#include "core/ue_reflect.h"

#include <windows.h>

#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "diagnostics/log.h"

namespace scctvr::ue {
namespace {

Layout g_layout;
bool g_ready = false;

struct TArrayHeader {
  uintptr_t data;
  int32_t num;
  int32_t max;
};

bool ReadArray(uintptr_t at, TArrayHeader& out) { return SafeRead(at, &out, sizeof(out)); }

bool InSection(uintptr_t module, const char* name, uintptr_t& begin, uintptr_t& end) {
  auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
  auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(module + dos->e_lfanew);
  auto sec = IMAGE_FIRST_SECTION(nt);
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
    if (strncmp(reinterpret_cast<const char*>(sec->Name), name, 8) == 0) {
      begin = module + sec->VirtualAddress;
      end = begin + sec->Misc.VirtualSize;
      return true;
    }
  }
  return false;
}

// Reads an FNameEntry's text at a candidate offset, wide or narrow.
std::string EntryText(uintptr_t entry, int offset, bool wide) {
  char buf[64] = {};
  if (wide) {
    wchar_t w[64] = {};
    if (!SafeRead(entry + offset, w, sizeof(w) - sizeof(wchar_t))) return "";
    for (int i = 0; i < 63 && w[i]; ++i) buf[i] = w[i] < 128 ? static_cast<char>(w[i]) : '?';
  } else if (!SafeRead(entry + offset, buf, sizeof(buf) - 1)) {
    return "";
  }
  return buf;
}

bool FindNames(uintptr_t begin, uintptr_t end) {
  for (uintptr_t p = begin; p + 12 <= end; p += 4) {
    TArrayHeader a;
    if (!ReadArray(p, a) || a.num < 1000 || a.num > 2000000 || a.max < a.num || a.max > 4000000 || (a.data & 3)) continue;
    uintptr_t e0 = Read<uintptr_t>(a.data);
    if (!e0) continue;
    for (int off : {8, 12, 16}) {
      for (bool wide : {true, false}) {
        if (EntryText(e0, off, wide) != "None") continue;
        // Entries carry their own index first; check a few to be sure.
        bool ok = true;
        for (int i = 1; i < 8 && ok; ++i) {
          uintptr_t e = Read<uintptr_t>(a.data + i * 4);
          ok = e && Read<int32_t>(e, -1) == i;
        }
        if (!ok) continue;
        g_layout.gnames = p;
        g_layout.nameEntryText = off;
        g_layout.namesWide = wide;
        LOG_I("ue", "GNames at 0x%08X: %d names, text at +%d (%s)", static_cast<unsigned>(p), a.num, off,
              wide ? "UTF-16" : "ANSI");
        return true;
      }
    }
  }
  return false;
}

bool FindObjects(uintptr_t begin, uintptr_t end) {
  for (uintptr_t p = begin; p + 12 <= end; p += 4) {
    if (p == g_layout.gnames) continue;
    TArrayHeader a;
    if (!ReadArray(p, a) || a.num < 1000 || a.num > 4000000 || a.max < a.num || a.max > 8000000 || (a.data & 3)) continue;
    // UObject::Index sits right after the vtable; most slots near the start are filled at boot.
    int checked = 0, matched = 0;
    for (int i = 0; i < 400 && checked < 64; ++i) {
      uintptr_t obj = Read<uintptr_t>(a.data + i * 4);
      if (!obj) continue;
      ++checked;
      matched += Read<int32_t>(obj + g_layout.objIndex, -1) == i;
    }
    if (checked >= 32 && matched == checked) {
      g_layout.gobjects = p;
      LOG_I("ue", "GObjObjects at 0x%08X: %d slots (%d/%d sampled objects have Index==slot)", static_cast<unsigned>(p),
            a.num, matched, checked);
      return true;
    }
  }
  return false;
}

// Name and Class offsets: Core's "Object" class has name "Object" and its class is named "Class".
// Outer offset: Object's outer is the package "Core".
bool MeasureObjectLayout() {
  const int n = ObjectCount();
  for (int nameOff = 8; nameOff <= 64; nameOff += 4) {
    for (int classOff = 8; classOff <= 64; classOff += 4) {
      if (classOff == nameOff) continue;
      for (int i = 0; i < n && i < 5000; ++i) {
        uintptr_t obj = ObjectAt(i);
        if (!obj || NameOf(Read<int32_t>(obj + nameOff, -1)) != "Object") continue;
        uintptr_t cls = Read<uintptr_t>(obj + classOff);
        if (!cls || NameOf(Read<int32_t>(cls + nameOff, -1)) != "Class") continue;
        g_layout.objName = nameOff;
        g_layout.objClass = classOff;
        for (int outerOff = 8; outerOff <= 64; outerOff += 4) {
          uintptr_t outer = Read<uintptr_t>(obj + outerOff);
          if (outer && Read<int32_t>(outer + g_layout.objIndex, -1) >= 0 &&
              NameOf(Read<int32_t>(outer + nameOff, -1)) == "Core") {
            g_layout.objOuter = outerOff;
            break;
          }
        }
        LOG_I("ue", "UObject layout: Index +%d, Outer +%d, Name +%d, Class +%d (from Core.Object, slot %d)",
              g_layout.objIndex, g_layout.objOuter, nameOff, classOff, i);
        return g_layout.objOuter >= 0;
      }
    }
  }
  return false;
}

bool SafeReadImpl(uintptr_t address, void* out, size_t size) {
  __try {
    memcpy(out, reinterpret_cast<const void*>(address), size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

}  // namespace

bool SafeRead(uintptr_t address, void* out, size_t size) {
  if (address < 0x10000) return false;
  return SafeReadImpl(address, out, size);
}

bool Discover() {
  if (g_ready) return true;
  uintptr_t module = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  uintptr_t begin = 0, end = 0;
  if (!InSection(module, ".data", begin, end)) {
    LOG_E("ue", "no .data section in the exe");
    return false;
  }
  if (!g_layout.gnames && !FindNames(begin, end)) return false;
  if (!g_layout.gobjects && !FindObjects(begin, end)) return false;
  if (!MeasureObjectLayout()) {
    LOG_W("ue", "found GNames/GObjObjects but couldn't measure the UObject layout yet");
    return false;
  }
  g_ready = true;
  return true;
}

bool Ready() { return g_ready; }
const Layout& GetLayout() { return g_layout; }

int NameCount() {
  TArrayHeader a{};
  return g_layout.gnames && ReadArray(g_layout.gnames, a) ? a.num : 0;
}

int ObjectCount() {
  TArrayHeader a{};
  return g_layout.gobjects && ReadArray(g_layout.gobjects, a) ? a.num : 0;
}

std::string NameOf(int index) {
  TArrayHeader a{};
  if (index < 0 || !ReadArray(g_layout.gnames, a) || index >= a.num) return "";
  uintptr_t entry = Read<uintptr_t>(a.data + index * 4);
  return entry ? EntryText(entry, g_layout.nameEntryText, g_layout.namesWide) : "";
}

uintptr_t ObjectAt(int index) {
  TArrayHeader a{};
  if (index < 0 || !ReadArray(g_layout.gobjects, a) || index >= a.num) return 0;
  return Read<uintptr_t>(a.data + index * 4);
}

// 6m: a freed object's memory keeps its class and fields (a gun from the last level passed those checks and crashed the
// game in DetachFromBone); a live one is in GObjObjects at its own index.
bool IsLive(uintptr_t obj) {
  if (!obj) return false;
  const int32_t index = Read<int32_t>(obj + g_layout.objIndex, -1);
  return index >= 0 && ObjectAt(index) == obj;
}

std::string ObjName(uintptr_t obj) { return obj && g_layout.objName >= 0 ? NameOf(Read<int32_t>(obj + g_layout.objName, -1)) : ""; }
uintptr_t ObjClass(uintptr_t obj) { return obj && g_layout.objClass >= 0 ? Read<uintptr_t>(obj + g_layout.objClass) : 0; }
uintptr_t ObjOuter(uintptr_t obj) { return obj && g_layout.objOuter >= 0 ? Read<uintptr_t>(obj + g_layout.objOuter) : 0; }

std::string ObjPath(uintptr_t obj) {
  std::string path = ObjName(obj);
  for (uintptr_t o = ObjOuter(obj), guard = 0; o && guard < 8; o = ObjOuter(o), ++guard) path = ObjName(o) + "." + path;
  return path;
}

// The engine's names ignore case: one name table entry per spelling-insensitive name, kept in whichever spelling was
// made first. 9b (the log: EBaseDoor.eLocked, eStatus, Actor.bHidden, DrawType, Physics, Controller.bFire all "not
// found" one run, found in others - so a locked door opened, captures failed): with a "bhidden" (say) named first, the
// property reads back as that, and an exact match missed it. Compared as the engine does.
bool SameName(const std::string& a, const std::string& b) { return a.size() == b.size() && _stricmp(a.c_str(), b.c_str()) == 0; }

int32_t ObjNameIndex(uintptr_t obj) { return obj && g_layout.objName >= 0 ? Read<int32_t>(obj + g_layout.objName, -1) : -1; }

namespace {
// 2026-12-08 (user: "rewrite anything that could allow more framerates"): FindObject and FindProperty read every object's
// name as text - about 100k objects in a level, several ms a scan, and some callers look again every 2 s (a hitch each
// time). The name table holds one entry per name ignoring case (see SameName), so a name asked for is turned into its
// table index and objects are compared by that number: the same objects match, in the same order, for one read each.
struct NameIndex {
  std::mutex m;
  std::unordered_map<std::string, std::vector<int32_t>> byText;  // Lower-case text -> the slots holding it.
  std::vector<uintptr_t> indexed;  // Each slot's entry when it was indexed (a slot given a new entry is indexed again).
  std::vector<uintptr_t> now;      // The table's entries as read this time.
} g_names;

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
  return s;
}

// Brings the index up to date with the table: its pointers are read in one go and only new or changed slots read as text.
void RefreshNamesLocked() {
  TArrayHeader a{};
  if (!g_layout.gnames || !ReadArray(g_layout.gnames, a) || a.num <= 0 || a.num > 4000000) {
    g_names.now.clear();
    return;
  }
  g_names.now.resize(a.num);
  if (!SafeRead(a.data, g_names.now.data(), size_t(a.num) * 4))
    for (int i = 0; i < a.num; ++i) g_names.now[i] = Read<uintptr_t>(a.data + i * 4);
  g_names.indexed.resize(a.num, 0);
  for (int i = 0; i < a.num; ++i) {
    const uintptr_t e = g_names.now[i];
    if (e == g_names.indexed[i]) continue;
    g_names.indexed[i] = e;
    if (!e) continue;
    auto& slots = g_names.byText[Lower(EntryText(e, g_layout.nameEntryText, g_layout.namesWide))];
    if (std::find(slots.begin(), slots.end(), i) == slots.end()) slots.push_back(i);
  }
}

bool Has(const std::vector<int32_t>& v, int32_t x) { return std::find(v.begin(), v.end(), x) != v.end(); }

// The time spent looking objects up (logged with the frame timings: perf).
std::mutex g_scanMutex;
ScanStats g_scans;
struct ScanTimer {
  LARGE_INTEGER at{};
  bool byName;
  const std::string& what;
  ScanTimer(bool byName, const std::string& what) : byName(byName), what(what) { QueryPerformanceCounter(&at); }
  ~ScanTimer() {
    static LARGE_INTEGER qpf{};
    if (!qpf.QuadPart) QueryPerformanceFrequency(&qpf);
    LARGE_INTEGER end;
    QueryPerformanceCounter(&end);
    const double ms = double(end.QuadPart - at.QuadPart) * 1000.0 / qpf.QuadPart;
    std::lock_guard lock(g_scanMutex);
    (byName ? g_scans.byName : g_scans.byClass) += 1;
    (byName ? g_scans.nameMs : g_scans.classMs) += ms;
    if (ms > g_scans.worstMs) g_scans.worstMs = ms, g_scans.worst = what;
  }
};
}  // namespace

std::vector<int32_t> NameIndices(const std::string& text) {
  std::vector<int32_t> out;
  if (text.empty()) return out;
  std::lock_guard lock(g_names.m);
  RefreshNamesLocked();
  const auto it = g_names.byText.find(Lower(text));
  if (it == g_names.byText.end()) return out;
  for (const int32_t i : it->second)  // Each still holding that text (a slot can be given another name).
    if (i < static_cast<int32_t>(g_names.now.size()) && g_names.now[i] &&
        SameName(EntryText(g_names.now[i], g_layout.nameEntryText, g_layout.namesWide), text))
      out.push_back(i);
  return out;
}

ScanStats TakeScanStats() {
  std::lock_guard lock(g_scanMutex);
  ScanStats s = g_scans;
  g_scans = {};
  return s;
}

uintptr_t FindObject(const std::string& name, const std::string& className, const std::string& outerName) {
  const ScanTimer timer(true, name);
  if (name.empty() || g_layout.objName < 0) return 0;
  const std::vector<int32_t> names = NameIndices(name);
  if (names.empty()) return 0;  // No such name: no object can carry it.
  std::vector<int32_t> classes, outers;
  if (!className.empty() && (classes = NameIndices(className)).empty()) return 0;
  if (!outerName.empty() && (outers = NameIndices(outerName)).empty()) return 0;
  TArrayHeader a{};
  if (!g_layout.gobjects || !ReadArray(g_layout.gobjects, a)) return 0;
  for (int i = 0; i < a.num; ++i) {
    const uintptr_t obj = Read<uintptr_t>(a.data + i * 4);
    if (!obj || !Has(names, ObjNameIndex(obj))) continue;
    if (!className.empty() && !Has(classes, ObjNameIndex(ObjClass(obj)))) continue;
    if (!outerName.empty() && !Has(outers, ObjNameIndex(ObjOuter(obj)))) continue;
    return obj;
  }
  return 0;
}

std::vector<uintptr_t> FindInstancesOf(uintptr_t cls, size_t max) {
  static const std::string kWhat = "(instances of a class)";
  const ScanTimer timer(false, kWhat);
  std::vector<uintptr_t> found;
  TArrayHeader a{};  // The table's header read once, not once an object.
  if (!cls || !g_layout.gobjects || g_layout.objClass < 0 || !ReadArray(g_layout.gobjects, a)) return found;
  for (int i = 0; i < a.num && found.size() < max; ++i) {
    const uintptr_t obj = Read<uintptr_t>(a.data + i * 4);
    if (obj && Read<uintptr_t>(obj + g_layout.objClass) == cls) found.push_back(obj);
  }
  return found;
}

// 9b (the logs: only byte and bool properties - eLocked, eStatus, DrawType, Physics, bHidden, bIsPawn, bFire - went missing,
// in some sessions all session long, while struct/float/object ones never did): the type check ("...Property" in its
// class's name) was exact, so a "ByteProperty"/"BoolProperty" name spelled otherwise in the name table failed exactly
// those. Matched ignoring case like the rest; and a miss logs what does carry that name (once each), to tell more.
bool HasPropertyWord(const std::string& s) {
  static const char kWord[] = "property";
  if (s.size() < 8) return false;
  for (size_t i = 0; i + 8 <= s.size(); ++i)
    if (_strnicmp(s.c_str() + i, kWord, 8) == 0) return true;
  return false;
}

uintptr_t FindProperty(const std::string& className, const std::string& propName) {
  const ScanTimer timer(true, propName);
  const int n = ObjectCount();
  // By name-table index (see FindObject); the "...Property" check, on text, only for the few of that name.
  const std::vector<int32_t> props = NameIndices(propName), owners = NameIndices(className), classWord = NameIndices("Class");
  TArrayHeader a{};
  if (!props.empty() && !owners.empty() && !classWord.empty() && g_layout.objName >= 0 && g_layout.gobjects && ReadArray(g_layout.gobjects, a)) {
    for (int i = 0; i < a.num; ++i) {
      const uintptr_t o = Read<uintptr_t>(a.data + i * 4);
      if (!o || !Has(props, ObjNameIndex(o))) continue;
      const uintptr_t outer = ObjOuter(o);
      if (Has(owners, ObjNameIndex(outer)) && Has(classWord, ObjNameIndex(ObjClass(outer))) && HasPropertyWord(ObjName(ObjClass(o))))
        return o;
    }
  }
  static std::vector<std::string> told;
  const std::string key = className + "." + propName;
  if (std::find(told.begin(), told.end(), key) == told.end() && told.size() < 64) {
    told.push_back(key);
    std::string seen;
    int count = 0;
    for (int i = 0; i < n && count < 6; ++i) {
      uintptr_t o = ObjectAt(i);
      if (!o || !SameName(ObjName(o), propName)) continue;
      const uintptr_t outer = ObjOuter(o);
      seen += (count++ ? "; " : "") + ObjName(o) + " in " + ObjName(outer) + " (" + ObjName(ObjClass(outer)) + "), a " + ObjName(ObjClass(o));
    }
    LOG_W("ue", "property %s missing: %d object(s) of that name of %d: %s", key.c_str(), count, n, count ? seen.c_str() : "none");
  }
  return 0;
}

bool MeasurePropertyLayout() {
  if (g_layout.propOffset >= 0) return true;
  uintptr_t loc = FindProperty("Actor", "Location"), rot = FindProperty("Actor", "Rotation");
  uintptr_t rad = FindProperty("Actor", "CollisionRadius"), hgt = FindProperty("Actor", "CollisionHeight");
  if (!loc || !rot || !rad || !hgt) {
    LOG_W("ue", "property layout: Actor.Location/Rotation/CollisionRadius/CollisionHeight not all found");
    return false;
  }
  // ArrayDim (1) then ElementSize (12 for vector/rotator structs, 4 for floats). Stock UE2 uses two
  // ints; SCCT packs them as two 16-bit words in one dword (0x000C0001 / 0x00040001, seen with
  // memprobe in PLAYTEST-1c). Accept both; propElementSize == propArrayDim marks the packed form.
  for (int k = 0x20; k <= 0x60; k += 4) {
    if (Read<int32_t>(loc + k) == 0x000C0001 && Read<int32_t>(rad + k) == 0x00040001) {
      g_layout.propArrayDim = g_layout.propElementSize = k;
      break;
    }
    if (Read<int32_t>(loc + k) == 1 && Read<int32_t>(loc + k + 4) == 12 && Read<int32_t>(rad + k) == 1 &&
        Read<int32_t>(rad + k + 4) == 4) {
      g_layout.propArrayDim = k;
      g_layout.propElementSize = k + 4;
      break;
    }
  }
  if (g_layout.propArrayDim < 0) {
    LOG_W("ue", "property layout: ArrayDim/ElementSize pair not found");
    return false;
  }
  // Offset: the field where Rotation sits 12 bytes after Location and Height 4 after Radius
  // (declaration order in Actor.uc). Accept either order, require both pairs to agree.
  for (int k = g_layout.propElementSize + 4; k <= 0x80; k += 4) {
    int32_t l = Read<int32_t>(loc + k, -1), r = Read<int32_t>(rot + k, -1);
    int32_t cr = Read<int32_t>(rad + k, -1), ch = Read<int32_t>(hgt + k, -1);
    if (l <= 0x20 || l > 0x4000 || r <= 0x20 || r > 0x4000) continue;
    if (std::abs(r - l) == 12 && std::abs(ch - cr) == 4) {
      g_layout.propOffset = k;
      LOG_I("ue", "UProperty layout: ArrayDim +0x%X, ElementSize +0x%X%s, Offset +0x%X "
            "(Actor.Location @+0x%X, Rotation @+0x%X, CollisionRadius @+0x%X, CollisionHeight @+0x%X)",
            g_layout.propArrayDim, g_layout.propElementSize,
            g_layout.propArrayDim == g_layout.propElementSize ? " (packed 16-bit)" : "", k, l, r, cr, ch);
      return true;
    }
  }
  LOG_W("ue", "property layout: Offset field not found");
  return false;
}

int PropertyOffset(uintptr_t prop) {
  if (!prop || g_layout.propOffset < 0) return -1;
  return Read<int32_t>(prop + g_layout.propOffset, -1);
}

int OffsetOf(const std::string& className, const std::string& propName) {
  int off = PropertyOffset(FindProperty(className, propName));
  if (off < 0) LOG_W("ue", "property %s.%s not found", className.c_str(), propName.c_str());
  return off;
}

std::string HexDump(uintptr_t address, size_t bytes) {
  std::string out;
  char buf[32];
  for (size_t off = 0; off < bytes; off += 4) {
    uint32_t v = 0;
    if (off % 32 == 0) {
      snprintf(buf, sizeof(buf), "\r\n    +%03X:", static_cast<unsigned>(off));
      out += buf;
    }
    if (SafeRead(address + off, &v, 4))
      snprintf(buf, sizeof(buf), " %08X", v);
    else
      snprintf(buf, sizeof(buf), " ????????");
    out += buf;
  }
  return out;
}

}  // namespace scctvr::ue
