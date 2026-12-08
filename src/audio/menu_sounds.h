#pragma once

// 9a (user: the VR SETTINGS entry with the main menu's "same font and colors and sounds"): the game's menu sounds are
// played by its sound engine (DARE, through DirectSound - the game folder's dsound.dll) from inside its Flash-like menu,
// so there's no call to ask for them. Instead they are learnt: while the main menu is up, every short one-shot sound the
// game starts is copied from its DirectSound buffer; the one that follows the laser's clicks is the "select" sound, the
// one that keeps coming with no click is the "hover" sound. Both are saved (SCCTVR\menu_sounds\*.wav) and loaded at the
// next launch, and VR SETTINGS plays them (winmm, from memory) on its own hover and clicks.
namespace scctvr::menusound {

enum Kind : int { kHover = 0, kSelect = 1, kKinds = 2 };

// Render thread, once the game's window exists: hooks the game's DirectSound buffers' Play (once) and loads saved sounds.
void Install();
// Render thread, each menu frame: whether the game's sounds are being listened to now (the main menu is up).
void SetListening(bool on);
// The pointer just sent a click to the game's menu (a sound following it is the select sound).
void NoteClick();
// VR SETTINGS: plays the game's own sound of that kind, if it has been learnt (ui.vr_menu_sounds, ui.vr_menu_volume).
void Play(Kind kind);
bool Have(Kind kind);

}  // namespace scctvr::menusound
