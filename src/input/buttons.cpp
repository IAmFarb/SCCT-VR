// Stage 3: controller buttons -> the game's own keys.
// The simplest faithful route: hold the key the game's default bindings already use
// (SplinterCell3User.ini) for exactly as long as the controller button is held, sent with SendInput
// from inside the game (it arrives like the real keyboard/mouse; B -> Escape already works this way).
// So every action keeps the game's own behaviour: taps, holds (crouch-walk, the quick-inventory
// wheel), and contextual Interaction. Runs from PlayerTick (gameplay only); a watchdog driven from
// every Draw releases everything in menus, when ticks stop, or when the game loses focus.
#include "input/buttons.h"

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

#include "core/ticks.h"
#include "diagnostics/log.h"

namespace scctvr::buttons {
namespace {

enum class Kind { Key, MouseLeft, MouseRight };

struct GameButton {
  const char* action;  // bindings.json action name
  Kind kind;
  WORD vk;             // Kind::Key only
  const char* gameAlias;
  bool down = false;
  DWORD tapUntil = 0;  // Held until then by Tap() (mod-initiated presses, e.g. physical crouch).
  bool forced = false;  // 8b: held by SetHeld() (the wrist menu holds the quick inventory open).
};

// Default SCCT key bindings (SplinterCell3User.ini, [Engine.Input]).
GameButton g_buttons[] = {
    {"fire", Kind::MouseLeft, 0, "Fire (LeftMouse)"},
    {"alt_fire", Kind::MouseRight, 0, "AltFire (RightMouse)"},
    {"crouch", Kind::Key, 'C', "Duck (C)"},
    {"jump", Kind::Key, VK_LSHIFT, "Jump (Shift)"},
    {"interact", Kind::Key, VK_SPACE, "Interaction (Space)"},
    {"reload", Kind::Key, 'R', "Reload (R)"},
    {"night_vision", Kind::Key, 'O', "NightVision (O)"},
    {"thermal_vision", Kind::Key, 'P', "ThermalVision (P)"},
    {"eev_vision", Kind::Key, '4', "EEVMode (4)"},
    {"quick_inventory", Kind::Key, VK_LCONTROL, "QuickInventory (Ctrl)"},
    {"wall_hug", Kind::Key, 'Q', "SwitchHand / SideToWall (Q)"},
    {"whistle", Kind::Key, 'V', "Whistle (V)"},
    {"scope", Kind::Key, 'E', "Scope (E)"},
    {"objectives", Kind::Key, VK_F1, "OpsatMenu (F1)"},      // 8g: left menu tap.
};

DWORD g_lastUpdate = 0;

bool GameFocused() {
  DWORD pid = 0;
  GetWindowThreadProcessId(GetForegroundWindow(), &pid);
  return pid == GetCurrentProcessId();
}

void Send(GameButton& b, bool down) {
  INPUT in{};
  if (b.kind == Kind::Key) {
    in.type = INPUT_KEYBOARD;
    in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(b.vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (down ? 0 : KEYEVENTF_KEYUP);
  } else {
    in.type = INPUT_MOUSE;
    if (b.kind == Kind::MouseLeft) in.mi.dwFlags = down ? MOUSEEVENTF_LEFTDOWN : MOUSEEVENTF_LEFTUP;
    else in.mi.dwFlags = down ? MOUSEEVENTF_RIGHTDOWN : MOUSEEVENTF_RIGHTUP;
  }
  SendInput(1, &in, sizeof(in));
  b.down = down;
  LOG_D("input", "button %s: %s %s", b.action, b.gameAlias, down ? "down" : "up");
}

}  // namespace

void Update(const input::ActionMap& map, const std::function<bool(const std::string&)>& suppressed) {
  g_lastUpdate = GetTickCount();
  const bool focused = GameFocused();
  for (GameButton& b : g_buttons) {
    const bool tapped = ticks::Before(b.tapUntil);
    const bool want = focused && ((map.Get(b.action).pressed && !(suppressed && suppressed(b.action))) || tapped || b.forced);
    if (want != b.down) Send(b, want);
  }
}

void Tap(const std::string& action) { TapFor(action, 120); }

void TapFor(const std::string& action, unsigned ms) {
  for (GameButton& b : g_buttons)
    if (action == b.action) b.tapUntil = ticks::In(ms);
}

void SetHeld(const std::string& action, bool held) {
  for (GameButton& b : g_buttons)
    if (action == b.action) b.forced = held;
}

std::vector<std::string> Held() {
  std::vector<std::string> out;
  for (const GameButton& b : g_buttons)
    if (b.down) out.push_back(b.action);
  return out;
}

void ReleaseAll() {
  for (GameButton& b : g_buttons)
    if (b.down) Send(b, false);
}

void Watchdog(bool screenContext) {
  if (screenContext || GetTickCount() - g_lastUpdate > 250 || !GameFocused()) ReleaseAll();
}

}  // namespace scctvr::buttons
