#pragma once
#include "input/action_map.h"
#include "input/xr_session.h"

// Desktop simulator (Stage 3d). With sim.enabled on, the head and both hands come from here instead
// of the headset, through the same xr:: accessors the camera, locomotion, buttons and laser pointer
// read; no headset frames are submitted, and the monitor shows the mod's first-person view.
// Setting sim.script to a script name (SCCTVR\sim\<name>.json) plays it once and logs PASS/FAIL
// per check to SCCTVR.log and SCCTVR\sim\<name>.result.txt. Needs the game focused (buttons and
// the laser pointer send real input).
namespace scctvr::sim {

bool Active();     // sim.enabled
void Update();     // Every Draw (game thread): advances the script, samples the game, runs checks.

const xr::HeadPose& Head();
const xr::HandPoses& Hand(int hand);
void Controls(input::HandControls out[2]);

}  // namespace scctvr::sim
