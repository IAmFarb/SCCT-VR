#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "input/action_map.h"

// Stage 5c: touch to interact. Squeeze grip with a hand near a door, keypad, switch, pickup, ...:
// the nearest of the game's available interactions (PlayerController.IManager) within reach of that
// hand becomes the selected one and the game's own Interaction runs, so Sam does the game's action.
namespace scctvr::touch {

// From locomotion before buttons. `grips`: grip pressed per hand ([kLeft], [kRight]), already with
// hysteresis; hands holding the goggles are skipped by the caller.
void OnPlayerTick(uintptr_t controller, const bool grips[2], const bool skip[2]);
bool Holding(int hand);  // This hand's grip started an interaction: don't also fire its own action.
bool RecentLunge(unsigned long ms);  // 7q: a lunge from a pipe (a takedown asked for) in the last ms.
// 8c: the game's interaction list (its interaction menu): how many, which is chosen, choose one.
int InteractionCount(uintptr_t controller);
int SelectedInteraction(uintptr_t controller);
void SelectInteraction(uintptr_t controller, int index);
uintptr_t InteractionAt(uintptr_t controller, int index);  // 8g: the i-th one offered (0 if none).
std::string InteractionText(uintptr_t interaction);  // 8h: the game's name for it, upper case ("" if none).
// 9c: the level's interactable things (pickups, switches, candles... - not doors, guards or exits), refreshed every 0.5 s:
// what the markers show while Sam aims (the game lists nothing then).
std::vector<uintptr_t> LevelInteractionsNow();

}  // namespace scctvr::touch
