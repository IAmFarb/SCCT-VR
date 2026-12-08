#pragma once
#include <map>
#include <string>
#include <vector>

#include "core/json.h"

// Settings and feature flags, driven by config/schema.json.
// Layering: schema defaults <- defaults.json <- defaults.json profile <- user.json.
// Every value is validated against the schema; a bad value logs a warning and keeps the default.
namespace scctvr::config {

struct Setting {
  enum class Kind { Bool, Float, Enum };
  Kind kind = Kind::Bool;
  bool b = false;
  double f = 0.0;
  std::string e;
  // Schema constraints.
  double min = -1e300, max = 1e300;
  std::vector<std::string> values;
};

struct Config {
  std::map<std::string, Setting> settings;
  std::map<std::string, bool> features;
  std::string profile;                // Active profile name, empty for none.
  std::vector<std::string> warnings;  // Validation problems, for the log.
  bool userFileBroken = false;        // user.json exists but isn't valid JSON (hot reload keeps the old settings).

  bool GetBool(const std::string& key, bool fallback = false) const;
  double GetFloat(const std::string& key, double fallback = 0.0) const;
  std::string GetEnum(const std::string& key, const std::string& fallback = "") const;
  bool Feature(const std::string& name) const;  // Unknown features are off.
};

// Builds the schema-default config. Returns false on a broken schema (the mod then stays flat).
bool LoadSchema(const json::Value& schema, Config& out, std::string& error);

// Applies an override layer (defaults.json or user.json). Never fails: problems become warnings.
void ApplyLayer(const json::Value& layer, const std::string& layerName, Config& cfg);

// Full load from a directory holding schema.json, defaults.json and (optionally) user.json.
bool LoadFromDir(const std::wstring& dir, Config& out, std::string& error);

// Human-readable list of settings that differ between two configs (for hot-reload logging).
std::vector<std::string> Diff(const Config& before, const Config& after);

}  // namespace scctvr::config
