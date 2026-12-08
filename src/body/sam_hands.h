#pragma once
#include <cstdint>

#include "core/xr_math.h"

// Sam's gloves on the player's hands (user, 2026-10-30: "giving the player Sam's gloves"; pulled forward from Stage 7).
// Sam's own model is shown in first person with his head and legs scaled away (Actor.SetBoneScale), and his arms
// reach for the controllers (Pawn.SetBoneChainTarget, the engine's own limb IK). Experimental: body.sam_hands.
namespace scctvr::body {

// Every gameplay tick (from locomotion), after the camera mapping exists.
void OnPlayerTick(uintptr_t controller);
// True while Sam's body is shown (the camera then doesn't hide him).
bool ShowingSam();
// Where Sam's hand bone is in the world (hand: input::kLeft / kRight). Works with or without his body shown.
bool HandBone(uintptr_t controller, int hand, xrmath::Vec3& world);
// The hand bones as of the last gameplay tick while his body is shown (for the draw-time scan); false if none.
bool LastHandBones(xrmath::Vec3 out[2]);
// 9c (user: level 1's hands "the wrong hand", the freshly measured levels' right): this level's saved hand measurement
// deleted and his hands measured again, at the next gameplay tick.
void RemeasureHands();

}  // namespace scctvr::body

#include <string>

#include "body/hand_palette.h"

namespace scctvr::body {
// 8h: whether `hand` is locked on (a ledge, pipe, ladder or guard) as of the last tick: the grab, his hand's animated
// frame (world, columns: to the fingers, to the thumb, across) and the saved offset applied in it.
bool LockedOn(int hand, std::string& grab, handpal::Affine& bone, handpal::Affine& offset);
}  // namespace scctvr::body

namespace scctvr::body {
// 8m: the empty hands' adjustment (the off hand's X: held starts it, tapped saves) and its copy onto the other hand.
void HandAdjustTick(bool adjustHeld, bool adjustTap);
bool HandAdjusting();  // (And briefly after, so the saving tap isn't also a wall hug.)
void CopyHandOffset(int from);  // input::kLeft / kRight -> the other hand, mirrored.
}  // namespace scctvr::body
