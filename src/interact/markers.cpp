// Stage 5: interaction markers (user request: the user's logo "around interactable objects that aren't
// doors ... to make them more spottable in VR"). v2 (PLAYTEST-5c: "a marker for every object", and one
// "stayed around too long after the item was gone"): the markers come from the game's own list of
// interactions in reach (PlayerController.IManager.Interactions), so they appear about a Sam-height
// away and vanish the moment an item is taken; capped at ui.marker_range_m from the head. Guards you can
// grab (ENpcZoneInteraction) get one too (user, 2026-10-28). Doors, exits and co-op are left out.
#include "interact/markers.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

#include "core/mod.h"
#include "core/ue_reflect.h"
#include "comfort/comfort.h"
#include "diagnostics/log.h"
#include "interact/grab_takedown.h"
#include "interact/touch.h"
#include "interact/throwing.h"
#include "ui/action_wheel.h"
#include "input/xr_session.h"

namespace scctvr::camera {
bool WorldToTracking(const xrmath::Vec3& world, xrmath::Vec3& xrPos);
bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world);
}

namespace scctvr::markers {
namespace {

int g_offLocation = -2, g_offIManager = -1, g_offInteractions = -1;
DWORD g_proMoveAt = 0;  // The game last offered a pipe takedown (EProMoveInteraction).

// The guard a pipe takedown would land on (PLAYTEST-5q: the takedown interaction's Owner is the player's controller, so
// its marker sat on Sam): the nearest other character below Sam within reach (2.5 m sideways, 4 m in all), from the
// level's controller list (LevelInfo.ControllerList -> Controller.nextController -> Pawn). Zero if none.
uintptr_t TakedownGuard(uintptr_t controller) {
  static int offLevel = -2, offList = -1, offNext = -1, offPawn = -1;
  if (offLevel == -2) {
    offLevel = ue::OffsetOf("Actor", "Level");
    offList = ue::OffsetOf("LevelInfo", "ControllerList");
    offNext = ue::OffsetOf("Controller", "nextController");
    offPawn = ue::OffsetOf("Controller", "Pawn");
  }
  if (offLevel < 0 || offList < 0 || offNext < 0 || offPawn < 0) return 0;
  const uintptr_t sam = ue::Read<uintptr_t>(controller + offPawn);
  const uintptr_t level = ue::Read<uintptr_t>(controller + offLevel);
  if (!sam || !level) return 0;
  const double sx = ue::Read<float>(sam + g_offLocation), sy = ue::Read<float>(sam + g_offLocation + 4), sz = ue::Read<float>(sam + g_offLocation + 8);
  uintptr_t best = 0;
  double bestD = 400;
  uintptr_t c = ue::Read<uintptr_t>(level + offList);
  for (int n = 0; c && n < 128; ++n, c = ue::Read<uintptr_t>(c + offNext)) {
    const uintptr_t p = c == controller ? 0 : ue::Read<uintptr_t>(c + offPawn);
    if (!p || takedown::GuardDown(p)) continue;  // 7x: no takedown marker on a guard already down.
    const double dx = ue::Read<float>(p + g_offLocation) - sx, dy = ue::Read<float>(p + g_offLocation + 4) - sy,
                 dz = ue::Read<float>(p + g_offLocation + 8) - sz;
    const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (dz < -40 && std::hypot(dx, dy) < 250 && d < bestD) bestD = d, best = p;
  }
  return best;
}

// 7x (user: the grab logo showed on the guard Sam held, and on knocked-out or dead guards): the guard an NPC interaction
// belongs to - its Owner if that's a character in the level's controller list, else the character nearest the
// interaction (within 1 m). Zero if none.
uintptr_t InteractionGuard(uintptr_t controller, uintptr_t interaction, const xrmath::Vec3& at) {
  static int offOwner = -2, offLevel = -1, offList = -1, offNext = -1, offPawn = -1;
  if (offOwner == -2) {
    offOwner = ue::OffsetOf("Actor", "Owner"), offLevel = ue::OffsetOf("Actor", "Level");
    offList = ue::OffsetOf("LevelInfo", "ControllerList"), offNext = ue::OffsetOf("Controller", "nextController");
    offPawn = ue::OffsetOf("Controller", "Pawn");
  }
  if (offLevel < 0 || offList < 0 || offNext < 0 || offPawn < 0) return 0;
  const uintptr_t owner = offOwner >= 0 ? ue::Read<uintptr_t>(interaction + offOwner) : 0;
  // 8p (user: "walking past a guard with the lunge icon it gave the lunge icon to a guard already killed"): a dead guard has
  // no controller, so his interaction was matched to the live guard walking by within 2 m. Its own guard (its owner)
  // comes first, standing or not (the caller leaves a downed one unmarked).
  if (owner && ue::IsLive(owner) && owner != ue::Read<uintptr_t>(controller + offPawn) &&
      ue::ObjName(ue::ObjClass(owner)).find("Controller") == std::string::npos) {  // (A pawn, not its AI.)
    const double dx = ue::Read<float>(owner + g_offLocation) - at.x, dy = ue::Read<float>(owner + g_offLocation + 4) - at.y,
                 dz = ue::Read<float>(owner + g_offLocation + 8) - at.z;
    if (dx * dx + dy * dy + dz * dz < 300.0 * 300.0) return owner;
  }
  const uintptr_t level = ue::Read<uintptr_t>(controller + offLevel);
  if (!level) return 0;
  uintptr_t best = 0;
  double bestD = 200;  // 8k: 2 m (a ragdoll's interaction can be off his Location).
  uintptr_t c = ue::Read<uintptr_t>(level + offList);
  for (int n = 0; c && n < 128; ++n, c = ue::Read<uintptr_t>(c + offNext)) {
    const uintptr_t p = c == controller ? 0 : ue::Read<uintptr_t>(c + offPawn);
    if (!p) continue;
    if (p == owner) return p;
    const double dx = ue::Read<float>(p + g_offLocation) - at.x, dy = ue::Read<float>(p + g_offLocation + 4) - at.y,
                 dz = ue::Read<float>(p + g_offLocation + 8) - at.z;
    const double d = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (d < bestD) bestD = d, best = p;
  }
  return best;
}

// 7x: Sam holds a guard (the game still lists that guard's interaction then).
bool HoldingGuard(uintptr_t controller) {
  const std::string& st = comfort::LiveState(controller);
  return st == "s_Grab" || st == "s_GrabTargeting";
}

bool IsMarkedClass(const std::string& c) {
  return c != "EDoorInteraction" && c != "EShetlandDoorInteraction" &&
         c != "EExitInteraction" && c.rfind("ECoop", 0) != 0;
}

}  // namespace

void OnPlayerTick(uintptr_t controller) {
  auto cfg = mod::Cfg();
  if (!cfg->Feature("stage5.markers") || !cfg->GetBool("ui.interaction_markers", true)) {
    xr::SetMarkers({});
    return;
  }
  if (g_offLocation == -2) {
    g_offLocation = ue::OffsetOf("Actor", "Location");
    g_offIManager = ue::OffsetOf("PlayerController", "IManager");
    g_offInteractions = ue::OffsetOf("EInteractionManager", "Interactions");
  }
  if (g_offLocation < 0 || g_offIManager < 0 || g_offInteractions < 0) return;
  std::vector<std::pair<double, xr::Marker>> nearby;  // 7h: guards (grab) get the hands logo.
  const uintptr_t mgr = ue::Read<uintptr_t>(controller + g_offIManager);
  const uintptr_t data = mgr ? ue::Read<uintptr_t>(mgr + g_offInteractions) : 0;
  const int32_t num = mgr ? ue::Read<int32_t>(mgr + g_offInteractions + 4) : 0;
  xrmath::Vec3 head;
  const double range = cfg->GetFloat("ui.marker_range_m", 2.0) * 100.0;
  const bool holding = HoldingGuard(controller);  // 7x: no guard markers while holding one.
  // 9c (user's clip: "when holding a gun the interactable icon just doesn't appear for things"): aiming, the game lists no
  // interactions at all - the level's own interactable things near the head are marked then (what a free hand's grip can
  // reach for: the gun's lowered for it, or a loose thing taken straight into the hand).
  std::vector<uintptr_t> cands;
  const bool aiming = comfort::LiveState(controller).find("Targeting") != std::string::npos;
  static const int offPawn = ue::OffsetOf("Controller", "Pawn");
  const uintptr_t sam = offPawn >= 0 ? ue::Read<uintptr_t>(controller + offPawn) : 0;
  const double samZ = sam ? ue::Read<float>(sam + g_offLocation + 8) : -1e9;
  if (data && num > 0 && num <= 64)
    for (int i = 0; i < num; ++i) cands.push_back(ue::Read<uintptr_t>(data + i * 4));
  else if (aiming && cfg->GetBool("ui.markers_while_aiming", true))
    for (const uintptr_t a : touch::LevelInteractionsNow())
      if (touch::OfferableWhileAiming(a)) cands.push_back(a);
  if (!cands.empty() && xr::Head().valid && camera::TrackingToWorld(xr::Head().position, head)) {
    for (const uintptr_t a : cands) {
      if (!a) continue;
      const std::string cls = ue::ObjName(ue::ObjClass(a));
      if (!IsMarkedClass(cls)) continue;
      if (cls.find("Slash") != std::string::npos && actionwheel::TarpArmed()) continue;  // 9c: the cut circle is up instead.
      if (throwing::HeldByHand(a)) continue;  // 9d: no marker on a thing a hand holds.
      // Guards and takedowns (EProMoveInteraction: from a pipe onto a guard below, PLAYTEST-5k) are marked at any
      // distance: the game only offers them when they can be done, and from a pipe the guard is over 2 m away.
      const bool anyRange = cls.find("Npc") != std::string::npos || cls == "EProMoveInteraction";
      if (cls == "EProMoveInteraction") {  // 5q: marked on the guard below (after the loop), not on Sam's controller.
        g_proMoveAt = GetTickCount();
        continue;
      }
      xrmath::Vec3 w{ue::Read<float>(a + g_offLocation), ue::Read<float>(a + g_offLocation + 4),
                     ue::Read<float>(a + g_offLocation + 8)};
      const bool npc = cls.find("Npc") != std::string::npos;
      // 9e (user: "some interactable logos are too low and should be higher" - a vent grate, a pump's control panel): the
      // interaction sits at the foot of the thing it works. Anything but a pickup or a guard is marked no lower than Sam's
      // middle (his Location) + ui.marker_min_above_sam_cm.
      const bool pickup = cls.find("Pickup") != std::string::npos || cls.find("MedKit") != std::string::npos || cls.find("Ammo") != std::string::npos;
      if (!npc && !pickup && samZ > -1e8) w.z = std::max(w.z, samZ + cfg->GetFloat("ui.marker_min_above_sam_cm", 0.0));
      if (npc && holding) continue;
      if (npc) {  // 7x: a knocked-out or dead guard can still be carried, but isn't marked as one to grab.
        // 8k (user: "a guard body having the lunge icon when down"): unmarked unless it's a standing guard's - a downed one's
        // interaction (a carry) may not be found as his at all, and was marked then.
        const uintptr_t guard = InteractionGuard(controller, a, w);
        if (!guard || takedown::GuardDown(guard)) {
          static uintptr_t logged = 0;
          if (a != logged) logged = a, LOG_I("marker", "%s (%s): no marker - %s", ue::ObjName(a).c_str(), cls.c_str(), guard ? "its guard is down" : "no standing guard of its found");
          continue;
        }
      }
      const double d = std::sqrt((w.x - head.x) * (w.x - head.x) + (w.y - head.y) * (w.y - head.y) + (w.z - head.z) * (w.z - head.z));
      if (d <= range || anyRange) nearby.push_back({d, {w, cls.find("Npc") != std::string::npos}});
    }
  }
  // The game offers the pipe takedown only in moments; the guard keeps his marker for a second after each (5q).
  if (!holding && g_proMoveAt && GetTickCount() - g_proMoveAt < 1000) {
    if (const uintptr_t guard = TakedownGuard(controller)) {
      const xrmath::Vec3 w{ue::Read<float>(guard + g_offLocation), ue::Read<float>(guard + g_offLocation + 4),
                           ue::Read<float>(guard + g_offLocation + 8) + 60};
      nearby.push_back({0.0, {w, true}});  // First: it's the one that matters on the pipe.
      static uintptr_t logged = 0;
      if (guard != logged) logged = guard, LOG_I("marker", "pipe takedown: marking %s", ue::ObjName(guard).c_str());
    }
  }
  std::sort(nearby.begin(), nearby.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<xr::Marker> out;
  // 2026-12-08 (user's clip: "computers have 2 interaction markers"; the log: a computer's EComputerInteraction and the
  // ETriggerInteraction beside it, its switch, both listed): one thing worked from one place gets one marker - a marker
  // within ui.marker_merge_cm of a nearer one is left out (guards' markers are never merged).
  const double merge = cfg->GetFloat("ui.marker_merge_cm", 60.0);
  std::vector<xrmath::Vec3> kept;
  for (const auto& [d, m] : nearby) {
    if (!m.grab && std::any_of(kept.begin(), kept.end(), [&](const xrmath::Vec3& k) {
          return (k.x - m.pos.x) * (k.x - m.pos.x) + (k.y - m.pos.y) * (k.y - m.pos.y) + (k.z - m.pos.z) * (k.z - m.pos.z) < merge * merge;
        }))
      continue;
    xrmath::Vec3 t;
    if (out.size() < 8 && camera::WorldToTracking(m.pos, t)) out.push_back({t, m.grab}), kept.push_back(m.pos);
  }
  xr::SetMarkers(out);
}

void Clear() { xr::SetMarkers({}); }

}  // namespace scctvr::markers
