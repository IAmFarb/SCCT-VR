#pragma once
#include <cstdint>

#include "core/xr_math.h"

// Stage 5a: hand gestures for gear. First one, at the user's request: night-vision goggles by gripping
// them at your forehead and sliding them down (or up to raise them), instead of a button.
namespace scctvr::gestures {

enum class Gesture { None, Grabbed, Lower, Raise, DialNext, DialPrev };

// Pure detector for one hand (unit-tested). Positions are the hand relative to the head, in the head's
// own frame: x right, y up, -z forward (metres). Grip near the goggles grabs them; while held, sliding
// down lowers and sliding up raises (`gogglesDown` decides which applies); twisting turns the vision-
// mode dial (user, 2026-10-28: "twist like a dial to activate the other 2 modes").
class GoggleDetector {
 public:
  // `handRot`: the hand's orientation (tracking space); twisting it about its own pointing axis while
  // holding the goggles turns the mode dial (DialNext = clockwise as you see it).
  Gesture Update(const xrmath::Vec3& rel, const xrmath::Quat& handRot, bool grip, double t, bool gogglesDown);
  bool Holding() const { return holding_; }

 private:
  bool gripWas_ = false, holding_ = false;
  double refY_ = 0;
  xrmath::Quat refRot_{0, 0, 0, 1};  // Hand orientation at the grab or the last dial click.
};

// Two-hand thrust (user, 2026-10-28: "if the player thrust both of their hands forward it'll grab an
// enemy"): both hands moving forward (head frame, -z) faster than 1.2 m/s in the same tick, both out in
// front of the face; 1.5 s cooldown. Positions as for GoggleDetector.
class ThrustDetector {
 public:
  bool Update(const xrmath::Vec3 rel[2], double t);

 private:
  bool have_ = false;
  xrmath::Vec3 last_[2] = {};
  double lastT_ = 0, cooldownUntil_ = 0;
};

// Twist (radians) of `rot` relative to `ref` about the hand's own pointing axis (-z); + = counter-
// clockwise as the player sees it (swing-twist decomposition).
double TwistAboutPointing(const xrmath::Quat& ref, const xrmath::Quat& rot);

// Whistle zone: in front of the mouth (head-relative position, as above).
bool InMouthZone(const xrmath::Vec3& rel);

// Hand position relative to the head, in the head frame (both poses in the same tracking space).
xrmath::Vec3 HeadRelative(const xrmath::Quat& headRot, const xrmath::Vec3& headPos, const xrmath::Vec3& handPos);

void OnPlayerTick(uintptr_t controller);  // Gameplay only (from locomotion).
bool GogglesDown();                      // Last known goggle state (simulator checks).
// True while `hand` is holding the goggles: its grip must not also trigger its normal action.
bool HoldingGoggles(int hand);

}  // namespace scctvr::gestures
