#pragma once
#include <cstdint>
#include <string>

// Stage 4a comfort: tracks the player controller's script state (walking, ledge, pipe, ladder, ...),
// dims the view during short scripted transitions, drives the motion vignette, and turns a real
// crouch into the game's crouch (standing play).
namespace scctvr::comfort {

// From locomotion just before PlayerTick. moveAmount/turnAmount 0..1: how hard the sticks drive
// movement and turning this tick (snap turns report 1 for a moment).
void OnPlayerTick(uintptr_t controller, float moveAmount, float turnAmount, float dt);
void OnScreenMoment();       // Menus/cinematics: no overlay.

const std::string& State();  // Controller state name at the last PlayerTick ("s_PlayerWalking", ...).
const std::string& LiveState(uintptr_t controller);  // Read now (the camera runs after the game's tick).
bool IsCrouched(uintptr_t pawn);  // Pawn.bIsCrouched.
// True while Sam is crouched because the player physically crouched: the camera then keeps the
// standing eye height so the real head drop is the only drop.
bool PhysicalCrouch();

// Pure helpers (unit-tested).
bool IsTransitionState(const std::string& state);  // Short scripted moves that get the comfort fade.
bool IsClimbState(const std::string& state);       // Ladders, pipes, ziplines, hand-over-hand: tunnel vignette.
bool IsGroundState(const std::string& state);      // Walking-type states: the stick is steered by head/hand yaw.
bool IsHoldingState(const std::string& state);     // Holding a guard or a body: head-steered, Strafe held, 10 cm lean.
bool IsInteractState(const std::string& state);    // Doors, pickups, keypads, ...: glide in, view keeps its heading.
bool IsStayPutState(const std::string& state);     // Stealth door: the view stays put while the game moves Sam.
bool IsWallState(const std::string& state);        // Wall hug: glide in, the view faces away from the wall.
bool IsHandClimbState(const std::string& state);   // Ladders, pipes, ledges: the hands climb (grip and pull).
bool IsCrawlState(const std::string& state);       // 9e: vents - the view keeps its heading, the stick goes where it looks.
// Physical crouch decision with hysteresis: returns +1 to crouch, -1 to stand, 0 to do nothing.
int CrouchDecision(bool physicallyCrouched, bool samCrouched, double headDropM, double thresholdM);

}  // namespace scctvr::comfort
