#include "gestures/gestures.h"

#include <windows.h>

#include <algorithm>
#include <string>

#include "comfort/comfort.h"
#include "core/mod.h"
#include "core/ue_reflect.h"
#include "diagnostics/log.h"
#include "input/action_map.h"
#include "input/buttons.h"
#include "input/xr_session.h"

namespace scctvr::gestures {
namespace {

GoggleDetector g_detector[2];
bool g_gogglesDown = false;
uintptr_t g_goggle = 0;  // The level's EGoggle actor.
int g_offCurrentMode = -2;
bool g_grip[2] = {false, false};
bool g_expectDown = false;
double g_expectUntil = 0;
int g_mode = 0;  // Vision mode we last chose: 0 night, 1 thermal, 2 EMF (EEV).
const char* const kModes[3] = {"night_vision", "thermal_vision", "eev_vision"};  // Their game keys (O, P, 4).

// The current level's EGoggle (recon: states GoggleUp/GoggleDown). Re-found when the level changes.
// 8p (user: goggles "harder on some levels"; the log: on level 3 and on level 2 loaded again the goggles were never found
// afresh - the last level's, freed but still looking like an EGoggle, were kept, their state never changed, and every
// slide was taken for a lowering): the level is told by the controller's package; a new one finds them again, and only
// goggles of the same package count.
uintptr_t FindGoggle(uintptr_t controller) {
  static uintptr_t forController = 0;  // A new controller: a level (re)loaded.
  const uintptr_t pkg = controller ? ue::ObjOuter(controller) : 0;
  if (controller != forController) forController = controller, g_goggle = 0;
  if (g_goggle && ue::IsLive(g_goggle) && ue::ObjName(ue::ObjClass(g_goggle)) == "EGoggle") return g_goggle;
  g_goggle = 0;
  static DWORD lastScan = 0;  // A full object scan: at most every 2 s while there are no goggles (menus).
  if (GetTickCount() - lastScan < 2000) return 0;
  lastScan = GetTickCount();
  // 2026-12-08 (performance): the class's name compared by its name-table slot first (a number), its text only then.
  const std::vector<int32_t> goggleName = ue::NameIndices("EGoggle");
  for (int i = 0, n = goggleName.empty() ? 0 : ue::ObjectCount(); i < n; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (!o || std::find(goggleName.begin(), goggleName.end(), ue::ObjNameIndex(ue::ObjClass(o))) == goggleName.end()) continue;
    if (ue::ObjName(ue::ObjClass(o)) == "EGoggle" && ue::ObjName(ue::ObjOuter(o)) != "Echelon" && (!pkg || ue::ObjOuter(o) == pkg)) {
      g_goggle = o;
      LOG_I("gesture", "goggles: %s", ue::ObjPath(o).c_str());
      break;
    }
  }
  return g_goggle;
}

double Now() {
  static LARGE_INTEGER freq{};
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER c;
  QueryPerformanceCounter(&c);
  return double(c.QuadPart) / freq.QuadPart;
}

}  // namespace

void OnPlayerTick(uintptr_t controller) {
  auto cfg = mod::Cfg();
  if (!cfg->Feature("stage5.gestures") || !cfg->GetBool("input.goggle_gesture", true)) return;
  const uintptr_t goggle = FindGoggle(controller);
  if (!goggle) return;
  const std::string& state = comfort::LiveState(goggle);
  const bool down = state == "GoggleDown";
  if (down != g_gogglesDown || g_offCurrentMode == -2) {
    if (g_offCurrentMode == -2) g_offCurrentMode = ue::OffsetOf("EGoggle", "CurrentMode");
    LOG_I("gesture", "goggles %s (state %s, CurrentMode %d)", down ? "DOWN" : "up", state.c_str(),
          g_offCurrentMode >= 0 ? ue::Read<int32_t>(goggle + g_offCurrentMode) : -1);
    g_gogglesDown = down;
  }
  const xr::HeadPose& head = xr::Head();
  if (!head.valid) return;
  const double t = Now();
  // 9d (user: "When the optic cable is activated you can't pull down the goggles"; the log: in s_OpticCable the game puts the
  // goggles down itself - its cable view is shown through them - so a hand only ever counted as raising them). In the cable
  // its night vision is kept apart: pulled down, the game's night vision key (the cable's own vision); pushed up, the same
  // key again to switch it back off.
  static bool opticNv = false, wasOptic = false;
  const bool optic = comfort::LiveState(controller) == "s_OpticCable";
  if (optic != wasOptic) opticNv = false, wasOptic = optic, g_expectUntil = 0;
  const bool believedDown = optic ? opticNv : t < g_expectUntil ? g_expectDown : down;
  input::HandControls controls[2];
  xr::Controls(controls);
  for (int k = 0; k < 2; ++k) {
    const int hand = k == 0 ? input::kLeft : input::kRight;
    const xr::HeadPose& grip = xr::Hand(hand).grip;
    // Grip with hysteresis (squeeze past 0.6, release below 0.4).
    const bool gripWas = g_grip[k];
    g_grip[k] = g_grip[k] ? controls[hand].grip > 0.4f : controls[hand].grip > 0.6f;
    if (!grip.valid) continue;
    const xrmath::Vec3 rel = HeadRelative(head.orientation, head.position, grip.position);
    if (g_grip[k] && !gripWas && !g_detector[k].Holding() && InMouthZone(rel) && cfg->GetBool("input.whistle_gesture", true)) {
      buttons::Tap("whistle");  // The game's Whistle (V): Sam whistles to draw a guard.
      xr::Pulse(hand, 0.3f, 0.05f);
      LOG_I("gesture", "%s hand at the mouth: whistle", k == 0 ? "left" : "right");
    }
    // The dial twists about the pointing (aim) axis; the grab position is the grip.
    const Gesture g = g_detector[k].Update(rel,
                                           xr::Hand(hand).aim.orientation, g_grip[k], t, believedDown);
    if (g == Gesture::None) continue;
    if (g == Gesture::Grabbed) {
      xr::Pulse(hand, 0.3f, 0.04f);  // "You've got hold of the goggles."
      LOG_D("gesture", "%s hand: holding the goggles", k == 0 ? "left" : "right");
      continue;
    }
    if (g == Gesture::DialNext || g == Gesture::DialPrev) {  // Vision-mode dial: night -> thermal -> EMF.
      g_mode = (g_mode + (g == Gesture::DialNext ? 1 : 2)) % 3;
      buttons::Tap(kModes[g_mode]);
      g_expectDown = true;  // Choosing a mode puts the goggles down in it.
      g_expectUntil = t + 1.5;
      xr::Pulse(hand, 0.4f, 0.03f);
      LOG_I("gesture", "%s hand: dial -> %s", k == 0 ? "left" : "right", kModes[g_mode]);
      continue;
    }
    if (optic) {  // 9d: the cable's own night vision, on and off with the same key.
      buttons::Tap("night_vision");
      opticNv = g == Gesture::Lower;
      xr::Pulse(hand, 0.6f, 0.06f);
      LOG_I("gesture", "%s hand: optic cable night vision %s", k == 0 ? "left" : "right", opticNv ? "on" : "off");
      continue;
    }
    // The game's own key, so Sam's goggle animation and sound play: lowering puts on night vision
    // (SwitchHeadset -1); raising presses the current mode's key again (pressing another would switch).
    buttons::Tap(g == Gesture::Lower ? "night_vision" : kModes[g_mode]);
    g_expectDown = g == Gesture::Lower;
    if (g == Gesture::Lower) g_mode = 0;
    g_expectUntil = t + 1.5;
    xr::Pulse(hand, 0.6f, 0.06f);
    LOG_I("gesture", "%s hand: goggles slid %s", k == 0 ? "left" : "right", g == Gesture::Lower ? "down" : "up");
  }
}

bool GogglesDown() { return g_gogglesDown; }
bool HoldingGoggles(int hand) { return g_detector[hand == input::kLeft ? 0 : 1].Holding(); }

}  // namespace scctvr::gestures
