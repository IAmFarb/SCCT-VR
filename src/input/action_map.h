#pragma once
#include <map>
#include <string>
#include <vector>

#include "core/json.h"

// Action map (Stage 3): named game actions -> controls, per controller family, from
// config/bindings.json. Pure logic, unit-tested; knows nothing about OpenXR.
//
// A binding is "<hand>.<control>[.long]" or several joined with "+" (all must be held).
//   hand:    left | right | dominant | off   (dominant/off resolved from input.dominant_hand)
//   control: thumbstick | thumbstick.x | thumbstick.y | thumbstick.click | trigger | grip |
//            a | x (primary face button) | b | y (secondary face button) | menu | view (= menu)
//   .long:   pressed only after being held kLongPressSec.
// Lookup order per action: detected family, then "generic", then "touch".
namespace scctvr::input {

constexpr int kLeft = 0, kRight = 1;
constexpr float kLongPressSec = 0.6f;

struct HandControls {
  float stickX = 0, stickY = 0;
  bool stickClick = false;
  float trigger = 0, grip = 0;
  bool primary = false, secondary = false, menu = false;
};

struct ActionValue {
  float x = 0, y = 0;    // Axes (sticks) or analog value in x (trigger/grip).
  bool pressed = false;  // Digital state (with thresholds for analog controls).
  bool justPressed = false;
};

class ActionMap {
 public:
  // Loads `actions` from a bindings.json document. Returns false on a malformed file.
  bool Load(const json::Value& doc, std::string& error);
  // Per frame: raw controls for both hands, family ("touch", "index", ...), dominant hand, dt.
  void Update(const HandControls hands[2], const std::string& family, int dominantHand, float dt);
  ActionValue Get(const std::string& action) const;
  std::vector<std::string> Actions() const;
  // The binding string chosen for an action with the current family (for logs and the menu).
  std::string BindingFor(const std::string& action) const;

 private:
  struct Term { int hand = -1; bool dominantRel = false, offRel = false; std::string control; bool isLong = false, isTap = false; };
  std::map<std::string, std::map<std::string, std::string>> bindings_;  // action -> family -> binding
  std::map<std::string, ActionValue> values_;
  std::map<std::string, float> heldFor_;  // action -> seconds held (for .long)
  std::map<std::string, bool> latched_;   // analog hysteresis per action
  std::string family_;

  static std::vector<Term> Parse(const std::string& binding);
};

}  // namespace scctvr::input
