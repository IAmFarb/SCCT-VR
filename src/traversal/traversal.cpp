#include "traversal/traversal.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#include "comfort/comfort.h"
#include "core/mod.h"
#include "core/ue_reflect.h"
#include "core/xr_math.h"
#include "diagnostics/log.h"
#include "gestures/gestures.h"
#include "input/action_map.h"
#include "input/buttons.h"
#include "input/xr_session.h"
#include "interact/touch.h"
#include "weapons/weapons.h"

namespace scctvr::camera {
bool TrackingToWorld(const xrmath::Vec3& xrPos, xrmath::Vec3& world);
bool CallFunction(uintptr_t object, uintptr_t function, void* parms);
void SetViewTarget(double x, double y, double z, bool hasYaw, int32_t yaw);  // The view goes there now (this tick).
void FaceViewForward();  // Where the head points now becomes straight ahead.
void AddClimbMove(double x, double y, double z, bool vertical, bool all);  // 7g: the view follows the hands along a climb (8g: all axes on a ledge).
}

namespace scctvr::traversal {
namespace {

// Recon (PLAYTEST-5f, memprobe states): ladder = s_GrabbingNarrowLadder (0.8 s) -> s_NarrowLadder (8-unit
// steps, ~130 units/s; Jump lets go); pipe = s_GrabbingHandOverHand (0.8 s) -> s_HandOverHand, Jump ->
// s_HandOverHandFeetUp, Duck back down / lets go; ledge = s_GrabbingLedge -> s_Ledge -> s_HoistingAboveLedge.
int g_offPawn = -2, g_offLocation = -1, g_offRotation = -1;
int g_offGeoNormal = -1;  // Ladder mounts: the ladder's facing.
int g_offGeoTop = -1, g_offLadderZone = -1, g_offOutTop = -1, g_offBaseEye = -1;  // Ladder tops (5p).
int g_offGeoBottom = -1;  // 7l: with the top, the ends of the pipe or ledge held (free hand movement along it).

struct Climb {
  std::string state;
  DWORD enteredAt = 0;
  bool hadGrip = false;         // A hand has gripped since this climb started (letting go then drops).
  DWORD noGripSince = 0;
  DWORD dropTapAt = 0;           // 7y: the last let-go press (tried again while Sam still hangs: a turn ate one).
  int dropTries = 0;
  xrmath::Vec3 lastHand[2] = {};  // Tracking-space grip positions last tick.
  bool haveLast[2] = {false, false};
  int pullWay = 0;              // 7k pipes: the way along it pulled now (+1 / -1), and how many turns then.
  int turns = 0, pullTurns = 0;   // Sam's turns round (counted by the recon above).
  bool pipeFacing = false;      // Forward on a pipe measured against his facing (else the view); switched by a loop.
  std::string directState;      // 7l: the state whose ends were last logged (pipe / ledge, moved by the hand).
  DWORD pullSeen = 0;
  double pullFrom = 0;          // Where along the pipe Sam was when that pull started (or last made progress).
  int lead = -1;                 // 7h: the hand that pulls (the latest to grip; the other takes over when it lets go).
  double vel[3] = {0, 0, 0};    // The pulling hand's smoothed speed (units/s, the way Sam should move).
  double pullUp = 0;            // On a ledge: how far the hands pulled down (units) -> climb up.
  bool checkGrab = false;       // A pipe/ledge grab in progress: was a hand reaching for it? (checked when it ends)
  DWORD grabStart = 0;
  DWORD reachAt[2] = {0, 0};    // Last time each hand was reached up with the grip held.
  bool climbing = false;
  DWORD topSince = 0, ladderExitAt = 0;  // Ladder top: pushing up there since; climbing off since (5p).
  double ladderExitZ = 0, ladderExitTop = 0;  // 8h: where the climb-off started (logged if the game drops him instead).
  bool topMountHold = false;    // 9e: just onto the ladder from its top: no climbing off again till the stick is let go.
} g;

bool IsGrabEntry(const std::string& s) {
  return s == "s_GrabbingHandOverHand" || s == "s_GrabbingLedge" || s == "s_HandOverHand" || s == "s_Ledge";
}
bool IsHanging(const std::string& s) {
  return IsGrabEntry(s) || s == "s_HandOverHandFeetUp";
}
bool IsVertical(const std::string& s) { return s == "s_NarrowLadder" || s == "s_Pipe"; }

}  // namespace

// Animation speed-up without touching physics (PLAYTEST-5q: "speed up those animations so it feels more fluid"; the ladder
// on/off "feels like the player is being locked in place"). Recon (memprobe animhunt): Sam's SkeletalMeshInstance
// (Actor.MeshInstance) keeps its playing channels in a TArray at +0x94 (count +0x98), 0x80 bytes each, with the
// normalised play position (0..1) at +0x0C: during a hoist it rose -0.03 -> 0.87 at 0.53/s. SetAnimRate through
// ProcessEvent changed nothing (v13, v19). So each tick, every channel that advanced gets that advance again x(speed-1),
// capped at the end (1.0): the animation finishes sooner, and the game, which waits for it, moves on sooner.
static void BoostAnimation(uintptr_t pawn, double speed) {
  static int offMI = -2;
  static float last[32];
  static uintptr_t lastPawn = 0;
  static DWORD lastAt = 0;
  if (offMI == -2) offMI = ue::OffsetOf("Actor", "MeshInstance");
  const uintptr_t mi = offMI >= 0 ? ue::Read<uintptr_t>(pawn + offMI) : 0;
  const uintptr_t chans = mi ? ue::Read<uintptr_t>(mi + 0x94) : 0;
  const int32_t num = mi ? ue::Read<int32_t>(mi + 0x98) : 0;
  if (!chans || num <= 0 || num > 32) return;
  const bool fresh = pawn != lastPawn || GetTickCount() - lastAt > 200;  // A new boost: just take the positions.
  lastPawn = pawn, lastAt = GetTickCount();
  for (int c = 0; c < num; ++c) {
    float* frame = reinterpret_cast<float*>(chans + c * 0x80 + 0x0C);
    const float f = *frame;
    if (!fresh && f > last[c] && f - last[c] < 0.2f && f < 1.f) *frame = std::min(1.f, f + static_cast<float>((f - last[c]) * (speed - 1.0)));
    last[c] = *frame;
  }
}

void OnPlayerTick(uintptr_t controller, const bool gripsIn[2], float stickForward, float& addForward, float& addStrafe) {
  // 7o: a hand holding a gun (the pistol, out while hanging from a pipe) isn't holding on: it neither climbs nor pulls.
  const bool grips[2] = {gripsIn[0] && !weapons::Holding(0), gripsIn[1] && !weapons::Holding(1)};
  addForward = addStrafe = 0;
  g.climbing = false;
  auto cfg = mod::Cfg();
  if (!cfg->Feature("stage5.traversal")) return;
  if (g_offPawn == -2) {
    g_offPawn = ue::OffsetOf("Controller", "Pawn");
    g_offLocation = ue::OffsetOf("Actor", "Location");
    g_offRotation = ue::OffsetOf("Actor", "Rotation");
    g_offGeoNormal = ue::OffsetOf("EPawn", "m_geoNormal");
    g_offGeoBottom = ue::OffsetOf("EPawn", "m_geoBottomPoint");
    g_offGeoTop = ue::OffsetOf("EPawn", "m_geoTopPoint");
    g_offLadderZone = ue::OffsetOf("Pawn", "m_NarrowLadderArmsZone");
    g_offOutTop = ue::OffsetOf("EPawn", "m_NLOutTopAnimOffset");
    g_offBaseEye = ue::OffsetOf("Pawn", "BaseEyeHeight");
  }
  const uintptr_t pawn = g_offPawn >= 0 ? ue::Read<uintptr_t>(controller + g_offPawn) : 0;
  if (!pawn || g_offLocation < 0) return;
  const DWORD now = GetTickCount();
  const std::string state = comfort::LiveState(controller);

  // Reaching for a pipe or ledge: any hand with its grip held, at any height or angle (PLAYTEST-5k: "no matter what
  // angle is jumped but if your hand grips a pipe it'll trigger the pipe grab"; v12-v16 wanted the hand raised).
  const xr::HeadPose& head = xr::Head();
  for (int k = 0; k < 2; ++k)
    if (grips[k]) g.reachAt[k] = now;
  {  // Recon (PLAYTEST-5f): Sam turns round when he changes direction on walls and pipes (a ~0.6-1 s pause).
    static int32_t anchorYaw = 0;
    static DWORD anchorAt = 0;
    const int32_t yaw = ue::Read<int32_t>(pawn + g_offRotation + 4);
    const int turned = std::abs(static_cast<int16_t>(static_cast<uint16_t>(yaw - anchorYaw)));
    if (turned > 21845 && (comfort::IsWallState(state) || state == "s_HandOverHand" || state == "s_HandOverHandFeetUp")) {
      LOG_I("climb", "%s: Sam turned round (%d deg in %u ms)", state.c_str(), turned * 360 / 65536, now - anchorAt);
      ++g.turns;  // 7k: the pipe's turn-round loop is told by these.
    }
    if (turned > 21845 || now - anchorAt > 1500) anchorYaw = yaw, anchorAt = now;
  }
  if (state != g.state) {  // A new move: start fresh.
    const std::string prev = g.state;
    const bool hadGripBefore = g.hadGrip && IsHanging(prev) && IsHanging(state);
    g.state = state;
    g.enteredAt = now;
    g.hadGrip = hadGripBefore;  // Grabbing -> hanging keeps "you're holding on".
    g.noGripSince = 0;
    g.dropTries = 0;
    g.haveLast[0] = g.haveLast[1] = false;
    g.vel[0] = g.vel[1] = g.vel[2] = 0;
    g.pullUp = 0;
    // Pipes and ledges are only held on to by a hand reaching for them (user: "don't let him grab the pipe
    // unless the player reaches their hand out and presses grip"). v13's zone change didn't stop the game's own
    // grab (PLAYTEST-5h), so it's checked when the grab finishes: a hand reached up with the grip held any time
    // from 0.7 s before the grab started, else Sam lets go.
    if (IsGrabEntry(state) && !IsHanging(prev)) g.grabStart = now, g.checkGrab = cfg->GetBool("input.grab_needs_hand", true);
    if (IsGrabEntry(state) && !IsHanging(prev)) {  // PLAYTEST-5i recon: why a reach isn't seen (grip, hand height).
      std::string hands;
      for (int k = 0; k < 2; ++k) {
        const xr::HeadPose& hp = xr::Hand(k).grip;
        const xrmath::Vec3 rel = hp.valid && head.valid ? gestures::HeadRelative(head.orientation, head.position, hp.position)
                                                        : xrmath::Vec3{0, -9, 0};
        char buf[96];
        snprintf(buf, sizeof buf, " %s grip %d at %+.2f m, reached %d ms ago;", k == 0 ? "left" : "right", grips[k] ? 1 : 0,
                 rel.y, g.reachAt[k] ? static_cast<int>(now - g.reachAt[k]) : -1);
        hands += buf;
      }
      LOG_I("climb", "%s starts:%s", state.c_str(), hands.c_str());
    }
    if (state == "s_GrabbingNarrowLadder") camera::FaceViewForward();  // PLAYTEST-5h: look straight at the ladder.
    // PLAYTEST-5k ("when going on a ladder from the top ... the vision will aim towards the right, make it always
    // face the ladder at first"): once on it, Sam's aim (the controller, which the view follows) is set to his body's
    // facing (the ladder) and the view recentred again; on the ladder the aim follows the body.
    if (state == "s_NarrowLadder" && prev == "s_GrabbingNarrowLadder") {
      *reinterpret_cast<int32_t*>(controller + g_offRotation + 4) = ue::Read<int32_t>(pawn + g_offRotation + 4);
    }
    // 9e (user's clip: "problems getting off the top of ladders"; the log: got on from the top, then within ~110 ms "top of
    // the ladder: climbing off ... by the stick", back on the floor, and the game put him on the ladder again 10 ms later -
    // six times over): the stick still held forward from walking onto the ladder is "up" once on it. Got on at its top, Sam
    // doesn't climb off again (stick or hands) until the stick has been let go or he has gone down a step.
    g.topMountHold = false;
    if (state == "s_NarrowLadder" && prev == "s_GrabbingNarrowLadder" && g_offGeoTop >= 0 && g_offLadderZone >= 0 &&
        cfg->GetBool("input.ladder_top_mount_hold", true)) {
      const double top = ue::Read<float>(pawn + g_offGeoTop + 8) - ue::Read<float>(pawn + g_offLadderZone + 8);
      if (ue::Read<float>(pawn + g_offLocation + 8) >= top - 8.0) {
        g.topMountHold = true;
        LOG_I("climb", "onto the ladder at its top: no climbing off till the stick is let go (stick forward %.2f)", stickForward);
      }
    }
    if (g.ladderExitAt && state == "s_PlayerJumping")  // 8h: the game let go instead of climbing off.
      LOG_W("climb", "top of the ladder: the game dropped Sam instead of climbing off (%u ms; the climb-off started at %.1f, top %.1f)",
            now - g.ladderExitAt, g.ladderExitZ, g.ladderExitTop);
    else if (g.ladderExitAt) LOG_I("climb", "climbed off the ladder in %u ms (was ~1700 before 5p)", now - g.ladderExitAt);
    g.ladderExitAt = g.topSince = 0;
    g.pullWay = 0;  // 7k: a new move: the pull is watched afresh.
    LOG_D("climb", "state %s -> %s", prev.c_str(), state.c_str());
  }
  {  // The slow climbing animations play faster (see BoostAnimation); the game's physics and positions are its own.
    const double speed = cfg->GetFloat("comfort.climb_anim_speed", 2.0);
    double want = 1.0;
    if (state == "s_HoistingAboveLedge" || state == "s_GrabbingLedge" || state == "s_GrabbingHandOverHand") want = speed;
    else if (state == "s_GrabbingNarrowLadder") want = speed * 1.25;  // Onto a ladder (2.1 s from the top).
    else if (state == "s_NarrowLadder" && g.ladderExitAt) want = cfg->GetFloat("comfort.ladder_exit_speed", 3.0);  // Off the top.
    // PLAYTEST-5t (pipe: "when I move my hand in a direction I can't move that same hand back to move in the opposite
    // direction"): reversing on a pipe makes Sam turn round (~1 s, the hand's stroke is spent in it). While his facing
    // swings (over ~2 deg a tick) the turn plays x comfort.pipe_turn_speed.
    static int32_t lastYaw = 0;
    const int32_t yawNow = ue::Read<int32_t>(pawn + g_offRotation + 4);
    const int turning = std::abs(static_cast<int16_t>(static_cast<uint16_t>(yawNow - lastYaw)));
    lastYaw = yawNow;
    if ((state == "s_HandOverHand" || state == "s_HandOverHandFeetUp") && turning > 360)
      want = cfg->GetFloat("comfort.pipe_turn_speed", 3.0);
    if (want > 1.01) BoostAnimation(pawn, want);
  }
  if (g.checkGrab && (state == "s_HandOverHand" || state == "s_Ledge" || state == "s_HandOverHandFeetUp")) {
    g.checkGrab = false;
    const DWORD lastReach = std::max(g.reachAt[0], g.reachAt[1]);
    if (lastReach && static_cast<int32_t>(lastReach - (g.grabStart - 700)) >= 0) {
      g.hadGrip = true;
    } else {
      LOG_I("climb", "%s without a hand reaching for it: Sam lets go", state.c_str());
      buttons::Tap("crouch");  // Duck: let go.
      return;
    }
  }
  if (!IsHanging(state)) g.checkGrab = false;

  // Ladder mount (PLAYTEST-5g/5o: "immediately put me on the ladder facing it"): while the mount plays the view faces
  // the ladder (EPawn.m_geoNormal). 5g also put the view where Sam ends up (Pawn.m_locationEnd); with the eye height
  // changing on the ladder that made it jump twice ("moves you to one spot then puts you in the correct spot").
  if (state == "s_GrabbingNarrowLadder" && g_offGeoNormal >= 0) {
    const float* n = reinterpret_cast<const float*>(pawn + g_offGeoNormal);
    camera::SetViewTarget(NAN, NAN, NAN, true, xrmath::ToUnits(std::atan2(-n[1], -n[0])));
  }
  // Ladder top (PLAYTEST-5p: "there is a noticeable pause when you hit the top ... trying to play the animation of Sam
  // climbing which would be fine in 3rd person but feels awful in VR"): pushing on up (stick or hands) at the top of
  // the ladder (EPawn.m_geoTopPoint - m_NarrowLadderArmsZone.Z) starts the game's climb-off; the view goes straight to
  // where Sam will stand (EPawn.m_NLOutTopAnimOffset from him, at his standing eye), and Sam's animation is asked to
  // play 3x faster on every channel (an experiment: v13's channel 0 alone did nothing). Physics untouched.
  if (state == "s_NarrowLadder" && g_offGeoTop >= 0 && g_offLadderZone >= 0 && g_offOutTop >= 0) {
    const double pz = ue::Read<float>(pawn + g_offLocation + 8);
    const double top = ue::Read<float>(pawn + g_offGeoTop + 8) - ue::Read<float>(pawn + g_offLadderZone + 8);
    if (g.topMountHold && ((stickForward < 0.3f && now - g.enteredAt > 400) || pz < top - 8.0)) {
      g.topMountHold = false;
      LOG_I("climb", "ladder top: climbing off allowed again (%s)", pz < top - 8.0 ? "a step down" : "the stick let go");
    }
    const bool pushingUp = !g.topMountHold && (stickForward > 0.5f || g.vel[2] > 15.0);
    // 8h (user: "I had a problem getting off at the top of ladders if I was physically climbing. When I hit the top I'd fall
    // back down"; the log: every exit started by the hands' pull went s_NarrowLadder -> s_PlayerJumping within 16-47 ms,
    // started 4 units under the top while the game was still between its steps; the one that worked, by the stick, had Sam
    // at the top exactly). The game's climb-off only works from its own top step: the exit waits until he's there
    // (input.ladder_top_tolerance, units) - the last few units are the game's own climbing, driven by the pull as before.
    const double tolerance = cfg->GetFloat("input.ladder_top_tolerance", 1.0);
    // 8p (user: "trying to climb a ladder by hand but it keeps bumping me off when I reach the top"; the log: every exit
    // by the hands started at 343, 13 units over the top - the pull had already set off the game's climb-off, which needs
    // forward held throughout; the 100 ms wait let the pull end first, and the game dropped him). Above the top (the
    // climb-off playing) or pulled there by the hands, the exit starts at once; the stick keeps its short wait.
    const bool above = pz > top + 1.0;
    if (!g.ladderExitAt && ((pz >= top - tolerance && pushingUp) || above)) {
      if (!g.topSince) g.topSince = now;
      if (above || stickForward <= 0.5f || now - g.topSince > 100) {
        g.ladderExitAt = now;
        g.ladderExitZ = pz, g.ladderExitTop = top;
        // 9b (user: "I still had some issues getting over a ladder when climbing it physically"; the log: every climb-off
        // started at the top step exactly (329.9, top 329.9) worked, while 2 of the 4 started just under it (329.0-329.2)
        // were dropped): a climb-off starting under the top puts Sam on the top step first.
        if (pz < top && cfg->GetBool("input.ladder_exit_snap", true)) {
          static const uintptr_t setLocation = ue::FindObject("SetLocation", "Function", "Actor");
          const float to[3] = {ue::Read<float>(pawn + g_offLocation), ue::Read<float>(pawn + g_offLocation + 4), static_cast<float>(top)};
          alignas(8) uint8_t parms[64] = {};
          memcpy(parms, to, sizeof to);
          if (!setLocation || !camera::CallFunction(pawn, setLocation, parms)) memcpy(reinterpret_cast<void*>(pawn + g_offLocation), to, sizeof to);
        }
        LOG_I("climb", "top of the ladder: climbing off at %.1f (top %.1f, by the %s; view goes there now)", pz, top,
              stickForward > 0.5f ? "stick" : "hands");
      }
    } else if (!g.ladderExitAt) {
      g.topSince = 0;
    }
    if (g.ladderExitAt && now - g.ladderExitAt > 4000) {  // The game never climbed off: give the view back.
      LOG_I("climb", "top of the ladder: no climb-off after 4 s, view back on Sam");
      g.ladderExitAt = g.topSince = 0;
    }
    if (g.ladderExitAt) {
      const double yaw = xrmath::ToRadians(ue::Read<int32_t>(pawn + g_offRotation + 4)), c = std::cos(yaw), s = std::sin(yaw);
      const float* out = reinterpret_cast<const float*>(pawn + g_offOutTop);
      const double eye = g_offBaseEye >= 0 ? ue::Read<float>(pawn + g_offBaseEye) : 64.0;
      const double px = ue::Read<float>(pawn + g_offLocation), py = ue::Read<float>(pawn + g_offLocation + 4);
      camera::SetViewTarget(px + c * out[0] - s * out[1], py + s * out[0] + c * out[1], pz + out[2] + eye, false, 0);
      addForward = 1.f;
      g.climbing = true;
      return;
    }
  }
  if (!comfort::IsHandClimbState(state) || !cfg->GetBool("input.hand_climb", true)) {
    g.vel[0] = g.vel[1] = g.vel[2] = 0;
    return;
  }
  g.climbing = true;
  static LARGE_INTEGER freq{}, lastQ{};
  if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
  LARGE_INTEGER q;
  QueryPerformanceCounter(&q);
  const double dt = lastQ.QuadPart ? double(q.QuadPart - lastQ.QuadPart) / freq.QuadPart : 0.0;
  lastQ = q;

  // Hands that hold on: how they moved since last tick, in the world (the same mapping for both ends, so
  // Sam's own movement isn't counted). Sam moves the opposite way (you pull yourself along). 7h (user: "climbing a
  // pole seems to only let one hand hold on at a time, if the player is dragging themselves and they reach with
  // another hand and grip go to that new hand"): hand over hand - the hand that gripped last pulls, the other only
  // holds; when the pulling hand lets go, the one still holding takes over. (It was the hand that moved most, so a
  // fresh grip, still, never took over from the one still dragging.)
  double move[3] = {0, 0, 0};
  int holding = 0;
  for (int k = 0; k < 2; ++k) {
    const bool on = grips[k] && xr::Hand(k).grip.valid;
    if (on && !g.haveLast[k]) g.lead = k;  // Just gripped: this hand pulls now.
  }
  if (g.lead < 0 || !grips[g.lead] || !xr::Hand(g.lead).grip.valid) g.lead = -1;
  for (int k = 0; k < 2; ++k) {
    const xr::HeadPose& hp = xr::Hand(k).grip;
    if (!grips[k] || !hp.valid) {
      g.haveLast[k] = false;
      continue;
    }
    ++holding;
    if (g.lead < 0) g.lead = k;  // The pulling hand let go: the one still holding pulls.
    xrmath::Vec3 a, b;
    if (k == g.lead && g.haveLast[k] && camera::TrackingToWorld(g.lastHand[k], a) && camera::TrackingToWorld(hp.position, b))
      move[0] = a.x - b.x, move[1] = a.y - b.y, move[2] = a.z - b.z;
    g.lastHand[k] = hp.position;
    g.haveLast[k] = true;
  }
  // 7g: the view follows this pull freely (camera_hook FreeClimbView); Sam keeps the game's own steps.
  // 8g (user: "when they're holding on a ledge they can actually pull themselves up freely, so they'll pull up and they'll
  // go up as far as their movement moves them and at a certain point it'll activate and pull them up"): on a ledge the
  // view also rises by how far the hands have pulled down (never below the hang), and past input.ledge_pull_cm the
  // game's climb-up starts (below).
  double ledgeRise = 0;
  if (state == "s_Ledge" && holding && dt > 0 && dt <= 0.2) {
    const double was = g.pullUp;
    g.pullUp = std::max(0.0, g.pullUp + move[2]);
    ledgeRise = g.pullUp - was;
  }
  if (dt > 0 && dt <= 0.2) {
    if (state == "s_Ledge") camera::AddClimbMove(move[0], move[1], ledgeRise, false, true);
    else camera::AddClimbMove(move[0], move[1], move[2], IsVertical(state), false);
  }

  // Letting go with both hands (after holding on) lets go of the ladder/pipe/ledge: Sam falls or drops. PLAYTEST-5i:
  // climbing hand over hand often lets go of both for a moment (v14 dropped Sam at 0.3 s), so 0.6 s.
  // 8p (user: "I stay on [the ladder] when not holding it"): on a ladder, not gripping it at all since getting on (1.5 s)
  // and not climbing it with the stick counts as letting go too - with the stick it stays the stick's ladder.
  {
    static DWORD stickAt = 0;
    if (std::fabs(stickForward) > 0.3f) stickAt = now;
    if (!holding && !g.hadGrip && IsVertical(state) && g.enteredAt && now - g.enteredAt > 3000 && now - stickAt > 3000 &&  // 9b: was 1.5 s
        cfg->GetBool("input.ladder_needs_hands", true)) {
      g.hadGrip = true;
      LOG_I("climb", "on the %s without holding it: Sam lets go", state.c_str());
    }
  }
  // 9b: near a ladder's top both hands come off to climb over it - that isn't letting go of the ladder (it dropped him).
  bool nearTop = false;
  if (state == "s_NarrowLadder" && g_offGeoTop >= 0 && g_offLadderZone >= 0) {
    const double top = ue::Read<float>(pawn + g_offGeoTop + 8) - ue::Read<float>(pawn + g_offLadderZone + 8);
    nearTop = ue::Read<float>(pawn + g_offLocation + 8) >= top - cfg->GetFloat("input.ladder_top_keep_units", 40.0);
  }
  if (holding) {
    g.hadGrip = true, g.dropTries = 0;
    g.noGripSince = 0;
  } else if (nearTop) {
    g.noGripSince = 0;
  } else if (g.hadGrip && cfg->GetBool("input.climb_release_drops", true)) {
    if (!g.noGripSince) g.noGripSince = now;
    // 7y (user: "while holding a gun I let go with my off hand and I didn't drop"): the press came while Sam was
    // turning round on the pipe and the game ignored it; while he still hangs it's pressed again (up to 5 times).
    // 9b (user: the ladder "keeps kicking me down"; the log: "both hands let go" pressed 5 times over and over mid-ladder -
    // climbing by hand, both are off for a moment while re-gripping): on a ladder it takes input.ladder_release_s with no
    // hand on it, and one press.
    const bool ladder = IsVertical(state);
    const DWORD wait = ladder ? static_cast<DWORD>(std::clamp(cfg->GetFloat("input.ladder_release_s", 1.5), 0.3, 10.0) * 1000) : 600;
    if (now - g.noGripSince > wait && now - g.dropTapAt > 700 && g.dropTries < (ladder ? 1 : 5)) {
      buttons::Tap(IsVertical(state) ? "jump" : "crouch");  // Jump lets go of a ladder; Duck drops from a pipe/ledge.
      LOG_I("climb", "both hands let go: Sam lets go of the %s (press %d)", state.c_str(), g.dropTries + 1);
      g.dropTapAt = now, ++g.dropTries;
      return;
    }
  }
  if (!holding || dt <= 0 || dt > 0.2) {
    g.vel[0] = g.vel[1] = g.vel[2] = 0;
    return;
  }

  if (state == "s_Ledge") {
    // PLAYTEST-5j (user: ledges "go back to before we started messing with the animation speeds. Just keep that as
    // it was"): v12's ledge, the game's own hang. Pulling the hands down 18 cm climbs up onto the ledge; sideways
    // pulls shimmy (below).
    if (g.pullUp > cfg->GetFloat("input.ledge_pull_cm", 28.0)) {  // 8g: was 18 (counted above now, the view rising with it).
      buttons::Tap("jump");
      LOG_I("climb", "hands pulled down %.0f cm on the ledge: climbing up", g.pullUp);
      g.pullUp = 0;
      return;
    }
  }

  // 7l (user: "just make it so the player can freely move across scalable items as far as their hand will go and they
  // can move it back ... Let the player move back and forth freely with no restrictions across the length of the pipe
  // or ledge"). Driving the game's own pipe/ledge movement kept stalling (Sam turned round, and moved in its own steps
  // and speed). So on a pipe or a ledge Sam is moved by the pulling hand itself: his position goes along the line between
  // the ends the game holds (EPawn.m_geoTopPoint / m_geoBottomPoint) by exactly the hand's pull along it, both ways, kept
  // input.climb_end_margin_cm short of each end, and the game gets no movement input (so it never turns him). If the
  // ends don't fit (Sam not on that line) the game's own movement is used as before. input.climb_direct turns it off.
  const bool sideways = state == "s_HandOverHand" || state == "s_HandOverHandFeetUp" || state == "s_Ledge";
  // 7q: a lunge from the pipe (a takedown) moves nothing for 1.5 s - the thrust itself was sliding him off the spot.
  if (sideways && touch::RecentLunge(1500)) {
    g.vel[0] = g.vel[1] = g.vel[2] = 0;
    return;
  }
  if (sideways && cfg->GetBool("input.climb_direct", true) && g_offGeoTop >= 0 && g_offGeoBottom >= 0) {
    const float* tp = reinterpret_cast<const float*>(pawn + g_offGeoTop);
    const float* bp = reinterpret_cast<const float*>(pawn + g_offGeoBottom);
    const xrmath::Vec3 top{tp[0], tp[1], tp[2]}, bottom{bp[0], bp[1], bp[2]};
    const xrmath::Vec3 loc{ue::Read<float>(pawn + g_offLocation), ue::Read<float>(pawn + g_offLocation + 4), ue::Read<float>(pawn + g_offLocation + 8)};
    // The line on the floor plan (pipes and ledges run level; his height is the game's).
    const double lx = bottom.x - top.x, ly = bottom.y - top.y, len = std::hypot(lx, ly);
    const double ux = len > 0 ? lx / len : 0, uy = len > 0 ? ly / len : 0;
    const double t = (loc.x - top.x) * ux + (loc.y - top.y) * uy;
    const double off = std::fabs(-(loc.x - top.x) * uy + (loc.y - top.y) * ux);  // Sideways from the line.
    const bool fits = len > 30 && off < 80 && t > -40 && t < len + 40;
    if (g.directState != state) {
      g.directState = state;
      LOG_I("climb", "%s: ends (%.0f, %.0f, %.0f) - (%.0f, %.0f, %.0f), %.0f long; Sam %.0f along, %.0f off the line: %s", state.c_str(), top.x,
            top.y, top.z, bottom.x, bottom.y, bottom.z, len, t, off, fits ? "moved by the hand" : "the game's own movement");
    }
    if (fits) {
      const double margin = cfg->GetFloat("input.climb_end_margin_cm", 15.0);
      const double want = std::clamp(t + move[0] * ux + move[1] * uy, std::min(margin, len / 2), std::max(len - margin, len / 2));
      if (std::fabs(want - t) > 0.01) {
        static const uintptr_t setLocation = ue::FindObject("SetLocation", "Function", "Actor");
        const float to[3] = {static_cast<float>(loc.x + ux * (want - t)), static_cast<float>(loc.y + uy * (want - t)), static_cast<float>(loc.z)};
        alignas(8) uint8_t parms[64] = {};
        memcpy(parms, to, sizeof to);
        if (!setLocation || !camera::CallFunction(pawn, setLocation, parms))
          memcpy(reinterpret_cast<void*>(pawn + g_offLocation), to, sizeof to);
      }
      g.vel[0] = g.vel[1] = g.vel[2] = 0;
      return;  // No input for the game: it neither moves nor turns him.
    }
  } else if (!sideways) {
    g.directState.clear();
  }

  // PLAYTEST-5i (after F.E.A.R. VR's climb_grip.h; v13/v14 moved Sam directly and the ladder ends broke: the
  // game's own exit jumped off, the bottom wouldn't let go). The input is the pulling hand's speed THIS tick,
  // smoothed (rise 30 ms, fall 10 ms since 5j, so jitter cancels out and a stop stops at once), as a fraction
  // of the game's own climbing speed there (ladder ~130 units/s, pipe ~100, ledge ~80, recon PLAYTEST-5f). Sam
  // moves only while a hand pulls, never on banked distance, and the game keeps its own ends, exits and steps.
  for (int i = 0; i < 3; ++i) {
    const double raw = move[i] / dt;
    const double tau = std::fabs(raw) > std::fabs(g.vel[i]) ? 0.03 : 0.01;  // 5j: 80/20 ms felt "a little floaty".
    g.vel[i] += (raw - g.vel[i]) * (1.0 - std::exp(-dt / tau));
  }
  const double speed = IsVertical(state) ? 130.0 : state == "s_Ledge" ? 80.0 : 100.0;
  const auto axis = [&](double v) {
    // 15 cm/s: pulling. x1.3: a normal pull reaches the game's full climbing speed (5j: "a little floaty").
    return std::fabs(v) < 15.0 ? 0.f : static_cast<float>(std::clamp(1.3 * v / speed, -1.0, 1.0));
  };
  if (IsVertical(state)) {  // Ladder: forward = up.
    // 8g (user, ladder clip: "I move a little bit and sams predetermined movement kicks in, that's no good ... Make it so
    // the player only goes as far as their hand goes"): the game climbs in its own 8-unit steps at its own speed. Between
    // the ladder's ends Sam is moved by the pulling hand itself (his height by exactly the hand's pull, no input for the
    // game, so no steps of its own); within input.ladder_end_margin_cm of the top or the bottom the game's own climbing
    // takes over, so its ways on and off the ladder work as before (v13/v14 moved him directly all the way: the ends
    // broke). input.ladder_direct turns it off.
    static const int colOff = ue::OffsetOf("Actor", "CollisionHeight");
    if (state == "s_NarrowLadder" && cfg->GetBool("input.ladder_direct", true) && g_offGeoTop >= 0 && g_offGeoBottom >= 0 && g_offLadderZone >= 0 && colOff >= 0) {
      const double margin = cfg->GetFloat("input.ladder_end_margin_cm", 12.0);
      const xrmath::Vec3 loc{ue::Read<float>(pawn + g_offLocation), ue::Read<float>(pawn + g_offLocation + 4), ue::Read<float>(pawn + g_offLocation + 8)};
      // 8p (user: "fix the ladders knocking me off still when I reach the top when climbing with my hands"; the log: an exit
      // started 0.4 under the top still dropped him - the game's own steps from where the hand left him went past it; the
      // stick's exits, from its own top step exactly, never fail): the hand carries him all the way to the top step itself
      // (no margin there), where the exit below starts.
      // 9b (user: "Getting over the top of a ladder with physical movement still isn't working and it keeps kicking me
      // down"; the log: all 6 climb-offs after the hands had carried Sam to the top failed - even put on the top step
      // exactly - while the earlier ones that worked had him brought there by the game's own climbing; its steps are 8
      // units apart from the top down, every way on lands on them: 266, 202, 138, 74 under a top of 329.9): the last
      // input.ladder_top_game_units under the top are the game's own steps again, driven by the pull. Coming up into
      // them, Sam is first set on their lowest step (on the game's grid), so its steps end on its top step and its own
      // climb-off follows.
      const double top = ue::Read<float>(pawn + g_offGeoTop + 8) - ue::Read<float>(pawn + g_offLadderZone + 8);
      const double zone = 8.0 * std::max(1.0, std::round(cfg->GetFloat("input.ladder_top_game_units", 24.0) / 8.0));
      const double upper = top - zone;
      // 9b (user: "I can't get off them from the bottom without hitting the crouch button"): the bottom's handover is on the
      // game's step grid too (8 units from the top down), so its own steps from there end on its bottom step and step off.
      const double lowerRaw = ue::Read<float>(pawn + g_offGeoBottom + 8) + ue::Read<float>(pawn + colOff) + margin;
      const double lower = top - 8.0 * std::floor((top - lowerRaw) / 8.0);  // The grid step at or above it.
      const double want = loc.z + move[2];
      static DWORD loggedFor = 0;  // Once per time on a ladder.
      if (loggedFor != g.enteredAt) {
        loggedFor = g.enteredAt;
        LOG_I("climb", "ladder: Sam at %.0f, moved by the hand between %.0f and %.0f (the game's own climbing beyond)", loc.z, lower, upper);
      }
      static const uintptr_t setLocation = ue::FindObject("SetLocation", "Function", "Actor");
      auto setZ = [&](double z) {
        const float to[3] = {static_cast<float>(loc.x), static_cast<float>(loc.y), static_cast<float>(z)};
        alignas(8) uint8_t parms[64] = {};
        memcpy(parms, to, sizeof to);
        if (!setLocation || !camera::CallFunction(pawn, setLocation, parms)) memcpy(reinterpret_cast<void*>(pawn + g_offLocation), to, sizeof to);
      };
      const bool gameZone = loc.z > upper + 0.01;  // Among the game's own top steps: they move him, both ways.
      if (lower < upper && !gameZone) {
        if (want > upper) {  // Into the top steps: onto the lowest of them, then the game's own climbing (below).
          if (loc.z < upper - 0.01) setZ(upper), LOG_I("climb", "ladder: near the top - the game's own steps from %.1f (top %.1f)", upper, top);
        } else if (want < lower && loc.z >= lower - 0.01) {  // 9b: into the bottom steps: onto the grid step, then the game's.
          if (loc.z > lower + 0.01) setZ(lower), LOG_I("climb", "ladder: near the bottom - the game's own steps from %.1f", lower);
        } else if (want >= lower || (loc.z < lower && move[2] > 0)) {
          if (std::fabs(move[2]) > 0.01) setZ(want);
          return;  // No input for the game: no steps of its own.
        }
      }
    }
    addForward = axis(g.vel[2]);
    if (g.topMountHold && addForward > 0) addForward = 0;  // 9e: not straight back off the top.
    return;
  }
  // Sideways: the world movement in Sam's body frame, like a stick.
  const double cyaw = xrmath::ToRadians(ue::Read<int32_t>(controller + g_offRotation + 4)), c = std::cos(cyaw), s = std::sin(cyaw);
  if (state == "s_HandOverHand" || state == "s_HandOverHandFeetUp") {
    // 7i-7k (user: the pipe "has a weird sudden stoppage", "stopping me when it shouldn't"; the log: Sam held at one spot
    // mid-pipe for seconds, turning round every ~1 s, with forward measured against the view (7h) and against his facing
    // (7i) alike). A pipe goes two ways only: just the pull along it is sent, as forward (no strafe - the hands'
    // sideways drift was going in too). Which way the game reads forward there isn't known for sure, so a turn-round loop
    // (two turns while pulling one way, no progress) switches between the view and his facing; the log says which held.
    const double pyaw = xrmath::ToRadians(ue::Read<int32_t>(pawn + g_offRotation + 4));
    double ax = std::cos(pyaw), ay = std::sin(pyaw);  // The pipe's line (his facing lies along it), one fixed way.
    if (ax < 0 || (ax == 0 && ay < 0)) ax = -ax, ay = -ay;
    const double along = g.vel[0] * ax + g.vel[1] * ay;
    const double at = ue::Read<float>(pawn + g_offLocation) * ax + ue::Read<float>(pawn + g_offLocation + 4) * ay;
    const int way = along > 15 ? 1 : along < -15 ? -1 : 0;
    if (way != 0) g.pullSeen = now;
    else if (now - g.pullSeen > 1000) g.pullWay = 0;  // Between strokes the pull pauses; a rest over 1 s starts over.
    if (way != 0 && way != g.pullWay) g.pullWay = way, g.pullFrom = at, g.pullTurns = g.turns;
    if (way != 0 && g.turns - g.pullTurns >= 2) {
      if ((at - g.pullFrom) * way < 5) {
        g.pipeFacing = !g.pipeFacing;
        LOG_I("climb", "%s: Sam kept turning round without moving: forward now measured against %s", state.c_str(),
              g.pipeFacing ? "his facing" : "the view");
      }
      g.pullFrom = at, g.pullTurns = g.turns;
    }
    const double dx = along * ax, dy = along * ay;  // The pull along the pipe, in the world.
    if (g.pipeFacing) {
      addForward = axis(dx * std::cos(pyaw) + dy * std::sin(pyaw));
    } else {  // As a stick against the view (as before 7i), without the sideways drift.
      addForward = axis(dx * c + dy * s);
      addStrafe = axis(-dx * s + dy * c);
    }
    return;
  }
  addForward = axis(g.vel[0] * c + g.vel[1] * s);
  addStrafe = axis(-g.vel[0] * s + g.vel[1] * c);
  // 8i (user: climbing "very janky, a lot of accidental dropping and climbing"; the log: Sam climbed up off ledges with
  // no pull-down and no button, 1-2 s after grabbing on): the hands drifting towards the wall went in as forward, which
  // on a ledge is the game's climb-up (and back, its drop). On a ledge the hands only shimmy; climbing up is the
  // pull-down (above), dropping is letting go with both hands.
  if (state == "s_Ledge") addForward = 0;
}

bool HandsClimbing() { return g.climbing; }
bool HoldStickUp() { return g.topMountHold; }

}  // namespace scctvr::traversal
