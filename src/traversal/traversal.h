#pragma once
#include <cstdint>

// Stage 5f: climbing with your hands (user, 2026-10-29). The game's own moves and animations stay; the
// hands replace the stick:
//   ladders (and vertical pipes)  grip and pull down to climb up, push up to climb down, 1:1 as far as the
//                                 game's climbing speed allows; let go with both hands and Sam lets go (falls);
//   hanging pipes, ledges         grip and pull sideways to move along; on a ledge pull down to climb up;
//                                 let go with both hands and Sam drops;
//   grabbing a pipe or ledge      only when a hand is reached up with the grip held (otherwise Sam lets go
//                                 again as soon as the game's grab finishes);
//   legs-up on a pipe             the hands are free (the stick moves Sam).
namespace scctvr::traversal {

// From locomotion every gameplay tick, before the stick. `grips`: grip state per hand (hysteresis applied).
// Adds the hands' climbing input to `addForward`/`addStrafe` (the game's own axes in that state).
// `stickForward`: the move stick's forward axis this tick (climbing up into the top of a ladder).
void OnPlayerTick(uintptr_t controller, const bool grips[2], float stickForward, float& addForward, float& addStrafe);
// True while the hands drive a climb: their grips must not also use interactions (touch).
bool HandsClimbing();
// 9e: just onto a ladder from its top, the stick still held: its forward (up, off the top again) isn't passed on.
bool HoldStickUp();

// Pure helper (unit-tested): the input (-1..1) that closes `pendingUnits` of wanted movement; 12 units
// (12 cm) or more = full input, under 2 = none.
float ClimbInput(double pendingUnits);

}  // namespace scctvr::traversal
