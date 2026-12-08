// Pure gesture logic, shared by the mod and the unit tests.
#include <algorithm>
#include <cmath>

#include "gestures/gestures.h"

namespace scctvr::gestures {
namespace {

// Where the goggles are: around and just above eye level, close in front of the face (not an arm
// reaching out for a ledge), roughly centred. Grabbing must start here.
// PLAYTEST-5h (user: activate "about an [inch] from your eyes"): the controller's grip point right at the headset's
// front is ~10 cm ahead of the eyes; 13 cm is the limit (v12: 30 cm, so a hand passing in front grabbed them).
bool InGoggleZone(const xrmath::Vec3& r) { return r.y > -0.06 && r.y < 0.14 && r.z > -0.13 && r.z < 0.06 && std::fabs(r.x) < 0.12; }

constexpr double kSlideDownM = 0.10;  // Slide this far down while holding them: lower.
constexpr double kSlideUpM = 0.08;    // Slide this far up while holding them: raise.
constexpr double kDialStep = 25.0 * 3.14159265358979 / 180.0;  // One click of the mode dial (PLAYTEST-5a: 35 felt stiff).

}  // namespace

// PLAYTEST-5a: "make it so the player has to grip and have the controller vibrate to indicate he
// grabbed the goggles and then he can slide them down or up", and no cooldown. So: grip inside the
// zone grabs (Grabbed: buzz); while held, sliding down lowers / up raises, measured from where the
// last action happened, so down-then-up in one grab works. Releasing the grip lets go.
Gesture GoggleDetector::Update(const xrmath::Vec3& r, const xrmath::Quat& handRot, bool grip, double t, bool gogglesDown) {
  (void)t;
  const bool pressed = grip && !gripWas_;
  gripWas_ = grip;
  if (!grip) {
    holding_ = false;
    return Gesture::None;
  }
  if (pressed) {
    if (!InGoggleZone(r)) return Gesture::None;
    holding_ = true;
    refY_ = r.y;
    refRot_ = handRot;
    return Gesture::Grabbed;
  }
  if (!holding_) return Gesture::None;
  // The mode dial: each 35-degree twist about the hand's pointing axis is one click, re-zeroed per click.
  const double twist = TwistAboutPointing(refRot_, handRot);
  if (std::fabs(twist) >= kDialStep) {
    refRot_ = handRot;
    return twist < 0 ? Gesture::DialNext : Gesture::DialPrev;  // Clockwise as you see it: next.
  }
  const double dy = r.y - refY_;
  if (!gogglesDown && dy <= -kSlideDownM) {
    refY_ = r.y;
    refRot_ = handRot;
    return Gesture::Lower;
  }
  if (gogglesDown && dy >= kSlideUpM) {
    refY_ = r.y;
    refRot_ = handRot;
    return Gesture::Raise;
  }
  // Keep the reference at the far end of any move the wrong way, so a little wobble counts.
  refY_ = gogglesDown ? std::min(refY_, r.y) : std::max(refY_, r.y);
  return Gesture::None;
}

bool ThrustDetector::Update(const xrmath::Vec3 rel[2], double t) {
  bool fired = false;
  if (have_ && t > lastT_ && t >= cooldownUntil_) {
    const double dt = t - lastT_;
    bool both = true;
    for (int k = 0; k < 2; ++k) {
      const double vForward = (last_[k].z - rel[k].z) / dt;  // Forward is -z.
      both = both && vForward > 1.2 && rel[k].z < -0.20;  // Fast, and out in front.
    }
    if (both) fired = true, cooldownUntil_ = t + 1.5;
  }
  last_[0] = rel[0], last_[1] = rel[1], lastT_ = t, have_ = true;
  return fired;
}

double TwistAboutPointing(const xrmath::Quat& ref, const xrmath::Quat& rot) {
  const xrmath::Quat q = xrmath::Mul(xrmath::Conjugate(ref), rot);  // In the hand's own frame.
  double a = 2.0 * std::atan2(q.z, q.w);                              // Twist part about local z.
  if (a > 3.14159265358979) a -= 2 * 3.14159265358979;
  if (a < -3.14159265358979) a += 2 * 3.14159265358979;
  return a;
}

xrmath::Vec3 HeadRelative(const xrmath::Quat& headRot, const xrmath::Vec3& headPos, const xrmath::Vec3& handPos) {
  return xrmath::Rotate(xrmath::Conjugate(headRot), {handPos.x - headPos.x, handPos.y - headPos.y, handPos.z - headPos.z});
}

// Whistle (user, 2026-10-29: "when the player grips around the mouth area Sam will whistle"): just below the
// goggle zone (which starts 8 cm under the eyes), close in front of the face.
// PLAYTEST-5q ("about an inch and a half down from where the headset is. It's way too easy to accidentally whistle
// when trying to grab the knife"): a small box right under the headset's front edge (6-13 cm below the eyes, within 12
// cm ahead, 6 cm either side), well above the knife at the right breast (-15 cm and lower).
bool InMouthZone(const xrmath::Vec3& r) { return r.y > -0.13 && r.y <= -0.06 && r.z > -0.12 && r.z < 0.03 && std::fabs(r.x) < 0.06; }

}  // namespace scctvr::gestures
