#include "interact/touch.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "comfort/comfort.h"
#include "core/mod.h"
#include "core/ue_reflect.h"
#include "core/xr_math.h"
#include "diagnostics/log.h"
#include "gestures/gestures.h"
#include "input/buttons.h"
#include "interact/bodies.h"
#include "interact/doors.h"
#include "input/xr_session.h"
#include "weapons/weapons.h"
#include "interact/throwing.h"
#include "interact/grab_takedown.h"
#include "ui/action_wheel.h"

namespace scctvr::camera {
bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world);
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);
}

namespace scctvr::touch {
// 7q (user: "takedowns from pipes became broken"): the last lunge from a pipe - the hands then drive no movement for a
// moment (with 7l the thrust itself slid Sam along the pipe), and the state 1 s later is logged.
DWORD g_lungeAt = 0;
std::string g_lungeState;
namespace {

int g_offIManager = -2, g_offInteractions = -1, g_offSelected = -1, g_offLocation = -1;
std::vector<std::pair<uintptr_t, DWORD>> g_seen;  // 8d: interactions seen lately (object, when).
bool g_gripWas[2] = {false, false};
bool g_holding[2] = {false, false};
int g_pendingTaps = 0;     // 9b: uses of the reached-for item since the gun went down (the game may miss one).
DWORD g_lastTapAt = 0;

// 9b (user's clip: the off hand at a generator, the pistol drawn before it came in reach - "I'm not able to interact with
// objects if I'm holding a gun in one hand"): aiming, the game lists no interactions, and only the ones it had listed
// before the gun came up were remembered (g_seen) - none there. So the level's own interaction objects are looked
// through too: the classes named ...Interaction (once a level: the object count changes), their live objects near the
// hand found when a free hand grips while aiming. Guards, doors (their own handles), exits and co-op ones are left out.
std::vector<uintptr_t> g_interactionClasses;
int g_classesAtCount = -1;
void EnsureInteractionClasses() {
  const int n = ue::ObjectCount();
  if (std::abs(n - g_classesAtCount) > 500) {
    g_interactionClasses.clear(), g_classesAtCount = n;
    // 2026-12-08 (performance): "is it a class?" by the class's name-table slot (a number) first, its text only then.
    const std::vector<int32_t> classWord = ue::NameIndices("Class");
    for (int i = 0; i < n; ++i) {
      const uintptr_t o = ue::ObjectAt(i);
      if (!o || std::find(classWord.begin(), classWord.end(), ue::ObjNameIndex(ue::ObjClass(o))) == classWord.end()) continue;
      if (ue::ObjName(ue::ObjClass(o)) != "Class") continue;
      const std::string c = ue::ObjName(o);
      if (c.size() < 12 || c.compare(c.size() - 11, 11, "Interaction") != 0 || c == "EInteractObject") continue;
      if (c.find("Npc") != std::string::npos || c.find("Door") != std::string::npos || c.find("Exit") != std::string::npos ||
          c.rfind("ECoop", 0) == 0 || c.find("ProMove") != std::string::npos)
        continue;
      g_interactionClasses.push_back(o);
    }
    LOG_I("touch", "%zu kinds of interaction in this level (looked through while aiming)", g_interactionClasses.size());
  }
}
// 9c: the level's interaction objects of those kinds, placed in it - one pass over the object list, kept 0.5 s (the
// grip's search and the aiming markers both use it).
const std::vector<uintptr_t>& LevelInteractions() {
  static std::vector<uintptr_t> found;
  static DWORD at = 0;
  if (at && GetTickCount() - at < 500) return found;
  at = GetTickCount();
  EnsureInteractionClasses();
  found.clear();
  for (int i = 0, n = ue::ObjectCount(); i < n; ++i) {
    const uintptr_t o = ue::ObjectAt(i);
    if (!o) continue;
    const uintptr_t cls = ue::ObjClass(o);
    if (std::find(g_interactionClasses.begin(), g_interactionClasses.end(), cls) == g_interactionClasses.end()) continue;
    const double x = ue::Read<float>(o + g_offLocation), y = ue::Read<float>(o + g_offLocation + 4), z = ue::Read<float>(o + g_offLocation + 8);
    if (x == 0 && y == 0 && z == 0) continue;  // Not placed in the level.
    found.push_back(o);
  }
  return found;
}
uintptr_t NearestLevelInteraction(const xrmath::Vec3& hand, double reach, double& dist) {
  uintptr_t best = 0;
  dist = reach;
  for (const uintptr_t o : LevelInteractions()) {
    if (!ue::IsLive(o) || bodies::IsBodyPickup(o) || throwing::HeldByHand(o)) continue;  // 9d: not a thing a hand holds.
    const double x = ue::Read<float>(o + g_offLocation), y = ue::Read<float>(o + g_offLocation + 4), z = ue::Read<float>(o + g_offLocation + 8);
    const double d = std::sqrt((x - hand.x) * (x - hand.x) + (y - hand.y) * (y - hand.y) + (z - hand.z) * (z - hand.z));
    if (d < dist) dist = d, best = o;
  }
  return best;
}

// 9c (user: "when holding a knife the opposite hand has an interact option behind a guard to grab them without lunging.
// Get rid of that"; the log: "left hand: ENpcZoneInteraction20" then "left hand locked on: guard"): a guard's interaction
// whose guard (its Owner) is up and about. A downed one's (carrying a body) is still the grip's.
bool StandingGuard(uintptr_t interaction) {
  if (ue::ObjName(ue::ObjClass(interaction)).find("Npc") == std::string::npos) return false;
  static const int offOwner = ue::OffsetOf("Actor", "Owner");
  const uintptr_t owner = offOwner >= 0 ? ue::Read<uintptr_t>(interaction + offOwner) : 0;
  return !owner || !takedown::GuardDown(owner);
}

// 9c (user: "when holding guns it still takes 2 grip presses to interact with objects. One plays a sound and the second
// actually lets you interact"; the log at a candle: the first Interaction 0.7 s after the aim dropped did nothing, the
// next 0.7 s later took it): with the gun still the game's weapon its first Interaction only puts the gun away (the
// sound). So the next try comes as soon as the game has let go of the gun (EPlayerController.ActiveGun empty for
// input.touch_after_holster_ms), not a fixed 0.7 s later (still at 0.7 s if that's never seen).
bool RetryNow(uintptr_t controller) {
  static DWORD gunGoneAt = 0;
  const DWORD now = GetTickCount();
  if (weapons::GameGunOut(controller)) gunGoneAt = 0;
  else if (!gunGoneAt) gunGoneAt = now;
  const DWORD sinceTap = now - g_lastTapAt;
  const DWORD settle = static_cast<DWORD>(mod::Cfg()->GetFloat("input.touch_after_holster_ms", 200));
  return sinceTap >= 700 || (sinceTap >= 150 && gunGoneAt && now - gunGoneAt >= settle);
}

bool Resolve() {
  if (g_offIManager == -2) {
    g_offIManager = ue::OffsetOf("PlayerController", "IManager");
    g_offInteractions = ue::OffsetOf("EInteractionManager", "Interactions");
    g_offSelected = ue::OffsetOf("EInteractionManager", "SelectedInteractions");
    g_offLocation = ue::OffsetOf("Actor", "Location");
    LOG_I("touch", "IManager +0x%X, Interactions +0x%X, SelectedInteractions +0x%X", g_offIManager, g_offInteractions,
          g_offSelected);
  }
  return g_offIManager >= 0 && g_offInteractions >= 0 && g_offSelected >= 0 && g_offLocation >= 0;
}

// Two-hand thrust (user, 2026-10-28): both hands shoved forward grabs a guard if the game offers the
// grab now (an ENpcZoneInteraction in reach, the same one the marker shows).
void TwoHandGrab(uintptr_t controller) {
  static gestures::ThrustDetector detector;
  const xr::HeadPose& head = xr::Head();
  const xr::HeadPose& l = xr::Hand(input::kLeft).grip;
  const xr::HeadPose& r = xr::Hand(input::kRight).grip;
  if (!head.valid || !l.valid || !r.valid || !mod::Cfg()->GetBool("input.thrust_grab", true)) return;
  static LARGE_INTEGER freq{};
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  const xrmath::Vec3 rel[2] = {gestures::HeadRelative(head.orientation, head.position, l.position),
                               gestures::HeadRelative(head.orientation, head.position, r.position)};
  const double t = double(now.QuadPart) / freq.QuadPart;
  const bool thrust = detector.Update(rel, t);
  // PLAYTEST-5j ("grabbing people while on the pole when normally allowed isn't working"): hanging from a pipe (or
  // legs up) you lunge DOWN at a guard, not forward. There, both hands moving outward from the head faster than
  // 1 m/s in the same tick count as the lunge (1.5 s apart).
  bool lunge = false;
  {
    static xrmath::Vec3 last[2] = {};
    static double lastT = 0, cooldownUntil = 0;
    const std::string& st = comfort::LiveState(controller);
    const bool hanging = st == "s_HandOverHand" || st == "s_HandOverHandFeetUp";
    const double dt = t - lastT;
    if (hanging && lastT > 0 && dt > 0 && dt < 0.1 && t > cooldownUntil) {
      bool both = true;
      for (int k = 0; k < 2; ++k) {
        const xrmath::Vec3 v = xrmath::Scale(xrmath::Sub(rel[k], last[k]), 1.0 / dt);
        const double out = xrmath::Dot(v, xrmath::Normalize(rel[k]));  // Speed away from the head.
        both = both && out > 1.0 && xrmath::Length(rel[k]) > 0.25;
      }
      if (both) lunge = true, cooldownUntil = t + 1.5;
    }
    last[0] = rel[0], last[1] = rel[1], lastT = t;
  }
  // PLAYTEST-5q ("now I couldn't do any takedown from the pipe"): the game offers the takedown only in moments (a thrust
  // logged it offered, the lunge 17 ms later found nothing). Hanging, the last offer counts for 0.6 s, and a two-hand
  // thrust counts as a lunge too.
  static DWORD offeredAt = 0;
  const std::string& hangState = comfort::LiveState(controller);
  const bool hangingNow = hangState == "s_HandOverHand" || hangState == "s_HandOverHandFeetUp";
  if (hangingNow) {
    const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
    const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_offInteractions) : 0;
    const int32_t num = mgr ? ue::Read<int32_t>(mgr + g_offInteractions + 4) : 0;
    if (data && num > 0 && num <= 64) offeredAt = GetTickCount();
    if (thrust) lunge = true;
  }
  if (!thrust && !lunge) return;
  if (lunge) {  // Whatever the game offers there (a takedown from the pipe): prefer an NPC interaction.
    const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
    const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_offInteractions) : 0;
    const int32_t num = mgr ? ue::Read<int32_t>(mgr + g_offInteractions + 4) : 0;
    std::string offered;
    int npc = -1;
    for (int i = 0; data && i < num && i < 64; ++i) {
      const std::string cls = ue::ObjName(ue::ObjClass(ue::Read<uintptr_t>(data + i * 4)));
      offered += " " + cls;
      if (npc < 0 && cls.find("Npc") != std::string::npos) npc = i;
    }
    if (num <= 0 && (!offeredAt || GetTickCount() - offeredAt > 600)) {
      LOG_I("touch", "lunge from the pipe, but the game offers nothing here");
      return;
    }
    if (npc >= 0) *reinterpret_cast<int32_t*>(mgr + g_offSelected) = npc;
    buttons::Tap("interact");
    xr::Pulse(input::kLeft, 0.7f, 0.08f);
    xr::Pulse(input::kRight, 0.7f, 0.08f);
    LOG_I("touch", "lunge from the pipe: interact (offered:%s)", offered.c_str());
    g_lungeAt = GetTickCount(), g_lungeState = comfort::LiveState(controller);  // 7q: Sam held still meanwhile; what came of it logged.
    return;
  }
  const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
  const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_offInteractions) : 0;
  const int32_t num = mgr ? ue::Read<int32_t>(mgr + g_offInteractions + 4) : 0;
  for (int i = 0; data && i < num && i < 64; ++i) {
    const uintptr_t obj = ue::Read<uintptr_t>(data + i * 4);
    // Any NPC interaction (ENpcZoneInteraction on the ground; hanging from a pipe it may differ, PLAYTEST-5f).
    if (!obj || ue::ObjName(ue::ObjClass(obj)).find("Npc") == std::string::npos || bodies::IsBodyPickup(obj)) continue;
    *reinterpret_cast<int32_t*>(mgr + g_offSelected) = i;
    buttons::Tap("interact");
    xr::Pulse(input::kLeft, 0.7f, 0.08f);
    xr::Pulse(input::kRight, 0.7f, 0.08f);
    LOG_I("touch", "two-hand thrust: grabbing (%s)", ue::ObjName(obj).c_str());
    return;
  }
  std::string offered;  // Recon: what the game offers instead (e.g. a takedown from a pipe).
  for (int i = 0; data && i < num && i < 64; ++i) offered += " " + ue::ObjName(ue::ObjClass(ue::Read<uintptr_t>(data + i * 4)));
  LOG_I("touch", "two-hand thrust, but no guard in reach to grab (offered:%s)", offered.empty() ? " nothing" : offered.c_str());
}

// 9h (user: "still not being able to turn off the light in the same room. Whenever I try the door next to it gets
// activated"; the log, every time: "ETriggerInteraction12 (8 cm away, 2 of 2)" and then s_OpenDoor): the game's Interaction
// key, tapped, runs the first thing it offers - its choice was set to the switch and the door opened anyway. Its own way to
// another one is its interaction menu: Interaction held, the one wanted chosen, let go (the wrist's menu works so). So for
// anything but the first, Interaction is held for input.touch_pick_hold_ms with the game's choice kept on it every tick
// (found by what it is: the list may change order), then let go. The first is tapped as before. The hold is a long tap
// (buttons::TapFor), so the key is let go on time even if these ticks stop.
// 9h, again (user: "the light switch still isn't working"; the log: "ETriggerInteraction12 chosen ... (2 of 2): Interaction
// held 407 ms and let go", then s_OpenDoor every time): held or tapped, the game runs the FIRST thing on its list, whatever
// its choice says. So the one wanted is now moved to the front of the game's list (swapped with the first; only the order
// changes) and kept there every tick for input.touch_pick_keep_ms while Interaction is tapped. Logged: how often the game
// had put it back, and what Sam did.
struct HeldPick {
  uintptr_t what = 0, first = 0;  // The one wanted, and what was first before it.
  DWORD at = 0, keep = 0;
  unsigned putBack = 0;  // Ticks the game had it off the front again.
  std::string state;     // Sam's state when it was tapped.
} g_pick;

DWORD PickKeepMs() {
  return static_cast<DWORD>(std::clamp(static_cast<double>(mod::Cfg()->GetFloat("input.touch_pick_keep_ms", 400)), 100.0, 2000.0));
}

// Puts `what` first on the game's list (swapped with the first). Its place before, or -1 if it isn't offered.
int MoveToFront(uintptr_t controller, uintptr_t what) {
  if (!Resolve() || !what) return -1;
  const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
  const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_offInteractions) : 0;
  const int32_t num = mgr ? ue::Read<int32_t>(mgr + g_offInteractions + 4) : 0;
  if (!data || num <= 0 || num > 64) return -1;
  auto* list = reinterpret_cast<uintptr_t*>(data);
  for (int i = 0; i < num; ++i) {
    if (list[i] != what) continue;
    if (i > 0) std::swap(list[0], list[i]);
    SelectInteraction(controller, 0);
    return i;
  }
  return -1;
}

void DrivePick(uintptr_t controller) {
  if (!g_pick.what) return;
  const int was = MoveToFront(controller, g_pick.what);
  if (was > 0) ++g_pick.putBack;
  const DWORD held = GetTickCount() - g_pick.at;
  const std::string& now = comfort::LiveState(controller);
  if (was < 0 || held >= g_pick.keep || now != g_pick.state) {
    LOG_I("touch", "%s kept first on the game's list for %lu ms (it was behind %s; put back by the game %u time(s)); Sam %s -> %s",
          ue::ObjName(g_pick.what).c_str(), held, ue::ObjName(g_pick.first).c_str(), g_pick.putBack, g_pick.state.c_str(),
          now.c_str());
    g_pick = {};
  }
}

}  // namespace

void RunInteraction(uintptr_t controller, uintptr_t interaction, int index) {
  if (index <= 0 || !interaction) {  // The first one: the game's tap runs it.
    SelectInteraction(controller, std::max(index, 0));
    buttons::Tap("interact");
    return;
  }
  const uintptr_t first = InteractionAt(controller, 0);
  if (MoveToFront(controller, interaction) < 0) {  // Not offered any more: as before.
    SelectInteraction(controller, index);
    buttons::Tap("interact");
    return;
  }
  buttons::Tap("interact");
  g_pick = {interaction, first, GetTickCount(), PickKeepMs(), 0, comfort::LiveState(controller)};
}

void OnPlayerTick(uintptr_t controller, const bool grips[2], const bool skip[2]) {
  DrivePick(controller);  // 9h.
  if (g_lungeAt && !g_lungeState.empty() && GetTickCount() - g_lungeAt > 1000) {  // 7q: what the lunge led to.
    LOG_I("touch", "1 s after the lunge from the pipe: %s -> %s", g_lungeState.c_str(), comfort::LiveState(controller).c_str());
    g_lungeState.clear();
  }
  auto cfg = mod::Cfg();
  const bool enabled = cfg->Feature("stage5.touch") && cfg->GetBool("input.touch_interact", true) && Resolve();
  // 8b (user: "when holding a gun with right hand the left hand couldn't interact with interactable items"): the game
  // takes no Interaction (and lists none) while aiming. A grip of the free hand then lowers the gun (weapons) and, once
  // the game is out of its aiming state, counts as pressed again, so the nearest interaction is used as usual.
  static int pendingHand = -1;
  static DWORD pendingAt = 0;
  bool forcePress[2] = {false, false};
  static bool pendingTold = false;
  if (pendingHand >= 0) {
    // 8i: a quick grab (the grip let go before the gun was down) still counts - it waited for the grip held, so a tap
    // lowered the gun and did nothing.
    // 9b (the log: "the gun is down, its grip tried again" and then nothing, 4 times of 5 at a candle): the game lists the
    // interactions again a moment after it leaves aiming, so the grip is tried every tick until one is in reach (it's
    // used then) or 2.5 s have gone.
    // 9b (user: "a sound playing when I try and grab stuff with the opposite hand when holding a gun but I can't actually
    // interact with anything"; the log: the Interaction 10 ms after the aim dropped became the game's Reload): the game
    // is still putting the gun away then. The grip is tried once it has been down input.touch_gun_down_ms (0.7 s).
    // 9b (user: "when grabbing things with my left hand it takes two grip presses"; the log: Interaction 0.7 s after the
    // aim dropped did nothing, the second grip 2 s later picked the bottle up): once used, it's used again every 0.7 s
    // (three times at most) until the game takes it - Sam leaves walking (S_Pickup...) or the hand holds the item.
    static DWORD downSince = 0;
    const std::string& liveState = comfort::LiveState(controller);
    const bool down = liveState.find("Targeting") == std::string::npos;
    if (!down) downSince = 0;
    else if (!downSince) downSince = GetTickCount();
    const bool taken = g_pendingTaps > 0 && (liveState != "s_PlayerWalking" || throwing::Holding(pendingHand));
    if (taken || GetTickCount() - pendingAt > 4500 || (g_pendingTaps >= 3 && GetTickCount() - g_lastTapAt > 700)) {
      if (taken) LOG_I("touch", "%s hand: taken by the game (%d use%s)", pendingHand == input::kLeft ? "left" : "right", g_pendingTaps, g_pendingTaps == 1 ? "" : "s");
      else if (pendingTold) LOG_I("touch", "%s hand: nothing was taken after the gun went down", pendingHand == input::kLeft ? "left" : "right");
      pendingHand = -1;
    } else if (g_pendingTaps > 0 && (g_pendingTaps >= 3 || !RetryNow(controller))) {
      // Used: waiting to see whether the game took it.
    } else if (down && GetTickCount() - downSince >= static_cast<DWORD>(mod::Cfg()->GetFloat("input.touch_gun_down_ms", 400))) {
      forcePress[pendingHand] = true;
      if (!pendingTold) pendingTold = true, LOG_I("touch", "%s hand: the gun is away, its grip tried again", pendingHand == input::kLeft ? "left" : "right");
    }
  }
  if (pendingHand < 0) pendingTold = false, g_pendingTaps = 0;
  double handWorld[2][3] = {};
  bool have[2] = {false, false};
  for (int k = 0; k < 2; ++k) {
    const xr::HeadPose& grip = xr::Hand(k).grip;
    xrmath::Vec3 w;
    if (grip.valid && camera::TrackingToWorld(grip.position, w)) handWorld[k][0] = w.x, handWorld[k][1] = w.y, handWorld[k][2] = w.z, have[k] = true;
  }
  if (enabled) TwoHandGrab(controller);  // Both hands thrust forward: grab a guard in reach.
  // 8d: the interactions the game lists while not aiming, remembered (it lists none while aiming).
  if (enabled && comfort::LiveState(controller).find("Targeting") == std::string::npos) {
    const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
    const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_offInteractions) : 0;
    const int32_t num = data ? ue::Read<int32_t>(mgr + g_offInteractions + 4) : 0;
    for (int i = 0; i < num && i < 64; ++i) {
      const uintptr_t o = ue::Read<uintptr_t>(data + i * 4);
      bool found = false;
      for (auto& s : g_seen)
        if (s.first == o) s.second = GetTickCount(), found = true;
      if (!found && o) {
        if (g_seen.size() >= 64) g_seen.erase(g_seen.begin());
        g_seen.push_back({o, GetTickCount()});
      }
    }
  }
  doors::OnGrips(controller, grips);  // A door grabbed earlier: click vs hold, and the stealth drive.
  for (int k = 0; k < 2; ++k) {
    const bool pressed = (grips[k] && !g_gripWas[k]) || forcePress[k];
    g_gripWas[k] = grips[k];    if (!grips[k]) g_holding[k] = false;
    if (!enabled || !pressed || skip[k] || !have[k]) continue;
    if (doors::DoorHand(k)) {  // 9c: this hand is pushing a stealth door open (chosen on the wheel): its grip is the door's.
      g_holding[k] = true;
      continue;
    }
    const xrmath::Vec3 hand{handWorld[k][0], handWorld[k][1], handWorld[k][2]};
    const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
    const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_offInteractions) : 0;
    int32_t num = data ? ue::Read<int32_t>(mgr + g_offInteractions + 4) : 0;
    if (num < 0 || num > 64) num = 0;
    // The nearest available interaction to the hand, within reach (interaction actors sit near the
    // handle/panel/object, not exactly on it, hence a generous radius).
    const double reach = cfg->GetFloat("input.touch_reach_m", 0.7) * 100.0;
    int best = -1;
    double bestD = reach;
    // Door handles from any side or angle (PLAYTEST-5c: the game only lists a door when Sam faces it).
    const double handXyz[3] = {hand.x, hand.y, hand.z};
    double handleD = reach;
    const uintptr_t handle = doors::NearestHandle(controller, handXyz, reach, handleD);
    for (int i = 0; i < num; ++i) {
      const uintptr_t obj = ue::Read<uintptr_t>(data + i * 4);
      if (!obj || bodies::IsBodyPickup(obj)) continue;  // Dragging on: a body is dragged (bodies), not picked up (5u).
      if (StandingGuard(obj)) continue;  // 9c: a standing guard is grabbed by the lunge (both hands), not one hand's grip.
      if (throwing::HeldByHand(obj)) continue;  // 9d: a thing a hand already holds isn't picked up again by the other.
      const double x = ue::Read<float>(obj + g_offLocation), y = ue::Read<float>(obj + g_offLocation + 4),
                   z = ue::Read<float>(obj + g_offLocation + 8);
      const double d = std::sqrt((x - hand.x) * (x - hand.x) + (y - hand.y) * (y - hand.y) + (z - hand.z) * (z - hand.z));
      LOG_D("touch", "%s hand grip: %s at %.0f cm", k == input::kLeft ? "left" : "right", ue::ObjName(obj).c_str(), d);
      if (d < bestD) bestD = d, best = i;
    }
    // 9g (user's clip: "trying to use a light switch on cargo ship and it kept accidentally opening the door. Maybe make the
    // interaction have a smaller range?"; the log: the game offered only the sliding door, its interaction 37-55 cm from the
    // hand, while the hand was on the switch the game didn't offer yet): a grip right at something else (within
    // input.touch_at_hand_cm) never takes an interaction 15 cm or more further away - it does nothing instead.
    if (!forcePress[k] && (best >= 0 || handle)) {
      double atD = 0;
      const uintptr_t at = NearestLevelInteraction(hand, cfg->GetFloat("input.touch_at_hand_cm", 25.0), atD);
      const uintptr_t offered = best >= 0 ? ue::Read<uintptr_t>(data + best * 4) : 0;
      const double usedD = std::min(best >= 0 ? bestD : 1e9, handle ? handleD : 1e9);
      if (at && at != offered && at != handle && !StandingGuard(at) && atD + 15 < usedD) {
        LOG_I("touch", "%s hand is at %s (%.0f cm) - the game doesn't offer it from here; %s (%.0f cm) not used", k == input::kLeft ? "left" : "right",
              ue::ObjName(at).c_str(), atD, ue::ObjName(handle && (best < 0 || handleD < bestD) ? handle : offered).c_str(), usedD);
        continue;
      }
    }
    if (handle && (best < 0 || handleD < bestD) && doors::GripDoor(controller, handle, k)) {
      g_holding[k] = true;  // The door module decides click (swing) or hold (stealth); the grip stays ours.
      if (forcePress[k]) pendingHand = -1;
      xr::Pulse(k, 0.4f, 0.04f);
      continue;
    }
    // 8d (user: "I'm able to interact with items in the world with my knife equipped but as soon as I pull out a gun I'm
    // not able to"): aiming, the game lists no interactions at all, so the ones it listed in the last seconds before are
    // remembered; a grip near one of those lowers the gun, and the grip is tried again once the list is back.
    std::vector<std::pair<uintptr_t, DWORD>>& seen = g_seen;
    const bool aiming = comfort::LiveState(controller).find("Targeting") != std::string::npos;
    if (best < 0 && aiming && !forcePress[k] && weapons::GunInHand() && weapons::Held(k) == weapons::kNone) {
      uintptr_t nearest = 0;
      double nearestD = reach;
      for (const auto& s : seen) {
        if (GetTickCount() - s.second > 15000 || !ue::IsLive(s.first) || bodies::IsBodyPickup(s.first)) continue;
        const double x = ue::Read<float>(s.first + g_offLocation), y = ue::Read<float>(s.first + g_offLocation + 4), z = ue::Read<float>(s.first + g_offLocation + 8);
        const double d = std::sqrt((x - hand.x) * (x - hand.x) + (y - hand.y) * (y - hand.y) + (z - hand.z) * (z - hand.z));
        if (d < nearestD) nearestD = d, nearest = s.first;
      }
      if (!nearest) nearest = NearestLevelInteraction(hand, reach, nearestD);  // 9b: not listed before the gun came up.
      // 9c: a loose thing (a bottle, a can) is taken by the hand itself - the gun stays up, nothing to lower.
      if (nearest && ue::ObjName(ue::ObjClass(nearest)) == "EPickupInteraction" && throwing::TakeSecond(k, nearest)) {
        g_holding[k] = true;
        xr::Pulse(k, 0.5f, 0.05f);
        continue;
      }
      if (nearest) {
        pendingHand = k, pendingAt = GetTickCount();
        weapons::LowerFor(4000);
        g_holding[k] = true;
        LOG_I("touch", "%s hand reaches %s while aiming (%.0f cm): the gun is lowered for it", k == input::kLeft ? "left" : "right",
              ue::ObjName(nearest).c_str(), nearestD);
        continue;
      }
    }
    // 9c (user: the game's door menu - "PICK LOCK, BREAK LOCK, OPTIC CABLE" - as goggle lenses, opened by grip and chosen by
    // gliding the hand): a door the game handles itself (locked; doors the mod swings returned above) with several
    // choices offered opens the action wheel at this hand; letting go of the grip there chooses.
    {
      const std::string bestCls = best >= 0 ? ue::ObjName(ue::ObjClass(ue::Read<uintptr_t>(data + best * 4))) : std::string();
      const bool atDoor = handle != 0 || bestCls.find("Door") != std::string::npos || bestCls.find("Lock") != std::string::npos;
      if (atDoor && !aiming && !forcePress[k] && actionwheel::OpenAtDoor(controller, k, best >= 0 ? ue::Read<uintptr_t>(data + best * 4) : 0)) {
        g_holding[k] = true;
        xr::Pulse(k, 0.35f, 0.04f);
        continue;
      }
    }
    if (best < 0) continue;  // Nothing within reach: the grip keeps its own job.
    const uintptr_t chosen = ue::Read<uintptr_t>(data + best * 4);
    if (doors::GripDoor(controller, chosen, k)) {
      g_holding[k] = true;  // The door module decides click (swing) or hold (stealth); the grip stays ours.
      if (forcePress[k]) pendingHand = -1;
      xr::Pulse(k, 0.4f, 0.04f);
      continue;
    }
    // 9c: a loose thing (a bottle, a can), or a second throwable with the other hand holding one: the hand takes its object
    // itself - no walk to it, no gun lowered, the game's one hand item untouched.
    if (ue::ObjName(ue::ObjClass(chosen)) == "EPickupInteraction" && throwing::TakeSecond(k, chosen)) {
      g_holding[k] = true;
      xr::Pulse(k, 0.5f, 0.05f);
      continue;
    }
    // 8b: aiming, the game takes no Interaction: the gun comes down first, then the grip is tried again. 8c (user: "when
    // holding a gun with the right hand and the grip is pressed on the left hand it seems to be playing something from
    // sam"): only for an interaction in reach of this hand - a grip at nothing doesn't lower the gun any more.
    if (!forcePress[k] && weapons::GunInHand() && weapons::Held(k) == weapons::kNone &&
        comfort::LiveState(controller).find("Targeting") != std::string::npos) {
      pendingHand = k, pendingAt = GetTickCount();
      weapons::LowerFor(4000);
      g_holding[k] = true;
      LOG_I("touch", "%s hand reaches %s while aiming: the gun is lowered for it", k == input::kLeft ? "left" : "right", ue::ObjName(chosen).c_str());
      continue;
    }
    // 9c (user: "Make it so you have to click the interact option then it appears"): a tarp gripped brings up the knife's
    // cut circle on it instead of the game's own cut.
    if (actionwheel::ArmTarp(controller, chosen)) {
      g_holding[k] = true;
      xr::Pulse(k, 0.35f, 0.04f);
      continue;
    }
    if (forcePress[k]) ++g_pendingTaps, g_lastTapAt = GetTickCount();  // 9b: used - tried again if the game doesn't take it.
    RunInteraction(controller, chosen, best);  // 9h: the first tapped; another chosen by holding Interaction.
    if (ue::ObjName(ue::ObjClass(chosen)) == "EPickupInteraction") throwing::NotePickup(k);  // 8e: held in this hand after.
    g_holding[k] = true;
    xr::Pulse(k, 0.5f, 0.05f);
    LOG_I("touch", "%s hand: %s (%.0f cm away, %d of %d)", k == input::kLeft ? "left" : "right",
          ue::ObjName(ue::Read<uintptr_t>(data + best * 4)).c_str(), bestD, best + 1, num);
  }
}

bool Holding(int hand) { return g_holding[hand == input::kLeft ? 0 : 1]; }
bool RecentLunge(unsigned long ms) { return g_lungeAt && GetTickCount() - g_lungeAt < ms; }

}  // namespace scctvr::touch

namespace scctvr::touch {
// 8c: the game's interaction list (what its interaction menu shows), for the wrist.
int InteractionCount(uintptr_t controller) {
  if (!Resolve() || g_offIManager < 0 || g_offInteractions < 0) return 0;
  const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
  const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_offInteractions) : 0;
  const int32_t num = data ? ue::Read<int32_t>(mgr + g_offInteractions + 4) : 0;
  return num >= 0 && num <= 64 ? num : 0;
}
int SelectedInteraction(uintptr_t controller) {
  if (!Resolve() || g_offIManager < 0 || g_offSelected < 0) return -1;
  const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
  return mgr ? ue::Read<int32_t>(mgr + g_offSelected) : -1;
}
void SelectInteraction(uintptr_t controller, int index) {
  if (!Resolve() || g_offIManager < 0 || g_offSelected < 0) return;
  const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
  if (mgr && index >= -1 && index < InteractionCount(controller)) *reinterpret_cast<int32_t*>(mgr + g_offSelected) = index;  // 9c: -1 = none
}
}  // namespace scctvr::touch

namespace scctvr::touch {
// 8g: the i-th interaction the game offers now (0 if none).
uintptr_t InteractionAt(uintptr_t controller, int index) {
  if (index < 0 || index >= InteractionCount(controller)) return 0;
  const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
  const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_offInteractions) : 0;
  return data ? ue::Read<uintptr_t>(data + index * 4) : 0;
}
}  // namespace scctvr::touch

namespace scctvr::touch {
// 8h: what the game calls an interaction (EInteractObject.GetDescription, its own words - "Extract", "Open door"...),
// upper-cased for the HUD font; "" if it has none. Asked once per interaction (the game's string is left to it).
std::string InteractionText(uintptr_t interaction) {
  static uintptr_t fn = 0;
  static int ret = -2;
  if (ret == -2) {
    fn = ue::FindObject("GetDescription", "Function", "EInteractObject");
    ret = -1;
    for (int i = 0, n = ue::ObjectCount(); fn && i < n && ret < 0; ++i) {
      const uintptr_t o = ue::ObjectAt(i);
      if (o && ue::ObjOuter(o) == fn && ue::ObjName(o) == "ReturnValue") ret = ue::PropertyOffset(o);
    }
    LOG_I("touch", "interaction names: GetDescription %s (return +%d)", fn ? "found" : "MISSING", ret);
  }
  static std::vector<std::pair<uintptr_t, std::string>> cache;
  for (const auto& c : cache)
    if (c.first == interaction) return c.second;
  std::string text;
  alignas(8) uint8_t parms[128] = {};
  if (fn && ret >= 0 && ret + 12 <= static_cast<int>(sizeof parms) && ue::IsLive(interaction) && camera::CallFunction(interaction, fn, parms)) {
    uintptr_t data = 0;
    int32_t num = 0;
    memcpy(&data, parms + ret, sizeof data), memcpy(&num, parms + ret + 4, sizeof num);
    for (int i = 0; data && i < num - 1 && i < 48; ++i) {
      const uint16_t ch = ue::Read<uint16_t>(data + i * 2);
      if (!ch) break;
      text += ch < 128 ? static_cast<char>(std::toupper(ch)) : '?';
    }
  }
  if (cache.size() > 64) cache.clear();
  cache.push_back({interaction, text});
  LOG_I("touch", "%s is called \"%s\"", ue::ObjName(interaction).c_str(), text.c_str());
  return text;
}
}  // namespace scctvr::touch

namespace scctvr::touch {
// 9c: the level's interactable things (not doors, guards or exits), for the markers while aiming (the game lists none then).
std::vector<uintptr_t> LevelInteractionsNow() {
  if (!Resolve()) return {};
  return LevelInteractions();
}

bool OfferableWhileAiming(uintptr_t a) {
  if (!a || !ue::IsLive(a)) return false;
  static const int offOwner = ue::OffsetOf("Actor", "Owner");
  const uintptr_t owner = offOwner >= 0 ? ue::Read<uintptr_t>(a + offOwner) : 0;
  const std::string ownerCls = owner ? ue::ObjName(ue::ObjClass(owner)) : "";
  const char* why = nullptr;
  if (!throwing::ActorCollides(a)) why = "its collision is off";
  else if (bodies::IsBodyPickup(a)) why = "a body's";
  else if (ownerCls.find("Npc") != std::string::npos || ownerCls.find("Pawn") != std::string::npos ||
           ownerCls.find("Controller") != std::string::npos || ownerCls.find("EAI") == 0)
    why = "a guard's";
  static std::vector<uintptr_t> logged;  // Each one once (a level has a few dozen at most).
  if (std::find(logged.begin(), logged.end(), a) == logged.end()) {
    if (logged.size() > 512) logged.clear();
    logged.push_back(a);
    LOG_I("marker", "while aiming: %s (%s, owner %s) %s%s", ue::ObjName(a).c_str(), ue::ObjName(ue::ObjClass(a)).c_str(),
          owner ? ue::ObjName(owner).c_str() : "none", why ? "not marked - " : "marked", why ? why : "");
  }
  return !why;
}
}  // namespace scctvr::touch
