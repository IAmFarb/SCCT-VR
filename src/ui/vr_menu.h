#pragma once
#include <d3d9.h>

// Stage 9a, VR SETTINGS (user, 2026-11-15: "Make a 'VR Settings' option on the main menu in the style of the rest of the
// interactable options in the main menu. Same font and colors and sounds. Make sure that's toggleable options for comfort
// settings, an option to reset height, and an option to adjust where the HUD elements are on your wrists and what wrists
// they're on").
// The game's menu is a Flash-like movie (Ubisoft's "Magma") the mod can't add to, so the entry is drawn by the mod onto
// the game's own image, right after the game draws a main-menu frame (render/stereo) - in the headset and on the monitor
// alike - with the game's menu lettering (Data\Textures\Font\titre_*_integration.pcx), its light-grey-on-grey bars and
// pale green, and its own menu sounds (audio/menu_sounds). The laser points at it like at the game's own items
// (input/pointer asks Point; the trigger over it or over the open page is the mod's, not the game's).
// Pages: VR SETTINGS (Comfort, Height, Wrist HUD, Back), each a list of the settings as the game lists its own.
namespace scctvr::vrmenu {

// Render thread, after the game has drawn a main-menu frame onto the back buffer (not yet captured or presented).
void Draw(IDirect3DDevice9* dev);
void OnDeviceLost();  // Its texture and state block (D3DPOOL_DEFAULT) let go before the device resets.

// Render thread (the pointer, each frame before Draw).
bool Shown();   // The entry is on the screen (the main menu is up and ui.vr_menu is on).
bool IsOpen();  // The page is up: it takes the laser, the trigger and B; the game's menu gets none of them.
// The laser on the screen at (u, v) (onScreen false: not on it). True when it's on the entry or on the open page.
bool Point(bool onScreen, double u, double v);
void Select();  // The trigger: the entry opens the page; on the page, the row under the laser.
void Back();    // B with the page up: one page back (closed from the first).


}  // namespace scctvr::vrmenu
