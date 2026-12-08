#pragma once
#include <string>
#include <vector>

#include "core/json.h"
#include "core/xr_math.h"
#include "input/action_map.h"

// Desktop simulator scripts (Stage 3d): timed head/hand poses and controls, plus checks on what the
// game did. Pure logic (unit-tested); the runtime (sim.cpp) feeds it to the mod in place of the
// headset. Format: docs/playtests/sim/README.md.
namespace scctvr::sim {

struct Pose {
  xrmath::Quat orientation{0, 0, 0, 1};
  xrmath::Vec3 position{0, 0, 0};  // Metres, OpenXR LOCAL space (y up, -z forward).
};

struct State {
  Pose head{{0, 0, 0, 1}, {0, 0, 0}};
  Pose hand[2] = {{{0, 0, 0, 1}, {-0.2, -0.3, -0.35}}, {{0, 0, 0, 1}, {0.2, -0.3, -0.35}}};  // [kLeft], [kRight]
  input::HandControls controls[2];
};

// What the game did, sampled by the runtime.
struct Probes {
  bool valid = false;
  double x = 0, y = 0;     // Pawn location, game units.
  double yawDeg = 0;       // Controller yaw.
  double eyeHeight = 0;    // Pawn EyeHeight, game units (64 standing, 36.5 crouched).
  bool screen = false;     // Screen moment (menu, cinematic) on the virtual screen.
  std::vector<std::string> buttonsDown;  // Actions whose game key is held.
  bool gogglesDown = false;              // EGoggle in GoggleDown.
};

struct Check {
  std::string key;  // moved_min_m, moved_max_m, turned_min_deg, turned_max_deg, eye_below, eye_above, eye_changed_min, eye_changed_max, screen, goggles_down, buttons_down, buttons_up
  double number = 0;
  bool flag = false;
  std::vector<std::string> list;
};

struct Step {
  double t = 0;  // Seconds from the start of the run.
  std::string note;
  bool mark = false;  // Snapshot the probes; later moved/turned checks measure from here.
  State state;        // Full state from t on (inherited from the previous step, then overridden).
  std::vector<Check> checks;
};

class Script {
 public:
  bool Load(const json::Value& doc, std::string& error);
  const std::string& Name() const { return name_; }
  const std::vector<Step>& Steps() const { return steps_; }
  double Duration() const { return steps_.empty() ? 0 : steps_.back().t; }
  // State in effect at time t (the last step with step.t <= t).
  const State& At(double t) const;

 private:
  std::string name_;
  std::vector<Step> steps_;
  State initial_;
};

// Evaluates one check; fills `detail` with what was measured. `mark` is the latest marked snapshot.
bool Evaluate(const Check& check, const Probes& mark, const Probes& now, std::string& detail);

// Yaw/pitch/roll in degrees (yaw left-positive about +Y, then pitch up about +X, then roll) to a quaternion.
xrmath::Quat FromYawPitchRoll(double yawDeg, double pitchDeg, double rollDeg);

}  // namespace scctvr::sim
