#pragma once
#include <cstdint>

// Dragging bodies by hand (user, 2026-11-02: "disable the body pickup function and implement the physics engine the
// game comes with so the player can drag bodies but still have it slow the player down as if they're carrying them";
// a debug menu toggle). Recon PLAYTEST-5u: a knocked-out guard is in s_Unconscious with Physics 11 (PHYS_HavokRagdoll);
// EPawn.ApplyHavokImpulse(int havokIndex, vector Impulse) pushes his ragdoll; EPlayerController.m_speedCarry (130)
// vs m_speedRun (400).
namespace scctvr::bodies {

// Every gameplay tick (from locomotion), with the grips (hysteresis applied).
void OnPlayerTick(uintptr_t controller, const bool grips[2]);
// While dragging: the most the move stick may push (the carry speed over the run speed), else 1.
float MoveLimit();
// True while a grip holds a body: it mustn't also use interactions.
bool Dragging(int hand);
// A grip just pressed by this hand would grab a body (dragging on, a body bone in reach): holsters let it through.
bool BodyInReach(uintptr_t controller, int hand);
// With dragging on, the interact button must not pick a knocked-out body up (the game's own carry).
bool BlockPickup(uintptr_t controller);
// With dragging on: this interaction is the game's pickup of a body (an ENpcZoneInteraction on a ragdoll).
bool IsBodyPickup(uintptr_t interaction);

}  // namespace scctvr::bodies
