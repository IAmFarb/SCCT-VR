#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "core/xr_math.h"

// Grab takedowns by hand (user, 2026-10-30, pulled forward from Stage 6C): while Sam holds a guard, the player's
// left hand is drawn locked to Sam's left hand (which holds the guard); the right hand is free. Right grip at the
// right breast draws the knife. Holding the right grip and punching forward knocks the guard out (the game's
// non-lethal Alt-fire); with the knife drawn the same thrust is the knife kill (the game's lethal Fire). Same for
// left-handed players (user: mirroring "would make that way too awkward").
namespace scctvr::takedown {

// Every gameplay tick (from locomotion). `grips`: grip per hand (hysteresis applied).
// adjustHeld / adjustTap: 7p, the knife adjustment's long press (start) and short press (save) - the off hand's X.
void OnPlayerTick(uintptr_t controller, const bool grips[2], bool adjustHeld = false, bool adjustTap = false);
bool KnifeAdjusting();  // 7v: the knife is frozen for adjustment (the sticks set the hand's openness).
bool KnifeDrawn();  // The right grip holds the knife (its grip mustn't also use interactions).
uintptr_t KnifeActor();  // 9b: the game's knife actor (0 until it was first drawn).
bool GuardDown(uintptr_t pawn);  // 7x: knocked out, dead, a ragdoll or no longer a live object.
// 8p: the knife for the hand editor's capture (the right hand only): grip frame, the knife in it, keys body.knife_hand_.
bool CaptureKnifeFrame(int hand, xrmath::Quat& baseQ, xrmath::Vec3& baseT, xrmath::Quat& adjQ, xrmath::Vec3& adjT, std::string& keys,
                       std::string& name, std::vector<uintptr_t>& actors);

}  // namespace scctvr::takedown
