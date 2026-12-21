#pragma once
#include <functional>
#include <string>
#include <vector>

#include "input/action_map.h"

// Controller buttons -> the game's default keys/mouse buttons, held while the button is held.
namespace scctvr::buttons {

// From PlayerTick, gameplay only. `suppressed` (optional): actions to hold released this tick (e.g. a grip
// that's holding the goggles, Stage 5a).
void Update(const input::ActionMap& map, const std::function<bool(const std::string&)>& suppressed = {});
void ReleaseAll();
std::vector<std::string> Held();          // Actions whose game key is held now (simulator checks).
void Tap(const std::string& action);      // Press an action's key for ~120 ms (applied by the next Update).
void TapFor(const std::string& action, unsigned ms);  // 9h: the same, held for `ms` (let go by itself).
void SetHeld(const std::string& action, bool held);  // 8b: hold an action's key down until released (next Updates).
void Watchdog(bool screenContext);         // Every Draw: releases in menus, without ticks, or unfocused.

}  // namespace scctvr::buttons
