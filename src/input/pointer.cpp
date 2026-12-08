// Laser pointer for the virtual screen (menus).
// Recon (PLAYTEST-3b run 2): the menu pointer is the Windows cursor with the game's arrow image; the
// game reads the mouse with raw input and never polls DirectInput or GetCursorPos.
// Run 3: jumping the cursor (SetCursorPos) moved the arrow but not the menu's hover; the menu keeps
// its own pointer, built from raw mouse motion. So the pointer sends *relative* mouse motion with
// SendInput from inside the game (it arrives as raw input), closing the loop each frame on the
// pointer position: the one the game itself last set with SetCursorPos if it does that, else the
// Windows cursor. Clicks and Escape via SendInput too. Windows draws the cursor on the monitor only,
// so the pointer is also drawn into the headset image. Trigger = left click, ui_back (B) = Escape.
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "core/json.h"
#include "core/mod.h"
#include "core/ue_reflect.h"
#include "debug/debug_menu.h"
#include "diagnostics/log.h"
#include "input/action_map.h"
#include "input/buttons.h"
#include "input/dinput_inject.h"
#include "input/xr_session.h"
#include "audio/menu_sounds.h"
#include "ui/vr_menu.h"

namespace scctvr::camera {
bool ScreenContext();
bool InMainMenu();
bool InCutscene();
bool InEEV();  // 8l.
uintptr_t LastController();  // 8p: the controller of the last view (a new one: a new level).
bool ForcedScreen();
void ForceScreen(bool on);
}
namespace scctvr::render {
HWND GameWindow();
unsigned DeviceGeneration();  // 8k: a new device (a new menu, a mission, an alt-tab).
void GameDrawSize(unsigned& w, unsigned& h);  // 9c.
}

namespace scctvr::pointer {
namespace {

// Menus can pause the game (no PlayerTick), so the pointer runs from the Draw hook every frame,
// with its own action map instance (independent press/release edges from gameplay's).
input::ActionMap g_map;
bool g_mapLoaded = false;
LARGE_INTEGER g_lastQpc{}, g_qpcFreq{};
bool g_clickDown = false;
DWORD g_escapeUntil = 0;
WORD g_tapVk = VK_ESCAPE;  // 8h: the key the timed tap holds (Escape, or F1 to close the objectives screen).
DWORD g_lastLog = 0;

// Dead-reckoned menu pointer (PLAYTEST-3b run 4: the game recentres the Windows cursor every frame,
// so neither GetCursorPos nor the game's SetCursorPos tells where its menu pointer is).
// Homed to the top-left corner when a menu appears, then: position += raw mouse motion x scale.
double g_estX = 0, g_estY = 0;     // Client pixels.
bool g_estValid = false;
int g_homingFrames = 0;
DWORD g_lastFrameTick = 0;
long g_unconfX = 0, g_unconfY = 0;  // Counts we sent that the game hasn't received yet.
DWORD g_lastSendTick = 0;
bool g_rehome = false;  // 9c: home at the next frame (the laser came back onto the screen).

// Menu cursor model (BUG-014, from cursor hunt 2 and the Widescreen Fix source, MIT): with the
// fix's RawInputMouse on, raw counts reach the menu as aMouseX/aMouseY axis input, 1 count = 1 menu
// unit (640x480 space, drawn at h/480 screen px per unit: 3 at 1440p), clamped to the screen width
// and to 0..495 units vertically. Writing the fix's own cursor tally (RawMouseCursorX/Y) doesn't
// move the menu (runs 7-8), so the pointer stays dead-reckoned, now with that scale and those bounds.

// Moves `unconf` towards zero by the part of `raw` that is our own motion arriving.
void Consume(long& unconf, long raw) {
  if (unconf > 0 && raw > 0) unconf -= std::min(unconf, raw);
  if (unconf < 0 && raw < 0) unconf -= std::max(unconf, raw);
}

// 9c (user: the menu cursor "having a hard time now tracking"; the log: the pointer reckoned in a 2560x1440 window while the
// square picture had the game drawing 1920x1440 - the menu cursor's space, and what the headset shows): the game's own
// draw size, else the window's client area.
bool MenuSpace(HWND wnd, RECT& rc) {
  unsigned w = 0, h = 0;
  render::GameDrawSize(w, h);
  if (w >= 320 && h >= 240) {
    rc = RECT{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
    return true;
  }
  return wnd && GetClientRect(wnd, &rc) && rc.right > 0 && rc.bottom > 0;
}

void SendMouseMove(int dx, int dy) {
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dx = dx;
  in.mi.dy = dy;
  in.mi.dwFlags = MOUSEEVENTF_MOVE;  // Relative: arrives at the game as raw mouse motion.
  SendInput(1, &in, sizeof(in));
}

bool GameFocused() {
  HWND fg = GetForegroundWindow();
  DWORD pid = 0;
  GetWindowThreadProcessId(fg, &pid);
  return pid == GetCurrentProcessId();
}

void SendMouseButton(bool down) {
  INPUT in{};
  in.type = INPUT_MOUSE;
  in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
  SendInput(1, &in, sizeof(in));
}

void SendKey(WORD vk, bool down) {
  INPUT in{};
  in.type = INPUT_KEYBOARD;
  in.ki.wVk = vk;
  in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
  in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
  SendInput(1, &in, sizeof(in));
}

}  // namespace

void MouseMove(int dx, int dy) { SendMouseMove(dx, dy); }

void Init() {
  json::Value doc;
  std::string err;
  g_mapLoaded = json::ParseFile(mod::DataDir() + L"\\bindings.json", doc, err) && g_map.Load(doc, err);
  QueryPerformanceFrequency(&g_qpcFreq);
  // 8p (user: "if the laser moves slow the mouse doesn't move"): with the Widescreen Fix's RawInputMouseRawData = 0 the
  // menus get mouse motion through Windows' pointer acceleration, which shrinks slow small moves to almost nothing - the
  // pointer is dead-reckoned at 1 unit per count, so it needs 1 (unaccelerated).
  const std::wstring ini = mod::DataDir() + L"\\..\\scripts\\SplinterCellChaosTheory.WidescreenFix.ini";
  if (GetFileAttributesW(ini.c_str()) != INVALID_FILE_ATTRIBUTES && GetPrivateProfileIntW(L"MAIN", L"RawInputMouseRawData", 1, ini.c_str()) == 0)
    LOG_W("pointer", "the Widescreen Fix has RawInputMouseRawData = 0 (Windows mouse acceleration in menus): the laser pointer loses slow "
                     "moves - set it to 1 in scripts\\SplinterCellChaosTheory.WidescreenFix.ini");
}

// 8h: any key as a short tap (held ~120 ms; the objectives screen's F1). Only while the game has focus.
void TapKey(WORD vk) {
  if (!GameFocused()) return;
  if (g_escapeUntil) SendKey(g_tapVk, false);
  g_tapVk = vk;
  SendKey(vk, true);
  g_escapeUntil = GetTickCount() + 120;
}
// Escape as a short key tap (held ~120 ms). Only while the game has focus.
void TapEscape() {
  if (!GameFocused()) return;
  if (g_escapeUntil) SendKey(g_tapVk, false);
  g_tapVk = VK_ESCAPE;
  SendKey(VK_ESCAPE, true);
  g_escapeUntil = GetTickCount() + 120;
}

void Service() {
  if (g_escapeUntil && GetTickCount() >= g_escapeUntil) {
    SendKey(g_tapVk, false);
    g_escapeUntil = 0;
  }
}


// 8j (user: "Make the A button on the right controller the skip cutscene button"): the skip worked only while the game's
// window had Windows focus (SendInput goes to the focused window; the log showed it unfocused). Without focus, Escape goes in
// through the game's own DirectInput keyboard and as a key message to its window instead.
DWORD g_skipUntil = 0;
void SkipCutscene() {
  if (GameFocused()) return TapEscape();  // As before (one Escape: the others would add a second).
  dinput::SetKey(0x01, true);  // DIK_ESCAPE
  if (HWND wnd = render::GameWindow()) PostMessageW(wnd, WM_KEYDOWN, VK_ESCAPE, 0x00010001);
  g_skipUntil = GetTickCount() + 120;
}
void SkipService() {
  if (!g_skipUntil || GetTickCount() < g_skipUntil) return;
  dinput::SetKey(0x01, false);
  if (HWND wnd = render::GameWindow()) PostMessageW(wnd, WM_KEYUP, VK_ESCAPE, 0xC0010001);
  g_skipUntil = 0;
}
void Release() {
  if (g_clickDown) SendMouseButton(false);
  g_clickDown = false;
}

// Where the Windows cursor is, as a fraction of the game window's client area (for drawing it into
// the headset image). False when it's outside the window or there's no window.
bool CursorInGame(double& u, double& v) {
  HWND wnd = render::GameWindow();
  RECT rc;
  if (!g_estValid || !wnd || !MenuSpace(wnd, rc)) return false;
  u = g_estX / rc.right;
  v = g_estY / rc.bottom;
  return true;
}

// Debug nudge (cursor hunt, BUG-014): each time debug.nudge_seq changes, send exactly
// (debug.nudge_x, debug.nudge_y) counts of raw mouse motion. Needs only game focus, so it works
// with the headset off (when the laser pointer itself is inactive and can't interfere).
void DebugNudge(const config::Config& cfg) {
  static double lastSeq = -1;
  const double seq = cfg.GetFloat("debug.nudge_seq", 0);
  if (seq == lastSeq) return;
  const bool first = lastSeq < 0;
  lastSeq = seq;
  if (first) return;  // The value at start-up isn't a request.
  if (!GameFocused()) {
    LOG_W("pointer", "debug nudge #%.0f skipped: the game isn't focused", seq);
    return;
  }
  int x = static_cast<int>(cfg.GetFloat("debug.nudge_x", 0)), y = static_cast<int>(cfg.GetFloat("debug.nudge_y", 0));
  LOG_I("pointer", "debug nudge #%.0f: (%d, %d) counts", seq, x, y);
  while (x || y) {  // In chunks, so no single raw event is implausibly large.
    const int sx = std::clamp(x, -500, 500), sy = std::clamp(y, -500, 500);
    SendMouseMove(sx, sy);
    x -= sx;
    y -= sy;
  }
}

// The per-frame work (below: Frame from the Draw hook, FrameOutsideDraw for videos).
void FrameBody();
DWORD g_drawFrameAt = 0;

// Called from the Draw hook every frame (runs even while the game is paused).
void Frame() {
  g_drawFrameAt = GetTickCount();
  FrameBody();
}

// 8k (user: in the menus "the cursor was having a really hard time following the pointer"): frames presented outside Draw
// (videos - 8j runs the A-skip there) also come between the menu's Draw frames, so the pointer ran twice a frame and its
// count bookkeeping went wrong. Only when Draw hasn't run for 250 ms (a video, a loading screen).
void FrameOutsideDraw() {
  if (GetTickCount() - g_drawFrameAt < 250) return;
  FrameBody();
}

void FrameBody() {
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  const float dt = g_lastQpc.QuadPart ? float(double(now.QuadPart - g_lastQpc.QuadPart) / g_qpcFreq.QuadPart) : 0.f;
  g_lastQpc = now;
  Service();
  SkipService();
  auto cfg = mod::Cfg();
  DebugNudge(*cfg);
  buttons::Watchdog(camera::ScreenContext());  // Never leave a game key held in menus.
  // 8g (user: "make A the skip cutscene button"): in a cinematic or a video, A taps Escape (the game's skip).
  const bool cutscene = !camera::InMainMenu() && (camera::InCutscene() || xr::PresentedOutsideDraw(500));
  if (!g_mapLoaded || !cfg->Feature("stage3.pointer") || !xr::ControllersReady() || !(camera::ScreenContext() || cutscene)) {
    Release();
    return;
  }
  input::HandControls hands[2];
  xr::Controls(hands);
  const int dominant = cfg->GetEnum("input.dominant_hand", "right") == "left" ? input::kLeft : input::kRight;
  g_map.Update(hands, xr::ControllerFamily(), dominant, std::min(dt, 0.1f));
  if (cutscene && g_map.Get("skip_cutscene").justPressed) {
    SkipCutscene();
    xr::Pulse(input::kRight, 0.3f, 0.03f);
    LOG_I("pointer", "right A: cutscene skipped (Escape%s)", GameFocused() ? "" : ", game window not focused");
  }
  if (!camera::ScreenContext()) return;
  if (camera::InEEV()) {  // 8l: the EEV is aimed by the sticks (locomotion), not the laser - its mouse moves would turn it.
    Release();
    return;
  }
  if (!GameFocused()) {  // The menu pointer moves the Windows mouse: only with the game focused.
    Release();
    return;
  }

  HWND wnd = render::GameWindow();
  RECT rc;
  if (!wnd || !MenuSpace(wnd, rc)) return;
  const DWORD tick = GetTickCount();
  // Screen pixels per raw mouse count; 0 = auto (h/480, see the menu cursor model above).
  double scale = cfg->GetFloat("ui.pointer_scale", 0.0);
  if (scale <= 0) scale = rc.bottom / 480.0;
  long rawX = 0, rawY = 0;
  dinput::TakeRawMouseMotion(rawX, rawY);

  // A new menu moment: push the pointer far up-left, where the menu clamps it at (0, 0). 8k (user: "the pointer doesn't follow
  // the laser pointer sometimes"; the log: Game Over -> main menu made the device again with no gap in frames, so the menu's
  // new cursor wasn't where the pointer reckoned it): also when the game makes its device again.
  static unsigned homedGen = 0;
  const unsigned gen = render::DeviceGeneration();
  // 8p (user: "when loading a new screen I can point at messes up the pointer sometimes"; the log: through a level's loading
  // screen the pointer kept sending motion the menu never took, and the new level's menus started with the cursor
  // elsewhere): also when the game's controller changes (a new level) and when a loading screen or video (over a second)
  // ends.
  static uintptr_t homedCtl = 0;
  static DWORD cutSince = 0;
  bool cutEnded = false;
  if (cutscene) {
    if (!cutSince) cutSince = tick;
  } else if (cutSince) {
    cutEnded = tick - cutSince > 1000, cutSince = 0;
  }
  const uintptr_t ctl = camera::LastController();
  if (tick - g_lastFrameTick > 500 || gen != homedGen || ctl != homedCtl || cutEnded || g_rehome) {
    g_rehome = false;
    homedGen = gen, homedCtl = ctl;
    for (int i = 0; i < 8; ++i) SendMouseMove(-1000, -1000);
    g_homingFrames = 10;
    g_estValid = false;
    g_unconfX = g_unconfY = 0;
    LOG_I("pointer", "menu: homing the pointer to the top-left (scale %.2f px/count, window %ldx%ld)", scale, rc.right,
          rc.bottom);
  }
  g_lastFrameTick = tick;
  if (g_homingFrames > 0) {
    // 8o (user: "the pointer seemingly randomly not tracking correctly"; the log: the push went out at the menu's first frame,
    // before the game read any mouse input - GetRawInputData 0 for 5 s - so the cursor never reached the corner and every
    // position after was off by where it really was): the push counts only once the game has read it; otherwise it's sent
    // again (up to 30 times, then taken as done).
    static long homeSeenX = 0, homeSeenY = 0;
    static int homeTries = 0;
    if (g_homingFrames == 10) homeSeenX = homeSeenY = 0;
    homeSeenX += rawX, homeSeenY += rawY;
    --g_homingFrames;
    g_estX = g_estY = 0;
    if (g_homingFrames == 0) {
      if ((homeSeenX > -2000 || homeSeenY > -2000) && ++homeTries < 30) {
        if (homeTries == 1 || homeTries % 10 == 0)
          LOG_I("pointer", "menu: the game hadn't read the push to the corner (%ld, %ld counts) - pushed again", homeSeenX, homeSeenY);
        for (int i = 0; i < 8; ++i) SendMouseMove(-1000, -1000);
        g_homingFrames = 10;
        return;
      }
      // 9c: what was seen of the last push (8 x -1000 counts per axis): about -8000 is right (an earlier unread one may add to it).
      LOG_I("pointer", "menu: pointer homed (-8000, -8000 sent, %ld, %ld seen; push %d)", homeSeenX, homeSeenY, homeTries + 1);
      homeTries = 0;
      g_estValid = true;
    }
    return;
  }

  Consume(g_unconfX, rawX);
  Consume(g_unconfY, rawY);
  if (tick - g_lastSendTick > 250) g_unconfX = g_unconfY = 0;  // Anything not seen by now never will be.
  g_estX = std::clamp(g_estX + rawX * scale, 0.0, double(rc.right - 1));
  g_estY = std::clamp(g_estY + rawY * scale, 0.0, 495.0 * scale);  // The menu allows 15 units below 480.

  // The debug menu panel (debug.menu): pointing at it, the trigger clicks its rows, not the game's menu.
  int panelRow = -1;
  double panelAcross = 0;
  if (xr::PointerOnDebugPanel(dominant, panelRow, &panelAcross)) {
    if (g_clickDown) SendMouseButton(false), g_clickDown = false;
    if (g_map.Get("ui_select").justPressed) {
      debugmenu::Click(panelRow, panelAcross);
      xr::Pulse(dominant, 0.4f, 0.03f);
    }
    return;
  }
  double u = 0, v = 0;
  const bool onScreen = xr::PointerOnScreen(dominant, u, v);
  {  // 9c: the laser back on the screen after half a second off it: homed again, so any drift is cleared by pointing away.
    static DWORD offSince = 0;
    if (!onScreen) {
      if (!offSince) offSince = tick;
    } else if (offSince) {
      if (tick - offSince > 500) g_rehome = true;
      offSince = 0;
    }
  }
  // 9a: VR SETTINGS on the main menu. Its page open, it takes the laser, the trigger and B, and the game's menu pointer
  // is left where it is (no motion is sent); on its entry, the trigger opens it instead of clicking the game.
  const bool onVrMenu = vrmenu::Point(onScreen, u, v);
  if (vrmenu::IsOpen()) {
    if (g_clickDown) SendMouseButton(false), g_clickDown = false;
    if (g_map.Get("ui_select").justPressed) vrmenu::Select(), xr::Pulse(dominant, 0.3f, 0.02f);
    if (g_map.Get("ui_back").justPressed) vrmenu::Back(), xr::Pulse(dominant, 0.2f, 0.02f);
    return;
  }
  if (onScreen) {
    // Where the pointer will be once our in-flight motion lands; send only what's still missing.
    const double predX = g_estX + g_unconfX * scale, predY = g_estY + g_unconfY * scale;
    const double tx = u * rc.right, ty = v * rc.bottom;
    const int cx = std::clamp(static_cast<int>(std::lround((tx - predX) / scale)), -400, 400);
    int cy = std::clamp(static_cast<int>(std::lround((ty - predY) / scale)), -400, 400);
    // User (pause menu): moving the laser slowly up/down, the cursor "stands still" and drifts off: single
    // vertical counts seem to be dropped by the in-mission menu. Send vertical motion two counts at a time.
    // Only in menus inside a mission: the main menu tracked single counts fine and drifted with this.
    if (!camera::InMainMenu() && std::abs(cy) < cfg->GetFloat("ui.pointer_min_step_y", 2)) cy = 0;
    if (cx || cy) {
      SendMouseMove(cx, cy);
      g_unconfX += cx;
      g_unconfY += cy;
      g_lastSendTick = tick;
    }
    if (tick - g_lastLog > 1500) {
      g_lastLog = tick;
      // 9c (user: the menu cursor still off on boot; the clips fit no one scale): the game controller's own viewport mouse
      // (PlayerController.fViewportMouseX/Y, fViewportResX/Y), logged beside the estimate - if it follows the real cursor,
      // the pointer can steer by it instead of reckoning.
      static int offMX = -1, offMY = -1, offRX = -1, offRY = -1, tries = 0;
      const uintptr_t pc = camera::LastController();
      if (offMX < 0 && tries < 5 && ue::IsLive(pc)) {  // (Once the game's tables are up; a few tries.)
        ++tries;
        offMX = ue::OffsetOf("PlayerController", "fViewportMouseX"), offMY = ue::OffsetOf("PlayerController", "fViewportMouseY");
        offRX = ue::OffsetOf("PlayerController", "fViewportResX"), offRY = ue::OffsetOf("PlayerController", "fViewportResY");
      }
      if (offMX >= 0 && offMY >= 0 && ue::IsLive(pc))
        LOG_D("pointer", "game viewport mouse (%.1f, %.1f) of (%.0f, %.0f)", ue::Read<float>(pc + offMX), ue::Read<float>(pc + offMY),
              offRX >= 0 ? ue::Read<float>(pc + offRX) : -1.f, offRY >= 0 ? ue::Read<float>(pc + offRY) : -1.f);
      LOG_D("pointer", "beam (%.3f, %.3f) -> target (%.0f, %.0f) | pointer (%.0f, %.0f) | raw (%ld, %ld) sent (%d, %d)", u,
            v, tx, ty, g_estX, g_estY, rawX, rawY, cx, cy);
    }
  }

  const input::ActionValue select = g_map.Get("ui_select");
  if (onVrMenu) {  // 9a: the entry - the trigger opens VR SETTINGS; the game's menu gets no click.
    if (g_clickDown) SendMouseButton(false), g_clickDown = false;
    if (select.justPressed) vrmenu::Select(), xr::Pulse(dominant, 0.3f, 0.02f);
  } else if (select.pressed != g_clickDown) {
    SendMouseButton(select.pressed);
    g_clickDown = select.pressed;
    menusound::NoteClick();  // 9a: a sound right after this is the game's select sound.
    if (select.pressed) xr::Pulse(dominant, 0.3f, 0.02f);
  }
  // 8h: the objectives screen closes with its own key (F1) - B, or the left menu button again.
  if (camera::ForcedScreen() && (g_map.Get("ui_back").justPressed || g_map.Get("objectives").justPressed || g_map.Get("game_pause").justPressed)) {
    TapKey(VK_F1);
    camera::ForceScreen(false);
    xr::Pulse(dominant, 0.2f, 0.02f);
    return;
  }
  if (g_map.Get("ui_back").justPressed) {
    TapEscape();
    xr::Pulse(dominant, 0.2f, 0.02f);
  }
}

}  // namespace scctvr::pointer
