#include "sim/sim_script.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace scctvr::sim {
namespace {

constexpr double kPi = 3.14159265358979323846;

bool Num(const json::Value& v, double& out) {
  if (v.type != json::Value::Type::Number) return false;
  out = v.n;
  return true;
}

// {"pos": [x, y, z], "ypr": [yaw, pitch, roll]}; either part may be omitted (kept from before).
bool ReadPose(const json::Value& v, Pose& pose, std::string& error) {
  if (const json::Value* p = v.Find("pos")) {
    if (p->arr.size() != 3 || !Num(p->arr[0], pose.position.x) || !Num(p->arr[1], pose.position.y) ||
        !Num(p->arr[2], pose.position.z)) {
      error = "pos must be [x, y, z] in metres";
      return false;
    }
  }
  if (const json::Value* r = v.Find("ypr")) {
    double ypr[3] = {0, 0, 0};
    if (r->arr.empty() || r->arr.size() > 3) {
      error = "ypr must be [yaw, pitch, roll] in degrees";
      return false;
    }
    for (size_t i = 0; i < r->arr.size(); ++i)
      if (!Num(r->arr[i], ypr[i])) {
        error = "ypr must be numbers";
        return false;
      }
    pose.orientation = FromYawPitchRoll(ypr[0], ypr[1], ypr[2]);
  }
  return true;
}

// A hand: its pose plus controls. "a" = primary face button (A/X), "b" = secondary (B/Y).
bool ReadHand(const json::Value& v, Pose& pose, input::HandControls& c, std::string& error) {
  if (!ReadPose(v, pose, error)) return false;
  if (const json::Value* s = v.Find("stick")) {
    double x = 0, y = 0;
    if (s->arr.size() != 2 || !Num(s->arr[0], x) || !Num(s->arr[1], y)) {
      error = "stick must be [x, y]";
      return false;
    }
    c.stickX = static_cast<float>(x);
    c.stickY = static_cast<float>(y);
  }
  double d;
  if (const json::Value* t = v.Find("trigger"); t && Num(*t, d)) c.trigger = static_cast<float>(d);
  if (const json::Value* g = v.Find("grip"); g && Num(*g, d)) c.grip = static_cast<float>(d);
  if (const json::Value* b = v.Find("click")) c.stickClick = b->b;
  if (const json::Value* b = v.Find("a")) c.primary = b->b;
  if (const json::Value* b = v.Find("b")) c.secondary = b->b;
  if (const json::Value* b = v.Find("menu")) c.menu = b->b;
  return true;
}

bool ReadCheck(const std::string& key, const json::Value& v, Check& c, std::string& error) {
  c.key = key;
  if (key == "moved_min_m" || key == "moved_max_m" || key == "turned_min_deg" || key == "turned_max_deg" ||
      key == "eye_below" || key == "eye_above" || key == "eye_changed_min" || key == "eye_changed_max") {
    if (!Num(v, c.number)) {
      error = key + " needs a number";
      return false;
    }
  } else if (key == "screen" || key == "goggles_down") {
    if (v.type != json::Value::Type::Bool) {
      error = key + " needs true or false";
      return false;
    }
    c.flag = v.b;
  } else if (key == "buttons_down" || key == "buttons_up") {
    for (const json::Value& a : v.arr) c.list.push_back(a.s);
  } else {
    error = "unknown check '" + key + "'";
    return false;
  }
  return true;
}

double WrapDeg(double d) {
  while (d > 180) d -= 360;
  while (d < -180) d += 360;
  return d;
}

bool Has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

}  // namespace

xrmath::Quat FromYawPitchRoll(double yawDeg, double pitchDeg, double rollDeg) {
  const double y = yawDeg * kPi / 360, p = pitchDeg * kPi / 360, r = rollDeg * kPi / 360;  // Half angles.
  const xrmath::Quat qy{0, std::sin(y), 0, std::cos(y)}, qp{std::sin(p), 0, 0, std::cos(p)}, qr{0, 0, std::sin(r), std::cos(r)};
  return xrmath::Mul(xrmath::Mul(qy, qp), qr);
}

bool Script::Load(const json::Value& doc, std::string& error) {
  steps_.clear();
  if (const json::Value* n = doc.Find("name")) name_ = n->s;
  const json::Value* steps = doc.Find("steps");
  if (!steps || steps->arr.empty()) {
    error = "no steps";
    return false;
  }
  State cur = initial_;
  double lastT = -1;
  for (size_t i = 0; i < steps->arr.size(); ++i) {
    const json::Value& s = steps->arr[i];
    Step step;
    const json::Value* t = s.Find("t");
    if (!t || !Num(*t, step.t) || step.t < lastT) {
      error = "step " + std::to_string(i) + ": t missing or going backwards";
      return false;
    }
    lastT = step.t;
    if (const json::Value* n = s.Find("note")) step.note = n->s;
    if (const json::Value* m = s.Find("mark")) step.mark = m->b;
    if (const json::Value* h = s.Find("head"); h && !ReadPose(*h, cur.head, error)) {
      error = "step " + std::to_string(i) + " head: " + error;
      return false;
    }
    const char* hands[2] = {"left", "right"};
    for (int k = 0; k < 2; ++k)
      if (const json::Value* h = s.Find(hands[k]); h && !ReadHand(*h, cur.hand[k], cur.controls[k], error)) {
        error = "step " + std::to_string(i) + " " + hands[k] + ": " + error;
        return false;
      }
    step.state = cur;
    if (const json::Value* c = s.Find("check")) {
      for (const auto& [key, val] : c->obj) {
        Check check;
        if (!ReadCheck(key, val, check, error)) {
          error = "step " + std::to_string(i) + ": " + error;
          return false;
        }
        step.checks.push_back(check);
      }
    }
    steps_.push_back(step);
  }
  return true;
}

const State& Script::At(double t) const {
  const State* s = &initial_;
  for (const Step& step : steps_) {
    if (step.t > t) break;
    s = &step.state;
  }
  return *s;
}

bool Evaluate(const Check& c, const Probes& mark, const Probes& now, std::string& detail) {
  char buf[160];
  if (!now.valid) {
    detail = "no game state (not in a level?)";
    return false;
  }
  const double moved = std::hypot(now.x - mark.x, now.y - mark.y) / 100.0;  // 100 units per metre.
  const double turned = std::fabs(WrapDeg(now.yawDeg - mark.yawDeg));
  bool ok = false;
  if (c.key == "moved_min_m" || c.key == "moved_max_m") {
    ok = c.key == "moved_min_m" ? moved >= c.number : moved <= c.number;
    snprintf(buf, sizeof(buf), "moved %.2f m", moved);
  } else if (c.key == "turned_min_deg" || c.key == "turned_max_deg") {
    ok = c.key == "turned_min_deg" ? turned >= c.number : turned <= c.number;
    snprintf(buf, sizeof(buf), "turned %.1f deg", turned);
  } else if (c.key == "eye_below" || c.key == "eye_above") {
    ok = c.key == "eye_below" ? now.eyeHeight < c.number : now.eyeHeight > c.number;
    snprintf(buf, sizeof(buf), "eye height %.1f", now.eyeHeight);
  } else if (c.key == "eye_changed_max") {
    ok = std::fabs(now.eyeHeight - mark.eyeHeight) <= c.number;
    snprintf(buf, sizeof(buf), "eye height %.1f -> %.1f", mark.eyeHeight, now.eyeHeight);
  } else if (c.key == "eye_changed_min") {
    ok = std::fabs(now.eyeHeight - mark.eyeHeight) >= c.number;
    snprintf(buf, sizeof(buf), "eye height %.1f -> %.1f", mark.eyeHeight, now.eyeHeight);
  } else if (c.key == "goggles_down") {
    ok = now.gogglesDown == c.flag;
    snprintf(buf, sizeof(buf), "goggles %s", now.gogglesDown ? "down" : "up");
  } else if (c.key == "screen") {
    ok = now.screen == c.flag;
    snprintf(buf, sizeof(buf), "screen moment %s", now.screen ? "yes" : "no");
  } else if (c.key == "buttons_down" || c.key == "buttons_up") {
    ok = true;
    for (const std::string& b : c.list) ok = ok && (Has(now.buttonsDown, b) == (c.key == "buttons_down"));
    std::string held;
    for (const std::string& b : now.buttonsDown) held += (held.empty() ? "" : ",") + b;
    snprintf(buf, sizeof(buf), "held [%s]", held.c_str());
  } else {
    snprintf(buf, sizeof(buf), "unknown check");
  }
  detail = buf;
  return ok;
}

}  // namespace scctvr::sim
