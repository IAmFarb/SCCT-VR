// Stage 1b: own the view. Hooks UObject::ProcessEvent (H3: UObject vtable slot 4) and watches for the
// engine's per-frame PlayerCalcView event. After the game's script has filled in the camera, the hook
// can rewrite CameraLocation/CameraRotation before the renderer uses them.
// Safety: the hook validates its own hypothesis on the first calls (every Function argument must be a
// UFunction) and removes itself if that fails. Feature flag: stage1.camera_hook.
#include <windows.h>
#include <intrin.h>
extern "C" IMAGE_DOS_HEADER __ImageBase;

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <limits>
#include <cstring>
#include <string>
#include <vector>

#include "MinHook.h"
#include "core/mod.h"
#include "core/ticks.h"
#include "core/ue_reflect.h"
#include "core/xr_math.h"
#include "diagnostics/log.h"
#include "diagnostics/stack.h"
#include "input/dinput_inject.h"
#include "input/xr_session.h"
#include "body/sam_hands.h"
#include "debug/debug_menu.h"
#include "diagnostics/mesh_capture.h"
#include "weapons/weapons.h"
#include "comfort/comfort.h"
#include "interact/throwing.h"
#include "ui/action_wheel.h"

namespace scctvr::render {
void RequestPresentStackLog();
unsigned DeviceGeneration();  // 8m: device_hooks - a new device (a mission, an alt-tab).
unsigned HudDrawsLastFrame();  // device_hooks: the game's HUD draws in the last frame.
}
namespace scctvr::locomotion {
void Init();
void OnPlayerTick(uintptr_t controller, float dt);
}

namespace scctvr::camera {
void ApplyFollowers();  // 7z, below.
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);  // Below.
// 8p: the EEV's zoom (1 = none), set by locomotion from the left stick; the view narrows by it in the EEV.
std::atomic<double> g_eevZoom{1.0};
void SetEevZoom(double z) {
  g_eevZoom = z < 1.0 ? 1.0 : z;
  if (z <= 1.0) xr::SetViewZoom(1.0);  // 9b: out of the EEV the headset never stays magnified.
}
namespace {

constexpr int kProcessEventSlot = 4;

// PlayerCalcView(out Actor ViewActor, out vector CameraLocation, out rotator CameraRotation).
// Parameter block layout follows UnrealScript packing: 4-byte object, 12-byte vector, 12-byte rotator.
struct FVector { float X, Y, Z; };
struct FRotator { int32_t Pitch, Yaw, Roll; };  // 65536 units = 360 degrees.
struct PlayerCalcViewParms {
  uintptr_t ViewActor;
  FVector CameraLocation;
  FRotator CameraRotation;
};

using ProcessEvent_t = void(__fastcall*)(uintptr_t self, void* edx, uintptr_t function, void* parms, void* result);
ProcessEvent_t g_original = nullptr;
uintptr_t g_target = 0;

// Up to four PlayerCalcView UFunctions (base class + overrides), resolved once at install.
uintptr_t g_calcView[4] = {};
std::atomic<int> g_validated{0};  // >0 validated, <0 failed.
std::atomic<int> g_checks{0};
std::atomic<unsigned> g_calcViewCalls{0};
DWORD g_lastLog = 0;

// Instance offsets of the script properties first-person needs, measured at install (-1 = unknown).
struct Offsets {
  int location = -1, rotation = -1, collisionHeight = -1, collisionRadius = -1, eyeHeight = -1, baseEyeHeight = -1;
  int hiddenWord = -1;     // Actor.bHidden lives in a bitfield dword...
  uint32_t hiddenBit = 0;  // ...under this mask (UBoolProperty::BitMask).
  int fovAngle = -1, desiredFov = -1, defaultFov = -1;  // Controller.FovAngle, PlayerController.Desired/DefaultFOV.
} g_off;

// BUG-011: "screen" moments (main menu, in-engine cinematics) use the game's own camera and are
// shown on the virtual screen instead of in first-person stereo. Decided at PlayerCalcView time,
// read by the Draw hook on the next tick.
std::atomic<bool> g_screenContext{false};
std::atomic<bool> g_floatScreen{false};  // Lockpicking (5t): the game camera on a small floating screen, gameplay input.
std::atomic<bool> g_opticView{false};  // 9d: the optic cable is the headset view (its wrist HUD and hands hidden).
uintptr_t g_lastController = 0;  // Controller of the most recent PlayerCalcView (menu or level).
uintptr_t g_menuCheckedFor = 0;
bool g_controllerIsMenu = false;
int g_cinematicWord = -1;  // EPlayerController.bInCinematic bitfield dword and mask.
uint32_t g_cinematicBit = 0;
// In-mission menus (pause, briefing, loadout; PLAYTEST-3d): the game pauses (LevelInfo.Pauser set)
// and/or stops drawing the world (PlayerController.bStopRenderWorld). Both are clear in play.
int g_stopRenderWord = -1;
uint32_t g_stopRenderBit = 0;
int g_offLevel = -1, g_offPauser = -1;  // Actor.Level, LevelInfo.Pauser.

bool InMissionMenu(uintptr_t controller) {
  if (g_stopRenderWord >= 0 && (ue::Read<uint32_t>(controller + g_stopRenderWord) & g_stopRenderBit)) return true;
  if (g_offLevel < 0 || g_offPauser < 0) return false;
  const uintptr_t level = ue::Read<uintptr_t>(controller + g_offLevel);
  return level && ue::Read<uintptr_t>(level + g_offPauser) != 0;
}

bool g_forceScreen = false;  // 8h: the objectives screen (OPSAT) is open: shown on the virtual screen.
// 8i (user: "I opened the objectives menu and I clicked out of it but it kept the screen look and everything became
// blurry until I hit pause"): closed by a click in it, the game's OPSAT went away but the mod kept the virtual screen, and
// the next button sent F1 again (the OPSAT open once more - the blur). The game's HUD changes state while the OPSAT is
// open; when it's back in the state it had when the OPSAT was asked for, the OPSAT is closed.
std::string g_opsatHudWas;  // The HUD's state when the OPSAT was asked for ("" = not known).
bool g_opsatHudChanged = false;
DWORD g_opsatAskedAt = 0;
std::string HudState(uintptr_t controller) {
  static int offHud = -2;
  if (offHud == -2) offHud = ue::OffsetOf("PlayerController", "myHUD"), LOG_I("camera", "PlayerController.myHUD +0x%X", offHud);
  if (offHud < 0 || !controller) return "";
  const uintptr_t hud = ue::Read<uintptr_t>(controller + offHud);
  if (!hud || !ue::IsLive(hud)) return "";
  const uintptr_t frame = ue::Read<uintptr_t>(hud + 0xC);
  const uintptr_t node = frame ? ue::Read<uintptr_t>(frame + 0x1C) : 0;
  return node ? ue::ObjName(node) : "-";
}
// 2026-12-07 (user's clip: "when I click exit it doesn't go back to the VR view"; the log: the HUD's state read "HUD" all
// session, the OPSAT open or not, so its closing was never seen): the game's own record of which screen is up,
// EPlayerController.eCurrentGUIType (Echelon.u), is watched the same way - it changes when the OPSAT comes up, and when
// it is back to what it was when the OPSAT was asked for, the OPSAT is closed.
int GuiType(uintptr_t controller) {
  static const int off = ue::OffsetOf("EPlayerController", "eCurrentGUIType");
  return off >= 0 && controller && ue::IsLive(controller) ? ue::Read<uint8_t>(controller + off) : -1;
}
int g_opsatGuiWas = -1;
bool g_opsatGuiChanged = false;
// 2026-12-07 (second clip: EXIT clicked, the view stayed on the screen; the log: eCurrentGUIType stayed 0 with the
// OPSAT up): EPlayerController.m_eActiveView is the game's ePlayerView (Normal, ..., Opsat, ...) - its ProcessOpsat
// switches it. The value it takes after the OPSAT was asked for is the OPSAT's; when it leaves that value, the game
// closed the OPSAT (its EXIT, or anything else).
int ActiveView(uintptr_t controller) {
  static const int off = ue::OffsetOf("EPlayerController", "m_eActiveView");
  return off >= 0 && controller && ue::IsLive(controller) ? ue::Read<uint8_t>(controller + off) : -1;
}
int g_opsatViewWas = -1;  // m_eActiveView when the OPSAT was asked for.
int g_opsatView = -1;     // The value it changed to: the OPSAT's (-1 = not seen yet).
// 2026-12-08 (user's clip: EXIT clicked on the objectives screen, the view stayed on the virtual screen; the log: none of
// the values above changed): the OPSAT is drawn with the HUD, so the HUD's draws a frame (render::HudDrawsLastFrame) jump
// while it's up. The usual count before it was asked for is the baseline; once the count has risen well above it and
// then stays close to it for 12 ticks, the game closed the OPSAT (its EXIT, or anything else).
double g_hudDrawsUsual = -1;  // Running average of the HUD's draws a frame, while the OPSAT isn't up.
double g_opsatBase = -1, g_opsatNow = 0, g_opsatPeak = 0;
int g_opsatLowTicks = 0;
bool WatchOpsatDraws() {
  const double d = render::HudDrawsLastFrame();
  if (!g_forceScreen) {
    g_hudDrawsUsual = g_hudDrawsUsual < 0 ? d : g_hudDrawsUsual + (d - g_hudDrawsUsual) * 0.05;
    return false;
  }
  if (g_opsatBase < 0) return false;
  g_opsatNow += (d - g_opsatNow) * 0.3;
  g_opsatPeak = std::max(g_opsatPeak, g_opsatNow);
  const bool seenUp = g_opsatPeak > g_opsatBase * 1.5 + 15;
  const bool backDown = g_opsatNow < g_opsatBase * 1.25 + 8;
  static DWORD lastLog = 0;
  if (GetTickCount() - lastLog > 1000)
    lastLog = GetTickCount(), LOG_I("camera", "objectives screen: HUD draws a frame %.0f (before it %.0f, highest %.0f)", g_opsatNow, g_opsatBase, g_opsatPeak);
  g_opsatLowTicks = seenUp && backDown ? g_opsatLowTicks + 1 : 0;
  if (g_opsatLowTicks < 12) return false;
  LOG_I("camera", "objectives screen closed by the game (HUD draws a frame %.0f, %.0f while it was up, %.0f before)", g_opsatNow, g_opsatPeak, g_opsatBase);
  g_forceScreen = false, g_opsatBase = -1, g_opsatLowTicks = 0, g_opsatView = -1, g_opsatGuiChanged = false, g_opsatHudChanged = false;
  return true;
}
// 9f (user: "on the objective menu it still does the same thing when I hit exit"; the log: the HUD's draws stayed at
// 112 after EXIT - the virtual screen draws the game's whole HUD, about as many draws as the OPSAT): the game recentres
// the Windows cursor (SetCursorPos) every frame while one of its pointer screens is up, and not in play - the log's
// counts matched each opening of the OPSAT to its closing. Once the game has done that since the OPSAT was asked for,
// a stop of 600 ms (the game in front) is the OPSAT closed by the game.
// 9g (user, again: "When I hit exit it's still not going back to gameplay"; the log: up, the HUD drew 141 a frame and the
// game set its pointer every frame; after EXIT, 43-64 draws - the flat screen's whole HUD, above the VR view's 22 the
// first rule waited for - and the pointer set only when the hand's beam moved it, 30-90 ms apart): closed is now the
// draws fallen under 55% of the OPSAT's highest AND the pointer no longer set every frame, for 15 ticks running.
bool GameInFront();
bool WatchOpsatCursor() {
  static DWORD lastT = 0;
  static double everyFrame = 0;  // Share of recent ticks the game set its pointer on (1 = every one).
  static int lowTicks = 0;
  const DWORD t = dinput::GameCursorTick(), now = GetTickCount();
  const bool fresh = t != lastT;
  lastT = t;
  if (!g_forceScreen || !mod::Cfg()->GetBool("ui.opsat_cursor_close", true)) {
    everyFrame = 0, lowTicks = 0;
    return false;
  }
  everyFrame += ((fresh ? 1.0 : 0.0) - everyFrame) * 0.1;
  const bool seen = t && static_cast<int32_t>(t - g_opsatAskedAt) >= 0;
  static DWORD lastLog = 0;
  if (now - lastLog > 1000)
    lastLog = now, LOG_I("camera", "objectives screen: the game's pointer %s, set on %.0f%% of ticks; HUD draws %.0f of %.0f highest", seen ? ("last set " + std::to_string(now - t) + " ms ago").c_str() : "not set yet",
                         everyFrame * 100, g_opsatNow, g_opsatPeak);
  if (!seen || now - g_opsatAskedAt < 1000 || !GameInFront()) return false;
  const char* why = nullptr;
  if (now - t >= 600) {
    why = "its pointer stopped";
  } else {
    const bool wasUp = g_opsatBase >= 0 && g_opsatPeak > g_opsatBase * 1.5 + 15;
    lowTicks = wasUp && g_opsatNow < g_opsatPeak * 0.55 && everyFrame < 0.6 ? lowTicks + 1 : 0;
    if (lowTicks >= 15) why = "its draws fell and its pointer is no longer set every frame";
  }
  if (!why) return false;
  LOG_I("camera", "objectives screen closed by the game (%s: HUD draws %.0f of %.0f highest, pointer on %.0f%% of ticks)", why, g_opsatNow,
        g_opsatPeak, everyFrame * 100);
  g_forceScreen = false, g_opsatBase = -1, g_opsatLowTicks = 0, g_opsatView = -1, g_opsatGuiChanged = false, g_opsatHudChanged = false;
  lowTicks = 0;
  return true;
}
void WatchOpsat(uintptr_t controller) {
  if (WatchOpsatDraws() || WatchOpsatCursor()) return;  // (The draws first: they update the counts the pointer rule reads.)
  {
    const int view = ActiveView(controller);
    static int loggedView = -2;
    if (view != loggedView) LOG_I("camera", "EPlayerController.m_eActiveView %d -> %d%s", loggedView, view, g_forceScreen ? " (objectives screen up)" : ""), loggedView = view;
    if (g_forceScreen && view >= 0 && g_opsatViewWas >= 0) {
      if (g_opsatView < 0) {
        if (view != g_opsatViewWas) g_opsatView = view;
      } else if (view != g_opsatView) {
        LOG_I("camera", "objectives screen closed by the game (m_eActiveView %d -> %d)", g_opsatView, view);
        g_forceScreen = false, g_opsatView = -1, g_opsatGuiChanged = false, g_opsatHudChanged = false;
        return;
      }
    }
  }
  {
    const int gui = GuiType(controller);
    static int loggedGui = -2;
    if (gui != loggedGui) LOG_I("camera", "EPlayerController.eCurrentGUIType %d -> %d%s", loggedGui, gui, g_forceScreen ? " (objectives screen up)" : ""), loggedGui = gui;
    if (g_forceScreen && gui >= 0 && g_opsatGuiWas >= 0) {
      if (gui != g_opsatGuiWas) {
        g_opsatGuiChanged = true;
      } else if (g_opsatGuiChanged) {
        LOG_I("camera", "objectives screen closed by the game (eCurrentGUIType back to %d)", gui);
        g_forceScreen = false, g_opsatGuiChanged = false, g_opsatHudChanged = false;
        return;
      }
    }
  }
  const std::string st = HudState(controller);
  static std::string logged;
  if (st != logged) LOG_I("camera", "HUD state %s -> %s%s", logged.c_str(), st.c_str(), g_forceScreen ? " (objectives screen up)" : ""), logged = st;
  if (!g_forceScreen || st.empty() || g_opsatHudWas.empty()) return;
  if (st != g_opsatHudWas) {
    g_opsatHudChanged = true;
  } else if (g_opsatHudChanged) {
    LOG_I("camera", "objectives screen closed by the game (HUD back in %s)", st.c_str());
    g_forceScreen = false, g_opsatHudChanged = false;
  }
}
// 8m (clip: back from the hand tool, the game sat paused behind Sam with its HUD and no menu, and the mod kept it on the
// virtual screen until a level was loaded): the game paused while it was in the background and rebuilt its device on the
// way back, but its pause menu never came up. The game's own menus stop the world being drawn (bStopRenderWorld, measured
// PLAYTEST-3d); a pause first seen while the game isn't in front or within 3 s of a new device, with the world still
// drawn, is let go (LevelInfo.Pauser cleared, as the game's SetPause(false) does) once the game has been in front 1.5 s.
bool GameInFront() {
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid == GetCurrentProcessId();
}
void LetGoStrandedPause(uintptr_t controller) {
  static unsigned gen = 0;
  static DWORD genAt = 0, frontSince = 0;
  static bool pausedWas = false, stranded = false;
  static uintptr_t seen = 0, before = 0;  // The controller of the last tick, and of the last tick before the new device.
  if (g_offLevel < 0 || g_offPauser < 0 || !mod::Cfg()->GetBool("ui.unstick_pause", true)) return;
  const DWORD now = GetTickCount();
  if (render::DeviceGeneration() != gen) gen = render::DeviceGeneration(), genAt = now, before = seen;
  seen = controller;
  // A new device for a new level (a new controller, its "press any key" screen) isn't an alt-tab.
  const bool sameLevelDevice = now - genAt < 3000 && controller == before;
  const uintptr_t level = ue::Read<uintptr_t>(controller + g_offLevel);
  if (!level || !ue::Read<uintptr_t>(level + g_offPauser)) {
    pausedWas = stranded = false;
    return;
  }
  const bool front = GameInFront();
  if (!pausedWas) {
    pausedWas = true;
    stranded = !front || sameLevelDevice;
    if (stranded) LOG_I("camera", "paused %s", !front ? "while the game is in the background" : "just after a new device");
  }
  if (!front) frontSince = 0;
  else if (!frontSince) frontSince = now;
  if (g_stopRenderWord >= 0 && (ue::Read<uint32_t>(controller + g_stopRenderWord) & g_stopRenderBit)) stranded = false;  // Its menu is up.
  if (!stranded || !frontSince || now - frontSince < 1500) return;
  *reinterpret_cast<uintptr_t*>(level + g_offPauser) = 0;
  stranded = pausedWas = false;
  LOG_I("camera", "the game stayed paused with no menu after coming back to it: pause let go");
}

// 8i (clip: a laptop's e-mails went blurry - the game draws a computer's screen with its HUD, not in the headset's
// view): while Sam uses a computer the game goes to the virtual screen, like a menu.
bool ScreenState(uintptr_t controller) {
  if (!mod::Cfg()->GetBool("vr.computer_screen", true)) return false;
  const std::string& s = comfort::LiveState(controller);
  // 8p (user: "zoom isn't working, when attempted it flips the camera"; the log: in the EEV the game draws from its own camera
  // ~10 m ahead, which its zoom moves): the virtual screen (the game's own view, zoom and afterglow) was made the default -
  // then put back (user: "go back to headset view version"); ui.eev_screen chooses.
  if (s == "s_EEV") return mod::Cfg()->GetBool("ui.eev_screen", false);  // 8l: on the virtual screen; 8o: off - in the headset view.
  // 2026-12-08 (user's clip: opening a file cabinet went to the windowed view): s_ScanFiles is searching a file cabinet -
  // an animation in the world with nothing on the HUD to read, so it stays in the headset view. Only states that put
  // their screen on the game's HUD (a computer's, a keyboard's) go to the virtual screen.
  return s == "s_Computer" || s == "s_Keyboard";
}
bool IsScreenContext(uintptr_t controller) {
  WatchOpsat(controller);
  if (g_forceScreen) return true;
  if (ScreenState(controller)) return true;
  // The main menu is a level named "menu" with its own controller (PLAYTEST-1a: menu.EPlayerController0).
  if (controller != g_menuCheckedFor) {
    g_menuCheckedFor = controller;
    g_controllerIsMenu = ue::ObjPath(controller).rfind("menu.", 0) == 0;
    LOG_I("camera", "controller %s: %s", ue::ObjPath(controller).c_str(), g_controllerIsMenu ? "main menu (virtual screen)" : "gameplay");
  }
  if (!g_controllerIsMenu) LetGoStrandedPause(controller);
  if (g_controllerIsMenu || InMissionMenu(controller)) return true;
  if (g_cinematicWord >= 0) return (ue::Read<uint32_t>(controller + g_cinematicWord) & g_cinematicBit) != 0;
  return false;
}

// VR view state (game thread only).
struct VrView {
  bool centred = false;
  int32_t recenterYaw = 0;
  xrmath::Vec3 origin{0, 0, 0};  // Head position at recenter, UE axes, metres.
  uintptr_t fovController = 0;   // Controller whose FOV we overrode, to restore on exit.
} g_vr;
// 9a (VR SETTINGS, RESET HEIGHT): the head's height when it was chosen (UE axes, metres) - the standing height that maps
// onto Sam's eyes. Set on the render thread (the same thread as the game's), applied at the next view.
std::atomic<bool> g_heightRefSet{false}, g_heightApply{false};
double g_heightRefZ = 0;
uintptr_t g_lastSamLogged = 0;
uintptr_t g_hiddenPawn = 0;  // The pawn we hid, so it can be shown again.

// UBoolProperty::BitMask sits 0x10 after the Offset field in this build (memprobe: bHidden 0x80,
// bHiddenEd 0x4000, both at +0x54 with Offset at +0x44). Verified per property: must be one bit.
constexpr int kBoolBitMaskAfterOffset = 0x10;

void SetHidden(uintptr_t actor, bool hidden) {
  // 9b (the log: "Actor.bHidden not usable (word -1, mask 0x0); body hiding disabled" at a launch whose next one found it):
  // the lookup is tried again (every 2 s) instead of giving up for the session.
  if (actor && g_off.hiddenWord < 0) {
    static DWORD lastTry = 0;
    if (GetTickCount() - lastTry > 2000) {
      lastTry = GetTickCount();
      const uintptr_t prop = ue::FindProperty("Actor", "bHidden");
      const int word = prop ? ue::PropertyOffset(prop) : -1;
      const uint32_t bit = prop ? ue::Read<uint32_t>(prop + ue::GetLayout().propOffset + kBoolBitMaskAfterOffset) : 0;
      if (word > 0 && bit && (bit & (bit - 1)) == 0) g_off.hiddenWord = word, g_off.hiddenBit = bit, LOG_I("camera", "Actor.bHidden found on a later try: word +0x%X bit 0x%X", word, bit);
    }
  }
  if (!actor || g_off.hiddenWord < 0) return;
  auto* word = reinterpret_cast<uint32_t*>(actor + g_off.hiddenWord);
  uint32_t v;
  if (!ue::SafeRead(reinterpret_cast<uintptr_t>(word), &v, 4)) return;
  uint32_t next = hidden ? (v | g_off.hiddenBit) : (v & ~g_off.hiddenBit);
  if (next != v) *word = next;  // Game thread, inside ProcessEvent: same thread the script runs on.
}

void ShowHiddenPawn() {
  // 8i: after a level change the pawn hidden last may be freed memory (its level unloaded) - writing its hidden bit then
  // would corrupt whatever lives there now (a crash later, inside the game). Only a live object is un-hidden.
  if (g_hiddenPawn && ue::IsLive(g_hiddenPawn)) SetHidden(g_hiddenPawn, false);
  g_hiddenPawn = 0;
}

bool IsCalcView(uintptr_t fn) {
  for (uintptr_t f : g_calcView)
    if (f && f == fn) return true;
  return false;
}

// Every PlayerTick UFunction (the base one plus each EPlayerController state's override, ~15).
// The native engine raises PlayerTick through ProcessEvent once per tick after reading input.
uintptr_t g_playerTick[64] = {};
int g_playerTickCount = 0;
bool IsPlayerTick(uintptr_t fn) {
  for (int i = 0; i < g_playerTickCount; ++i)
    if (g_playerTick[i] == fn) return true;
  return false;
}

void Validate(uintptr_t function) {
  // H3 check: the 2nd argument of the real ProcessEvent is always a UFunction.
  const bool ok = ue::ObjName(ue::ObjClass(function)) == "Function";
  int n = ++g_checks;
  if (!ok) {
    g_validated = -1;
    LOG_E("camera", "ProcessEvent hypothesis failed on call %d (arg is not a UFunction); removing hook", n);
    MH_DisableHook(reinterpret_cast<void*>(g_target));
    return;
  }
  if (n == 200) {
    g_validated = 1;
    LOG_I("camera", "ProcessEvent hook validated: 200/200 calls carried a UFunction (H3 confirmed, slot %d @0x%08X)",
          kProcessEventSlot, static_cast<unsigned>(g_target));
  }
}

// Logs Sam's size once per pawn: the collision cylinder is the most reliable world-scale ruler
// (a standing human is ~1.8 m, so CollisionHeight, a half-height, should be ~0.9 m in units).
void LogPawnOnce(uintptr_t pawn) {
  if (!pawn || pawn == g_lastSamLogged) return;
  g_lastSamLogged = pawn;
  float h = g_off.collisionHeight >= 0 ? ue::Read<float>(pawn + g_off.collisionHeight) : -1.f;
  float r = g_off.collisionRadius >= 0 ? ue::Read<float>(pawn + g_off.collisionRadius) : -1.f;
  float eye = g_off.eyeHeight >= 0 ? ue::Read<float>(pawn + g_off.eyeHeight) : -1.f;
  float baseEye = g_off.baseEyeHeight >= 0 ? ue::Read<float>(pawn + g_off.baseEyeHeight) : -1.f;
  LOG_I("camera", "pawn %s: CollisionHeight %.1f (half-height), CollisionRadius %.1f, EyeHeight %.1f, BaseEyeHeight %.1f"
        " -> if Sam is 1.8 m tall: %.1f units per metre",
        ue::ObjName(pawn).c_str(), h, r, eye, baseEye, h > 0 ? h * 2.f / 1.8f : 0.f);
}

// BUG-006: SCCT snaps EyeHeight between stances (64 standing, 36.5 crouched): a ~27 cm instant
// drop that's harsh in a headset. Ease the eye's world Z towards its target with a frame-rate
// independent exponential (time constant comfort.eye_height_smoothing_ms; 0 = off). Only this
// game-driven height is eased; the tracked head offset added later is never smoothed. Large jumps
// (teleports, level changes, > 1.5 m) snap immediately so the eye never drifts through geometry.
// 2026-12-08 (user: "double check that the right eye jittering should be fixed"): the right eye's pass draws the same
// moment as the left's, but ~3 ms later (the left eye is drawn in between). The view's easing steps measured their step by
// the clock and took the right eye's pass to have "dt ~ 0" - it never did, so they moved on again in it, and the right eye
// was drawn from a slightly different place than the left by an amount that changed every frame: a shimmer in that eye
// whenever the view was easing (eye height on slopes and stairs, crouching, glides, pull-ups, crawl caps). The time since
// the last frame's step, read here: none in the right eye's pass, and the clock isn't moved on by it.
double StepSeconds(LARGE_INTEGER& last) {
  static LARGE_INTEGER freq{};
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  if (xr::Pass() == 1) return 0.0;
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  const double dt = last.QuadPart ? double(now.QuadPart - last.QuadPart) / freq.QuadPart : 0.0;
  last = now;
  return dt;
}
// The moment of this frame's view (seconds): the left eye's in the right eye's pass.
double ViewNow() {
  static LARGE_INTEGER freq{};
  static double left = 0;
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  if (xr::Pass() == 1 && left > 0) return left;
  LARGE_INTEGER q;
  QueryPerformanceCounter(&q);
  left = double(q.QuadPart) / freq.QuadPart;
  return left;
}

float SmoothedEyeZ(uintptr_t pawn, float targetZ) {
  static uintptr_t lastPawn = 0;
  static float z = 0.f;
  static LARGE_INTEGER last{};
  const double dt = StepSeconds(last);
  const double tauMs = mod::Cfg()->GetFloat("comfort.eye_height_smoothing_ms", 120);
  // BUG-012 diagnostics: log fast vertical changes of the eye target (climbs, ledges, crates) so
  // the trajectory can be read back: per-frame jump, gap to the eased height, and whether it snapped.
  static float lastTarget = 0.f;
  static unsigned logged = 0;
  const float step = targetZ - lastTarget;
  lastTarget = targetZ;
  if (pawn == lastPawn && std::fabs(step) > 4.f && dt > 0 && logged < 400) {
    ++logged;
    LOG_D("climb", "eye target %+.1f units in %.1f ms (gap to eased %.1f)%s", step, dt * 1000.0, targetZ - z,
          std::fabs(targetZ - z) > 150.f ? " -> SNAP (over 150)" : "");
  }
  if (pawn != lastPawn || tauMs <= 0 || std::fabs(targetZ - z) > 150.f || dt > 0.5) {
    lastPawn = pawn;
    z = targetZ;
    return z;
  }
  if (dt <= 0) return z;  // Second (right-eye) pass of the same tick: same height as the left eye.
  z += static_cast<float>((targetZ - z) * (1.0 - std::exp(-dt * 1000.0 / tauMs)));
  return z;
}

// PLAYTEST-5e ("some interaction sections where you crawl under stuff ... the head is too high and clips
// through it like at the rocks at the beginning of level 1"): a real crouch may stop higher than Sam's
// crouched eye, and the head may lean 35 cm ahead of him. While Sam is crouched the view may rise at most
// comfort.crouch_head_room_m above his crouched eye (NaN = no cap), and leans at most 8 cm (5o).
float g_crouchCapZ = std::numeric_limits<float>::quiet_NaN();
float g_standingEyeAboveFeet = 0.f;  // Sam's eye above his feet when standing (the pull-up path ends there).
float g_bodyTopZ = std::numeric_limits<float>::quiet_NaN();  // The top of Sam's collision, less 8 (5p): the view stays below.
xrmath::Quat g_feetUp{0, 0, 0, 1};  // Legs up on a pipe: the head frame's pitch (identity otherwise).
struct EyeCam {
  bool valid = false;
  FVector loc{};
  FRotator rot{};
};
EyeCam g_eyeCam[3];  // 6j: per pass (mono, left, right): the camera the frame is drawn from.
bool g_wallActive = false;  // Wall hug (PLAYTEST-5f): the view faces g_wallAwayYaw, away from the wall.
int32_t g_wallAwayYaw = 0;
int32_t g_viewYawRel = 0;   // The final view yaw relative to Sam's body (controller yaw), last frame.

// First person: put the eye at the pawn's eye height above its collision centre (Location), level
// the roll, and optionally take the controller's aim rotation instead of the orbit camera's
// (which carries damping, shake and tilt).
void ApplyFirstPerson(uintptr_t controller, PlayerCalcViewParms* p, bool aimRotation) {
  uintptr_t pawn = p->ViewActor;
  if (!pawn || g_off.location < 0) return;
  LogPawnOnce(pawn);
  FVector loc = ue::Read<FVector>(pawn + g_off.location);
  float eye = g_off.eyeHeight >= 0 ? ue::Read<float>(pawn + g_off.eyeHeight) : 0.f;
  if (eye <= 0.f && g_off.collisionHeight >= 0) eye = ue::Read<float>(pawn + g_off.collisionHeight) * 0.85f;
  // Stage 4a physical crouch: while Sam is crouched because the player crouched for real, keep the
  // standing eye height above his feet, so the tracked head drop is the only drop (no double dip).
  const float colH = g_off.collisionHeight >= 0 ? ue::Read<float>(pawn + g_off.collisionHeight) : 0.f;
  float& standingEyeAboveFeet = g_standingEyeAboveFeet;
  float eyeZ = loc.Z + eye;
  // Stance from Pawn.bIsCrouched: eye heights vary between sessions (64/36.5 and 91.5/64 seen).
  if (!comfort::IsCrouched(pawn)) standingEyeAboveFeet = eye + colH;
  else if (comfort::PhysicalCrouch() && standingEyeAboveFeet > 0) eyeZ = loc.Z - colH + standingEyeAboveFeet;
  // Legs up on a pipe (PLAYTEST-5f): Sam lies along under the pipe, face down; his eye height (straight up
  // from his centre) would be above the pipe. Just below his centre instead (estimate, check in the headset).
  if (comfort::LiveState(controller) == "s_HandOverHandFeetUp") eyeZ = loc.Z - 20.f;
  g_crouchCapZ = comfort::IsCrouched(pawn) ? static_cast<float>(loc.Z + eye + mod::Cfg()->GetFloat("comfort.crouch_head_room_m", -0.10) * 100.0 * mod::Cfg()->GetFloat("render.world_scale", 1.0))
                                           : std::numeric_limits<float>::quiet_NaN();
  // PLAYTEST-5p (crawling under the level 1 rock, s_Vent: "see how my head is going through the rock? I need that to
  // not happen"): the crouch cap above only knows the normal crouch. Sam's collision always fits under what he is in,
  // so in every state the view stays below the top of his collision cylinder (less 8 units).
  g_bodyTopZ = colH > 0 ? static_cast<float>(loc.Z + colH - 8.f) : std::numeric_limits<float>::quiet_NaN();
  p->CameraLocation = {loc.X, loc.Y, SmoothedEyeZ(pawn, eyeZ)};
  if (aimRotation && g_off.rotation >= 0) p->CameraRotation = ue::Read<FRotator>(controller + g_off.rotation);
  p->CameraRotation.Roll = 0;

  // Hide the body we're standing inside (Stage 7 brings a proper body back). Re-applied every
  // frame because game script also toggles bHidden (e.g. around cinematics).
  if (mod::Cfg()->GetBool("body.hide_player", true) && !body::ShowingSam() && !meshcap::KeepSamShown()) {  // 5l: his hands shown: the body stays (7f: also while his model is captured).
    if (g_hiddenPawn && g_hiddenPawn != pawn) ShowHiddenPawn();
    SetHidden(pawn, true);
    g_hiddenPawn = pawn;
  } else {
    ShowHiddenPawn();
  }
}

void SetFov(uintptr_t controller, float fov) {
  if (g_off.fovAngle >= 0) *reinterpret_cast<float*>(controller + g_off.fovAngle) = fov;
  if (g_off.desiredFov >= 0) *reinterpret_cast<float*>(controller + g_off.desiredFov) = fov;  // Or the game eases back.
}

void RestoreFov() {
  if (!g_vr.fovController) return;
  float dflt = g_off.defaultFov >= 0 ? ue::Read<float>(g_vr.fovController + g_off.defaultFov, 75.f) : 75.f;
  SetFov(g_vr.fovController, dflt);
  LOG_I("camera", "VR view off: FOV restored to %.0f", dflt);
  g_vr.fovController = 0;
}

// Stage 1d: the headset owns the view. Position = Sam's eye + tracked head offset; rotation = body
// yaw (mouse/controller turning) + head orientation, including the head's own pitch and roll.
// Nothing the game computes (orbit, damping, shake, tilt) reaches the final rotation.
// Stage 4 (PLAYTEST-4a: getting on/off ladders and climbing crates "feels like I'm being snapped on
// and off"): during traversal moves the game teleports Sam onto the ladder/ledge and turns him to
// face it in one tick, which in first person moves and spins the player. While the controller is in a
// grab/pull-up or climbing state (and briefly after), the camera glides to Sam's new eye position and
// facing instead (time constant comfort.traversal_glide_ms). Normal walking is untouched.
void GlideTraversal(uintptr_t controller, PlayerCalcViewParms* p) {
  static bool active = false;
  static FVector loc{};
  static double yaw = 0;
  static DWORD tailUntil = 0;
  static LARGE_INTEGER last{};
  const double dt = StepSeconds(last);  // (None in the right eye's pass.)
  const double tau = mod::Cfg()->GetFloat("comfort.traversal_glide_ms", 180) / 1000.0;
  const std::string& state = comfort::LiveState(controller);
  const bool traversal = tau > 0 && (comfort::IsTransitionState(state) || comfort::IsClimbState(state) || comfort::IsInteractState(state) ||
                                     comfort::IsWallState(state));
  if (traversal) tailUntil = GetTickCount() + 400;
  const bool want = traversal || ticks::Before(tailUntil);
  const FVector target = p->CameraLocation;
  const double targetYaw = p->CameraRotation.Yaw;
  const double dx = target.X - loc.X, dy = target.Y - loc.Y, dz = target.Z - loc.Z;
  const double dyaw = static_cast<int16_t>(static_cast<uint16_t>(static_cast<int32_t>(targetYaw - yaw)));  // Wrapped.
  if (!active && !want) {  // Follow exactly, remembering this frame for the next one.
    loc = target;
    yaw = targetYaw;
    return;
  }
  if (std::sqrt(dx * dx + dy * dy + dz * dz) > 400) {  // A real teleport (checkpoint, level change): don't glide.
    loc = target;
    yaw = targetYaw;
    active = false;
    return;
  }
  active = true;
  if (dt > 0) {  // Second (right-eye) pass of a tick: dt 0, same values as the left eye.
    const double k = 1.0 - std::exp(-std::min(dt, 0.1) / tau);
    loc.X += static_cast<float>(dx * k), loc.Y += static_cast<float>(dy * k), loc.Z += static_cast<float>(dz * k);
    yaw += dyaw * k;
  }
  p->CameraLocation = loc;
  p->CameraRotation.Yaw = static_cast<int32_t>(std::lround(yaw));
  if (!want && std::fabs(dx) + std::fabs(dy) + std::fabs(dz) < 2 && std::fabs(dyaw) < 100) active = false;
}

// Stage 4 roomscale (v3, PLAYTEST-4b). v1 held the view at a leash edge until Sam caught up ("stop me
// and kinda jitter me back"); v2 credited Sam's steps back to the view a tick late ("jitters a little
// when I stop ... not exactly 1 to 1"). v3 decouples them: while you walk in the room, the view is a
// fixed world anchor (W) plus your tracked head offset, exactly 1:1, and Sam's own movement doesn't
// touch it; locomotion walks Sam towards the view. W rides along with Sam (carry) when the stick moves
// him, when he isn't on the ground (ladders, falls, scripted moves), on teleports, or with roomscale
// walking off. If the view gets more than comfort.head_radius_m ahead of Sam's body (a wall stops him,
// or you outpace him), W is held back so the view stays within reach of his collision, out of walls.
constexpr double kFreeLeanM = 0.12;  // Leaning this far doesn't walk Sam.
struct Roomscale {
  bool init = false;
  double wx = 0, wy = 0;          // World anchor of the tracking origin (horizontal).
  double lastBx = 0, lastBy = 0;  // Sam's eye (base) last tick.
  double ax = 0, ay = 0;          // W - base this tick: added to the camera in both eye passes.
} g_rs;
bool g_stickDriving = false;               // Set by locomotion each tick.
// Tracking -> world mapping of the last view (Stage 5c): world = base + YawRotate((p - origin) * upm, yaw).
struct Mapping {
  bool valid = false;
  double bx = 0, by = 0, bz = 0;  // World point the tracking origin maps to.
  int32_t yaw = 0;
  double upm = 100;
} g_mapping;
xrmath::Vec3 g_roomscaleTarget{0, 0, 0};   // World units from Sam's eye to where the view leads.

void UpdateRoomscale(uintptr_t controller, double bx, double by, const xrmath::Vec3& headOff, int32_t bodyYaw) {
  auto cfg = mod::Cfg();
  const double upm = 100.0 * cfg->GetFloat("render.world_scale", 1.0);
  const bool holding = comfort::IsHoldingState(comfort::LiveState(controller));
  const double radius = cfg->GetFloat("comfort.head_radius_m", 0.35);
  // PLAYTEST-5v ("if I lean too far in one direction ... the game holds my vision from going any farther even in a wide
  // open area"): the crouched 8 cm limit (5o, for the rock) is gone - crawls (s_Vent, s_NarrowGap) keep 5 cm and the
  // collision-top cap; and while Sam is walking after the view (not blocked), the limit stretches to
  // comfort.head_radius_open_m.
  const std::string& rsState = comfort::LiveState(controller);
  const bool tight = rsState == "s_Vent" || rsState == "s_NarrowGap";  // 5p: crawls and squeezes: 5 cm.
  // 7u (user: "when the player grabs a guard there seems to be a kind of fish eye effect, maybe it's because it won't let
  // the player move? Try having the player be able to move their head freely and just having the guard move with
  // them"): holding (PLAYTEST-5c) kept the head to a 10 cm lean and didn't walk Sam; now, with comfort.hold_free_head, the
  // head moves as freely as ever and walks Sam after it - the game carries the guard with him.
  // 8f (user, guard grab clip: "Something broke here"): the game never walks Sam in a hold, so the free head drifted the
  // view 50-100 cm off him (the guard far away, looking at the floor), and the head's walking pushes (Strafe doesn't
  // apply in s_Grab) made the game turn Sam about. Locked again by default, with a wider lean (comfort.hold_lean_m).
  const bool holdLocked = holding && !cfg->GetBool("comfort.hold_free_head", false);
  double maxR = (holdLocked ? std::min(cfg->GetFloat("comfort.hold_lean_m", 0.15), radius) : tight ? std::min(0.05, radius) : radius) * upm;
  const bool walk = maxR > 0 && !holdLocked && cfg->GetBool("comfort.roomscale_walk", true);
  const bool ground = comfort::IsGroundState(comfort::LiveState(controller));
  if (!g_rs.init) g_rs = {true, bx, by, bx, by, 0, 0};
  const double dbx = bx - g_rs.lastBx, dby = by - g_rs.lastBy;
  g_rs.lastBx = bx, g_rs.lastBy = by;
  {  // 9e (user: "when hopping on ladders from the top the player isn't always made center on the ladder ... Make the player
     // on ladders always in the middle"): getting onto a ladder, and once on it, the view is put on Sam's eye whatever
     // spot in the room the head is at; the head moves it from there as before.
    static std::string was;
    const bool ladderNow = rsState == "s_GrabbingNarrowLadder" || rsState == "s_NarrowLadder";
    if (rsState != was && ladderNow && cfg->GetBool("comfort.ladder_centre", true)) {
      g_rs.wx = bx - headOff.x, g_rs.wy = by - headOff.y;
      LOG_I("camera", "%s: the view centred on Sam (head %.0f units off him)", rsState.c_str(), std::hypot(headOff.x, headOff.y));
    }
    was = rsState;
  }
  // Stealth door (user: "when I hold the grip on the door handle it won't move me"): the game walks Sam to
  // the middle of the door, but the view stays where you stood (W isn't carried or held back). Afterwards
  // the view isn't pulled to Sam either: roomscale walking brings him back to you (up to 4 s, within 1.5 m).
  static bool returning = false;
  static DWORD returnUntil = 0;
  const bool stayPut = comfort::IsStayPutState(comfort::LiveState(controller));
  if (stayPut) returning = true, returnUntil = GetTickCount() + 4000;
  // 8f (user: "if sam hops onto something he doesn't have to climb if the thumbstick isn't held forward he'll just go
  // backwards a little bit and fall off"): a hop ends with the game moving Sam ~57 units onto the ledge in the tick he's
  // back to walking, which wasn't carried - the view stayed behind and roomscale walked him back off. His moves are
  // carried for comfort.landing_carry_ms after any state off the ground.
  static DWORD carryUntil = 0;
  if (!ground) carryUntil = GetTickCount() + static_cast<DWORD>(cfg->GetFloat("comfort.landing_carry_ms", 600));
  const bool landing = ticks::Before(carryUntil);
  if (std::hypot(dbx, dby) > 300 || (!stayPut && (!walk || !ground || g_stickDriving || landing))) g_rs.wx += dbx, g_rs.wy += dby;  // Carry.
  double ex = g_rs.wx + headOff.x - bx, ey = g_rs.wy + headOff.y - by, e = std::hypot(ex, ey);
  if (returning && !stayPut && (e <= maxR || e > 1.5 * upm || !ticks::Before(returnUntil))) returning = false;
  {  // Sam following (5v): his movement this tick toward the view's lead, smoothed; > 40 units/s = not blocked.
    static double follow = 0;
    const double toward = e > 1 ? (dbx * ex + dby * ey) / e : 0.0;  // Units this tick.
    follow += (toward - follow) * 0.2;
    if (!holdLocked && !tight && walk && ground && follow > 0.5)
      maxR = std::max(maxR, cfg->GetFloat("comfort.head_radius_open_m", 0.6) * upm);
  }
  if (maxR > 0 && e > maxR && !returning) {  // Hold the view back within reach of Sam's body.
    const double k = (e - maxR) / e;
    g_rs.wx -= ex * k, g_rs.wy -= ey * k;
    ex *= 1 - k, ey *= 1 - k, e = maxR;
  }
  if (holdLocked) {  // PLAYTEST-5j ("stop Sam's head from going through the guard's head"): no leaning forward of Sam's eye (7u: locked holds only).
    const double yr = xrmath::ToRadians(bodyYaw), fx = std::cos(yr), fy = std::sin(yr);
    const double fwd = ex * fx + ey * fy;
    if (fwd > 0) g_rs.wx -= fx * fwd, g_rs.wy -= fy * fwd, ex -= fx * fwd, ey -= fy * fwd, e = std::hypot(ex, ey);
  }
  if (g_wallActive) {  // Wall hug (5f): the wall is behind the view; the head leans back at most comfort.wall_head_room_m.
    const double ang = xrmath::ToRadians(g_wallAwayYaw), nx = std::cos(ang), ny = std::sin(ang);
    const double back = -(ex * nx + ey * ny), room = cfg->GetFloat("comfort.wall_head_room_m", 0.10) * upm;
    if (back > room) {
      const double k = back - room;
      g_rs.wx += nx * k, g_rs.wy += ny * k, ex += nx * k, ey += ny * k;
      e = std::hypot(ex, ey);
    }
  }
  const double free = kFreeLeanM * upm;
  g_roomscaleTarget = {0, 0, 0};
  if (walk && ground && e > free) {
    g_roomscaleTarget = {ex * (e - free) / e, ey * (e - free) / e, 0};
  }
  // PLAYTEST-5d ("try moving the guard like 4 inches forward so he's not as close"): the guard's spot is
  // the game's, so the view eases back behind Sam's eye instead (1 cm per tick).
  static double back = 0;
  const double wantBack = holding ? cfg->GetFloat("comfort.hold_pullback_m", 0.30) * upm : 0.0;
  back += std::clamp(wantBack - back, -1.0, 1.0);
  const double yawRad = bodyYaw * 3.14159265358979 / 32768.0;
  g_rs.ax = g_rs.wx - bx - std::cos(yawRad) * back, g_rs.ay = g_rs.wy - by - std::sin(yawRad) * back;
}

// During interactions the game turns Sam to face the door/item (IsInteractState). Absorbing that turn into
// the recenter yaw keeps the view's world heading, so the player isn't spun (PLAYTEST-5c stealth door).
void ViewYawLock(uintptr_t controller, int32_t bodyYaw) {
  static int32_t last = 0;
  static bool have = false;
  const std::string state = comfort::LiveState(controller);
  // Pipes (PLAYTEST-5f): Sam turns round whenever he changes direction along a pipe; the view mustn't spin.
  const bool pipe = state == "s_HandOverHand" || state == "s_HandOverHandFeetUp" || state == "s_GrabbingHandOverHand";
  // 9e: in a vent the game's turn of Sam (into it, along it) isn't the view's either.
  const bool vent = comfort::IsCrawlState(state) && mod::Cfg()->GetBool("comfort.vent_keep_heading", true);
  const int32_t delta = static_cast<int16_t>(static_cast<uint16_t>(bodyYaw - last));  // Wrapped.
  if (have && (comfort::IsInteractState(state) || pipe || vent))  // (Holding: 5h turns Sam himself, the view follows him.)
    g_vr.recenterYaw += delta;
  // 9e (user: "when crawling through stuff is an option would you be able to see what direction it would've put Sam and put
  // the player in that direction"): getting into a vent the game turns Sam to the way the vent goes (the log: 88 + 59 deg
  // over 2 s). That turn is kept out of the view while it plays (no slow spin), and once it's done - Sam's heading still
  // for comfort.vent_face_settle_ms - the view is turned once so where you look is the way he crawls.
  static bool wasVent = false, entering = false;
  static DWORD enterAt = 0, turnAt = 0;
  const DWORD now = GetTickCount();
  if (vent && !wasVent && mod::Cfg()->GetBool("comfort.vent_face_crawl", true)) entering = true, enterAt = turnAt = now;
  if (!vent) entering = false;
  if (entering && have && std::abs(delta) > 30) turnAt = now;  // (30 units: under 0.2 deg.)
  const DWORD settle = static_cast<DWORD>(std::max(50.0, double(mod::Cfg()->GetFloat("comfort.vent_face_settle_ms", 300))));
  if (entering && now - enterAt > 400 && (now - turnAt > settle || now - enterAt > 4000)) {
    entering = false;
    const int32_t rel = g_viewYawRel;  // Where the view looks, relative to Sam (head included).
    g_vr.recenterYaw += rel;
    LOG_I("camera", "vent: the view turned %.0f deg to face the way Sam crawls (%lu ms after getting in)", rel * 360.0 / 65536.0, now - enterAt);
  }
  wasVent = vent;
  last = bodyYaw;
  have = true;
}

// Pull-ups (user, 2026-10-29: "No jittery pull ups or instant popping I want a constant smooth camera
// movement"). Recon PLAYTEST-5f: in s_HoistingAboveLedge Sam's body barely moves for the whole animation
// (0.7-2.1 s), then jumps ~57 units forward and up onto the ledge in one tick. The end is known at the
// start: the ledge top (EPawn.m_geoTopPoint) and the forward offset (EPlayerController.m_HoistAnimOffset.X).
// So the view follows one smooth path there over comfort.hoist_ms: up first, then over the edge. When the
// game's jump comes, the path's end becomes Sam's real eye (no pop).
void HoistPath(uintptr_t controller, PlayerCalcViewParms* p) {
  static int offTop = -2, offAnim = -1;
  static bool on = false, landed = false;
  static FVector from{}, to{};
  static double t0 = 0;
  static double T = 1.0;
  static std::string cur, prev;  // This state and the one before it.
  static bool jumpPending = false;  // A jump pull-up is playing: glide when Sam lands.
  const double now = ViewNow();  // The left eye's moment in the right eye's pass.
  if (offTop == -2) {
    offTop = ue::OffsetOf("EPawn", "m_geoTopPoint");
    offAnim = ue::OffsetOf("EPlayerController", "m_HoistAnimOffset");
  }
  const std::string& state = comfort::LiveState(controller);
  const bool hoisting = state == "s_HoistingAboveLedge";
  if (state != cur) prev = cur, cur = state;
  const bool fromHang = hoisting && prev == "s_Ledge";
  // PLAYTEST-5i: the predicted end is right only when pulling up from a hang (s_Ledge: m_geoTopPoint is that
  // ledge); jump pull-ups were off by 1.1-3.4 m (the point is stale). Those glide Quake VR style instead: when
  // Sam lands on top, the view goes from his last eye before it to his new one in comfort.hoist_glide_ms.
  if (hoisting && !fromHang && !on) {
    jumpPending = true;
    from = p->CameraLocation;  // Follow Sam (barely moving) until he lands; the glide starts here.
    return;
  }
  if (!hoisting && jumpPending) {
    jumpPending = false;
    on = true, landed = true, t0 = now, T = mod::Cfg()->GetFloat("comfort.hoist_glide_ms", 350) / 1000.0;
    LOG_I("climb", "pull-up landed: the view glides up %.0f units over %.0f ms", p->CameraLocation.Z - from.Z, T * 1000);
  }
  const uintptr_t pawn = p->ViewActor;
  if (hoisting && fromHang && !on && pawn && offTop >= 0 && g_off.location >= 0) {
    T = mod::Cfg()->GetFloat("comfort.hoist_ms", 1000) / 1000.0;
    on = true, landed = false, t0 = now;
    from = p->CameraLocation;
    const FVector loc = ue::Read<FVector>(pawn + g_off.location);
    const double yaw = xrmath::ToRadians(ue::Read<int32_t>(pawn + g_off.rotation + 4));
    const double fwd = offAnim >= 0 ? ue::Read<float>(controller + offAnim) : 57.0;
    const double topZ = ue::Read<float>(pawn + offTop + 8);
    to = {static_cast<float>(loc.X + std::cos(yaw) * fwd), static_cast<float>(loc.Y + std::sin(yaw) * fwd),
          static_cast<float>(topZ + g_standingEyeAboveFeet)};
    if (g_standingEyeAboveFeet <= 0 || std::fabs(to.Z - from.Z) > 400) to.Z = from.Z + 150;  // Bad read: a plain rise.
    LOG_I("climb", "pull-up: view path (%.0f, %.0f, %.0f) -> (%.0f, %.0f, %.0f) over %.0f ms", from.X, from.Y, from.Z, to.X, to.Y,
          to.Z, T * 1000);
  }
  if (!on) return;
  if (!hoisting && !landed) {
    landed = true;
    LOG_I("climb", "pull-up done: predicted end off by (%.0f, %.0f, %.0f), %.0f ms in", p->CameraLocation.X - to.X,
          p->CameraLocation.Y - to.Y, p->CameraLocation.Z - to.Z, (now - t0) * 1000);
  }
  if (landed) to = p->CameraLocation;  // The real end: follow Sam from here.
  const double u = std::clamp((now - t0) / T, 0.0, 1.0);
  const auto smooth = [](double x) { x = std::clamp(x, 0.0, 1.0); return x * x * (3 - 2 * x); };
  const double up = smooth(u / 0.7), over = smooth((u - 0.35) / 0.65);  // Rise first, then over the edge.
  p->CameraLocation = {static_cast<float>(from.X + (to.X - from.X) * over), static_cast<float>(from.Y + (to.Y - from.Y) * over),
                       static_cast<float>(from.Z + (to.Z - from.Z) * up)};
  if ((u >= 1 && landed) || now - t0 > 5) on = false;
}

// Wall hug (user, 2026-10-29: "glide the camera to the wall and make sure they're facing away from the
// wall"). Recon PLAYTEST-5f: in s_SideToWall Sam's Rotation points ALONG the wall (it flips with the move
// direction); he walked up facing the wall. So the view faces the perpendicular nearest to the opposite of
// that approach, whichever way Sam turns along the wall; the glide eases the turn in.
// 8i (user: "when attaching to a wall it made the vision aim towards the wall, it's gotta aim directly against the
// wall"): the way he walked up isn't always the way to the wall (the head turned, or walking along it). The wall itself
// is found: a trace 80 units out from Sam to each side of his facing (which lies along the wall); the side it hits is the
// wall, and the view faces the other way. -1 if neither side (or both) hits.
// The world's geometry between two points (Actor.Trace from `actor`, actors not traced): 1 hit (where), 0 clear, -1 the
// trace couldn't be made.
int TraceWorld(uintptr_t actor, const float s[3], const float e[3], float hitAt[3]) {
  static uintptr_t fn = 0;
  static int hit = -1, end = -1, start = -1;
  static bool tried = false;
  if (!tried) {
    tried = true;
    fn = ue::FindObject("Trace", "Function", "Actor");
    for (int i = 0, n = ue::ObjectCount(); fn && i < n; ++i) {
      const uintptr_t o = ue::ObjectAt(i);
      if (!o || ue::ObjOuter(o) != fn) continue;
      const std::string name = ue::ObjName(o);
      if (name == "HitLocation") hit = ue::PropertyOffset(o);
      else if (name == "TraceEnd") end = ue::PropertyOffset(o);
      else if (name == "TraceStart") start = ue::PropertyOffset(o);
    }
  }
  if (!fn || hit < 0 || end < 0 || start < 0 || !actor || !ue::IsLive(actor)) return -1;
  alignas(8) uint8_t parms[256] = {};
  memcpy(parms + start, s, 3 * sizeof(float)), memcpy(parms + end, e, 3 * sizeof(float));
  if (!CallFunction(actor, fn, parms)) return -1;
  memcpy(hitAt, parms + hit, 3 * sizeof(float));
  return hitAt[0] != 0 || hitAt[1] != 0 || hitAt[2] != 0 ? 1 : 0;
}

int WallSide(uintptr_t pawn, int32_t bodyYaw) {
  static const int offLoc = ue::OffsetOf("Actor", "Location");
  if (offLoc < 0 || !pawn || !ue::IsLive(pawn)) return -1;
  const float* loc = reinterpret_cast<const float*>(pawn + offLoc);
  double dist[2] = {1e9, 1e9};
  for (int side = 0; side < 2; ++side) {
    const double yaw = xrmath::ToRadians(bodyYaw + (side ? -16384 : 16384));
    const float s[3] = {loc[0], loc[1], loc[2]}, e[3] = {float(loc[0] + 80 * std::cos(yaw)), float(loc[1] + 80 * std::sin(yaw)), loc[2]};
    float h[3];
    const int r = TraceWorld(pawn, s, e, h);
    if (r < 0) return -1;
    if (r > 0) dist[side] = std::hypot(h[0] - loc[0], h[1] - loc[1]);
  }
  LOG_I("camera", "wall hug: wall %.0f units at +90 deg, %.0f at -90 deg", dist[0] > 1e8 ? -1.0 : dist[0], dist[1] > 1e8 ? -1.0 : dist[1]);
  if (dist[0] > 1e8 && dist[1] > 1e8) return -1;
  return dist[0] <= dist[1] ? 0 : 1;
}

void WallView(uintptr_t controller, PlayerCalcViewParms* p) {
  static int32_t approach = 0;
  const bool wall = comfort::IsWallState(comfort::LiveState(controller));
  const int32_t body = p->CameraRotation.Yaw;
  if (!wall) {
    approach = body;
    g_wallActive = false;
    return;
  }
  int32_t want = g_wallActive ? g_wallAwayYaw : approach + 32768;
  if (!g_wallActive && p->ViewActor) {
    // Sam's own facing (along the wall), not the view's: the trace goes square to it.
    static const int offRot = ue::OffsetOf("Actor", "Rotation");
    const int32_t samYaw = offRot >= 0 ? ue::Read<int32_t>(p->ViewActor + offRot + 4) : body;
    const int side = WallSide(p->ViewActor, samYaw);
    if (side >= 0) want = samYaw + (side == 0 ? -16384 : 16384);  // Away from the side the wall is on.
  }
  const int32_t a = body + 16384, b = body - 16384;
  const auto dist = [](int32_t x, int32_t y) { return std::abs(static_cast<int16_t>(static_cast<uint16_t>(x - y))); };
  const int32_t pick = dist(a, want) <= dist(b, want) ? a : b;
  // 9g (user: "was having inconsistent problems moving back and forth"): Sam turns round (~120-180 deg over up
  // to a second) whenever he reverses along the wall, and following his facing mid-turn swung the wall's
  // direction - and with it which way the stick moved him. Once on the wall the direction only follows his
  // facing within 20 deg (a slightly bent wall), never through a turn.
  if (!g_wallActive || dist(pick, g_wallAwayYaw) <= 3641) g_wallAwayYaw = pick;
  if (!g_wallActive) LOG_I("camera", "wall hug: view faces away from the wall (yaw %d)", g_wallAwayYaw & 0xFFFF);
  g_wallActive = true;
  p->CameraRotation.Yaw = g_wallAwayYaw;
}

// Legs up on a pipe (user, 2026-10-29: "their perspective will change facing down and they can move their
// head around and look"): the whole head frame pitches down by comfort.feet_up_pitch_deg about the
// recentered right axis (eased in/out over 0.5 s); looking straight ahead then looks at the floor.
xrmath::Quat FeetUpFrame(uintptr_t controller) {
  static double blend = 0;
  static LARGE_INTEGER last{};
  const double dt = std::min(0.1, StepSeconds(last));  // (None in the right eye's pass.)
  const bool feetUp = comfort::LiveState(controller) == "s_HandOverHandFeetUp";
  // PLAYTEST-5n ("when I hit jump when holding onto a pipe make sure the view goes straight down and then from there
  // let the player adjust"): wherever the head looks as the legs go up ends up looking straight down. Its yaw
  // becomes straight ahead, and the tilt is comfort.feet_up_pitch_deg plus the head's own pitch at that moment.
  // 8e (user: "no matter what make the players view look down when starting the action and the camera on right stick is
  // broken here"): the tilt turns about the right axis of where the head looked as the legs went up, kept for the whole
  // hang. It used the recentred yaw, which the right stick turns (TurnView) - a stick turn then tipped the view
  // sideways instead of spinning it, and setting that yaw at the start jerked the view round. Now the stick only adds a
  // turn about the vertical (the final camera's yaw), so looking straight down it spins the view in place.
  static bool wasFeetUp = false;
  static double tilt = 90;
  static int32_t axisYaw = 0;
  if (feetUp && !wasFeetUp) {
    const xr::HeadPose& h = xr::Head();
    const double base = mod::Cfg()->GetFloat("comfort.feet_up_pitch_deg", 90);
    tilt = base;
    axisYaw = g_vr.recenterYaw;
    if (h.valid) {
      const xrmath::Rot r = xrmath::QuatToRot(h.orientation);
      axisYaw = r.yaw;
      tilt = std::clamp(base + static_cast<int16_t>(static_cast<uint16_t>(r.pitch)) * 360.0 / 65536.0, 0.0, 180.0);
    }
    LOG_I("camera", "legs up on the pipe: the view turns %.0f deg down", tilt);
  }
  wasFeetUp = feetUp;
  blend = std::clamp(blend + (feetUp ? dt : -dt) / 0.5, 0.0, 1.0);
  const double ease = blend * blend * (3 - 2 * blend);
  const double pitch = -tilt * xrmath::kPi / 180.0 * ease;
  // XR space: y up, -z forward. Rotate about the right axis of the recentered forward: yaw it there, pitch, yaw back.
  const double rc = -xrmath::ToRadians(axisYaw);  // UE yaw (clockwise from above) -> XR angle about +y.
  const xrmath::Quat yawTo{0, std::sin(rc / 2), 0, std::cos(rc / 2)}, yawBack{0, -std::sin(rc / 2), 0, std::cos(rc / 2)};
  return xrmath::Mul(xrmath::Mul(yawTo, xrmath::PitchQuat(pitch)), yawBack);
}

// Traversal asks for the view to be somewhere now (ladder mounts, climbing off the top: PLAYTEST-5g), set every
// gameplay tick while it applies; the traversal glide eases into it.
struct ViewTarget {
  DWORD at = 0;
  FVector eye{};
  bool hasYaw = false;
  int32_t yaw = 0;
} g_viewTarget;

void ApplyViewTarget(PlayerCalcViewParms* p) {
  if (!g_viewTarget.at || GetTickCount() - g_viewTarget.at > 150) return;
  if (!std::isnan(g_viewTarget.eye.X)) p->CameraLocation = g_viewTarget.eye;  // NaN: the yaw only.
  if (g_viewTarget.hasYaw) p->CameraRotation.Yaw = g_viewTarget.yaw;
}

// 7g (user: "for items that Sam can scale and the player can move back and forth on look into a way so the player can
// move back and forth freely instead of being locked into Sam's pre determined movement distances"). The game moves Sam
// on a ladder, pipe or ledge in its own steps (and v13/v14's direct moves broke the ends, PLAYTEST-5i), so Sam keeps
// them; the view instead follows the hands 1:1 along the climb (traversal adds each tick's pull), and Sam's own steps
// are taken out of it, up to comfort.climb_free_cm away from where the game has him. Letting go eases the view back.
struct FreeClimb {
  DWORD at = 0;
  double pending[3] = {0, 0, 0};
  bool axes[3] = {false, false, false};
} g_freeClimb;

void FreeClimbView(PlayerCalcViewParms* p) {
  static double off[3] = {0, 0, 0};
  static FVector prev{};
  static bool havePrev = false;
  static LARGE_INTEGER last{};
  const double dt = StepSeconds(last);  // (None in the right eye's pass.)
  const double radius = mod::Cfg()->GetFloat("comfort.climb_free_cm", 30.0);
  bool active = radius > 0 && g_freeClimb.at && GetTickCount() - g_freeClimb.at < 150;
  // 9d (user's clip: "when I got on the ladder from the top it put me not center"; the log: "free view 30 cm from Sam's
  // step" right after the mount): Sam's own way onto the ladder (s_Grabbing*, and his turn to face it just after) was being
  // taken out of the view like a climbing step, leaving the view 30 cm off him. While he mounts and for
  // comfort.climb_free_settle_ms after, the view stays on him.
  {
    static std::string lastState;
    static DWORD settledAt = 0;
    const std::string& st = g_lastController ? comfort::LiveState(g_lastController) : std::string();
    if (st != lastState) lastState = st, settledAt = GetTickCount() + static_cast<DWORD>(mod::Cfg()->GetFloat("comfort.climb_free_settle_ms", 600));
    if (st.rfind("s_Grabbing", 0) == 0 || ticks::Before(settledAt)) {
      active = false;
      off[0] = off[1] = off[2] = 0;
    }
  }
  const double cam[3] = {p->CameraLocation.X, p->CameraLocation.Y, p->CameraLocation.Z};
  const double step[3] = {havePrev ? cam[0] - prev.X : 0, havePrev ? cam[1] - prev.Y : 0, havePrev ? cam[2] - prev.Z : 0};
  prev = p->CameraLocation, havePrev = true;
  if (std::sqrt(step[0] * step[0] + step[1] * step[1] + step[2] * step[2]) > 200) off[0] = off[1] = off[2] = 0;  // A teleport.
  for (int a = 0; a < 3; ++a) {
    if (active && g_freeClimb.axes[a]) off[a] += g_freeClimb.pending[a] - step[a];  // The hands move the view; Sam's steps don't.
    else off[a] *= std::exp(-dt / 0.2);
    g_freeClimb.pending[a] = 0;
  }
  const double len = std::sqrt(off[0] * off[0] + off[1] * off[1] + off[2] * off[2]);
  if (len > radius && len > 0)
    for (double& o : off) o *= radius / len;
  if (len < 0.05) return;
  p->CameraLocation = {static_cast<float>(cam[0] + off[0]), static_cast<float>(cam[1] + off[1]), static_cast<float>(cam[2] + off[2])};
  static DWORD lastLog = 0;
  if (GetTickCount() - lastLog > 1000) lastLog = GetTickCount(), LOG_D("climb", "free view %.0f cm from Sam's step", len);
}

// PLAYTEST-5t ("when choking out a guard from a grab ... the head of the player went through the head of a guard"):
// while holding someone, and for 3 s after (the choke/knock-out plays as the hold ends), the view is kept at least
// comfort.guard_head_room_m from the nearest other character's head (his Location + 55 units; from the level's
// controller list), pushed straight away from it.
void KeepOutOfGuardHead(uintptr_t controller, PlayerCalcViewParms* p) {
  static int offLevel = -2, offList = -1, offNext = -1, offPawn = -1;
  static DWORD holdingUntil = 0;
  if (offLevel == -2) {
    offLevel = ue::OffsetOf("Actor", "Level");
    offList = ue::OffsetOf("LevelInfo", "ControllerList");
    offNext = ue::OffsetOf("Controller", "nextController");
    offPawn = ue::OffsetOf("Controller", "Pawn");
  }
  if (comfort::IsHoldingState(comfort::LiveState(controller))) holdingUntil = GetTickCount() + 3000;
  if (!ticks::Before(holdingUntil) || offLevel < 0 || offList < 0 || offNext < 0 || offPawn < 0 ||
      g_off.location < 0)
    return;
  const uintptr_t sam = ue::Read<uintptr_t>(controller + offPawn), level = ue::Read<uintptr_t>(controller + offLevel);
  if (!sam || !level) return;
  // 6c ("guard head clipping fix didn't work"): his Location + 55 isn't where his head is drawn while Sam holds him
  // (the hold animation places the mesh); his head bone is. GetBoneCoords("B Head") through the game's ProcessEvent.
  static uintptr_t boneCoords = 0;
  static int32_t headBone = -2;
  if (headBone == -2) {
    boneCoords = ue::FindObject("GetBoneCoords", "Function", "Actor");
    headBone = -1;
    for (int i = 0, n = ue::NameCount(); i < n && headBone < 0; ++i)
      if (ue::NameOf(i) == "B Head") headBone = i;
  }
  // 7u: 0.12 m (was 0.35): the log had his head 25-35 cm away the whole hold, so the view was pushed off the player's head
  // every frame (the "fish eye"); now only a view really inside his head is moved out.
  const double room = mod::Cfg()->GetFloat("comfort.guard_head_room_m", 0.12) * 100.0;
  uintptr_t c = ue::Read<uintptr_t>(level + offList);
  for (int n = 0; c && n < 128; ++n, c = ue::Read<uintptr_t>(c + offNext)) {
    const uintptr_t pawn = c == controller ? 0 : ue::Read<uintptr_t>(c + offPawn);
    if (!pawn || pawn == sam) continue;
    const FVector loc = ue::Read<FVector>(pawn + g_off.location);
    double hx = loc.X, hy = loc.Y, hz = loc.Z + 55;
    {
      const double ex = p->CameraLocation.X - loc.X, ey = p->CameraLocation.Y - loc.Y;
      if (ex * ex + ey * ey > 250.0 * 250.0) continue;  // Only guards near the view.
    }
    struct {
      int32_t bone;
      uint32_t forceRefresh;
      float coords[12];
    } parms{headBone, 0, {}};
    if (boneCoords && headBone >= 0 && g_original) {
      g_original(pawn, nullptr, boneCoords, &parms, nullptr);
      if (parms.coords[0] != 0 || parms.coords[1] != 0) hx = parms.coords[0], hy = parms.coords[1], hz = parms.coords[2] + 8;
    }
    const double dx = p->CameraLocation.X - hx, dy = p->CameraLocation.Y - hy, dz = p->CameraLocation.Z - hz;
    const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
    static DWORD lastLog = 0;
    if (d < room * 2 && GetTickCount() - lastLog > 1000)
      lastLog = GetTickCount(), LOG_I("camera", "guard head %.0f cm from the view (room %.0f)", d, room);
    if (d >= room || d < 1e-3) continue;
    const double k = room / d;  // Out along the line from his head to the eye.
    p->CameraLocation = {static_cast<float>(hx + dx * k), static_cast<float>(hy + dy * k), static_cast<float>(hz + dz * k)};
  }
}

// 9e (user: "massive framerate [drops], might be caused by being able to see through the wall", and a black field at the
// bottom of the view squeezing through a gap; the log: 4,900 draws a frame there against ~700 elsewhere - a view inside or
// past a wall sees the level from outside, where the engine's culling lets everything through). The view is kept on Sam's
// side of the world's geometry: a line from his centre to the head, and a head past what it meets is put
// comfort.view_wall_margin_cm short of it. On the ground, crawling and squeezing only (a climb's view paths cross ledges
// on purpose).
// 9f (user's clip: a door shut through Sam, "my vision bugs out and I'm not able to recover"; the log: both eyes at Sam's
// centre, separation 0.00): each eye was pulled along its own line, so a wall at Sam's centre put both eyes on that one
// point - no depth, the view at his waist. Now the head centre is traced (once a frame, the right eye reuses the left's)
// and both eyes move by the same amount, keeping their separation; and a line that meets something at Sam's very centre
// (he's inside it: nothing to keep the view on the near side of) leaves the view alone.
void KeepOutOfWalls(uintptr_t controller, PlayerCalcViewParms* p, const xrmath::Vec3& eyeFromHead) {
  static bool haveShift = false;
  static FVector shift{};
  const int pass = xr::Pass();
  if (pass == 1) {  // The left eye's trace this frame.
    if (haveShift) p->CameraLocation = {p->CameraLocation.X + shift.X, p->CameraLocation.Y + shift.Y, p->CameraLocation.Z + shift.Z};
    return;
  }
  haveShift = false;
  auto cfg = mod::Cfg();
  const uintptr_t pawn = p->ViewActor;
  if (!pawn || g_off.location < 0 || !cfg->GetBool("comfort.view_wall_check", true)) return;
  const std::string& st = comfort::LiveState(controller);
  if (!comfort::IsGroundState(st) && !comfort::IsCrawlState(st) && st != "s_NarrowGap") return;
  const FVector c = ue::Read<FVector>(pawn + g_off.location);
  const float s[3] = {c.X, c.Y, c.Z};
  const float e[3] = {static_cast<float>(p->CameraLocation.X - eyeFromHead.x), static_cast<float>(p->CameraLocation.Y - eyeFromHead.y),
                      static_cast<float>(p->CameraLocation.Z - eyeFromHead.z)};  // The head centre.
  float h[3];
  if (TraceWorld(pawn, s, e, h) <= 0) return;
  const double dx = e[0] - s[0], dy = e[1] - s[1], dz = e[2] - s[2], len = std::sqrt(dx * dx + dy * dy + dz * dz);
  if (len < 1e-3) return;
  const double hitAt = ((h[0] - s[0]) * dx + (h[1] - s[1]) * dy + (h[2] - s[2]) * dz) / len;
  const double margin = cfg->GetFloat("comfort.view_wall_margin_cm", 8.0);
  static DWORD lastLog = 0;
  if (hitAt <= margin) {  // Something at Sam's centre: he's inside it.
    if (GetTickCount() - lastLog > 2000)
      lastLog = GetTickCount(), LOG_I("camera", "view not kept out of a wall: Sam's centre is inside something (%.0f units) (%s)", hitAt, st.c_str());
    return;
  }
  const double back = len - std::min(hitAt - margin, len);
  shift = {static_cast<float>(-dx * back / len), static_cast<float>(-dy * back / len), static_cast<float>(-dz * back / len)};
  haveShift = true;
  p->CameraLocation = {p->CameraLocation.X + shift.X, p->CameraLocation.Y + shift.Y, p->CameraLocation.Z + shift.Z};
  if (GetTickCount() - lastLog > 2000)
    lastLog = GetTickCount(), LOG_I("camera", "view kept out of a wall: %.0f units back (%s)", back, st.c_str());
}

void ApplyVr(uintptr_t controller, PlayerCalcViewParms* p) {
  ApplyFirstPerson(controller, p, true);  // Eye position, body yaw in CameraRotation.Yaw, body hidden.
  ApplyViewTarget(p);
  HoistPath(controller, p);
  WallView(controller, p);
  GlideTraversal(controller, p);
  FreeClimbView(p);
  ViewYawLock(controller, p->CameraRotation.Yaw);
  const xr::HeadPose& head = xr::Head();
  // Recentering is always about the head centre; a stereo pass then renders from its eye (head
  // pose + half the IPD), so the two passes differ only by the eye offset the runtime reports.
  xrmath::Rot headRot = xrmath::QuatToRot(head.orientation);
  if (!g_vr.centred || xr::ConsumeRecenterRequest()) {
    xrmath::Vec3 hp = xrmath::XrToUe(head.position);
    const bool first = !g_vr.centred;
    g_vr.centred = true;
    g_vr.recenterYaw = headRot.yaw;
    g_vr.origin = hp;
    // 9a: a height set in VR SETTINGS holds for the first centring; a recenter afterwards takes the height of the moment.
    if (first && g_heightRefSet) g_vr.origin.z = g_heightRefZ;
    else g_heightRefSet = false;
    g_rs.init = false;  // The view snaps back onto Sam.
    LOG_I("camera", "VR recentered: head yaw %d, position (%.2f, %.2f, %.2f) m", headRot.yaw, hp.x, hp.y, hp.z);
  }
  if (g_heightApply.exchange(false) && g_heightRefSet) g_vr.origin.z = g_heightRefZ;  // 9a: RESET HEIGHT, during play.
  const int pass = xr::Pass();
  xr::HeadPose view = pass >= 0 ? xr::Eye(pass) : head;
  xr::HeadPose headC = head;  // Head centre, in the same (possibly pitched) frame as the eye.
  {
    const xrmath::Quat fu = FeetUpFrame(controller);
    g_feetUp = fu;  // Hands and markers map through the same pitched frame (5k).
    if (fu.w < 0.999999) {  // Legs up on a pipe: the head frame pitched about the recentered origin.
      const xrmath::Vec3 o{g_vr.origin.y, g_vr.origin.z, -g_vr.origin.x};  // UE -> XR axes.
      for (xr::HeadPose* h : {&view, &headC}) {
        h->orientation = xrmath::Mul(fu, h->orientation);
        const xrmath::Vec3 r = xrmath::Rotate(fu, xrmath::Sub(h->position, o));
        h->position = {o.x + r.x, o.y + r.y, o.z + r.z};
      }
    }
  }
  xrmath::Rot hmd = xrmath::QuatToRot(view.orientation);
  xrmath::Vec3 pos = xrmath::XrToUe(view.position);
  if (pass >= 0) {
    // render.ipd_scale: scale the eye's offset from the head centre (1 = real IPD). A diagnostic
    // and comfort knob: >1 exaggerates depth, <1 flattens it.
    const double s = mod::Cfg()->GetFloat("render.ipd_scale", 1.0);
    const xrmath::Vec3 hc = xrmath::XrToUe(headC.position);
    pos = {hc.x + (pos.x - hc.x) * s, hc.y + (pos.y - hc.y) * s, hc.z + (pos.z - hc.z) * s};
  }
  int32_t bodyYaw = p->CameraRotation.Yaw;
  // 8p (user: "EEV HUD opened up but it made me spin constantly"): the head aims the EEV by setting the controller's
  // rotation (below), and the game's camera follows the controller - so its yaw came back next frame with the head's turn
  // in it and the turn was added again, every frame. In the EEV the body's yaw stays what it was going in; leaving puts
  // the controller back there.
  const bool eevAim = g_off.rotation >= 0 && comfort::LiveState(controller) == "s_EEV" && mod::Cfg()->GetBool("ui.eev_head_aim", true) &&
                      !mod::Cfg()->GetBool("ui.eev_screen", false);  // 8p: on the screen the right stick aims it.
  {
    static uintptr_t eevCtl = 0;
    static int32_t eevYaw = 0, eevPitch = 0;
    if (eevAim) {
      if (eevCtl != controller) eevCtl = controller, eevYaw = bodyYaw, eevPitch = ue::Read<int32_t>(controller + g_off.rotation);
      bodyYaw = eevYaw;
    } else if (eevCtl) {
      if (eevCtl == controller && ue::IsLive(controller)) {
        int32_t* r = reinterpret_cast<int32_t*>(controller + g_off.rotation);
        r[0] = eevPitch, r[1] = eevYaw, bodyYaw = eevYaw;
      }
      eevCtl = 0;
    }
  }
  if (int32_t held = 0; !eevAim && throwing::HeldViewYaw(held)) bodyYaw = held;  // 8p: a throw turns the controller along it.
  // 9h (user's clip, 2026-12-08 20:49: the right eye still a headset frame off every third frame, with the copies proven
  // finished and the eyes' positions an exact eye-width apart): the body's yaw and the recentre yaw are read again in the
  // right eye's pass, so anything that turned the controller or the recentre between the passes turned the right eye
  // alone. The right eye now takes the left's, and how often they differed is logged with the eyes' check below.
  static int32_t leftBodyYaw = 0, leftRecenterYaw = 0;
  static bool haveLeftYaw = false;
  static unsigned yawDiffered = 0;
  static int32_t yawDiffMax = 0;
  int32_t recenterYaw = g_vr.recenterYaw;
  if (pass == 0) {
    leftBodyYaw = bodyYaw, leftRecenterYaw = recenterYaw, haveLeftYaw = true;
  } else if (pass == 1 && haveLeftYaw) {
    const int32_t d = std::abs(static_cast<int16_t>(static_cast<uint16_t>(bodyYaw - leftBodyYaw))) +
                      std::abs(static_cast<int16_t>(static_cast<uint16_t>(recenterYaw - leftRecenterYaw)));
    if (d) ++yawDiffered, yawDiffMax = std::max(yawDiffMax, d);
    bodyYaw = leftBodyYaw, recenterYaw = leftRecenterYaw;
  } else {
    haveLeftYaw = false;
  }
  const double upm = 100.0 * mod::Cfg()->GetFloat("render.world_scale", 1.0);  // SCCT: ~100 units/m (PLAYTEST-1c).
  if (pass != 1) {  // Roomscale anchor: once per tick (the left pass, or the mono pass), from the head centre.
    const xrmath::Vec3 hc = xrmath::XrToUe(head.position);
    const xrmath::Vec3 headOff = xrmath::YawRotate(
        {(hc.x - g_vr.origin.x) * upm, (hc.y - g_vr.origin.y) * upm, 0}, bodyYaw - recenterYaw);
    UpdateRoomscale(controller, p->CameraLocation.X, p->CameraLocation.Y, headOff, bodyYaw);
    // The tracking -> world mapping this tick, for hands (Stage 5c): the same transform as the view.
    g_mapping = {true, p->CameraLocation.X + g_rs.ax, p->CameraLocation.Y + g_rs.ay,
                 p->CameraLocation.Z + mod::Cfg()->GetFloat("comfort.height_offset_m", 0.0) * upm, bodyYaw - recenterYaw, upm};
  }
  xrmath::Vec3 offset = xrmath::YawRotate(
      {(pos.x - g_vr.origin.x) * upm, (pos.y - g_vr.origin.y) * upm, (pos.z - g_vr.origin.z) * upm},
      bodyYaw - recenterYaw);
  p->CameraLocation.X += static_cast<float>(g_rs.ax + offset.x);
  p->CameraLocation.Y += static_cast<float>(g_rs.ay + offset.y);
  p->CameraLocation.Z += static_cast<float>(offset.z + mod::Cfg()->GetFloat("comfort.height_offset_m", 0.0) * upm);
  // PLAYTEST-5e crouch head room (see g_crouchCapZ). The cap eases in (150 ms) so starting to crouch
  // doesn't snap the view down; it never pushes the view up.
  const float zBeforeCap = p->CameraLocation.Z;
  {
    static float capEased = 0.f;
    static bool capOn = false;
    static LARGE_INTEGER lastQ{};
    const double capDt = StepSeconds(lastQ);  // (None in the right eye's pass.)
    const std::string& capState = comfort::LiveState(controller);  // Not while a pull-up/ladder glide leads Sam upward.
    const bool tight = capState == "s_Vent" || capState == "s_NarrowGap";
    // 6c ("I need physical crouches to be smooth up to down, nothing interrupting the flow"): on open ground the cap
    // pulled the view ~30 cm under the real head the moment the game crouched Sam, and let go at once when he stood.
    // Now only in crawls and squeezes, and it lets go by easing back up to the head.
    const float k = capDt > 0 ? static_cast<float>(1.0 - std::exp(-std::min(capDt, 0.1) / 0.15)) : 0.f;
    if (std::isnan(g_crouchCapZ) || !tight) {
      if (capOn) {
        capEased += (p->CameraLocation.Z - capEased) * k;
        if (p->CameraLocation.Z - capEased < 0.5f) capOn = false;
        else p->CameraLocation.Z = capEased;
      }
    } else {
      if (!capOn) capEased = std::max(p->CameraLocation.Z, g_crouchCapZ), capOn = true;
      capEased += (g_crouchCapZ - capEased) * k;
      p->CameraLocation.Z = std::min(p->CameraLocation.Z, capEased);
    }
    // 5t: only in crawls and squeezes (the rock was s_Vent). On the ground the crouch/stand change of Sam's collision
    // is instant while the eye eases, so the cap jolted the view ("a jitter when I crouch and stand").
    if (tight && !std::isnan(g_bodyTopZ) && p->CameraLocation.Z > g_bodyTopZ) {  // 5p.
      p->CameraLocation.Z = g_bodyTopZ;
    }
  }
  // 9e (user's clip: "a weird floating thing on the right side of my vision" in the vent; the log: the holstered pistol
  // 10-24 units ABOVE the eye): the cap above lowers the view, but the hands, the holsters and everything else placed from
  // the tracking space kept the uncapped height (in the vent Sam's eye height read 119 - the view sat a metre under it).
  // They're lowered with the view.
  if (pass != 1) {
    if (g_mapping.valid && mod::Cfg()->GetBool("comfort.hands_follow_cap", true)) g_mapping.bz += p->CameraLocation.Z - zBeforeCap;
    ApplyFollowers();  // 7z: held items onto this view's mapping.
  }
  KeepOutOfGuardHead(controller, p);  // 5t: not into the head of a guard being held / choked.
  {  // 9e: nor past a wall (9f: the head centre is kept out, both eyes moved alike).
    const xrmath::Vec3 hc = xrmath::XrToUe(headC.position);
    const xrmath::Vec3 eyeFromHead =
        pass >= 0 ? xrmath::YawRotate({(pos.x - hc.x) * upm, (pos.y - hc.y) * upm, (pos.z - hc.z) * upm}, bodyYaw - recenterYaw)
                  : xrmath::Vec3{0, 0, 0};
    KeepOutOfWalls(controller, p, eyeFromHead);
  }
  p->CameraRotation = {hmd.pitch, bodyYaw + hmd.yaw - recenterYaw, hmd.roll};
  // 8o (user: "I want the EEV HUD in the VR and have it function like it does in the actual game"): in the EEV the
  // headset view stays (its HUD drawn in it, ui.eev_screen off) and the EEV aims where you look - the controller's
  // rotation is the head's, which the game's EEV traces and scans along (its mouse aim in the game).
  if (eevAim && pass <= 0) {
    int32_t* r = reinterpret_cast<int32_t*>(controller + g_off.rotation);
    r[0] = p->CameraRotation.Pitch, r[1] = p->CameraRotation.Yaw;
  }
  if (g_off.rotation >= 0)  // For the stick along walls and pipes (locomotion): where the view looks, relative to Sam.
    g_viewYawRel = static_cast<int16_t>(static_cast<uint16_t>(p->CameraRotation.Yaw - ue::Read<int32_t>(controller + g_off.rotation + 4)));
  {  // 6j: the final camera of this pass, for Sam's hands (his GPU bone palette is camera-relative).
    const int slot = std::clamp(pass + 1, 0, 2);
    g_eyeCam[slot] = {true, p->CameraLocation, p->CameraRotation};
  }

  // Stereo check: every ~3 s, log both passes' final camera so the eye separation is visible in the log.
  static DWORD lastStereoLog = 0;
  static FVector leftLoc{};
  static FRotator leftRot{};
  if (pass == 0) leftLoc = p->CameraLocation, leftRot = p->CameraRotation;
  if (pass == 1) {  // 2026-12-08: the eyes' distance apart, every frame - steady at the eye width unless something drifts.
    static double sepMin = 1e9, sepMax = 0, sepSum = 0;
    static unsigned sepN = 0;
    static DWORD sepSince = GetTickCount();
    // 9h: and their view angles - the right's minus the left's, which should hold still (only the headset's own eye angles).
    static int turnMin[3] = {65536, 65536, 65536}, turnMax[3] = {-65536, -65536, -65536};
    const int turn[3] = {static_cast<int16_t>(static_cast<uint16_t>(p->CameraRotation.Pitch - leftRot.Pitch)),
                         static_cast<int16_t>(static_cast<uint16_t>(p->CameraRotation.Yaw - leftRot.Yaw)),
                         static_cast<int16_t>(static_cast<uint16_t>(p->CameraRotation.Roll - leftRot.Roll))};
    for (int i = 0; i < 3; ++i) turnMin[i] = std::min(turnMin[i], turn[i]), turnMax[i] = std::max(turnMax[i], turn[i]);
    const double dx = p->CameraLocation.X - leftLoc.X, dy = p->CameraLocation.Y - leftLoc.Y, dz = p->CameraLocation.Z - leftLoc.Z;
    const double sep = std::sqrt(dx * dx + dy * dy + dz * dz);
    sepMin = std::min(sepMin, sep), sepMax = std::max(sepMax, sep), sepSum += sep, ++sepN;
    if (GetTickCount() - sepSince > 10000) {
      const xrmath::Vec3 a = xr::Eye(0).position, b = xr::Eye(1).position;
      const double ipdMm = 1000.0 * std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
      LOG_I("stereo", "eyes apart: %.2f units on average, %.2f to %.2f (%u frames; the headset's IPD %.1f mm)", sepSum / sepN, sepMin,
            sepMax, sepN, ipdMm);
      constexpr double kDeg = 360.0 / 65536.0;
      LOG_I("stereo", "eyes' view angles, right minus left: pitch %.2f to %.2f, yaw %.2f to %.2f, roll %.2f to %.2f deg; Sam's or the recentre "
            "yaw changed between the eyes in %u frames (up to %.2f deg; the right eye kept the left's)",
            turnMin[0] * kDeg, turnMax[0] * kDeg, turnMin[1] * kDeg, turnMax[1] * kDeg, turnMin[2] * kDeg, turnMax[2] * kDeg, yawDiffered,
            yawDiffMax * kDeg);
      sepMin = 1e9, sepMax = 0, sepSum = 0, sepN = 0, sepSince = GetTickCount();
      for (int i = 0; i < 3; ++i) turnMin[i] = 65536, turnMax[i] = -65536;
      yawDiffered = 0, yawDiffMax = 0;
    }
  }
  if (pass == 1 && GetTickCount() - lastStereoLog > 3000) {
    lastStereoLog = GetTickCount();
    const float dx = p->CameraLocation.X - leftLoc.X, dy = p->CameraLocation.Y - leftLoc.Y, dz = p->CameraLocation.Z - leftLoc.Z;
    LOG_D("stereo", "eyes: L (%.1f, %.1f, %.1f) R (%.1f, %.1f, %.1f) separation %.2f units (ipd_scale %.2f)", leftLoc.X,
          leftLoc.Y, leftLoc.Z, p->CameraLocation.X, p->CameraLocation.Y, p->CameraLocation.Z,
          std::sqrt(dx * dx + dy * dy + dz * dz), mod::Cfg()->GetFloat("render.ipd_scale", 1.0));
  }

  // The headset frustum is a true horizontal FOV on an image of RenderAspect(); SCCT's FovAngle is
  // 4:3-based (BUG-009), so convert, or the game draws wider than declared (fisheye, flat depth).
  double fov = pass >= 0 ? xr::StereoHFovDeg() : xr::MonoHFovDeg();
  // 8p (user: "the zoom didn't work at all"): the game's EEV zoom narrows its FOV, which this sets every frame. In the
  // EEV the view is drawn narrower by the zoom (left stick, locomotion) into the same headset frame: magnified.
  // 8p: in steps, each instant (a gliding zoom smeared the EEV's frame blending into streaks); both eyes alike.
  // 9b (user's clip: the zoomed EEV streaked with its radial zoom blur, which the game draws while its view angle is
  // narrowed): the game's angle stays as it is; the headset shows the frame magnified instead (xr::SetViewZoom).
  if (pass <= 0) xr::SetViewZoom(comfort::LiveState(controller) == "s_EEV" ? g_eevZoom.load() : 1.0);
  const double gameFov = xrmath::GameFovForHorizontal(fov, xr::RenderAspect());
  SetFov(controller, static_cast<float>(gameFov));
  if (g_vr.fovController != controller) {
    g_vr.fovController = controller;
    LOG_I("camera", "VR view on: horizontal FOV %.1f -> game FovAngle %.1f (aspect %.3f), %.0f units/m", fov, gameFov,
          xr::RenderAspect(), upm);
  }
}

// 9d (user: "make it so your head is the optic camera and you look around with your head"): in s_OpticCable the view is
// the cable's camera, where the game puts it (under the door), in stereo, turned by the headset: it faces where the game
// aimed it on the way in, and the head turns it from there.
void ApplyOpticHead(uintptr_t controller, PlayerCalcViewParms* p) {
  static uintptr_t ctl = 0;
  static int32_t yawOff = 0;
  static DWORD lastAt = 0;
  const xr::HeadPose& head = xr::Head();
  const int pass = xr::Pass();
  const xr::HeadPose view = pass >= 0 ? xr::Eye(pass) : head;
  const DWORD now = GetTickCount();
  if (ctl != controller || now - lastAt > 500) {  // Into the cable: the head's yaw now looks where the game's camera does.
    ctl = controller;
    yawOff = p->CameraRotation.Yaw - xrmath::QuatToRot(head.orientation).yaw;
    LOG_I("camera", "optic cable: the head turns the cable's camera (game yaw %d)", p->CameraRotation.Yaw);
  }
  lastAt = now;
  const xrmath::Rot r = xrmath::QuatToRot(view.orientation);
  p->CameraRotation = {r.pitch, r.yaw + yawOff, r.roll};
  if (pass >= 0) {  // Each eye its side of the head centre.
    const double upm = 100.0 * mod::Cfg()->GetFloat("render.world_scale", 1.0);
    const xrmath::Vec3 e = xrmath::XrToUe(view.position), c = xrmath::XrToUe(head.position);
    const xrmath::Vec3 off = xrmath::YawRotate({(e.x - c.x) * upm, (e.y - c.y) * upm, (e.z - c.z) * upm}, yawOff);
    p->CameraLocation.X += static_cast<float>(off.x), p->CameraLocation.Y += static_cast<float>(off.y);
    p->CameraLocation.Z += static_cast<float>(off.z);
  }
  const double fov = pass >= 0 ? xr::StereoHFovDeg() : xr::MonoHFovDeg();
  SetFov(controller, static_cast<float>(xrmath::GameFovForHorizontal(fov, xr::RenderAspect())));
}

void ApplyTest(uintptr_t controller, PlayerCalcViewParms* p) {
  // Visible proof that we own the view. Hot-reloadable: change debug.camera_test in user.json while playing.
  static std::string lastMode;
  const std::string mode = mod::Cfg()->GetEnum("debug.camera_test", "off");
  if (mode != lastMode) {
    LOG_I("camera", "camera test mode: %s", mode.c_str());
    lastMode = mode;
    if (mode.rfind("first_person", 0) != 0) ShowHiddenPawn();  // Leaving first person: Sam visible again.
  }
  if (mode == "yaw_plus_90") {
    p->CameraRotation.Yaw += 16384;  // Look 90 degrees to the right of where the game points.
  } else if (mode == "level") {
    p->CameraRotation.Pitch = 0;  // Horizon locked: mouse up/down no longer tilts the view.
    p->CameraRotation.Roll = 0;
  } else if (mode == "raise_1m") {
    p->CameraLocation.Z += 52.5f;  // Named before calibration: PLAYTEST-1b showed this is ~0.5 m in SCCT.
  } else if (mode == "first_person") {
    ApplyFirstPerson(controller, p, false);
  } else if (mode == "first_person_aim") {
    ApplyFirstPerson(controller, p, true);
  }
}

void __fastcall HookProcessEvent(uintptr_t self, void* edx, uintptr_t function, void* parms, void* result) {
  if (g_validated.load(std::memory_order_relaxed) == 0) Validate(function);
  debugmenu::OnGameThread();  // The debug menu's queued actions (cheap when idle).
  // 6x: shots go where the laser points; 7h: the game's own reloads skipped, the shot's spread the mod's.
  const weapons::EventAction gun = weapons::BeforeEvent(self, function);
  if (actionwheel::WatchingEvents()) actionwheel::OnGameEvent(self, function);  // 9d: the tarp cut's notifies.
  if (gun == weapons::kSkip) return;
  // Stage 3b: controller locomotion goes in after the engine read the keyboard/mouse into the
  // input axes and before the script uses them (parms: float DeltaTime).
  if (parms && g_playerTickCount && IsPlayerTick(function)) {
    // 6z: the mod's per-tick game logic (movement, hands, guns, bodies, climbing...), timed and logged every 10 s.
    static LARGE_INTEGER freq{}, a{}, b{};
    static double total = 0;
    static unsigned ticks = 0;
    static DWORD since = GetTickCount();
    // 2026-12-07 (user: jitter still there at a steady 90 Hz; Windows up 27 days, past the 24.8-day point where the mod's
    // own timers broke): the game's own tick time (DeltaTime) - a game clock that lost precision shows as ticks of ~0 and
    // big jumps, or game time running apart from real time.
    static double dtSum = 0, dtMin = 1e9, dtMax = 0;
    static unsigned dtTiny = 0, dtAtCap = 0;
    const double gameDt = *static_cast<float*>(parms);
    dtSum += gameDt, dtMin = std::min(dtMin, gameDt), dtMax = std::max(dtMax, gameDt), dtTiny += gameDt < 0.001 ? 1u : 0u;
    // Ticks held to the game's own frame cap (vr.fps_limit: its MAXFPS and the widescreen fix's FPSLimit): within 0.3 ms
    // of 1/cap - that cap's sleep, inside the time the headset counts for the frame.
    if (const double cap = debugmenu::GameFrameCap(); cap > 0 && std::fabs(gameDt - 1.0 / cap) < 0.0003) ++dtAtCap;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&a);
    locomotion::OnPlayerTick(self, *static_cast<float*>(parms));
    QueryPerformanceCounter(&b);
    total += double(b.QuadPart - a.QuadPart) * 1000.0 / freq.QuadPart, ++ticks;
    if (GetTickCount() - since > 10000) {
      const DWORD wallMs = GetTickCount() - since;
      LOG_I("perf", "mod game logic: %.2f ms per tick (%u ticks)", total / ticks, ticks);
      LOG_I("perf", "game tick time: avg %.2f ms, min %.2f, max %.2f, %u of %u under 1 ms, %u held at the game's frame cap; game time %.2f s in %.2f s real",
            dtSum * 1000.0 / ticks, dtMin * 1000.0, dtMax * 1000.0, dtTiny, ticks, dtAtCap, dtSum, wallMs / 1000.0);
      // 2026-12-08: the mod's object lookups (full passes over the engine's object list), which can each cost a frame.
      if (const ue::ScanStats sc = ue::TakeScanStats(); sc.byName + sc.byClass)
        LOG_I("perf", "mod object lookups: %u by name (%.2f ms), %u by class (%.2f ms); the slowest %.2f ms (%s)", sc.byName,
              sc.nameMs, sc.byClass, sc.classMs, sc.worstMs, sc.worst.c_str());
      total = 0, ticks = 0, since = GetTickCount();
      dtSum = 0, dtMin = 1e9, dtMax = 0, dtTiny = 0, dtAtCap = 0;
    }
  }
  g_original(self, edx, function, parms, result);
  if (gun == weapons::kTracked) weapons::AfterEvent();
  if (!parms || !IsCalcView(function)) return;

  auto* p = static_cast<PlayerCalcViewParms*>(parms);
  unsigned calls = ++g_calcViewCalls;
  g_lastController = self;

  // Stage 2a recon: once per controller (menu, then each level), log who called PlayerCalcView and
  // ask the Present hook to do the same on the next frame. The shared callers are the frame driver.
  static uintptr_t stackLoggedFor = 0;
  if (self != stackLoggedFor && mod::Cfg()->Feature("stage2.recon")) {
    stackLoggedFor = self;
    char label[96];
    snprintf(label, sizeof(label), "PlayerCalcView by %s", ue::ObjName(self).c_str());
    stack::LogCallers(label, stack::CurrentEsp());
    render::RequestPresentStackLog();
  }
  DWORD now = GetTickCount();
  if (calls == 1 || now - g_lastLog >= 2000) {
    g_lastLog = now;
    LOG_D("camera", "PlayerCalcView #%u by %s: view=%s loc=(%.1f, %.1f, %.1f) rot=(P %d, Y %d, R %d)", calls,
          ue::ObjName(self).c_str(), ue::ObjName(p->ViewActor).c_str(), p->CameraLocation.X, p->CameraLocation.Y,
          p->CameraLocation.Z, p->CameraRotation.Pitch, p->CameraRotation.Yaw, p->CameraRotation.Roll);
    if (g_off.location >= 0 && p->ViewActor) {
      FVector pl = ue::Read<FVector>(p->ViewActor + g_off.location);
      FRotator cr = g_off.rotation >= 0 ? ue::Read<FRotator>(self + g_off.rotation) : FRotator{};
      float eye = g_off.eyeHeight >= 0 ? ue::Read<float>(p->ViewActor + g_off.eyeHeight) : -1.f;
      LOG_D("camera", "  pawn loc=(%.1f, %.1f, %.1f) eye=%.1f | controller rot=(P %d, Y %d, R %d)", pl.X, pl.Y, pl.Z,
            eye, cr.Pitch, cr.Yaw, cr.Roll);
    }
  }
  if (xr::Running() && mod::Cfg()->Feature("stage1.xr_view")) {
    const bool screen = mod::Cfg()->Feature("stage2.virtual_screen") && IsScreenContext(self);
    // PLAYTEST-5t (lockpicking: "make it a floating screen on the door when activated"): the game's own lockpick
    // close-up on a small screen in front of you (FloatScreen), while the controllers keep driving the game.
    // 9c (user: "Optic Cable wasn't working either"; the log: Sam went into s_OpticCable from the door wheel, the headset
    // kept showing his own head's view - not the cable's camera - and he left it 4 s later): the optic cable's view goes
    // on that floating screen too (ui.optic_screen).
    const std::string& live = comfort::LiveState(self);
    // 9d: the optic cable is the headset view now, turned by the head (ui.optic_head); the floating screen only with that off.
    // 9f (user's clip: "there's a weird camera jump up before it goes to the view under the door. Make it so there isn't
    // any camera movement till it changes to the under the door optic camera view"; the log: s_OpticCable 1.3 s before
    // m_eActiveView left 0, Normal): the game's camera swings over the door first. The headset keeps the first-person
    // view until the game's view is the cable's.
    const bool opticState = !screen && live == "s_OpticCable";
    const bool opticHeadOn = mod::Cfg()->GetBool("ui.optic_head", true);
    const bool opticHead = opticState && opticHeadOn && ActiveView(self) != 0;
    {
      static bool waitTold = false;
      if (opticState && opticHeadOn && !opticHead && !waitTold) LOG_I("camera", "optic cable: first-person view until the cable's camera is up");
      waitTold = opticState && !opticHead;
    }
    g_opticView = opticHead;
    const bool floating = !screen && ((mod::Cfg()->GetBool("ui.lockpick_screen", true) && live == "s_PickLock") ||
                                      (!opticHeadOn && mod::Cfg()->GetBool("ui.optic_screen", true) && opticState));
    if (floating != g_floatScreen.exchange(floating))
      LOG_I("camera", "%s", floating ? (live == "s_OpticCable" ? "optic cable: floating screen" : "lockpick: floating screen") : "floating screen closed");
    if (screen != g_screenContext.exchange(screen))
      LOG_I("camera", "%s", screen ? "screen moment (menu/cinematic): game camera, virtual screen" : "back to first-person VR");
    if (screen || floating) {
      RestoreFov();      // The game's own camera and FOV, as on the monitor.
      ShowHiddenPawn();  // Sam may be part of the scene (menu, cinematics).
    } else if (opticHead) {
      ApplyOpticHead(self, p);
    } else {
      ApplyVr(self, p);
    }
  } else {
    g_screenContext = false;
    RestoreFov();
    ApplyTest(self, p);
  }
}

}  // namespace

// Stage 4 roomscale: where the view leads Sam's eye (world units; 0 = no walk wanted).
xrmath::Vec3 RoomscaleTarget() { return g_roomscaleTarget; }
// Stage 4 roomscale: the stick (or another input) is moving Sam this tick; the view rides along.
void SetStickDriving(bool driving) { g_stickDriving = driving; }

// 6j: the camera a pass (-1 mono, 0 left, 1 right) was drawn from: location and rotation (65536 units = 360 degrees).
bool EyeCamera(int pass, double loc[3], int32_t rot[3]) {
  const EyeCam& e = g_eyeCam[std::clamp(pass + 1, 0, 2)];
  if (!e.valid) return false;
  loc[0] = e.loc.X, loc[1] = e.loc.Y, loc[2] = e.loc.Z;
  rot[0] = e.rot.Pitch, rot[1] = e.rot.Yaw, rot[2] = e.rot.Roll;
  return true;
}

// Stage 4a physical crouch: how far the head is below its recentered (standing) height, metres.
bool ResetHeight() {
  const xr::HeadPose& h = xr::Head();
  if (!h.valid) {
    LOG_W("camera", "reset height: the headset isn't tracked");
    return false;
  }
  g_heightRefZ = xrmath::XrToUe(h.position).z;
  g_heightRefSet = true, g_heightApply = true;
  LOG_I("camera", "reset height: the head's height now (%.2f m in the play space) is Sam's eye height", g_heightRefZ);
  return true;
}

double HeadDropMeters() {
  const xr::HeadPose& h = xr::Head();
  return g_vr.centred && h.valid ? g_vr.origin.z - xrmath::XrToUe(h.position).z : 0.0;
}

// Stage 5 doors: call a script function on an object through the game's own ProcessEvent (game thread
// only, e.g. from a PlayerTick hook). `parms` must be laid out as the function's parameters (zeroed
// buffer for none). False if the hook isn't installed.
// 6c: ProcessEvent silently skips a function with a native number (UFunction.iNative, +0x70 low word: e.g.
// ApplyHavokImpulse 0x3EE, SetBoneChainTarget 0x45A, SetAnimRate 0x488), which is why those never did anything. For
// those the native's exec thunk (UFunction.Func, +0x78) is called the way the script interpreter does: on a frame
// whose Code is the function's own Script (UStruct.Script TArray at +0x50; its EX_NativeParm stubs read each parameter
// from Locals = our parms; 6d: +0x4C, read first, is the parms size and crashed the first SetBoneChainTarget).
// FFrame here: vtable +0, Node +4, Object +8, Code +0xC, Locals +0x10 (the ApplyHavokImpulse thunk reads Object at +8
// and Code at +0xC). The vtable (FOutputDevice, only used to log script errors) is a table of do-nothing stubs.
namespace {
void __stdcall FrameStub(const void*, int) {}  // Serialize(const TCHAR*, EName): thiscall, callee pops 8.
void* g_frameVtable[16];
struct NativeFrame {
  void** vtable;
  uintptr_t node, object;
  const uint8_t* code;
  void* locals;
  uintptr_t extra[8];  // Later UE2 frames carry more (previous frame, out parms): zeroed.
};
}  // namespace

bool CallFunction(uintptr_t object, uintptr_t function, void* parms) {
  if (!g_original || !object || !function) return false;
  // 8f (user: "level 2 crashes instantly on launch"): two crashes as 02_Cargoship started, inside this call - a pointer
  // kept from before the level loaded (the object or the function gone, its memory reused). Both must be live objects
  // now, and the function a Function; otherwise nothing is called (logged with the caller, once per function).
  static uintptr_t s_funcClass = 0;
  const bool funcOk = ue::IsLive(function) &&
                      (s_funcClass ? ue::ObjClass(function) == s_funcClass : ue::ObjName(ue::ObjClass(function)) == "Function");
  if (funcOk && !s_funcClass) s_funcClass = ue::ObjClass(function);
  if (!funcOk || !ue::IsLive(object)) {
    static uintptr_t warned = 0;
    if (warned != function) {
      warned = function;
      LOG_W("camera", "engine call refused: %s on %s is no longer a live object (caller d3d9+0x%X)",
            funcOk ? ue::ObjName(function).c_str() : "a function", funcOk ? "an actor that" : "-",
            static_cast<unsigned>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - reinterpret_cast<uintptr_t>(&__ImageBase)));
    }
    return false;
  }
  uint8_t none[64] = {};
  const uint16_t iNative = ue::Read<uint16_t>(function + 0x70);
  if (!iNative) {
    g_original(object, nullptr, function, parms ? parms : none, nullptr);
    return true;
  }
  const uintptr_t exec = ue::Read<uintptr_t>(function + 0x78);
  const uintptr_t script = ue::Read<uintptr_t>(function + 0x50);  // UStruct.Script data (+0x4C is the parms size).
  if (!exec || !script) return false;
  // Safety (6d): a function with parameters starts with EX_NativeParm (0x29); anything else and we don't call it.
  if (ue::Read<uint8_t>(function + 0x73) > 0 && ue::Read<uint8_t>(script, 0) != 0x29) {
    static uintptr_t warned = 0;
    if (warned != function) warned = function, LOG_W("camera", "native %s: unexpected script byte 0x%02X, not called", ue::ObjName(function).c_str(), ue::Read<uint8_t>(script, 0));
    return false;
  }
  if (!g_frameVtable[0])
    for (void*& v : g_frameVtable) v = reinterpret_cast<void*>(&FrameStub);
  NativeFrame frame{g_frameVtable, function, object, reinterpret_cast<const uint8_t*>(script), parms ? parms : none, {}};
  const uint16_t retOffset = ue::Read<uint16_t>(function + 0x76);
  uint8_t* base = static_cast<uint8_t*>(parms ? parms : none);
  void* result = retOffset != 0xFFFF ? base + retOffset : none + 32;
  using ExecFn = void(__thiscall*)(uintptr_t self, NativeFrame* stack, void* result);
  reinterpret_cast<ExecFn>(exec)(object, &frame, result);
  return true;
}

// Stage 5c: a tracking-space (OpenXR LOCAL) position in the game world, with the same mapping as the
// current view (Sam's eye, roomscale anchor, body yaw, recenter). False before the first VR view.
// Legs up on a pipe the head frame is pitched about the recentred origin (FeetUpFrame); hands and markers go
// through the same turn (PLAYTEST-5k: the takedown marker was off while hanging legs up).
xrmath::Vec3 FeetUpTurn(const xrmath::Vec3& xrPos, bool inverse) {
  if (g_feetUp.w > 0.999999) return xrPos;
  const xrmath::Vec3 o{g_vr.origin.y, g_vr.origin.z, -g_vr.origin.x};  // UE -> XR axes.
  const xrmath::Vec3 r = xrmath::Rotate(inverse ? xrmath::Conjugate(g_feetUp) : g_feetUp, xrmath::Sub(xrPos, o));
  return {o.x + r.x, o.y + r.y, o.z + r.z};
}

bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world) {
  if (!g_mapping.valid) return false;
  const xrmath::Vec3 p = xrmath::XrToUe(FeetUpTurn(xrPos, false));
  const xrmath::Vec3 o = xrmath::YawRotate(
      {(p.x - g_vr.origin.x) * g_mapping.upm, (p.y - g_vr.origin.y) * g_mapping.upm, (p.z - g_vr.origin.z) * g_mapping.upm},
      g_mapping.yaw);
  world = {g_mapping.bx + o.x, g_mapping.by + o.y, g_mapping.bz + o.z};
  return true;
}

// 7z (user: "The sam hands drifting when moving fast was fixed but it's still happening to the equipment sam can
// hold"): the held guns, magazine and knife are placed in the game tick, from the last view's tracking -> world mapping,
// before Sam moves that tick; the view is made after he moved. Each item placed is remembered with the mapping it was
// placed with, and when the new view's mapping is made they're moved by its change (position, and yaw turn), so they
// stay in the hands at any speed. The next tick places them afresh.
struct Follower {
  uintptr_t actor = 0;
  float loc[3] = {0, 0, 0};
  int32_t rot[3] = {0, 0, 0};
  double base[3] = {0, 0, 0};
  int32_t yaw = 0;
  DWORD at = 0;
};
std::vector<Follower> g_followers;
void FollowView(uintptr_t actor) {
  if (!actor || !g_mapping.valid || g_off.location < 0 || g_off.rotation < 0) return;
  Follower f;
  f.actor = actor;
  memcpy(f.loc, reinterpret_cast<const void*>(actor + g_off.location), sizeof f.loc);
  memcpy(f.rot, reinterpret_cast<const void*>(actor + g_off.rotation), sizeof f.rot);
  f.base[0] = g_mapping.bx, f.base[1] = g_mapping.by, f.base[2] = g_mapping.bz, f.yaw = g_mapping.yaw, f.at = GetTickCount();
  for (Follower& o : g_followers)
    if (o.actor == actor) return void(o = f);
  if (g_followers.size() < 64) g_followers.push_back(f);
}
// 8i (user: "a jitter when I let go of the thrown object"): an item let go of stops following at once - kept for its
// 250 ms, a thrown bottle was put back in the hand each frame after it had started flying.
void Unfollow(uintptr_t actor) {
  for (auto it = g_followers.begin(); it != g_followers.end(); ++it)
    if (it->actor == actor) return void(g_followers.erase(it));
}
void ApplyFollowers() {
  if (!mod::Cfg()->GetBool("weapons.follow_view", true)) return;
  const DWORD now = GetTickCount();
  for (auto it = g_followers.begin(); it != g_followers.end();) {
    if (now - it->at > 250 || !ue::IsLive(it->actor)) {
      it = g_followers.erase(it);
      continue;
    }
    const Follower& f = *it++;
    // 9d (the crashes at exe+0x1E566C: the collision hash walked onto a freed bottle): an actor in the collision hash
    // isn't moved round the engine - held things have their collision switched off, so they still follow.
    if (throwing::ActorCollides(f.actor)) continue;
    const int32_t dyaw = g_mapping.yaw - f.yaw;
    const xrmath::Vec3 rel = xrmath::YawRotate({f.loc[0] - f.base[0], f.loc[1] - f.base[1], f.loc[2] - f.base[2]}, dyaw);
    const float loc[3] = {float(g_mapping.bx + rel.x), float(g_mapping.by + rel.y), float(g_mapping.bz + rel.z)};
    memcpy(reinterpret_cast<void*>(f.actor + g_off.location), loc, sizeof loc);
    int32_t* r = reinterpret_cast<int32_t*>(f.actor + g_off.rotation);
    r[0] = f.rot[0], r[1] = f.rot[1] + dyaw, r[2] = f.rot[2];
  }
}

// 7y: the tracking -> world mapping now (Sam's hands: targets made at the tick are moved to the draw's mapping).
bool CurrentMapping(double base[3], int32_t& yaw) {
  if (!g_mapping.valid) return false;
  base[0] = g_mapping.bx, base[1] = g_mapping.by, base[2] = g_mapping.bz, yaw = g_mapping.yaw;
  return true;
}

// Stage 5 markers: the inverse of TrackingToWorld (a game-world point in tracking space, for layers).
bool WorldToTracking(const xrmath::Vec3& world, xrmath::Vec3& xrPos) {
  if (!g_mapping.valid) return false;
  const xrmath::Vec3 o = xrmath::YawRotate(
      {(world.x - g_mapping.bx) / g_mapping.upm, (world.y - g_mapping.by) / g_mapping.upm, 0}, -g_mapping.yaw);
  const xrmath::Vec3 ue{g_vr.origin.x + o.x, g_vr.origin.y + o.y, g_vr.origin.z + (world.z - g_mapping.bz) / g_mapping.upm};
  xrPos = FeetUpTurn({ue.y, ue.z, -ue.x}, true);  // Inverse of XrToUe (x, y, z) -> (-z, x, y), then of the pitch.
  return true;
}

// The main menu (its own "menu" level), as opposed to a menu inside a mission.
bool InMainMenu() { return g_controllerIsMenu; }
// 8h (user: "Left select button to pull up objectives screen isn't working. It just makes everything blurry with no text"):
// the OPSAT draws its text with the HUD, which isn't drawn in the headset's view; while it's open the game goes to the
// virtual screen like a menu does.
void ForceScreen(bool on) {
  if (on != g_forceScreen) LOG_I("camera", "objectives screen %s", on ? "open: virtual screen" : "closed");
  if (on && !g_forceScreen) {
    g_opsatHudWas = HudState(g_lastController), g_opsatHudChanged = false, g_opsatAskedAt = GetTickCount();
    g_opsatGuiWas = GuiType(g_lastController), g_opsatGuiChanged = false;
    g_opsatViewWas = ActiveView(g_lastController), g_opsatView = -1;
    g_opsatBase = g_hudDrawsUsual, g_opsatNow = std::max(0.0, g_hudDrawsUsual), g_opsatPeak = g_opsatNow, g_opsatLowTicks = 0;
  }
  if (!on) g_opsatBase = -1, g_opsatLowTicks = 0;
  g_forceScreen = on;
}
bool ForcedScreen() { return g_forceScreen; }
// 9b: a menu inside a mission (pause, briefing, loadout) - not the objectives screen, not the main menu.
bool InPauseMenu() { return g_lastController && !g_controllerIsMenu && !g_forceScreen && ue::IsLive(g_lastController) && InMissionMenu(g_lastController); }
// 8i: the EEV (EPlayerController s_EEV) shows its screen with the HUD: the HUD is drawn in the headset view meanwhile.
bool HudInView() {
  if (!g_lastController || !ue::IsLive(g_lastController) || !mod::Cfg()->GetBool("ui.eev_hud", true)) return false;
  const bool eev = comfort::LiveState(g_lastController) == "s_EEV";
  static bool was = false;
  static DWORD onAt = 0;
  if (eev != was) {
    LOG_I("camera", "EEV %s: the game's HUD %s the headset view", eev ? "on" : "off", eev ? "shown in" : "out of"), was = eev;
    onAt = eev ? GetTickCount() : 0;
  }
  // 8p (user: in the EEV "the image kinda becomes inverted"; the clip: a tilted see-through copy of the scene over the view,
  // likely the EEV's afterglow drawn with its HUD): every draw of two frames logged once a session, 1.5 s into the EEV.
  static bool drawsLogged = false;
  if (eev && onAt && !drawsLogged && GetTickCount() - onAt > 1500) {
    drawsLogged = true;
    LOG_I("camera", "EEV: logging every draw of two frames (to find what draws the see-through copy)");
    meshcap::RequestDrawLog();
  }
  return eev;
}
// 8l: Sam is in the EEV (EPlayerController s_EEV).
bool InEEV() { return g_lastController && ue::IsLive(g_lastController) && comfort::LiveState(g_lastController) == "s_EEV"; }
// 8g: an in-engine cinematic is playing (EPlayerController.bInCinematic).
bool InCutscene() { return g_lastController && g_cinematicWord >= 0 && (ue::Read<uint32_t>(g_lastController + g_cinematicWord) & g_cinematicBit) != 0; }

// Live flag check too: a paused game may not run PlayerCalcView, which normally decides this.
bool ScreenContext() {
  return g_forceScreen || g_screenContext || (g_lastController && mod::Cfg()->Feature("stage2.virtual_screen") && InMissionMenu(g_lastController));
}
uintptr_t LastController() { return g_lastController; }
bool FloatScreen() { return g_floatScreen; }
bool OpticView() { return g_opticView; }
int32_t RecenterYaw() { return g_vr.recenterYaw; }
void TurnView(int32_t delta) { g_vr.recenterYaw -= delta; }  // The view turns; Sam's body doesn't.
int32_t ViewYawRelative() { return g_viewYawRel; }
// Ladder mounts (PLAYTEST-5h/5j/5o): where the head points now becomes Sam's facing (a yaw-only recenter). 5j also
// reset the room position, which with the mount's position target made the view jump twice (5o: removed).
void FaceViewForward() {
  const xr::HeadPose& h = xr::Head();
  if (!h.valid) return;
  g_vr.recenterYaw = xrmath::QuatToRot(h.orientation).yaw;
  LOG_I("camera", "ladder: the view faces the ladder");
}
void SetViewTarget(double x, double y, double z, bool hasYaw, int32_t yaw) {
  g_viewTarget = {GetTickCount(), {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)}, hasYaw, yaw};
}
void AddClimbMove(double x, double y, double z, bool vertical, bool all) {  // 7g: traversal, each hand-climb tick (8g: all = every axis, a ledge).
  if (!g_freeClimb.at || GetTickCount() - g_freeClimb.at > 150) g_freeClimb.pending[0] = g_freeClimb.pending[1] = g_freeClimb.pending[2] = 0;
  g_freeClimb.at = GetTickCount();
  g_freeClimb.axes[0] = g_freeClimb.axes[1] = all || !vertical, g_freeClimb.axes[2] = all || vertical;
  g_freeClimb.pending[0] += x, g_freeClimb.pending[1] += y, g_freeClimb.pending[2] += z;
}
int32_t WallYawRelative() {
  const uintptr_t c = g_lastController;
  return c && g_off.rotation >= 0 ? static_cast<int16_t>(static_cast<uint16_t>(g_wallAwayYaw - ue::Read<int32_t>(c + g_off.rotation + 4))) : 0;
}
int32_t HeadYawRelative() {
  return xr::Head().valid ? xrmath::QuatToRot(xr::Head().orientation).yaw - g_vr.recenterYaw : 0;
}

// Called once the engine tables are known (ue::Ready()).
bool Install() {
  int found = 0;
  const int n = ue::ObjectCount();
  for (int i = 0; i < n && found < 4; ++i) {
    uintptr_t o = ue::ObjectAt(i);
    if (o && ue::ObjName(o) == "PlayerCalcView" && ue::ObjName(ue::ObjClass(o)) == "Function") {
      g_calcView[found++] = o;
      LOG_I("camera", "watching %s @0x%08X", ue::ObjPath(o).c_str(), static_cast<unsigned>(o));
    }
  }
  if (!found) {
    LOG_E("camera", "no PlayerCalcView function found; camera hook not installed");
    return false;
  }

  // The vtable must come from a live Actor: PLAYTEST-1b showed UClass objects carry a different
  // slot-4 function (0x10CF4A90, likely UObject::ProcessEvent) than actors (0x1098DCC0, likely
  // AActor::ProcessEvent, which is what PlayerCalcView on a PlayerController goes through).
  // The main menu is a level with its own EPlayerController, so one appears within seconds of boot.
  uintptr_t pcClass = ue::FindObject("EPlayerController", "Class");
  uintptr_t sample = 0;
  for (int tries = 0; tries < 60 && !sample; ++tries) {
    auto instances = ue::FindInstancesOf(pcClass, 1);
    if (!instances.empty()) sample = instances.front();
    else Sleep(1000);
  }
  if (!sample) {
    LOG_E("camera", "no EPlayerController instance after 60 s; camera hook not installed");
    return false;
  }
  uintptr_t classVtbl = ue::Read<uintptr_t>(ue::FindObject("Object", "Class", "Core"));
  LOG_I("camera", "for the record: UClass vtable slot %d = 0x%08X", kProcessEventSlot,
        static_cast<unsigned>(ue::Read<uintptr_t>(classVtbl + kProcessEventSlot * 4)));
  uintptr_t vtbl = ue::Read<uintptr_t>(sample);
  g_target = ue::Read<uintptr_t>(vtbl + kProcessEventSlot * 4);
  uint8_t prologue[8] = {};
  ue::SafeRead(g_target, prologue, sizeof(prologue));
  LOG_I("camera", "ProcessEvent candidate: vtable 0x%08X slot %d -> 0x%08X, bytes %02X %02X %02X %02X %02X %02X %02X %02X",
        static_cast<unsigned>(vtbl), kProcessEventSlot, static_cast<unsigned>(g_target), prologue[0], prologue[1],
        prologue[2], prologue[3], prologue[4], prologue[5], prologue[6], prologue[7]);
  // PLAYTEST-1a saw slot 4 = 0x1098DCC0 in the EPlayerCam and EPlayerController instance vtables.
  // The exe is hash-locked, so any other value means the reasoning is off: refuse rather than guess.
  constexpr uintptr_t kSeenInRecon = 0x1098DCC0;
  if (g_target != kSeenInRecon) {
    LOG_E("camera", "candidate 0x%08X differs from the 0x%08X seen in instance vtables; not hooking",
          static_cast<unsigned>(g_target), static_cast<unsigned>(kSeenInRecon));
    return false;
  }

  MH_STATUS st = MH_Initialize();
  if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
    LOG_E("camera", "MinHook init failed: %s", MH_StatusToString(st));
    return false;
  }
  st = MH_CreateHook(reinterpret_cast<void*>(g_target), reinterpret_cast<void*>(&HookProcessEvent),
                     reinterpret_cast<void**>(&g_original));
  if (st == MH_OK) st = MH_EnableHook(reinterpret_cast<void*>(g_target));
  if (st != MH_OK) {
    LOG_E("camera", "hooking ProcessEvent failed: %s", MH_StatusToString(st));
    return false;
  }
  LOG_I("camera", "ProcessEvent hooked; validating on the next 200 calls");

  // Property offsets for first person. Missing ones just disable the modes that need them.
  if (ue::MeasurePropertyLayout()) {
    g_off.location = ue::OffsetOf("Actor", "Location");
    g_off.rotation = ue::OffsetOf("Actor", "Rotation");
    g_off.collisionHeight = ue::OffsetOf("Actor", "CollisionHeight");
    g_off.collisionRadius = ue::OffsetOf("Actor", "CollisionRadius");
    g_off.eyeHeight = ue::OffsetOf("Pawn", "EyeHeight");
    g_off.baseEyeHeight = ue::OffsetOf("Pawn", "BaseEyeHeight");
    LOG_I("camera", "offsets: Location +0x%X Rotation +0x%X CollisionHeight +0x%X CollisionRadius +0x%X "
          "EyeHeight +0x%X BaseEyeHeight +0x%X", g_off.location, g_off.rotation, g_off.collisionHeight,
          g_off.collisionRadius, g_off.eyeHeight, g_off.baseEyeHeight);
    g_off.fovAngle = ue::OffsetOf("Controller", "FovAngle");  // Exact case matters: memprobe found "FovAngle".
    g_off.desiredFov = ue::OffsetOf("PlayerController", "DesiredFOV");
    g_off.defaultFov = ue::OffsetOf("PlayerController", "DefaultFOV");
    LOG_I("camera", "FOV offsets: FovAngle +0x%X DesiredFOV +0x%X DefaultFOV +0x%X", g_off.fovAngle, g_off.desiredFov,
          g_off.defaultFov);
    uintptr_t hidden = ue::FindProperty("Actor", "bHidden");
    int word = ue::PropertyOffset(hidden);
    uint32_t bit = ue::Read<uint32_t>(hidden + ue::GetLayout().propOffset + kBoolBitMaskAfterOffset);
    if (word > 0 && bit && (bit & (bit - 1)) == 0) {
      g_off.hiddenWord = word;
      g_off.hiddenBit = bit;
      LOG_I("camera", "Actor.bHidden: word +0x%X bit 0x%X", word, bit);
    } else {
      LOG_W("camera", "Actor.bHidden not usable (word %d, mask 0x%X); body hiding disabled", word, bit);
    }
    for (int i = 0, count = ue::ObjectCount(); i < count && g_playerTickCount < 64; ++i) {
      uintptr_t o = ue::ObjectAt(i);
      if (o && ue::ObjName(o) == "PlayerTick" && ue::ObjName(ue::ObjClass(o)) == "Function")
        g_playerTick[g_playerTickCount++] = o;
    }
    LOG_I("camera", "%d PlayerTick functions found (controller locomotion hook)", g_playerTickCount);
    locomotion::Init();
    uintptr_t cine = ue::FindProperty("EPlayerController", "bInCinematic");
    int cword = ue::PropertyOffset(cine);
    uint32_t cbit = ue::Read<uint32_t>(cine + ue::GetLayout().propOffset + kBoolBitMaskAfterOffset);
    if (cword > 0 && cbit && (cbit & (cbit - 1)) == 0) {
      g_cinematicWord = cword;
      g_cinematicBit = cbit;
      LOG_I("camera", "EPlayerController.bInCinematic: word +0x%X bit 0x%X", cword, cbit);
    } else {
      LOG_W("camera", "EPlayerController.bInCinematic not usable; in-engine cinematics stay first person");
    }
    uintptr_t stop = ue::FindProperty("PlayerController", "bStopRenderWorld");
    int sword = ue::PropertyOffset(stop);
    uint32_t sbit = ue::Read<uint32_t>(stop + ue::GetLayout().propOffset + kBoolBitMaskAfterOffset);
    if (sword > 0 && sbit && (sbit & (sbit - 1)) == 0) {
      g_stopRenderWord = sword;
      g_stopRenderBit = sbit;
    }
    g_offLevel = ue::OffsetOf("Actor", "Level");
    g_offPauser = ue::OffsetOf("LevelInfo", "Pauser");
    LOG_I("camera", "in-mission menu detection: bStopRenderWorld word +0x%X bit 0x%X, Actor.Level +0x%X, LevelInfo.Pauser +0x%X",
          g_stopRenderWord, g_stopRenderBit, g_offLevel, g_offPauser);
  }
  return true;
}

}  // namespace scctvr::camera
