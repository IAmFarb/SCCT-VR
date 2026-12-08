#include "input/action_map.h"

#include <cmath>

namespace scctvr::input {
namespace {

// Analog controls count as pressed above kOn and released below kOff (hysteresis).
constexpr float kOn = 0.6f, kOff = 0.4f;

std::vector<std::string> Split(const std::string& s, char sep) {
  std::vector<std::string> out;
  size_t start = 0;
  for (size_t i = 0; i <= s.size(); ++i) {
    if (i == s.size() || s[i] == sep) {
      out.push_back(s.substr(start, i - start));
      start = i + 1;
    }
  }
  return out;
}

}  // namespace

std::vector<ActionMap::Term> ActionMap::Parse(const std::string& binding) {
  std::vector<Term> terms;
  for (const std::string& part : Split(binding, '+')) {
    Term t;
    std::vector<std::string> bits = Split(part, '.');
    if (bits.size() < 2) continue;
    if (bits[0] == "left") t.hand = kLeft;
    else if (bits[0] == "right") t.hand = kRight;
    else if (bits[0] == "dominant") t.dominantRel = true;
    else if (bits[0] == "off") t.offRel = true;
    else continue;
    if (bits.back() == "long") {
      t.isLong = true;
      bits.pop_back();
    } else if (bits.back() == "tap") {  // 8g: let go before a long press (so the same button can have a .long job).
      t.isTap = true;
      bits.pop_back();
    }
    for (size_t i = 1; i < bits.size(); ++i) t.control += (i > 1 ? "." : "") + bits[i];
    terms.push_back(t);
  }
  return terms;
}

bool ActionMap::Load(const json::Value& doc, std::string& error) {
  bindings_.clear();
  const json::Value* actions = doc.Find("actions");
  if (!actions || !actions->IsObject()) {
    error = "bindings: no 'actions' object";
    return false;
  }
  for (const auto& [name, perFamily] : actions->obj) {
    if (name.empty() || name[0] == '$' || !perFamily.IsObject()) continue;
    for (const auto& [family, b] : perFamily.obj)
      if (b.type == json::Value::Type::String) bindings_[name][family] = b.s;
  }
  return true;
}

std::string ActionMap::BindingFor(const std::string& action) const {
  auto it = bindings_.find(action);
  if (it == bindings_.end()) return "";
  for (const std::string& f : {family_, std::string("generic"), std::string("touch")}) {
    auto b = it->second.find(f);
    if (b != it->second.end()) return b->second;
  }
  return "";
}

void ActionMap::Update(const HandControls hands[2], const std::string& family, int dominantHand, float dt) {
  family_ = family;
  const int dom = dominantHand == kLeft ? kLeft : kRight, off = 1 - dom;
  for (const auto& [name, unused] : bindings_) {
    ActionValue v;
    bool allHeld = true, anyLong = false, anyTap = false;
    std::vector<Term> terms = Parse(BindingFor(name));
    if (terms.empty()) allHeld = false;
    for (const Term& t : terms) {
      const HandControls& h = hands[t.dominantRel ? dom : t.offRel ? off : t.hand];
      const std::string& c = t.control;
      bool held = false;
      if (c == "thumbstick") {
        v.x = h.stickX;
        v.y = h.stickY;
        held = std::hypot(h.stickX, h.stickY) > kOn;
      } else if (c == "thumbstick.x") {
        v.x = h.stickX;
        held = std::fabs(h.stickX) > kOn;
      } else if (c == "thumbstick.y") {
        v.x = h.stickY;
        held = std::fabs(h.stickY) > kOn;
      } else if (c == "thumbstick.up" || c == "thumbstick.down") {  // 8g: pushed mostly up / down, past 0.75.
        const float y = c == "thumbstick.up" ? h.stickY : -h.stickY;
        bool& l = latched_[name + "/" + c];
        l = l ? y > 0.4f : (y > 0.75f && std::fabs(h.stickY) > 1.5f * std::fabs(h.stickX));
        held = l;
      } else if (c == "thumbstick.click") {
        held = h.stickClick;
      } else if (c == "trigger" || c == "grip") {
        const float a = c == "trigger" ? h.trigger : h.grip;
        v.x = a;
        bool& l = latched_[name + "/" + c];
        l = l ? a > kOff : a > kOn;
        held = l;
      } else if (c == "a" || c == "x") {
        held = h.primary;
      } else if (c == "b" || c == "y") {
        held = h.secondary;
      } else if (c == "menu" || c == "view") {
        held = h.menu;
      }  // Unknown controls (dpad, trackpad on Touch-style hardware) never press.
      allHeld = allHeld && held;
      anyLong = anyLong || t.isLong;
      anyTap = anyTap || t.isTap;
    }
    float& heldFor = heldFor_[name];
    const float before = heldFor;
    heldFor = allHeld ? heldFor + dt : 0.f;
    if (anyTap) {  // 8g: one tick on release, when let go before a long press.
      const bool tapped = !allHeld && before > 0.f && before < kLongPressSec;
      v.justPressed = v.pressed = tapped;
      values_[name] = v;
      continue;
    }
    const bool pressed = allHeld && (!anyLong || heldFor >= kLongPressSec);
    v.justPressed = pressed && !values_[name].pressed;
    v.pressed = pressed;
    values_[name] = v;
  }
}

ActionValue ActionMap::Get(const std::string& action) const {
  auto it = values_.find(action);
  return it == values_.end() ? ActionValue{} : it->second;
}

std::vector<std::string> ActionMap::Actions() const {
  std::vector<std::string> out;
  for (const auto& [name, unused] : bindings_) out.push_back(name);
  return out;
}

}  // namespace scctvr::input
