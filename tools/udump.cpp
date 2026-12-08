// Read-only dump of Unreal Engine 2 packages (.u): every class with its parent, plus the members
// (properties, functions, states) of classes whose names contain a focus word.
// Usage: udump.exe <System dir> <output.md>
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <string>
#include <vector>

namespace {

const char* kFocus[] = {"LevelInfo", "GameInfo", "InteractObject", "InteractionManager", "BaseDoor", "Inventory", "DoorOpener", "Cam", "View", "PlayerController", "Pawn", "ESam", "HUD", "Input", "Console", "Canvas",
                        "Interface", "Goggle", "Vision", "Weapon", "SC20K", "Opsat", "OPSAT", "Listener"};

struct Reader {
  const std::vector<uint8_t>& b;
  size_t p = 0;
  bool bad = false;
  uint32_t U32() {
    if (p + 4 > b.size()) { bad = true; return 0; }
    uint32_t v;
    memcpy(&v, &b[p], 4);
    p += 4;
    return v;
  }
  int32_t I32() { return static_cast<int32_t>(U32()); }
  int32_t Compact() {  // FCompactIndex
    if (p >= b.size()) { bad = true; return 0; }
    uint8_t b0 = b[p++];
    int32_t v = b0 & 0x3F;
    if (b0 & 0x40) {
      for (int shift = 6; shift < 35; shift += 7) {
        if (p >= b.size()) { bad = true; return 0; }
        uint8_t x = b[p++];
        v |= (x & 0x7F) << shift;
        if (!(x & 0x80)) break;
      }
    }
    return (b0 & 0x80) ? -v : v;
  }
};

struct Export { int32_t cls, super, outer; std::string name; int32_t size = 0, offset = 0; };

// Classes whose embedded UnrealScript source (ScriptText) gets written to <srcDir>\<Class>.uc.
std::vector<std::string> g_sourceClasses;
std::wstring g_sourceDir;
struct Import { std::string cls, name; };

bool IsFocus(const std::string& n) {
  for (const char* f : kFocus)
    if (n.find(f) != std::string::npos) return true;
  return false;
}

std::string DumpPackage(const std::wstring& path, const std::string& file, std::string& summary) {
  std::ifstream in(path, std::ios::binary);
  std::vector<uint8_t> b((std::istreambuf_iterator<char>(in)), {});
  Reader r{b};
  char line[512];
  if (r.U32() != 0x9E2A83C1u) return "\n## " + file + "\nnot an Unreal package\n";
  uint16_t ver = static_cast<uint16_t>(b[4] | (b[5] << 8)), lic = static_cast<uint16_t>(b[6] | (b[7] << 8));
  r.p = 8;
  r.U32();  // package flags
  // Licensee 124 (SCCT) adds one dword after the flags (value 1 in every package seen so far).
  const bool scct = lic == 124;
  if (scct) r.U32();
  uint32_t nameCount = r.U32(), nameOff = r.U32(), expCount = r.U32(), expOff = r.U32(), impCount = r.U32(),
           impOff = r.U32();
  if (nameCount > 200000 || expCount > 200000 || impCount > 200000 || nameOff >= b.size() || expOff >= b.size() ||
      impOff >= b.size()) {
    snprintf(line, sizeof(line), "\n## %s\nheader looks wrong (names=%u exports=%u imports=%u) — format differs\n",
             file.c_str(), nameCount, expCount, impCount);
    return line;
  }

  std::vector<std::string> names(nameCount);
  r.p = nameOff;
  for (auto& n : names) {
    // Stock UE2 counts the terminating null in the length; SCCT doesn't (but still stores it).
    int32_t len = r.Compact();
    int32_t chars = scct ? len : len - 1;
    if (chars < 0 || r.p + chars + 1 > b.size()) { r.bad = true; break; }
    n.assign(reinterpret_cast<const char*>(&b[r.p]), chars);
    r.p += chars + 1;
    r.U32();  // flags
  }
  auto Name = [&](int32_t i) { return i >= 0 && i < static_cast<int32_t>(names.size()) ? names[i] : std::string("?"); };

  std::vector<Import> imports(impCount);
  r.p = impOff;
  for (auto& im : imports) {
    r.Compact();  // class package
    im.cls = Name(r.Compact());
    r.I32();      // outer
    im.name = Name(r.Compact());
  }
  std::vector<Export> exports(expCount);
  r.p = expOff;
  for (auto& e : exports) {
    e.cls = r.Compact();
    e.super = r.Compact();
    e.outer = r.I32();
    e.name = Name(r.Compact());
    r.U32();  // flags
    e.size = r.Compact();
    if (e.size > 0) e.offset = r.Compact();
  }
  if (r.bad) return "\n## " + file + "\ntables ran past the end of the file — format differs\n";

  auto Ref = [&](int32_t ref) -> std::string {
    if (ref > 0 && ref <= static_cast<int32_t>(exports.size())) return exports[ref - 1].name;
    if (ref < 0 && -ref <= static_cast<int32_t>(imports.size())) return imports[-ref - 1].name;
    return "";
  };

  // ScriptText: a UTextBuffer = tagged properties (just "None"), int Pos, int Top, FString Text.
  for (const Export& e : exports) {
    if (e.name != "ScriptText" || e.outer <= 0 || e.size <= 0) continue;
    const std::string& owner = exports[e.outer - 1].name;
    bool wanted = false;
    for (const auto& c : g_sourceClasses) wanted |= c == owner;
    if (!wanted) continue;
    Reader t{b};
    t.p = e.offset;
    if (Name(t.Compact()) != "None") { summary += "  " + owner + ": ScriptText has unexpected properties\n"; continue; }
    t.I32();  // Pos
    t.I32();  // Top
    int32_t len = t.Compact();
    std::string text;
    if (len > 0 && t.p + len <= b.size()) {
      text.assign(reinterpret_cast<const char*>(&b[t.p]), len - 1);
    } else if (len < 0 && t.p + size_t(-len) * 2 <= b.size()) {
      for (int32_t k = 0; k < -len - 1; ++k) text += static_cast<char>(b[t.p + k * 2]);
    }
    if (t.bad || text.empty()) { summary += "  " + owner + ": ScriptText unreadable\n"; continue; }
    std::ofstream(g_sourceDir + L"\\" + std::wstring(owner.begin(), owner.end()) + L".uc", std::ios::binary) << text;
    summary += "  source: " + owner + ".uc (" + std::to_string(text.size()) + " bytes)\n";
  }

  // UDUMP_FUNCS=Owner.Func,...: a function's children (parameters and locals, in order) and a rough scan of its bytecode
  // for calls and variables (0x1B virtual call + name, 0x1C final call + object, 0x01/0x00 instance/local variable).
  // UDUMP_CLASS=SkeletalMesh,...: every export of those classes, with its size (7f: Sam's meshes).
  if (const char* want = getenv("UDUMP_CLASS")) {
    const std::string list = std::string(",") + want + ",";
    if (list == ",?,") {  // A histogram of the export classes.
      std::map<std::string, int> count;
      for (const Export& e : exports) ++count[Ref(e.cls)];
      for (const auto& [c, n] : count) summary += "  " + file + ": " + std::to_string(n) + " x " + (c.empty() ? "Class" : c) + "\n";
    }
    for (const Export& e : exports)
      if (list.find("," + Ref(e.cls) + ",") != std::string::npos)
        summary += "  " + file + ": " + Ref(e.cls) + " " + e.name + " (" + std::to_string(e.size) + " bytes, outer " +
                   (e.outer > 0 ? exports[e.outer - 1].name : std::string("-")) + ")\n";
  }
  if (const char* want = getenv("UDUMP_FUNCS")) {
    const std::string list = std::string(",") + want + ",";
    for (size_t i = 0; i < exports.size(); ++i) {
      const Export& f = exports[i];
      if (Ref(f.cls) != "Function" || f.outer <= 0) continue;
      const std::string owner = exports[f.outer - 1].name;
      if (list.find("," + owner + "." + f.name + ",") == std::string::npos && list.find("," + owner + ".*,") == std::string::npos) continue;
      std::string s = "\n### " + owner + "." + f.name + " (" + file + ")\n  children:";
      for (const Export& m : exports)
        if (m.outer == static_cast<int32_t>(i + 1)) s += " " + m.name + ":" + Ref(m.cls);
      s += "\n  refs:";
      for (int32_t p = f.offset; p + 1 < f.offset + f.size && p + 1 < static_cast<int32_t>(b.size()); ++p) {
        const uint8_t op = b[p];
        if (op != 0x1B && op != 0x1C && op != 0x01 && op != 0x00 && op != 0x12) continue;
        Reader t{b};
        t.p = p + 1;
        const int32_t v = t.Compact();
        if (t.bad) continue;
        const std::string n = op == 0x1B ? Name(v) : Ref(v);
        if (n.empty() || n == "?" || n == "None") continue;
        s += std::string(" ") + (op == 0x1B ? "call:" : op == 0x1C ? "final:" : op == 0x12 ? "ctx:" : "var:") + n;
      }
      summary += s + "\n";
    }
  }

  std::map<std::string, std::string> out;  // sorted by class name
  int classes = 0;
  for (size_t i = 0; i < exports.size(); ++i) {
    const Export& e = exports[i];
    if (e.cls != 0) continue;  // ClassIndex 0 = this export is a UClass
    ++classes;
    std::string entry = "- `" + e.name + "` : `" + Ref(e.super) + "`";
    if (IsFocus(e.name)) {
      entry += " **[focus]**";
      std::map<std::string, std::vector<std::string>> byKind;
      for (const Export& m : exports)
        if (m.outer == static_cast<int32_t>(i + 1)) byKind[Ref(m.cls)].push_back(m.name);
      for (const auto& [kind, list] : byKind) {
        entry += "\n  - " + (kind.empty() ? std::string("?") : kind) + ": ";
        for (size_t k = 0; k < list.size(); ++k) entry += (k ? ", " : "") + list[k];
      }
    }
    out[e.name] = entry;
  }
  snprintf(line, sizeof(line), "\n## %s (version %u, licensee %u, %d classes, %u exports)\n\n", file.c_str(), ver, lic,
           classes, expCount);
  std::string text = line;
  for (const auto& [n, entry] : out) text += entry + "\n";
  summary += file + ": " + std::to_string(classes) + " classes\n";
  return text;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: udump <System dir> <output.md> [<source dir> <Class,Class,...>]\n");
    return 2;
  }
  std::wstring dir = argv[1];
  if (argc >= 5) {
    g_sourceDir = argv[3];
    CreateDirectoryW(g_sourceDir.c_str(), nullptr);
    std::string list;
    for (const wchar_t* p = argv[4]; *p; ++p) list += static_cast<char>(*p);
    for (size_t start = 0, comma; start < list.size(); start = comma + 1) {
      comma = list.find(',', start);
      if (comma == std::string::npos) comma = list.size();
      g_sourceClasses.push_back(list.substr(start, comma - start));
    }
  }
  std::string body = "# UnrealScript class dump\n\nGenerated by tools/udump.cpp from the game's System\\*.u (read-only).\n"
                     "Focus classes list their members grouped by kind (property type, Function, State, ...).\n";
  std::string summary;
  WIN32_FIND_DATAW fd;
  std::wstring pattern = L"*.u";  // UDUMP_PATTERN: other package files (*.scl maps, *.ukx animations).
  if (const char* p = getenv("UDUMP_PATTERN")) pattern.assign(p, p + strlen(p));
  HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return 1;
  std::vector<std::wstring> files;
  do files.push_back(fd.cFileName); while (FindNextFileW(h, &fd));
  FindClose(h);
  for (const auto& f : files) {
    std::string narrow;
    for (wchar_t c : f) narrow += static_cast<char>(c);  // .u file names are ASCII
    body += DumpPackage(dir + L"\\" + f, narrow, summary);
  }
  std::ofstream(argv[2], std::ios::binary) << body;
  fputs(summary.c_str(), stdout);
  return 0;
}
