#include "core/json.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace scctvr::json {
namespace {

class Parser {
 public:
  explicit Parser(const std::string& text) : t_(text) {}

  bool Run(Value& out, std::string& error) {
    if (!ParseValue(out, 0)) {
      error = "line " + std::to_string(Line()) + ": " + err_;
      return false;
    }
    SkipWs();
    if (i_ != t_.size()) {
      error = "line " + std::to_string(Line()) + ": unexpected text after the end";
      return false;
    }
    return true;
  }

 private:
  const std::string& t_;
  size_t i_ = 0;
  std::string err_;

  size_t Line() const {
    size_t line = 1;
    for (size_t k = 0; k < i_ && k < t_.size(); ++k) line += t_[k] == '\n';
    return line;
  }
  bool Fail(const char* msg) {
    err_ = msg;
    return false;
  }
  void SkipWs() {
    while (i_ < t_.size() && (t_[i_] == ' ' || t_[i_] == '\t' || t_[i_] == '\r' || t_[i_] == '\n')) ++i_;
  }
  bool Literal(const char* word) {
    size_t len = strlen(word);
    if (t_.compare(i_, len, word) != 0) return false;
    i_ += len;
    return true;
  }

  bool ParseValue(Value& v, int depth) {
    if (depth > 64) return Fail("nested too deeply");
    SkipWs();
    if (i_ >= t_.size()) return Fail("unexpected end of file");
    char c = t_[i_];
    if (c == '{') return ParseObject(v, depth);
    if (c == '[') return ParseArray(v, depth);
    if (c == '"') { v.type = Value::Type::String; return ParseString(v.s); }
    if (Literal("true")) { v.type = Value::Type::Bool; v.b = true; return true; }
    if (Literal("false")) { v.type = Value::Type::Bool; v.b = false; return true; }
    if (Literal("null")) { v.type = Value::Type::Null; return true; }
    if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber(v);
    return Fail("expected a value");
  }

  bool ParseNumber(Value& v) {
    const char* start = t_.c_str() + i_;
    char* end = nullptr;
    v.n = strtod(start, &end);
    if (end == start) return Fail("bad number");
    i_ += end - start;
    v.type = Value::Type::Number;
    return true;
  }

  bool ParseString(std::string& out) {
    ++i_;  // opening quote
    out.clear();
    while (i_ < t_.size()) {
      char c = t_[i_++];
      if (c == '"') return true;
      if (c != '\\') { out += c; continue; }
      if (i_ >= t_.size()) break;
      char e = t_[i_++];
      switch (e) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          if (i_ + 4 > t_.size()) return Fail("bad \\u escape");
          unsigned code = strtoul(t_.substr(i_, 4).c_str(), nullptr, 16);
          i_ += 4;
          out += code < 0x80 ? static_cast<char>(code) : '?';
          break;
        }
        default: return Fail("bad escape in string");
      }
    }
    return Fail("unterminated string");
  }

  bool ParseArray(Value& v, int depth) {
    ++i_;
    v.type = Value::Type::Array;
    SkipWs();
    if (i_ < t_.size() && t_[i_] == ']') { ++i_; return true; }
    for (;;) {
      Value item;
      if (!ParseValue(item, depth + 1)) return false;
      v.arr.push_back(std::move(item));
      SkipWs();
      if (i_ < t_.size() && t_[i_] == ',') { ++i_; continue; }
      if (i_ < t_.size() && t_[i_] == ']') { ++i_; return true; }
      return Fail("expected ',' or ']'");
    }
  }

  bool ParseObject(Value& v, int depth) {
    ++i_;
    v.type = Value::Type::Object;
    SkipWs();
    if (i_ < t_.size() && t_[i_] == '}') { ++i_; return true; }
    for (;;) {
      SkipWs();
      if (i_ >= t_.size() || t_[i_] != '"') return Fail("expected a \"key\"");
      std::string key;
      if (!ParseString(key)) return false;
      SkipWs();
      if (i_ >= t_.size() || t_[i_] != ':') return Fail("expected ':' after key");
      ++i_;
      Value item;
      if (!ParseValue(item, depth + 1)) return false;
      v.obj[key] = std::move(item);
      SkipWs();
      if (i_ < t_.size() && t_[i_] == ',') { ++i_; continue; }
      if (i_ < t_.size() && t_[i_] == '}') { ++i_; return true; }
      return Fail("expected ',' or '}'");
    }
  }
};

}  // namespace

const Value* Value::Find(const std::string& key) const {
  if (type != Type::Object) return nullptr;
  auto it = obj.find(key);
  return it == obj.end() ? nullptr : &it->second;
}

bool Parse(const std::string& text, Value& out, std::string& error) {
  std::string body = text;
  if (body.size() >= 3 && body.compare(0, 3, "\xEF\xBB\xBF") == 0) body.erase(0, 3);  // UTF-8 BOM
  out = Value{};
  return Parser(body).Run(out, error);
}

bool ParseFile(const std::wstring& path, Value& out, std::string& error) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) {
    error = "can't open file";
    return false;
  }
  std::string text;
  char buf[4096];
  size_t got;
  while ((got = fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, got);
  fclose(f);
  return Parse(text, out, error);
}

}  // namespace scctvr::json
