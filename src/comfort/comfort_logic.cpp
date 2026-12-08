// Pure comfort logic, shared by the mod and the unit tests.
#include <string>

#include "comfort/comfort.h"

namespace scctvr::comfort {

// Short scripted transitions (recon: EPlayerController states) get the comfort fade. Sustained
// climbing gets a tunnel instead (IsClimbState); s_Ledge shimmying keeps the normal view.
bool IsTransitionState(const std::string& s) {
  return s.rfind("s_Grabbing", 0) == 0 || s == "s_HoistingAboveLedge" || s == "s_Fence" ||
         s.rfind("s_Scale", 0) == 0 || s == "s_PipeSlideDown" || s == "s_NarrowLadderSlideDown";
}

// Sustained climbing and hanging travel (PLAYTEST-4a: "it only dims for a fraction of the time going
// up and down" a ladder). These keep a tunnel vignette for their whole length instead of a full fade,
// so the centre of the view stays clear. s_Roll is neither: crouch/stand passes through it.
bool IsClimbState(const std::string& s) {
  return s == "s_NarrowLadder" || s == "s_Pipe" || s == "s_ZipLine" || s == "s_HandOverHand" || s == "s_HandOverHandFeetUp" ||
         s == "s_Rappelling" || s == "s_SBRopeClimb";
}

// Holding someone (user, 2026-10-29: "when you use the stick ... the guard spins around ... Have the guard
// always facing forward for the player"): grabbing a guard, aiming with him, carrying a body. Sam is
// walked straight and turned by the stick's sideways part (locomotion). (Writing Sam's yaw to face the view broke
// the grab: the guard walked in place, Sam couldn't move; PLAYTEST-5c v5.)
bool IsHoldingState(const std::string& s) { return s == "s_Grab" || s == "s_GrabTargeting" || s == "s_Carry"; }

// Interactions where the game steps and turns Sam into place (doors, pickups, keypads, locks, ...).
// PLAYTEST-5c (stealth door): "It snapped Sam to a specific position and turned the camera right, felt very
// unnatural": in these the camera glides to his new spot and the view keeps its world heading.
bool IsInteractState(const std::string& s) {
  return s == "s_OpenDoor" || s == "s_OpenDoorStealth" || s == "S_Pickup" || s == "s_InteractWithObject" || s == "s_KeyPadInteract" ||
         s == "s_PickLock" || s == "s_BreakLock" || s == "s_Computer" || s == "s_Keyboard" || s == "s_HackWire" || s == "s_Valve" ||
         s == "s_GrabEquipment" || s == "s_MedKit" || s == "s_OpenWindow";
}

// States where Sam walks on the ground and the stick is steered by the head or hand direction. In
// every other state (ladders, pipes, ledges, hand-over-hand, ...) the game reads the stick in its own
// frame (forward = up the ladder), so it passes through unrotated (PLAYTEST-4a: on a ladder "up goes
// up ... no matter what direction I'm facing"). Unknown/empty state counts as ground.
// Interactions where your view stays where you stood while the game steps Sam into place (user,
// 2026-10-29: "when I hold the grip on the door handle it won't move me"); Sam walks back after.
bool IsStayPutState(const std::string& s) { return s == "s_OpenDoorStealth"; }

// Wall hugging (s_SideToWall, PLAYTEST-5f): the view glides to the wall and faces away from it.
bool IsWallState(const std::string& s) { return s == "s_SideToWall"; }

// 9e (user: crawling into the level 2 grate "turns the player around ... Have the player face the same direction they're
// facing when starting the crawl"): in a vent the game turns Sam to the vent's own way; the view keeps its heading there
// (camera_hook ViewYawLock), the turn stick turns the view only and the stick moves him where the view looks.
bool IsCrawlState(const std::string& s) { return s == "s_Vent"; }

// Climbing and hanging moves driven by the hands (user, 2026-10-29): grip and pull, like climbing for real.
// Hanging with the legs up (s_HandOverHandFeetUp) leaves the hands free: the stick moves Sam there.
bool IsHandClimbState(const std::string& s) {
  return s == "s_NarrowLadder" || s == "s_HandOverHand" || s == "s_Ledge" || s == "s_Pipe";
}

bool IsGroundState(const std::string& s) {
  return s.empty() || s == "s_PlayerWalking" || s == "s_FirstPersonTargeting" || s == "s_Targeting" || IsHoldingState(s) ||
         s == "s_PlayerSniping";
}

int CrouchDecision(bool physicallyCrouched, bool samCrouched, double headDropM, double thresholdM) {
  if (!physicallyCrouched && !samCrouched && headDropM > thresholdM) return +1;
  if (physicallyCrouched && samCrouched && headDropM < thresholdM - 0.1) return -1;  // 10 cm of hysteresis.
  return 0;
}

}  // namespace scctvr::comfort
