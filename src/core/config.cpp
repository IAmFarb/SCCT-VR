#include "core/config.h"

#include <windows.h>

#include <cstdio>

namespace scctvr::config {
namespace {

std::string Describe(const Setting& s) {
  char buf[64];
  switch (s.kind) {
    case Setting::Kind::Bool: return s.b ? "true" : "false";
    case Setting::Kind::Float: snprintf(buf, sizeof(buf), "%g", s.f); return buf;
    default: return "\"" + s.e + "\"";
  }
}

// Validates `v` against `s`'s schema and stores it. Returns an error message, or "" on success.
std::string Assign(Setting& s, const json::Value& v) {
  using T = json::Value::Type;
  switch (s.kind) {
    case Setting::Kind::Bool:
      if (v.type != T::Bool) return "expected true or false";
      s.b = v.b;
      return "";
    case Setting::Kind::Float:
      if (v.type != T::Number) return "expected a number";
      if (v.n < s.min || v.n > s.max) {
        char buf[96];
        snprintf(buf, sizeof(buf), "%g is outside %g..%g", v.n, s.min, s.max);
        return buf;
      }
      s.f = v.n;
      return "";
    case Setting::Kind::Enum:
      if (v.type != T::String) return "expected a text value";
      for (const auto& allowed : s.values)
        if (allowed == v.s) { s.e = v.s; return ""; }
      return "\"" + v.s + "\" isn't one of the allowed values";
  }
  return "unknown setting kind";
}

void ApplyValues(const json::Value& obj, const std::string& where, Config& cfg) {
  for (const auto& [key, v] : obj.obj) {
    if (key.empty() || key[0] == '$' || key == "profiles" || key == "profile" || key == "features") continue;
    auto it = cfg.settings.find(key);
    if (it == cfg.settings.end()) {
      cfg.warnings.push_back(where + ": unknown setting '" + key + "' ignored");
      continue;
    }
    std::string err = Assign(it->second, v);
    if (!err.empty())
      cfg.warnings.push_back(where + ": '" + key + "' " + err + "; keeping " + Describe(it->second));
  }
}

}  // namespace

bool Config::GetBool(const std::string& key, bool fallback) const {
  auto it = settings.find(key);
  return it != settings.end() && it->second.kind == Setting::Kind::Bool ? it->second.b : fallback;
}

double Config::GetFloat(const std::string& key, double fallback) const {
  auto it = settings.find(key);
  return it != settings.end() && it->second.kind == Setting::Kind::Float ? it->second.f : fallback;
}

std::string Config::GetEnum(const std::string& key, const std::string& fallback) const {
  auto it = settings.find(key);
  return it != settings.end() && it->second.kind == Setting::Kind::Enum ? it->second.e : fallback;
}

bool Config::Feature(const std::string& name) const {
  auto it = features.find(name);
  return it != features.end() && it->second;
}

bool LoadSchema(const json::Value& schema, Config& out, std::string& error) {
  using T = json::Value::Type;
  out = Config{};
  const json::Value* settings = schema.Find("settings");
  if (!settings || !settings->IsObject()) {
    error = "schema has no 'settings' object";
    return false;
  }
  for (const auto& [key, def] : settings->obj) {
    if (key.empty() || key[0] == '$') continue;
    const json::Value* type = def.Find("type");
    const json::Value* dflt = def.Find("default");
    if (!type || type->type != T::String || !dflt) {
      error = "schema entry '" + key + "' needs 'type' and 'default'";
      return false;
    }
    Setting s;
    if (type->s == "bool") {
      s.kind = Setting::Kind::Bool;
    } else if (type->s == "float") {
      s.kind = Setting::Kind::Float;
      if (const auto* mn = def.Find("min"); mn && mn->type == T::Number) s.min = mn->n;
      if (const auto* mx = def.Find("max"); mx && mx->type == T::Number) s.max = mx->n;
    } else if (type->s == "enum") {
      s.kind = Setting::Kind::Enum;
      const json::Value* values = def.Find("values");
      if (!values || values->type != T::Array || values->arr.empty()) {
        error = "schema enum '" + key + "' needs a non-empty 'values' list";
        return false;
      }
      for (const auto& v : values->arr) s.values.push_back(v.s);
    } else {
      error = "schema entry '" + key + "' has unknown type '" + type->s + "'";
      return false;
    }
    std::string err = Assign(s, *dflt);
    if (!err.empty()) {
      error = "schema default for '" + key + "': " + err;
      return false;
    }
    out.settings[key] = s;
  }
  if (const json::Value* features = schema.Find("features"); features && features->IsObject()) {
    for (const auto& [name, def] : features->obj) {
      if (name.empty() || name[0] == '$') continue;
      const json::Value* dflt = def.Find("default");
      out.features[name] = !dflt || dflt->type != T::Bool || dflt->b;  // Features default on.
    }
  }
  return true;
}

void ApplyLayer(const json::Value& layer, const std::string& layerName, Config& cfg) {
  if (!layer.IsObject()) {
    cfg.warnings.push_back(layerName + ": not a JSON object, ignored");
    return;
  }
  ApplyValues(layer, layerName, cfg);
  if (const json::Value* features = layer.Find("features"); features && features->IsObject()) {
    for (const auto& [name, v] : features->obj) {
      if (name.empty() || name[0] == '$') continue;
      if (!cfg.features.count(name))
        cfg.warnings.push_back(layerName + ": unknown feature '" + name + "' ignored");
      else if (v.type != json::Value::Type::Bool)
        cfg.warnings.push_back(layerName + ": feature '" + name + "' expected true or false");
      else
        cfg.features[name] = v.b;
    }
  }
  if (const json::Value* profile = layer.Find("profile"); profile && profile->type == json::Value::Type::String)
    cfg.profile = profile->s;
}

bool LoadFromDir(const std::wstring& dir, Config& out, std::string& error) {
  json::Value schema, defaults, user;
  std::string err;
  if (!json::ParseFile(dir + L"\\schema.json", schema, err)) {
    error = "schema.json: " + err;
    return false;
  }
  if (!LoadSchema(schema, out, error)) return false;

  if (json::ParseFile(dir + L"\\defaults.json", defaults, err))
    ApplyLayer(defaults, "defaults.json", out);
  else
    out.warnings.push_back("defaults.json: " + err + " (using schema defaults)");

  const std::wstring userPath = dir + L"\\user.json";
  bool haveUser = GetFileAttributesW(userPath.c_str()) != INVALID_FILE_ATTRIBUTES;
  if (haveUser && !json::ParseFile(userPath, user, err)) {
    out.warnings.push_back("user.json: " + err + " (ignored until fixed)");
    out.userFileBroken = true;
    haveUser = false;
  }
  // The profile is chosen in user.json but its values live in defaults.json.
  if (haveUser) {
    if (const auto* p = user.Find("profile"); p && p->type == json::Value::Type::String) out.profile = p->s;
  }
  if (!out.profile.empty()) {
    const json::Value* profiles = defaults.Find("profiles");
    const json::Value* chosen = profiles ? profiles->Find(out.profile) : nullptr;
    if (chosen)
      ApplyLayer(*chosen, "profile '" + out.profile + "'", out);
    else
      out.warnings.push_back("profile '" + out.profile + "' not found in defaults.json");
  }
  if (haveUser) ApplyLayer(user, "user.json", out);
  return true;
}

std::vector<std::string> Diff(const Config& before, const Config& after) {
  std::vector<std::string> changes;
  for (const auto& [key, s] : after.settings) {
    auto it = before.settings.find(key);
    if (it == before.settings.end() || Describe(it->second) != Describe(s))
      changes.push_back(key + " = " + Describe(s));
  }
  for (const auto& [name, on] : after.features) {
    auto it = before.features.find(name);
    if (it == before.features.end() || it->second != on)
      changes.push_back("feature " + name + " = " + (on ? "on" : "off"));
  }
  return changes;
}

}  // namespace scctvr::config
