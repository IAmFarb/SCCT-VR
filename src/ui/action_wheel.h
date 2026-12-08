#pragma once
#include <cstdint>

// 9c: the door action wheel and the tarp knife cut (pure parts: ui/action_wheel_logic).
//   Wheel: gripping at a door the game itself handles (a locked one) opens the game's own interaction menu (its
//   Interaction key held, as the player does) and shows its choices (pick lock, break lock, optic cable...) as a ring of
//   goggle lenses at that hand. Glide the hand towards a lens (it lights up), let go of the grip to choose it; let go in
//   the middle to cancel. If the game opens no menu there, its one action is used, as before.
//   Knife cut: gripping a tarp the game offers to cut (or pressing interact there) brings up a glowing green circle on it
//   with a line down from it. Push the knife's tip into the circle, then draw it down the line to the arrow: the game's
//   own cut runs, sped up (input.knife_cut_anim_speed).
namespace scctvr::actionwheel {

// From touch, when a grip at a door would use the game's interaction: true if the wheel took the grip.
// 9c: the wheel comes up after input.door_wheel_hold_ms (1 s) of grip; let go sooner and `chosen` (the interaction the
// grip was at, 0: the one the game lists) is used as a plain grip always did.
bool OpenAtDoor(uintptr_t controller, int hand, uintptr_t chosen);
// 9c: from the door module, an unlocked door's handle held 2 s: OPEN DOOR STEALTH / BASH DOOR.
bool OpenStealthWheel(uintptr_t controller, int hand, uintptr_t door, uintptr_t interaction);
// From touch, before it uses an interaction: true if it's a tarp to cut, whose circle is now shown.
bool ArmTarp(uintptr_t controller, uintptr_t interaction);
bool Holding(int hand);  // The wheel has this hand's grip (until it's let go of).
bool TakesInteract();    // The interact button is the tarp circle's now (not the game's own cut).
bool TarpArmed();        // 9c: the tarp's cut circle is up (its marker is hidden meanwhile).
// Every gameplay tick, after touch: the wheel's glide and release, and the tarp cut. `grips`: the hands' grips as they
// are (the wheel's own included); interactPressed: the interact button went down this tick.
void OnPlayerTick(uintptr_t controller, const bool grips[2], bool interactPressed);
void Close();  // Menus / cinematics: put away.

// 9d: the game's door menu rows are EDoorInteraction.eDoorActions (EchelonIngredient.u).
enum DoorAction { kActOpen = 0, kActOpenSlide, kActStealth, kActBash, kActBreak, kActClose, kActCloseSlide, kActPick, kActOptic };
// The row `action` has in the interaction menu the game has built (EPlayerController.m_arrMenus), or -1 when that list
// isn't readable or doesn't hold it. Used by the menu macros to scroll to the right row.
int GameMenuRow(uintptr_t controller, int action);

// 9d: while the game's tarp cut plays, its script events are passed here (camera_hook's ProcessEvent), to see its notifies.
bool WatchingEvents();
void OnGameEvent(uintptr_t self, uintptr_t function);

}  // namespace scctvr::actionwheel
