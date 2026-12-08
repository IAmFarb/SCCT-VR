#pragma once
#include <string>
#include <cstdint>

#include "core/xr_math.h"

// Stage 8, the HUD on Sam's wrist (user, 2026-11-09). The game's own HUD is drawn into a hidden texture
// (render/device_hooks, 8b); xr_session shows a piece of it on a watch on the back of the left wrist:
// - the light and sound meters (the game's bottom-right panel), normally;
// - its quick inventory (the item boxes and the line naming them), while the right stick click holds it open - the
//   right index fingertip over the watch steers the game's menu pointer, the right trigger (or the click again) lets go,
//   which picks ("when the right stick is clicked these boxes ... appear where a watch would be on the left hand");
// - its interaction menu, while the game shows it (the interact button held with several choices) - the fingertip
//   picks a row, the right trigger chooses it ("when this menu would pop up have it replace what is on the left wrist
//   and allow the player to select items with their finger and clicking the trigger").
namespace scctvr::wrist {

enum Mode : int { kMeters = 0, kInventory = 1, kInteract = 2, kModes = 3 };

// Game thread, each gameplay tick. menuTap: the menu button was pressed this tick; interactHeld: the interact button.
void OnPlayerTick(uintptr_t controller, bool menuTap, bool interactHeld);
bool MenuOpen();          // The quick inventory is held open (the right trigger picks, it doesn't fire).
bool SuppressInteract();  // The interact button is let go of for the game (a row was chosen on the watch).
bool TakesTrigger();      // 8g: the right trigger chooses on the watch now (it does not fire).
Mode CurrentMode();
// 9a: the hand that picks on the watch and moves it (input::kLeft / kRight): the one not wearing it (hud.watch_hand).
int PickHand();

// Render thread: where the watch is and how big (tracking space). False when hidden. SetAspect: the shown piece's
// width / height (xr_session knows it), so the finger maps onto it.
struct View {
  Mode mode = kMeters;
  xrmath::Quat orientation{0, 0, 0, 1};
  xrmath::Vec3 position{0, 0, 0};
  double width = 0.08;  // Metres (the height follows the piece's shape).
  int highlight = -1;   // Interaction menu: the row under the finger.
};
bool Get(View& out);
bool GetHealth(View& out);  // 8g: the health bar on the right wrist.
bool PromptText(std::string& out);  // 8h: a mission prompt's words for the watch (false: none).
void SetAspect(Mode mode, double aspect);

}  // namespace scctvr::wrist
