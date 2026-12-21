#pragma once
#include <cstdint>

// Virtual mouse and keyboard at the DirectInput 8 layer (Stage 3). SCCT reads the mouse and keyboard
// through DirectInput, which ignores Windows cursor moves and injected input from other processes
// (tested 2026-10-27). Hooking IDirectInputDevice8::GetDeviceState/GetDeviceData from inside the game
// lets the mod add its own deltas, buttons and keys to what the game reads; the real devices keep
// working alongside.
namespace scctvr::dinput {

bool Install();  // Hooks the shared DirectInput 8 device methods (any thread, once).

// Mouse: deltas accumulate until the game's next mouse read consumes them.
void AddMouseDelta(int dx, int dy);
void AddMouseWheel(int dz);  // 8o: the wheel (120 a notch), as the game reads it through DirectInput.
void SetMouseButton(int button, bool down);  // 0 = left, 1 = right, 2 = middle.
// Keyboard by DirectInput scan code (DIK_*); held until released.
void SetKey(uint8_t dik, bool down);

// The pointer position the game itself last set with SetCursorPos (screen pixels), if within 1 s.
// PLAYTEST-3b run 4: SCCT recentres the Windows cursor to the screen centre every frame (mouse
// capture), so this is NOT the menu pointer.
bool GameCursor(long& x, long& y);
// 9f: when the game last called SetCursorPos (GetTickCount; 0 = never) - every frame while one of its pointer screens
// (menus, computers, the objectives screen) is up, not in play.
unsigned long GameCursorTick();

// Relative mouse motion the game received as raw input since the last call (real + injected).
void TakeRawMouseMotion(long& dx, long& dy);

// Everything the game's mouse moved in total (real + injected) since the last call, for cursor tracking.
void TakeObservedMouseMotion(long& dx, long& dy);

}  // namespace scctvr::dinput
