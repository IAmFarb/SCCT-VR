#pragma once
#include <cstdint>

// Stage 5: the user's logo floating at nearby interactable objects that aren't doors.
namespace scctvr::markers {

void OnPlayerTick(uintptr_t controller);  // Gameplay ticks: refresh the marker positions.
void Clear();                             // Menus/cinematics: none.

}  // namespace scctvr::markers
