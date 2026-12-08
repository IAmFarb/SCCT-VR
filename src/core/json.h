#pragma once
#include <map>
#include <memory>
#include <string>
#include <vector>

// Minimal JSON reader for the mod's own config files (schema, defaults, user settings).
// Not a general-purpose library: no \u escapes beyond ASCII, numbers are doubles.
namespace scctvr::json {

struct Value {
  enum class Type { Null, Bool, Number, String, Array, Object };
  Type type = Type::Null;
  bool b = false;
  double n = 0.0;
  std::string s;
  std::vector<Value> arr;
  std::map<std::string, Value> obj;  // Sorted keys; source order isn't needed.

  bool IsObject() const { return type == Type::Object; }
  const Value* Find(const std::string& key) const;
};

// Returns false and fills `error` (with line number) on malformed input.
bool Parse(const std::string& text, Value& out, std::string& error);
bool ParseFile(const std::wstring& path, Value& out, std::string& error);

}  // namespace scctvr::json
