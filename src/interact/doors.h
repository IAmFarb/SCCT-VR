#pragma once
#include <cstdint>

// Stage 5 doors (PLAYTEST-5c), v4:
//   click grip on the handle, or tap interact  -> the door opens (a Trigger from Sam) or closes (its
//                                                 DoClose) by itself; Sam stays put;
//   hold grip, or hold interact                -> Sam's own stealth door mode, chosen the way the player
//                                                 does it (hold Interaction, wheel one notch down,
//                                                 release); while gripping, pushing the hand forward /
//                                                 pulling it back eases the door open / shut.
namespace scctvr::doors {

// Every gameplay tick, before buttons. `interactHeld`: the interact action is pressed now.
void OnPlayerTick(uintptr_t controller, bool interactHeld);
// Every gameplay tick from touch, with the grips (hysteresis applied) per hand.
void OnGrips(uintptr_t controller, const bool grips[2]);
// True while the interact button is being used for a door: don't also press the game's Interaction.
bool ConsumingInteract();
// Touch found a door interaction for a gripping hand. False if it isn't a door we drive.
bool GripDoor(uintptr_t controller, uintptr_t interaction, int hand);
// The door interaction whose handle is nearest a hand (world position), within `reach` (world units), from
// any side or angle; 0 if none. `dist` gets its distance.
uintptr_t NearestHandle(uintptr_t controller, const double hand[3], double reach, double& dist);
// In stealth door mode with the hand driving: the forward input this tick (-1..1).
bool StealthDrive(float& forward);
// 9c: the door wheel's unlocked-door choices: the game's stealth opening (then pushed by this hand on its handle) or its bash.
// 9d: `row`: the menu row the wheel expects it on (-1: the old fixed notches); the game's built menu is checked first.
void BeginMenuOption(uintptr_t controller, int hand, uintptr_t door, bool bash, int row = -1);
bool DoorHand(int hand);  // 9c: this hand drives a door now (its grip belongs to the door).
// 9d: open (or close) an unlocked door by itself, Sam staying put; false for a locked one.
bool SwingDoor(uintptr_t controller, uintptr_t door);

// Pure helpers (unit-tested), yaw in UE units (65536 = 360 deg). IsOpenYaw: more than ~8 deg off closed.
bool IsOpenYaw(int32_t yaw, int32_t closedYaw);
int32_t YawTowards(double fromX, double fromY, double toX, double toY);
// The door yaw for a hand swinging around the hinge: the start yaw plus the hand's swing, kept between
// the closed and opened yaws.
int32_t DragYaw(int32_t startYaw, int32_t handStartYaw, int32_t handYaw, int32_t closedYaw, int32_t openedYaw);

}  // namespace scctvr::doors
