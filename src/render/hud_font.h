#pragma once
#include <cstdint>
#include <string>
#include <vector>

// The game's own HUD font (user, 2026-11-03: "find the games font for the ammo count and use that font"):
// Data\Textures\Font\txt_hud.pcx, a 512x128 sheet of 12-pixel glyphs in cells ruled off by the colour of its top-left
// pixel, in character order from the space (32). Read from the game folder, never changed.
namespace scctvr::hudfont {

// Draws `text` centred in a w x h BGRA image (clear background, a dark outline round the letters), scaled up by whole
// pixels to fit. False if the sheet couldn't be read.
bool Render(const std::string& text, uint32_t w, uint32_t h, std::vector<uint8_t>& bgra);

// 9a: the main menu's lettering (Data\Textures\Font\titre_regular_integration.pcx, or titre_bold_integration.pcx):
// `text` (lower case drawn as the sheet's small capitals) as one line of coverage, 0..255 per pixel, at the sheet's own
// size (w x h). False if the sheet couldn't be read.
bool MenuLine(const std::string& text, bool bold, std::vector<uint8_t>& coverage, int& w, int& h);

}  // namespace scctvr::hudfont
