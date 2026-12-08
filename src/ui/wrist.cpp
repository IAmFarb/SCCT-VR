#include "ui/wrist.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <mutex>
#include <cmath>
#include <string>

#include "core/mod.h"
#include "core/ue_reflect.h"
#include "diagnostics/log.h"
#include "input/action_map.h"
#include "input/buttons.h"
#include "input/xr_session.h"
#include "interact/touch.h"
#include "comfort/comfort.h"
#include "debug/debug_menu.h"
#include "weapons/weapons.h"

namespace scctvr::pointer {
void MouseMove(int dx, int dy);
}

namespace scctvr::camera {
bool OpticView();  // 9d: the optic cable is the headset view (no wrist HUD then).
}

namespace scctvr::wrist {
namespace {

using xrmath::Quat;
using xrmath::Vec3;

std::atomic<int> g_mode{kMeters};
std::atomic<bool> g_menu{false};
std::atomic<bool> g_suppressInteract{false};
std::atomic<bool> g_promptIdle{false};  // 8g: a mission prompt is on the watch but the finger isn't (the trigger stays the gun's).
std::mutex g_promptMutex;
std::string g_promptText;  // 8h: the mission prompt's words, drawn on the watch by the mod (the game draws no panel for it).
void SetPromptText(const std::string& t) {
  std::lock_guard lock(g_promptMutex);
  g_promptText = t;
}
std::atomic<int> g_highlight{-1};
std::atomic<double> g_aspect[kModes] = {2.0, 2.0, 2.0};
int g_cursor[2] = {0, 0};  // Where the game's menu pointer was moved to (mouse units from where it opened).

Quat FromColumns(const Vec3& X, const Vec3& Y, const Vec3& Z) {
  const double tr = X.x + Y.y + Z.z;
  if (tr > 0) {
    const double s = std::sqrt(tr + 1.0) * 2;
    return {(Y.z - Z.y) / s, (Z.x - X.z) / s, (X.y - Y.x) / s, 0.25 * s};
  }
  if (X.x > Y.y && X.x > Z.z) {
    const double s = std::sqrt(1.0 + X.x - Y.y - Z.z) * 2;
    return {0.25 * s, (Y.x + X.y) / s, (Z.x + X.z) / s, (Y.z - Z.y) / s};
  }
  if (Y.y > Z.z) {
    const double s = std::sqrt(1.0 + Y.y - X.x - Z.z) * 2;
    return {(Y.x + X.y) / s, 0.25 * s, (Z.y + Y.z) / s, (Z.x - X.z) / s};
  }
  const double s = std::sqrt(1.0 + Z.z - X.x - Y.y) * 2;
  return {(Z.x + X.z) / s, (Z.y + Y.z) / s, 0.25 * s, (X.y - Y.x) / s};
}

// The watch on the back of the left wrist, facing out of the back of the hand: read like a watch with the forearm
// across you (left to right from elbow to hand, the thumb side towards you). In the grip frame: right -Z, up -Y, out -X.
// 8d (user: "look into a way for me to reposition the HUD in game so I can pick a more natural spot for it on the
// wrist"): the right hand grips the watch and moves it; let go, the place is saved (hud.watch_*_cm). While dragged,
// its place (in the left grip's frame) is this.
// 8f (user: "I'm able to move it around but I'm not able to rotate it, allow me to freely move it and rotate it so I can
// place it where I want and where I place it it saves as the default"): gripped, the watch is held rigidly in the right
// hand (turns with it too); let go, its place and its turn against the default facing (hud.watch_rot_x/y/z/w, a
// quaternion in the left grip's frame) are saved.
void HealthDragTick(bool grip, bool gripWas);  // 8h, below: the health bar moved by the other hand.
bool HealthDragging();                           // 9a, below.
bool g_dragging = false;
Vec3 g_dragOff{0, 0, 0};
Quat g_dragRot{0, 0, 0, 1};
DWORD g_justSaved = 0;
Vec3 g_savedOff{0, 0, 0};
Quat g_savedRot{0, 0, 0, 1};

Quat SavedRot() {
  auto cfg = mod::Cfg();
  Quat r{cfg->GetFloat("hud.watch_rot_x", 0.0), cfg->GetFloat("hud.watch_rot_y", 0.0), cfg->GetFloat("hud.watch_rot_z", 0.0), cfg->GetFloat("hud.watch_rot_w", 1.0)};
  const double n = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
  if (n < 1e-6) return {0, 0, 0, 1};
  return {r.x / n, r.y / n, r.z / n, r.w / n};
}

const Quat& BaseFacing() {
  static const Quat b = FromColumns({0, 0, -1}, {0, -1, 0}, {-1, 0, 0});
  return b;
}

// 9a (user: "adjust where the HUD elements are on your wrists and what wrists they're on"): the watch and the health bar
// each on the wrist VR SETTINGS chose (hud.watch_hand, hud.health_hand); the other hand moves it and (the watch) picks on
// it. On the back of either wrist each faces out of the back of that hand, read with the forearm across you: the left
// wrist's facing above, the right wrist's its mirror (right +Z, up -Y, out +X - the health bar's from 8g).
int WatchHand() { return mod::Cfg()->GetEnum("hud.watch_hand", "left") == "right" ? input::kRight : input::kLeft; }
int HealthHand() { return mod::Cfg()->GetEnum("hud.health_hand", "right") == "left" ? input::kLeft : input::kRight; }
int Other(int hand) { return hand == input::kLeft ? input::kRight : input::kLeft; }
const Quat& FacingFor(int hand) {
  static const Quat right = FromColumns({0, 0, 1}, {0, -1, 0}, {1, 0, 0});
  return hand == input::kLeft ? BaseFacing() : right;
}

bool WatchPose(Quat& q, Vec3& t) {
  const int wh = WatchHand();
  const xr::HeadPose& g = xr::Hand(wh).grip;
  if (!g.valid) return false;
  auto cfg = mod::Cfg();
  const bool recent = GetTickCount() - g_justSaved < 1500;
  const Vec3 off = g_dragging ? g_dragOff
                  : recent    ? g_savedOff
                              : Vec3{cfg->GetFloat("hud.watch_out_cm", -4.0) / 100, cfg->GetFloat("hud.watch_up_cm", 0.0) / 100, cfg->GetFloat("hud.watch_back_cm", 9.0) / 100};
  const Quat rot = g_dragging ? g_dragRot : recent ? g_savedRot : SavedRot();
  q = xrmath::Mul(g.orientation, xrmath::Mul(FacingFor(wh), rot));
  const Vec3 o = xrmath::Rotate(g.orientation, off);
  t = {g.position.x + o.x, g.position.y + o.y, g.position.z + o.z};
  return true;
}

double Width(Mode m) {
  auto cfg = mod::Cfg();
  return (m == kInventory ? cfg->GetFloat("hud.inventory_width_cm", 14.0) : m == kInteract ? cfg->GetFloat("hud.interact_width_cm", 10.0)
                                                                                        : cfg->GetFloat("hud.watch_width_cm", 8.0)) / 100;
}

// The right index fingertip over the watch as it is now: (u, v) from its top-left corner, 0..1 across and down.
bool FingerOnWatch(Mode m, double& u, double& v) {
  Quat q;
  Vec3 t;
  const xr::HeadPose& aim = xr::Hand(Other(WatchHand())).aim;
  if (!aim.valid || !WatchPose(q, t)) return false;
  const Vec3 reach = xrmath::Rotate(aim.orientation, {0, 0, -mod::Cfg()->GetFloat("hud.finger_reach_cm", 3.0) / 100});
  const Vec3 tip{aim.position.x + reach.x, aim.position.y + reach.y, aim.position.z + reach.z};
  const Vec3 local = xrmath::Rotate(xrmath::Conjugate(q), xrmath::Sub(tip, t));
  const double w = Width(m), h = w / std::max(0.2, g_aspect[m].load());
  u = local.x / w + 0.5, v = 0.5 - local.y / h;
  return std::fabs(local.z) < 0.10 && u > -0.25 && u < 1.25 && v > -0.25 && v < 1.25;
}

void CloseMenu(bool picked) {
  if (!g_menu) return;
  g_menu = false;
  buttons::SetHeld("quick_inventory", false);  // Letting go of it picks what the pointer is on (the game's own way).
  LOG_I("hud", "quick inventory %s", picked ? "released: picked" : "closed");
}

}  // namespace

bool MenuOpen() { return g_menu; }
bool SuppressInteract() { return g_suppressInteract; }
bool TakesTrigger() { return g_mode == kInteract && !g_promptIdle; }
Mode CurrentMode() { return static_cast<Mode>(g_mode.load()); }
int PickHand() { return Other(WatchHand()); }
void SetAspect(Mode mode, double aspect) {
  if (mode >= 0 && mode < kModes && aspect > 0.05) g_aspect[mode] = aspect;
}

void OnPlayerTick(uintptr_t controller, bool menuTap, bool interactHeld) {
  auto cfg = mod::Cfg();
  if (!cfg->GetBool("hud.wrist", true)) {
    CloseMenu(false), g_mode = kMeters;
    return;
  }
  input::HandControls hc[2];
  xr::Controls(hc);
  // 9a: "r" below is the hand that picks on and moves the watch, "l" the hand wearing it (right and left unless the
  // watch was put on the right wrist).
  const int wh = WatchHand(), pick = Other(wh);
  static bool trigWas = false;
  const bool trig = trigWas ? hc[pick].trigger > 0.5f : hc[pick].trigger > 0.8f;
  const bool trigPressed = trig && !trigWas;
  trigWas = trig;

  {  // 8h: the health bar (on the right wrist unless moved), moved by the other hand's grip.
    static bool lGripWas = false;
    const int hand = Other(HealthHand());
    const bool lGrip = lGripWas ? hc[hand].grip > 0.5f : hc[hand].grip > 0.8f;
    HealthDragTick(lGrip, lGripWas);
    lGripWas = lGrip;
  }
  // 8d: moving the watch - the other hand's grip closed on it (within hud.drag_reach_cm of its middle, no gun in that hand).
  {
    static bool gripWas = false;
    const bool grip = gripWas ? hc[pick].grip > 0.5f : hc[pick].grip > 0.8f;
    const xr::HeadPose& r = xr::Hand(pick).grip;
    const xr::HeadPose& l = xr::Hand(wh).grip;
    static Quat inHandQ{0, 0, 0, 1};  // The watch held in the picking hand: its pose in that hand's frame.
    static Vec3 inHandT{0, 0, 0};
    if (grip && !gripWas && !g_dragging && !HealthDragging() && r.valid && l.valid && weapons::Held(pick) == weapons::kNone) {
      Quat q;
      Vec3 t;
      if (WatchPose(q, t) && xrmath::Length(xrmath::Sub(r.position, t)) < cfg->GetFloat("hud.drag_reach_cm", 7.0) / 100) {
        g_dragOff = xrmath::Rotate(xrmath::Conjugate(l.orientation), xrmath::Sub(t, l.position));
        g_dragRot = xrmath::Mul(xrmath::Conjugate(xrmath::Mul(l.orientation, FacingFor(wh))), q);
        inHandQ = xrmath::Mul(xrmath::Conjugate(r.orientation), q);
        inHandT = xrmath::Rotate(xrmath::Conjugate(r.orientation), xrmath::Sub(t, r.position));
        g_dragging = true;
        xr::Pulse(pick, 0.4f, 0.05f);
        LOG_I("hud", "watch picked up to move and turn it");
      }
    }
    if (g_dragging && grip && r.valid && l.valid) {
      // Where the picking hand now carries it, then back into the wearing grip's frame (so it stays on the wrist after).
      const Quat q = xrmath::Mul(r.orientation, inHandQ);
      const Vec3 o = xrmath::Rotate(r.orientation, inHandT);
      const Vec3 t{r.position.x + o.x, r.position.y + o.y, r.position.z + o.z};
      g_dragOff = xrmath::Rotate(xrmath::Conjugate(l.orientation), xrmath::Sub(t, l.position));
      g_dragRot = xrmath::Mul(xrmath::Conjugate(xrmath::Mul(l.orientation, FacingFor(wh))), q);
    }
    if (g_dragging && !grip) {
      auto put = [](const char* key, double v, const char* fmt) {
        char buf[32];
        snprintf(buf, sizeof buf, fmt, v);
        debugmenu::SetUserSetting(key, buf);
      };
      put("hud.watch_out_cm", g_dragOff.x * 100, "%.2f"), put("hud.watch_up_cm", g_dragOff.y * 100, "%.2f"), put("hud.watch_back_cm", g_dragOff.z * 100, "%.2f");
      put("hud.watch_rot_x", g_dragRot.x, "%.5f"), put("hud.watch_rot_y", g_dragRot.y, "%.5f"), put("hud.watch_rot_z", g_dragRot.z, "%.5f"),
          put("hud.watch_rot_w", g_dragRot.w, "%.5f");
      LOG_I("hud", "watch moved and saved: out %.1f, up %.1f, back %.1f cm, turn (%.3f %.3f %.3f %.3f)", g_dragOff.x * 100, g_dragOff.y * 100,
            g_dragOff.z * 100, g_dragRot.x, g_dragRot.y, g_dragRot.z, g_dragRot.w);
      xr::Pulse(pick, 0.6f, 0.08f);
      // The saved values reach the settings a moment later; until then it stays where it was put (g_savedOff/Rot).
      g_dragging = false;
      g_justSaved = GetTickCount(), g_savedOff = g_dragOff, g_savedRot = g_dragRot;
    }
    gripWas = grip;
  }

  // The interaction menu: the game shows it while the interact button is held with more than one choice.
  static DWORD interactSince = 0;
  if (!interactHeld) interactSince = 0, g_suppressInteract = false;
  else if (!interactSince) interactSince = GetTickCount();
  const int choices = interactHeld ? touch::InteractionCount(controller) : 0;
  const bool interactMenu = interactHeld && !g_suppressInteract && choices > 1 && GetTickCount() - interactSince > 300 &&
                            cfg->GetBool("hud.interact_menu", true);
  if (interactMenu) {
    if (g_mode != kInteract) LOG_I("hud", "interaction menu on the wrist (%d choices)", choices);
    g_mode = kInteract;
    double u = 0, v = 0;
    int row = -1;
    if (FingerOnWatch(kInteract, u, v)) {
      // Its rows: below the "INTERACT" title (hud.interact_list_top of the piece), hud.interact_row each.
      const double top = cfg->GetFloat("hud.interact_list_top", 0.30), rowH = cfg->GetFloat("hud.interact_row", 0.178);
      if (v >= top && u >= 0 && u <= 1) row = std::min(choices - 1, static_cast<int>((v - top) / rowH));
    }
    if (row >= 0 && row != g_highlight) {
      touch::SelectInteraction(controller, row);
      xr::Pulse(pick, 0.15f, 0.02f);
    }
    g_highlight = row >= 0 ? row : touch::SelectedInteraction(controller);
    if (trigPressed) {  // Chosen: the interact button is let go of for the game, which runs the chosen one.
      g_suppressInteract = true;
      xr::Pulse(pick, 0.6f, 0.08f);
      LOG_I("hud", "interaction %d chosen on the wrist", g_highlight.load());
    }
    return;
  }
  // 8g (user: "look for anytime this kind of menu is trying to get the player to 'extract' from a mission and when it does
  // that replace the HUD on the left hand with the menu ... the player can use their finger to select and trigger to
  // extract"): while the game offers a mission prompt of its own - an extraction, or another objective / trigger prompt
  // (EObjectiveInteraction, ECustomObjectiveInteraction, ETriggerInteraction, or any class named for extracting) - the
  // watch shows the game's interaction panel without the button held; the right fingertip on it and the trigger run it.
  g_promptIdle = false;
  SetPromptText("");
  if (!interactHeld && !g_menu && !menuTap && cfg->GetBool("hud.extract_prompt", true)) {
    int prompt = -1;
    uintptr_t promptObj = 0;
    for (int i = 0, n = touch::InteractionCount(controller); i < n && prompt < 0; ++i) {
      const uintptr_t o = touch::InteractionAt(controller, i);
      if (!o || !ue::IsLive(o)) continue;
      const std::string c = ue::ObjName(ue::ObjClass(o));
      if (c == "EObjectiveInteraction" || c == "ECustomObjectiveInteraction" || c == "ETriggerInteraction" || c.find("xtract") != std::string::npos ||
          c.find("Exfil") != std::string::npos)
        prompt = i, promptObj = o;
    }
    if (prompt >= 0) {
      static uintptr_t shownFor = 0;
      if (shownFor != promptObj) shownFor = promptObj, LOG_I("hud", "mission prompt on the wrist: %s (%s)", ue::ObjName(promptObj).c_str(), ue::ObjName(ue::ObjClass(promptObj)).c_str());
      g_mode = kInteract;
      double u = 0, v = 0;
      const bool finger = FingerOnWatch(kInteract, u, v) && u >= 0 && u <= 1 && v >= 0 && v <= 1;
      g_highlight = finger ? 0 : -1;
      g_promptIdle = !finger;  // The trigger is the gun's unless the finger is on the watch.
      {  // 8h (user: "HUD for the screen to extract didn't work"): the game draws nothing for a prompt until its button is
         // held, so the watch showed an empty panel. Its own name for it is drawn instead, marked while the finger is on it.
        std::string name = touch::InteractionText(promptObj);
        if (name.empty()) name = ue::ObjName(ue::ObjClass(promptObj)).find("xtract") != std::string::npos ? "EXTRACT" : "OBJECTIVE";
        SetPromptText(finger ? "> " + name + " <" : name);
      }
      if (finger && trigPressed) {
        touch::SelectInteraction(controller, prompt);
        buttons::Tap("interact");
        xr::Pulse(pick, 0.6f, 0.08f);
        LOG_I("hud", "mission prompt chosen on the wrist: %s", ue::ObjName(promptObj).c_str());
      }
      return;
    }
  }
  if (g_mode == kInteract) g_mode = kMeters, g_highlight = -1;

  // 8d (user: "when activating the right stick hud while hanging it spun the player and the HUD wasn't accessible"): the
  // game opens no quick inventory hanging from a pipe or ladder (and its stick also turned Sam there): not offered then.
  const std::string st = comfort::LiveState(controller);
  const bool hanging = st.find("HandOverHand") != std::string::npos || st.find("Ladder") != std::string::npos || st.find("Ledge") != std::string::npos;
  if (menuTap && hanging && !g_menu) {
    xr::Pulse(wh, 0.15f, 0.03f);
    LOG_I("hud", "quick inventory: not while hanging (%s)", st.c_str());
    menuTap = false;
  }
  if (menuTap && cfg->GetBool("hud.item_menu", true)) {
    if (g_menu) {
      CloseMenu(true);
    } else {
      g_menu = true, g_cursor[0] = g_cursor[1] = 0;
      buttons::SetHeld("quick_inventory", true);
      xr::Pulse(wh, 0.3f, 0.04f);
      LOG_I("hud", "quick inventory held open on the wrist");
    }
  }
  if (g_menu) {
    // 8c: the game picks with its own pointer on the screen (the saved HUD picture shows it over the boxes). Opened, it
    // is pushed into the screen's top-left corner, where it stops - so where it is is known - then moved each tick to
    // the screen spot under the fingertip: the watch shows the screen piece hud.menu_x0..y1, and the pointer counts
    // hud.cursor_units_y across the screen's height (the Widescreen Fix: 480), as many per unit across.
    static int pinTicks = 0;
    if (g_cursor[0] == 0 && g_cursor[1] == 0 && pinTicks == 0) pinTicks = 3;
    if (pinTicks > 0) {
      for (int i = 0; i < 6; ++i) pointer::MouseMove(-100, -100);
      if (--pinTicks == 0) g_cursor[0] = g_cursor[1] = 1;  // At the corner (1 so it isn't pinned again).
    } else {
      double u = 0, v = 0;
      if (FingerOnWatch(kInventory, u, v)) {
        const double x0 = cfg->GetFloat("hud.menu_x0", 0.37), y0 = cfg->GetFloat("hud.menu_y0", 0.80), x1 = cfg->GetFloat("hud.menu_x1", 0.675),
                     y1 = cfg->GetFloat("hud.menu_y1", 0.968);
        const double unitsY = cfg->GetFloat("hud.cursor_units_y", 480), unitsX = unitsY * cfg->GetFloat("hud.screen_aspect", 1.779);
        const int tx = static_cast<int>(std::lround((x0 + std::clamp(u, 0.0, 1.0) * (x1 - x0)) * unitsX));
        const int ty = static_cast<int>(std::lround((y0 + std::clamp(v, 0.0, 1.0) * (y1 - y0)) * unitsY));
        const int dx = std::clamp(tx - g_cursor[0], -80, 80), dy = std::clamp(ty - g_cursor[1], -80, 80);
        if (dx || dy) pointer::MouseMove(dx, dy), g_cursor[0] += dx, g_cursor[1] += dy;
      }
    }
    if (trigPressed) xr::Pulse(pick, 0.6f, 0.08f), CloseMenu(true);
  }
  g_mode = g_menu ? kInventory : kMeters;
}

bool Get(View& out) {
  if (!mod::Cfg()->GetBool("hud.wrist", true) || camera::OpticView() || !WatchPose(out.orientation, out.position)) return false;
  out.mode = CurrentMode();
  out.width = Width(out.mode);
  out.highlight = g_highlight;
  return true;
}

// 8g (user: "On the right wrist add something that accurately displaces health"): the game's own health bar (cut from its
// HUD like the meters), on the back of the right wrist: read with the forearm across you, like the watch.
namespace {
// 8h (user: "Make it so I can adjust the health bar like I can the other HUD on the left arm"): gripped with the left hand
// (within hud.drag_reach_cm), the bar is held rigidly in that hand - moved and turned - and where it's let go is saved
// (hud.health_*_cm and hud.health_rot_*, in the right grip's frame).
struct Placement {
  Vec3 off{0, 0, 0};
  Quat rot{0, 0, 0, 1};
};
std::mutex g_healthMutex;
bool g_healthDragging = false;
Placement g_healthDrag, g_healthSaved;
DWORD g_healthSavedAt = 0;
// 9a: on its chosen wrist (the right one's facing: right +Z, up -Y, out of the back of the hand +X; the left one's mirror).
const Quat& HealthFacing() { return FacingFor(HealthHand()); }
bool HealthDragging() { return g_healthDragging; }
Placement HealthPlacement0(const Quat& q, const Vec3& t, const xr::HeadPose& r) {  // A pose (tracking space) against the right grip.
  Placement p;
  p.off = xrmath::Rotate(xrmath::Conjugate(r.orientation), xrmath::Sub(t, r.position));
  p.rot = xrmath::Mul(xrmath::Conjugate(xrmath::Mul(r.orientation, HealthFacing())), q);
  return p;
}
Placement HealthPlacement() {
  std::lock_guard lock(g_healthMutex);
  if (g_healthDragging) return g_healthDrag;
  if (g_healthSavedAt && GetTickCount() - g_healthSavedAt < 1500) return g_healthSaved;
  auto cfg = mod::Cfg();
  Placement p;
  p.off = {cfg->GetFloat("hud.health_out_cm", 4.0) / 100, cfg->GetFloat("hud.health_up_cm", 0.0) / 100, cfg->GetFloat("hud.health_back_cm", 9.0) / 100};
  Quat r{cfg->GetFloat("hud.health_rot_x", 0.0), cfg->GetFloat("hud.health_rot_y", 0.0), cfg->GetFloat("hud.health_rot_z", 0.0), cfg->GetFloat("hud.health_rot_w", 1.0)};
  const double n = std::sqrt(r.x * r.x + r.y * r.y + r.z * r.z + r.w * r.w);
  if (n > 1e-6) p.rot = {r.x / n, r.y / n, r.z / n, r.w / n};
  return p;
}
bool HealthPose(Quat& q, Vec3& t) {
  const xr::HeadPose& g = xr::Hand(HealthHand()).grip;
  if (!g.valid) return false;
  const Placement p = HealthPlacement();
  q = xrmath::Mul(g.orientation, xrmath::Mul(HealthFacing(), p.rot));
  const Vec3 o = xrmath::Rotate(g.orientation, p.off);
  t = {g.position.x + o.x, g.position.y + o.y, g.position.z + o.z};
  return true;
}
void HealthDragTick(bool grip, bool gripWas) {
  auto cfg = mod::Cfg();
  // 9a: "l" is the hand that moves it, "r" the one wearing it (left and right unless it was put on the left wrist).
  const int wearing = HealthHand();
  const xr::HeadPose& l = xr::Hand(Other(wearing)).grip;
  const xr::HeadPose& r = xr::Hand(wearing).grip;
  static Quat inHandQ{0, 0, 0, 1};
  static Vec3 inHandT{0, 0, 0};
  if (grip && !gripWas && !g_healthDragging && !g_dragging && l.valid && r.valid && weapons::Held(Other(wearing)) == weapons::kNone &&
      cfg->GetBool("hud.health_wrist", true)) {
    Quat q;
    Vec3 t;
    if (HealthPose(q, t) && xrmath::Length(xrmath::Sub(l.position, t)) < cfg->GetFloat("hud.drag_reach_cm", 7.0) / 100) {
      inHandQ = xrmath::Mul(xrmath::Conjugate(l.orientation), q);
      inHandT = xrmath::Rotate(xrmath::Conjugate(l.orientation), xrmath::Sub(t, l.position));
      std::lock_guard lock(g_healthMutex);
      g_healthDrag = HealthPlacement0(q, t, r);
      g_healthDragging = true;
      xr::Pulse(Other(HealthHand()), 0.4f, 0.05f);
      LOG_I("hud", "health bar picked up to move and turn it");
    }
  }
  if (g_healthDragging && grip && l.valid && r.valid) {
    const Quat q = xrmath::Mul(l.orientation, inHandQ);
    const Vec3 o = xrmath::Rotate(l.orientation, inHandT);
    std::lock_guard lock(g_healthMutex);
    g_healthDrag = HealthPlacement0(q, {l.position.x + o.x, l.position.y + o.y, l.position.z + o.z}, r);
  }
  if (g_healthDragging && !grip) {
    Placement p;
    {
      std::lock_guard lock(g_healthMutex);
      p = g_healthDrag, g_healthDragging = false, g_healthSaved = p, g_healthSavedAt = GetTickCount();
    }
    auto put = [](const char* key, double v, const char* fmt) {
      char buf[32];
      snprintf(buf, sizeof buf, fmt, v);
      debugmenu::SetUserSetting(key, buf);
    };
    put("hud.health_out_cm", p.off.x * 100, "%.2f"), put("hud.health_up_cm", p.off.y * 100, "%.2f"), put("hud.health_back_cm", p.off.z * 100, "%.2f");
    put("hud.health_rot_x", p.rot.x, "%.5f"), put("hud.health_rot_y", p.rot.y, "%.5f"), put("hud.health_rot_z", p.rot.z, "%.5f"), put("hud.health_rot_w", p.rot.w, "%.5f");
    xr::Pulse(Other(HealthHand()), 0.6f, 0.08f);
    LOG_I("hud", "health bar moved and saved: (%.1f, %.1f, %.1f) cm", p.off.x * 100, p.off.y * 100, p.off.z * 100);
  }
}

}  // namespace

bool GetHealth(View& out) {
  auto cfg = mod::Cfg();
  if (!cfg->GetBool("hud.wrist", true) || !cfg->GetBool("hud.health_wrist", true) || camera::OpticView() || !HealthPose(out.orientation, out.position)) return false;
  out.width = cfg->GetFloat("hud.health_width_cm", 9.0) / 100;
  out.mode = kMeters, out.highlight = -1;
  return true;
}

}  // namespace scctvr::wrist

namespace scctvr::wrist {
bool PromptText(std::string& out) {
  std::lock_guard lock(g_promptMutex);
  out = g_promptText;
  return !out.empty();
}
}  // namespace scctvr::wrist
