// Stage 2: synchronous stereo by rendering the frame twice (ladder rung 3, D-007).
// UGameEngine::Draw (0x10A3E480, GameEngine vtable slot 32, PLAYTEST-2a) asks PlayerCalcView for the
// view, renders the scene and presents. While the headset is showing us, the hook calls it twice per
// tick: pass 0 renders the left eye (its Present goes to the headset only), pass 1 the right eye
// (headset + monitor). Game logic ticks once; only drawing is repeated.
// Feature flag: stage2.stereo. Setting: vr.render_mode (stereo | mono).
#include <windows.h>
#include <d3d9.h>

#include <cstdint>

#include "MinHook.h"
#include "core/mod.h"
#include "core/ue_reflect.h"
#include "diagnostics/crash.h"
#include "diagnostics/log.h"
#include "diagnostics/profiler.h"
#include "input/xr_session.h"
#include "interact/throwing.h"
#include "sim/sim.h"
#include "ui/vr_menu.h"

namespace scctvr::render {
IDirect3DDevice9* CurrentDevice();
unsigned PresentSerial();
}
namespace scctvr::camera {
bool ScreenContext();
bool FloatScreen();  // Lockpicking: a small floating screen with gameplay input (5t).
}
namespace scctvr::pointer {
void Frame();
}

namespace scctvr::stereo {
namespace {

constexpr uintptr_t kDraw = 0x10A3E480;
constexpr int kDrawSlot = 32;
// First bytes of Draw in the v1.05 exe: sub esp, 0x274; mov eax, [0x112327B4]. Checked before hooking.
constexpr uint8_t kDrawPrologue[] = {0x81, 0xEC, 0x74, 0x02, 0x00, 0x00, 0xA1};

using Draw_t = void(__fastcall*)(uintptr_t self, void* edx, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4,
                                 uintptr_t a5);
Draw_t g_origDraw = nullptr;
unsigned g_stereoFrames = 0;

// One Draw pass, returning the device it is safe to capture from afterwards: the one the game
// presented with during this very pass (BUG-008), or null if it didn't present (loading, device
// re-creation), in which case nothing is captured this tick.
IDirect3DDevice9* DrawPass(uintptr_t self, void* edx, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5,
                           int phase = profiler::kOneView) {
  const unsigned before = render::PresentSerial();
  {
    const profiler::PhaseScope drawing(phase);
    g_origDraw(self, edx, a1, a2, a3, a4, a5);
  }
  return render::PresentSerial() != before ? render::CurrentDevice() : nullptr;
}

// Draw presents the previous image near its start, then renders (BUG-007), so each eye's image is
// captured right after its pass returns: rendered, not yet presented.
void __fastcall HookDraw(uintptr_t self, void* edx, uintptr_t a1, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5) {
  struct InDraw {  // Presents inside Draw are handled per pass; others by OnPresent (BUG-010).
    InDraw() { xr::SetInDraw(true); }
    ~InDraw() { xr::SetInDraw(false); }
  } inDraw;
  crash::Heartbeat();  // The freeze watchdog: a frame is under way.
  profiler::OnGameThread();
  const profiler::PhaseScope modWork(profiler::kMod);  // Back to "game tick" once Draw returns.
  throwing::BeforeDraw();  // 8k: a throw being set off drawn at the hand, not Sam's.
  sim::Update();     // Desktop simulator (sim.enabled): stands in for the headset.
  pointer::Frame();  // Every frame, even while menus pause the game.
  if (!xr::TickBegin()) {
    {
      const profiler::PhaseScope drawing(profiler::kOneView);
      g_origDraw(self, edx, a1, a2, a3, a4, a5);
    }
    vrmenu::Draw(nullptr);  // 9a: no headset frame - not shown (and the menu sounds aren't listened for).
    return;
  }
  xr::SetFloatingScreen(!camera::ScreenContext() && camera::FloatScreen());
  if (camera::ScreenContext() || camera::FloatScreen()) {  // Menu, cinematic or lockpick: one pass onto the virtual screen.
    // The game draws its own (green) menu cursor; the mod's drawn arrow is a calibration aid only.
    IDirect3DDevice9* dev = DrawPass(self, edx, a1, a2, a3, a4, a5);
    vrmenu::Draw(dev);  // 9a: VR SETTINGS on the main menu, onto the frame just drawn (headset and monitor).
    xr::CaptureEye(dev, 0, mod::Cfg()->GetBool("ui.pointer_draw_arrow", false));
    xr::TickEnd(xr::FrameKind::Screen);
    return;
  }
  vrmenu::Draw(nullptr);  // 9a: not a menu frame.
  if (!xr::StereoReady() || !mod::Cfg()->Feature("stage2.stereo")) {
    xr::CaptureEye(DrawPass(self, edx, a1, a2, a3, a4, a5), 0);
    xr::TickEnd(xr::FrameKind::Mono);
    return;
  }
  xr::SetPass(0);
  xr::CaptureEye(DrawPass(self, edx, a1, a2, a3, a4, a5, profiler::kLeftEye), 0);
  xr::SetPass(1);
  // Its Present (the left image) is skipped by OnPresent, but still counts as "presented".
  xr::CaptureEye(DrawPass(self, edx, a1, a2, a3, a4, a5, profiler::kRightEye), 1);
  xr::SetPass(-1);
  xr::TickEnd(xr::FrameKind::Stereo);
  if (++g_stereoFrames == 1) LOG_I("stereo", "first stereo tick: Draw rendered twice (left, right), captured after each pass");
}

}  // namespace

bool Install() {
  uintptr_t engine = 0;
  if (uintptr_t cls = ue::FindObject("GameEngine", "Class")) {
    auto inst = ue::FindInstancesOf(cls, 1);
    if (!inst.empty()) engine = inst.front();
  }
  uintptr_t slot = engine ? ue::Read<uintptr_t>(ue::Read<uintptr_t>(engine) + kDrawSlot * 4) : 0;
  uint8_t bytes[sizeof(kDrawPrologue)] = {};
  ue::SafeRead(kDraw, bytes, sizeof(bytes));
  if (slot != kDraw || memcmp(bytes, kDrawPrologue, sizeof(bytes)) != 0) {
    LOG_E("stereo", "UGameEngine::Draw check failed (vtable slot %d = 0x%08X, expected 0x%08X; prologue %s); stereo off",
          kDrawSlot, static_cast<unsigned>(slot), static_cast<unsigned>(kDraw),
          memcmp(bytes, kDrawPrologue, sizeof(bytes)) == 0 ? "ok" : "differs");
    return false;
  }
  MH_STATUS st = MH_Initialize();
  if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return false;
  st = MH_CreateHook(reinterpret_cast<void*>(kDraw), reinterpret_cast<void*>(&HookDraw), reinterpret_cast<void**>(&g_origDraw));
  if (st == MH_OK) st = MH_EnableHook(reinterpret_cast<void*>(kDraw));
  if (st != MH_OK) {
    LOG_E("stereo", "hooking UGameEngine::Draw failed: %s", MH_StatusToString(st));
    return false;
  }
  LOG_I("stereo", "UGameEngine::Draw hooked at 0x%08X (GameEngine @0x%08X)", static_cast<unsigned>(kDraw),
        static_cast<unsigned>(engine));
  return true;
}

}  // namespace scctvr::stereo
