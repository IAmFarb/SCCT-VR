// Read-only probe of the running game from outside (ReadProcessMemory), for recon without restarts.
// Uses the GNames/GObjObjects addresses and UObject layout confirmed in PLAYTEST-1a.
// Usage:
//   memprobe props <Class> <Prop> [<Prop> ...]   hex-dump the UProperty objects
//   memprobe obj <Name> [bytes]                   hex-dump the first object with this name
//   memprobe hunt start <file>                    snapshot every writable float/int in range
//   memprobe hunt <up|down|same|changed> <file>   keep candidates that moved that way since last time
//   memprobe hunt show <file>                     print the remaining candidates and their values
//   memprobe raw start <file> <label>             dump writable memory; first cursor state
//   memprobe raw step <file> <label>              keep 2-byte cells consistent with the labels so far
//   memprobe lin start|step <file> <offset>       linear hunt: cursor at <offset> counts from start
//   memprobe lin show <file> [n]                  print fits (type, slope, values)
//   memprobe peek <hexaddr> [bytes]               hex-dump raw memory (bytes in decimal)
//   memprobe refs <hexaddr> [back]                find pointers into [addr-back, addr]
//   memprobe poke <hexaddr> <int32>               write one int (the only write; recon tests)
//   memprobe raw show <file> [n]                 print candidates with int16/int32/float/double views
#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kGNames = 0x1130DFC0, kGObjects = 0x11312084;
constexpr int kOuter = 0x18, kName = 0x20, kClass = 0x24, kNameText = 12;

HANDLE g_proc = nullptr;

template <typename T>
T Rd(uint32_t addr) {
  T v{};
  ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(addr)), &v, sizeof(T), nullptr);
  return v;
}

std::string NameOf(int idx) {
  uint32_t data = Rd<uint32_t>(kGNames), num = Rd<uint32_t>(kGNames + 4);
  if (idx < 0 || static_cast<uint32_t>(idx) >= num) return "";
  uint32_t entry = Rd<uint32_t>(data + idx * 4);
  char buf[64] = {};
  ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(entry + kNameText)), buf, 63, nullptr);
  return buf;
}

std::string ObjName(uint32_t o) { return o ? NameOf(Rd<int32_t>(o + kName)) : ""; }

std::vector<uint32_t> AllObjects() {
  uint32_t data = Rd<uint32_t>(kGObjects), num = Rd<uint32_t>(kGObjects + 4);
  std::vector<uint32_t> v(num);
  ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(data)), v.data(), num * 4, nullptr);
  return v;
}

void Dump(uint32_t addr, int bytes) {
  std::vector<uint32_t> d(bytes / 4);
  ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(addr)), d.data(), bytes, nullptr);
  for (int i = 0; i < bytes / 4; ++i) {
    if (i % 8 == 0) printf("\n  +%03X:", i * 4);
    printf(" %08X", d[i]);
  }
  printf("\n");
}

// --- Value hunt (find the menu cursor). Candidates are 4-byte cells in committed, writable memory
// that hold a plausible coordinate, either as a float in (0.0005, 4000) or an int in [1, 4000].
// Stored as (address, kind, value) so each step compares against the previous reading.
struct Cand {
  uint32_t addr;
  uint8_t isFloat;
  float value;
};

bool InRangeF(float f) { return f > 0.0005f && f < 4000.f; }
bool InRangeI(int32_t i) { return i >= 1 && i <= 4000; }

int HuntStart(const char* file) {
  std::vector<Cand> out;
  MEMORY_BASIC_INFORMATION mbi;
  std::vector<uint8_t> buf;
  for (uintptr_t a = 0x10000; a < 0x7FFF0000 && VirtualQueryEx(g_proc, reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi));
       a = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
    const DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE;
    if (mbi.State != MEM_COMMIT || !(mbi.Protect & writable) || (mbi.Protect & PAGE_GUARD)) continue;
    buf.resize(mbi.RegionSize);
    SIZE_T got = 0;
    if (!ReadProcessMemory(g_proc, mbi.BaseAddress, buf.data(), mbi.RegionSize, &got)) continue;
    const uint32_t base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
    for (SIZE_T o = 0; o + 4 <= got; o += 4) {
      float f;
      int32_t i;
      memcpy(&f, &buf[o], 4);
      memcpy(&i, &buf[o], 4);
      if (InRangeF(f)) out.push_back({static_cast<uint32_t>(base + o), 1, f});
      else if (InRangeI(i)) out.push_back({static_cast<uint32_t>(base + o), 0, static_cast<float>(i)});
    }
  }
  FILE* f = fopen(file, "wb");
  if (!f) return 1;
  fwrite(out.data(), sizeof(Cand), out.size(), f);
  fclose(f);
  printf("snapshot: %zu candidates\n", out.size());
  return 0;
}

int HuntFilter(const char* how, const char* file) {
  FILE* f = fopen(file, "rb");
  if (!f) return 1;
  std::vector<Cand> in;
  Cand c;
  while (fread(&c, sizeof(c), 1, f) == 1) in.push_back(c);
  fclose(f);
  std::vector<Cand> out;
  const bool show = strcmp(how, "show") == 0;
  for (const Cand& k : in) {
    uint32_t raw = 0;
    if (!ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(k.addr)), &raw, 4, nullptr)) continue;
    float now;
    if (k.isFloat) {
      memcpy(&now, &raw, 4);
      if (!InRangeF(now) && !show) continue;
    } else {
      const int32_t i = static_cast<int32_t>(raw);
      if (!InRangeI(i) && !show) continue;
      now = static_cast<float>(i);
    }
    const float d = now - k.value;
    const float tol = k.isFloat ? std::max(0.5f, std::fabs(k.value) * 0.02f) : 2.f;  // "really moved"
    bool keep = show;
    if (!strcmp(how, "up")) keep = d > tol;
    else if (!strcmp(how, "down")) keep = d < -tol;
    else if (!strcmp(how, "same")) keep = std::fabs(d) <= (k.isFloat ? std::fabs(k.value) * 0.001f + 1e-6f : 0.f);
    else if (!strcmp(how, "changed")) keep = std::fabs(d) > tol;
    if (keep) out.push_back({k.addr, k.isFloat, now});
  }
  if (show) {
    for (size_t i = 0; i < out.size() && i < 60; ++i)
      printf("  %08X %s %.4f\n", out[i].addr, out[i].isFloat ? "float" : "int  ", out[i].value);
    printf("%zu candidates\n", out.size());
    return 0;
  }
  f = fopen(file, "wb");
  if (!f) return 1;
  fwrite(out.data(), sizeof(Cand), out.size(), f);
  fclose(f);
  printf("%s: %zu -> %zu candidates\n", how, in.size(), out.size());
  return 0;
}

// --- Raw hunt (hunt 2): type-independent. Each snapshot gets a label naming the cursor state the
// mod's exact nudges put it in (A, B, ...). A 2-byte cell survives only if it holds the same bytes
// at every snapshot with the same label and different bytes from every snapshot with another
// label. Run one hunt per axis (only that axis moves), so an X cell never sees equal X states under
// different labels. The first snapshot is a full dump of writable memory (<file>.dump); the second
// turns it into a candidate list.
constexpr int kMaxSteps = 16;
struct RawCand {
  uint32_t addr;
  uint16_t v[kMaxSteps];
};
struct RawHeader {
  uint32_t count, steps;
  char labels[kMaxSteps];
};

template <typename F>
void ForEachWritableRegion(F fn) {
  MEMORY_BASIC_INFORMATION mbi;
  std::vector<uint8_t> buf;
  for (uintptr_t a = 0x10000; a < 0x7FFF0000 && VirtualQueryEx(g_proc, reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi));
       a = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
    const DWORD writable = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE;
    if (mbi.State != MEM_COMMIT || !(mbi.Protect & writable) || (mbi.Protect & PAGE_GUARD)) continue;
    buf.resize(mbi.RegionSize);
    SIZE_T got = 0;
    if (!ReadProcessMemory(g_proc, mbi.BaseAddress, buf.data(), mbi.RegionSize, &got) || got == 0) continue;
    fn(static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress)), buf.data(), static_cast<uint32_t>(got));
  }
}

int RawStart(const std::string& file, char label) {
  FILE* f = fopen((file + ".dump").c_str(), "wb");
  if (!f) return 1;
  uint64_t total = 0;
  ForEachWritableRegion([&](uint32_t base, const uint8_t* data, uint32_t size) {
    fwrite(&base, 4, 1, f);
    fwrite(&size, 4, 1, f);
    fwrite(data, 1, size, f);
    total += size;
  });
  fclose(f);
  RawHeader h{0, 1, {label}};
  f = fopen(file.c_str(), "wb");
  if (!f) return 1;
  fwrite(&h, sizeof(h), 1, f);
  fclose(f);
  printf("raw start [%c]: dumped %.1f MB of writable memory\n", label, total / 1048576.0);
  return 0;
}

bool RawKeep(const RawHeader& h, const RawCand& c, uint16_t now, char label) {
  for (uint32_t i = 0; i < h.steps; ++i)
    if ((h.labels[i] == label) != (c.v[i] == now)) return false;
  return true;
}

int RawStep(const std::string& file, char label) {
  FILE* f = fopen(file.c_str(), "rb");
  if (!f) return 1;
  RawHeader h;
  if (fread(&h, sizeof(h), 1, f) != 1) { fclose(f); return 1; }
  if (h.steps >= kMaxSteps) { fclose(f); fprintf(stderr, "too many steps\n"); return 1; }
  std::vector<RawCand> in(h.count), out;
  if (h.count && fread(in.data(), sizeof(RawCand), h.count, f) != h.count) { fclose(f); return 1; }
  fclose(f);

  if (h.steps == 1) {  // Second snapshot: compare the full dump against memory now.
    FILE* d = fopen((file + ".dump").c_str(), "rb");
    if (!d) return 1;
    uint32_t base, size;
    std::vector<uint8_t> old, cur;
    while (fread(&base, 4, 1, d) == 1 && fread(&size, 4, 1, d) == 1) {
      old.resize(size);
      if (fread(old.data(), 1, size, d) != size) break;
      cur.resize(size);
      SIZE_T got = 0;
      ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(base)), cur.data(), size, &got);
      for (uint32_t o = 0; o + 2 <= got; o += 2) {
        uint16_t a, b;
        memcpy(&a, &old[o], 2);
        memcpy(&b, &cur[o], 2);
        RawCand c{base + o, {a}};
        if (RawKeep(h, c, b, label)) {
          c.v[1] = b;
          out.push_back(c);
        }
      }
    }
    fclose(d);
  } else {
    for (RawCand c : in) {
      uint16_t now;
      if (!ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(c.addr)), &now, 2, nullptr)) continue;
      if (!RawKeep(h, c, now, label)) continue;
      c.v[h.steps] = now;
      out.push_back(c);
    }
  }
  const uint32_t before = h.count;
  h.labels[h.steps++] = label;
  h.count = static_cast<uint32_t>(out.size());
  f = fopen(file.c_str(), "wb");
  if (!f) return 1;
  fwrite(&h, sizeof(h), 1, f);
  fwrite(out.data(), sizeof(RawCand), out.size(), f);
  fclose(f);
  printf("raw [%c] step %u: %u -> %u candidates\n", label, h.steps, before, h.count);
  return 0;
}

// Prints each candidate's history and the bytes around it read as int16/int32/float/double, so the
// real storage type (and its partner axis, usually nearby) can be recognised.
int RawShow(const std::string& file, int limit) {
  FILE* f = fopen(file.c_str(), "rb");
  if (!f) return 1;
  RawHeader h;
  if (fread(&h, sizeof(h), 1, f) != 1) { fclose(f); return 1; }
  std::vector<RawCand> in(h.count);
  if (h.count && fread(in.data(), sizeof(RawCand), h.count, f) != h.count) { fclose(f); return 1; }
  fclose(f);
  printf("%u candidates, labels %.*s\n", h.count, static_cast<int>(h.steps), h.labels);
  for (uint32_t n = 0; n < h.count && static_cast<int>(n) < limit; ++n) {
    const RawCand& c = in[n];
    printf("%08X  history:", c.addr);
    for (uint32_t i = 0; i < h.steps; ++i) printf(" %c=%04X", h.labels[i], c.v[i]);
    uint8_t b[16] = {};
    const uint32_t at = c.addr & ~7u;
    ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(at)), b, 16, nullptr);
    int16_t s;
    int32_t i32;
    float fl;
    double db;
    memcpy(&s, &b[c.addr - at], 2);
    printf("\n          now int16 %d", s);
    if ((c.addr & 3) == 0) {
      memcpy(&i32, &b[c.addr - at], 4);
      memcpy(&fl, &b[c.addr - at], 4);
      printf(" | int32 %d | float %g", i32, fl);
    } else {  // High half of a 4-byte value.
      memcpy(&i32, &b[c.addr - at - 2], 4);
      memcpy(&fl, &b[c.addr - at - 2], 4);
      printf(" | (as high half) int32 %d float %g", i32, fl);
    }
    memcpy(&db, b, 8);
    printf(" | double@%08X %g\n", at, db);
  }
  return 0;
}

// --- Linear hunt (hunt 3): the menu cursor may be a scaled copy (e.g. 640x480 units, or times a
// sensitivity), so exact byte matches fail on rounding. Each snapshot records the nudge offset the
// cursor is at (in counts from the first snapshot); a cell survives while some reading of it (int16,
// int32, float, double) fits value = a + k * offset within rounding, with a real slope.
constexpr int kLinSteps = 10;  // Keeps the second step (millions of changed cells) within 32-bit memory.
struct LinCand {
  uint32_t addr;  // 4-aligned; the 8 bytes at addr & ~7 are kept per step.
  uint8_t v[kLinSteps][8];
};
struct LinHeader {
  uint32_t count, steps;
  float offsets[kLinSteps];
};

// Reading `kind` (0 int16 lo, 1 int16 hi, 2 int32, 3 float, 4 double) of the 8 bytes for this address.
bool LinValue(uint32_t addr, const uint8_t* b8, int kind, double& out) {
  const uint32_t o = addr & 7;
  if (kind == 0 || kind == 1) {
    int16_t s;
    memcpy(&s, b8 + o + (kind == 1 ? 2 : 0), 2);
    out = s;
  } else if (kind == 2) {
    int32_t i;
    memcpy(&i, b8 + o, 4);
    out = i;
  } else if (kind == 3) {
    float f;
    memcpy(&f, b8 + o, 4);
    if (!std::isfinite(f)) return false;
    out = f;
  } else {
    if (o != 0) return false;
    double d;
    memcpy(&d, b8, 8);
    if (!std::isfinite(d)) return false;
    out = d;
  }
  return std::fabs(out) < 1e7;
}

// Least-squares line through (offset, value); fits if every residual is within rounding and the
// cursor's span of motion moved the value by a meaningful amount.
bool LinFits(const LinHeader& h, const LinCand& c, int kind, double* slope = nullptr) {
  const uint32_t n = h.steps;
  double sx = 0, sy = 0, sxx = 0, sxy = 0, ys[kLinSteps];
  for (uint32_t i = 0; i < n; ++i) {
    if (!LinValue(c.addr, c.v[i], kind, ys[i])) return false;
    sx += h.offsets[i];
    sy += ys[i];
    sxx += double(h.offsets[i]) * h.offsets[i];
    sxy += h.offsets[i] * ys[i];
  }
  const double den = n * sxx - sx * sx;
  if (den <= 0) return false;
  const double k = (n * sxy - sx * sy) / den, a = (sy - k * sx) / n;
  float lo = h.offsets[0], hi = h.offsets[0];
  for (uint32_t i = 1; i < n; ++i) lo = std::min(lo, h.offsets[i]), hi = std::max(hi, h.offsets[i]);
  const double span = std::fabs(k) * (hi - lo);
  if (span < 4 && !(kind >= 3 && span > 1e-3 && span >= std::fabs(a) * 0.01)) return false;
  const double tol = (kind <= 2 ? 1.01 : 0.0) + span * 0.01;
  for (uint32_t i = 0; i < n; ++i)
    if (std::fabs(ys[i] - (a + k * h.offsets[i])) > tol) return false;
  if (slope) *slope = k;
  return true;
}

bool LinAny(const LinHeader& h, const LinCand& c) {
  for (int kind = 0; kind < 5; ++kind)
    if (LinFits(h, c, kind)) return true;
  return false;
}

int LinStart(const std::string& file, float offset) {
  if (RawStart(file, 'A')) return 1;  // Reuses the full dump.
  LinHeader h{0, 1, {offset}};
  FILE* f = fopen(file.c_str(), "wb");
  if (!f) return 1;
  fwrite(&h, sizeof(h), 1, f);
  fclose(f);
  return 0;
}

int LinStep(const std::string& file, float offset) {
  FILE* f = fopen(file.c_str(), "rb");
  if (!f) return 1;
  LinHeader h;
  if (fread(&h, sizeof(h), 1, f) != 1 || h.steps >= kLinSteps) { fclose(f); return 1; }
  std::vector<LinCand> in(h.count), out;
  if (h.count && fread(in.data(), sizeof(LinCand), h.count, f) != h.count) { fclose(f); return 1; }
  fclose(f);
  const uint32_t before = h.count;
  h.offsets[h.steps] = offset;
  if (h.steps == 1) {  // Second snapshot: every 4-byte cell that changed since the full dump.
    FILE* d = fopen((file + ".dump").c_str(), "rb");
    if (!d) return 1;
    uint32_t base, size;
    std::vector<uint8_t> old, cur;
    while (fread(&base, 4, 1, d) == 1 && fread(&size, 4, 1, d) == 1) {
      old.resize(size);
      if (fread(old.data(), 1, size, d) != size) break;
      cur.assign(size, 0);
      SIZE_T got = 0;
      ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(base)), cur.data(), size, &got);
      for (uint32_t o = 0; o + 8 <= got; o += 4) {
        if (memcmp(&old[o], &cur[o], 4) == 0) continue;
        LinCand c{};
        c.addr = base + o;
        const uint32_t a8 = o & ~7u;
        memcpy(c.v[0], &old[a8], 8);
        memcpy(c.v[1], &cur[a8], 8);
        out.push_back(c);
      }
    }
    fclose(d);
  } else {
    for (LinCand c : in) {
      if (!ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(c.addr & ~7u)), c.v[h.steps], 8, nullptr)) continue;
      LinHeader t = h;
      t.steps = h.steps + 1;
      if (LinAny(t, c)) out.push_back(c);
    }
  }
  ++h.steps;
  h.count = static_cast<uint32_t>(out.size());
  f = fopen(file.c_str(), "wb");
  if (!f) return 1;
  fwrite(&h, sizeof(h), 1, f);
  fwrite(out.data(), sizeof(LinCand), out.size(), f);
  fclose(f);
  printf("lin step %u (offset %.0f): %u -> %u candidates\n", h.steps, offset, before, h.count);
  return 0;
}

int LinShow(const std::string& file, int limit) {
  FILE* f = fopen(file.c_str(), "rb");
  if (!f) return 1;
  LinHeader h;
  if (fread(&h, sizeof(h), 1, f) != 1) { fclose(f); return 1; }
  std::vector<LinCand> in(h.count);
  if (h.count && fread(in.data(), sizeof(LinCand), h.count, f) != h.count) { fclose(f); return 1; }
  fclose(f);
  static const char* kKinds[] = {"int16", "int16hi", "int32", "float", "double"};
  printf("%u candidates over %u steps\n", h.count, h.steps);
  for (uint32_t n = 0; n < h.count && static_cast<int>(n) < limit; ++n) {
    for (int kind = 0; kind < 5; ++kind) {
      double k;
      if (!LinFits(h, in[n], kind, &k)) continue;
      printf("%08X %-7s slope %.5f/count:", in[n].addr, kKinds[kind], k);
      for (uint32_t i = 0; i < h.steps; ++i) {
        double y;
        LinValue(in[n].addr, in[n].v[i], kind, y);
        printf(" %g", y);
      }
      printf("\n");
    }
  }
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: memprobe props <Class> <Prop>... | memprobe obj <Name> [bytes]\n");
    return 2;
  }
  DWORD pid = 0;
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  PROCESSENTRY32W pe{sizeof(pe)};
  for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe))
    if (_wcsicmp(pe.szExeFile, L"splintercell3.exe") == 0) pid = pe.th32ProcessID;
  CloseHandle(snap);
  if (!pid) { fprintf(stderr, "game not running\n"); return 1; }
  g_proc = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_INFORMATION, FALSE, pid);
  if (!g_proc) { fprintf(stderr, "OpenProcess failed (%lu)\n", GetLastError()); return 1; }

  if (strcmp(argv[1], "lin") == 0 && argc >= 4) {
    if (strcmp(argv[2], "show") == 0) return LinShow(argv[3], argc > 4 ? atoi(argv[4]) : 60);
    const float offset = argc > 4 ? static_cast<float>(atof(argv[4])) : 0.f;
    if (strcmp(argv[2], "start") == 0) return LinStart(argv[3], offset);
    if (strcmp(argv[2], "step") == 0) return LinStep(argv[3], offset);
  }
  if (strcmp(argv[1], "raw") == 0 && argc >= 4) {
    if (strcmp(argv[2], "show") == 0) return RawShow(argv[3], argc > 4 ? atoi(argv[4]) : 60);
    const char label = argc > 4 ? argv[4][0] : 'A';
    if (strcmp(argv[2], "start") == 0) return RawStart(argv[3], label);
    if (strcmp(argv[2], "step") == 0) return RawStep(argv[3], label);
  }
  if (strcmp(argv[1], "callers") == 0) {  // callers <hexaddr>: E8/E9 rel32 calls and jumps to it in executable pages.
    const uint32_t target = strtoul(argv[2], nullptr, 16);
    MEMORY_BASIC_INFORMATION mbi;
    std::vector<uint8_t> buf;
    for (uintptr_t a = 0x10000; a < 0x7FFF0000 && VirtualQueryEx(g_proc, reinterpret_cast<LPCVOID>(a), &mbi, sizeof(mbi));
         a = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize) {
      const DWORD exec = PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
      if (mbi.State != MEM_COMMIT || !(mbi.Protect & exec)) continue;
      buf.resize(mbi.RegionSize);
      SIZE_T got = 0;
      if (!ReadProcessMemory(g_proc, mbi.BaseAddress, buf.data(), mbi.RegionSize, &got)) continue;
      const uint32_t base = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(mbi.BaseAddress));
      for (uint32_t o = 0; o + 5 <= got; ++o) {
        if (buf[o] != 0xE8 && buf[o] != 0xE9) continue;
        int32_t rel;
        memcpy(&rel, &buf[o + 1], 4);
        if (base + o + 5 + rel == target) printf("  %08X %s\n", base + o, buf[o] == 0xE8 ? "call" : "jmp");
      }
    }
    return 0;
  }
  if (strcmp(argv[1], "refs") == 0) {  // refs <hexaddr> [back]: 4-byte values pointing into [addr-back, addr].
    const uint32_t addr = strtoul(argv[2], nullptr, 16), back = argc > 3 ? atoi(argv[3]) : 256;
    int n = 0;
    ForEachWritableRegion([&](uint32_t base, const uint8_t* data, uint32_t size) {
      for (uint32_t o = 0; o + 4 <= size && n < 200; o += 4) {
        uint32_t v;
        memcpy(&v, data + o, 4);
        if (v <= addr && v >= addr - back) {
          printf("  %08X -> %08X (target -0x%X)%s\n", base + o, v, addr - v, base + o < 0x12000000 && base + o >= 0x10900000 ? "  [exe image]" : "");
          ++n;
        }
      }
    });
    return 0;
  }
  if (strcmp(argv[1], "poke") == 0 && argc >= 4) {  // poke <hexaddr> <int32>: recon writes (menu cursor test).
    HANDLE w = OpenProcess(PROCESS_VM_WRITE | PROCESS_VM_OPERATION, FALSE, pid);
    const int32_t v = atoi(argv[3]);
    const BOOL ok = w && WriteProcessMemory(w, reinterpret_cast<LPVOID>(static_cast<uintptr_t>(strtoul(argv[2], nullptr, 16))), &v, 4, nullptr);
    printf("poke %s = %d: %s\n", argv[2], v, ok ? "ok" : "failed");
    if (w) CloseHandle(w);
    return ok ? 0 : 1;
  }
  if (strcmp(argv[1], "region") == 0) {  // region <hexaddr>: VirtualQuery details.
    MEMORY_BASIC_INFORMATION mbi{};
    VirtualQueryEx(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(strtoul(argv[2], nullptr, 16))), &mbi, sizeof(mbi));
    printf("base %p size %zX alloc %p state %lX protect %lX type %lX\n", mbi.BaseAddress, mbi.RegionSize,
           mbi.AllocationBase, mbi.State, mbi.Protect, mbi.Type);
    HANDLE ms = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    MODULEENTRY32W me{sizeof(me)};
    for (BOOL ok = Module32FirstW(ms, &me); ok; ok = Module32NextW(ms, &me))
      if (me.modBaseAddr == mbi.AllocationBase)
        printf("module %ls (size %lX) %ls\n", me.szModule, me.modBaseSize, me.szExePath);
    CloseHandle(ms);
    return 0;
  }
  if (strcmp(argv[1], "peek") == 0) {
    const uint32_t addr = strtoul(argv[2], nullptr, 16);
    printf("%08X %s (%s)", addr, ObjName(addr).c_str(), ObjName(Rd<uint32_t>(addr + kClass)).c_str());
    Dump(addr, argc > 3 ? atoi(argv[3]) : 0x40);
    return 0;
  }
  if (strcmp(argv[1], "hunt") == 0 && argc >= 4) {
    if (strcmp(argv[2], "start") == 0) return HuntStart(argv[3]);
    return HuntFilter(argv[2], argv[3]);
  }

  auto objs = AllObjects();
  if (strcmp(argv[1], "flags") == 0 && argc >= 5) {  // flags <ObjName> <Class> <BoolProp>...: live values.
    uint32_t live = 0;
    for (uint32_t o : objs)
      if (o && ObjName(o) == argv[2] && ObjName(Rd<uint32_t>(o + kOuter)) != "EchelonCharacter") live = o;  // Last match: not the class default.
    printf("%s @%08X (%s, outer %s)\n", argv[2], live, ObjName(Rd<uint32_t>(live + kClass)).c_str(),
           ObjName(Rd<uint32_t>(live + kOuter)).c_str());
    for (int a = 4; a < argc && live; ++a) {
      for (uint32_t o : objs) {
        if (!o || ObjName(o) != argv[a] || ObjName(Rd<uint32_t>(o + kOuter)) != argv[3]) continue;
        const std::string cls = ObjName(Rd<uint32_t>(o + kClass));
        const uint32_t off = Rd<uint32_t>(o + 0x44);
        if (cls == "BoolProperty") {
          const uint32_t mask = Rd<uint32_t>(o + 0x54);
          printf("  %-22s +0x%03X mask %08X = %d\n", argv[a], off, mask, (Rd<uint32_t>(live + off) & mask) ? 1 : 0);
        } else {
          printf("  %-22s +0x%03X (%s) = %08X\n", argv[a], off, cls.c_str(), Rd<uint32_t>(live + off));
        }
        break;
      }
    }
    return 0;
  }
  if (strcmp(argv[1], "names") == 0 && argc >= 3) {  // names <substring>: engine names containing it (bone recon).
    const uint32_t num = Rd<uint32_t>(kGNames + 4);
    for (uint32_t i = 0; i < num; ++i) {
      const std::string n = NameOf(static_cast<int>(i));
      if (n.find(argv[2]) != std::string::npos) printf("%u %s\n", i, n.c_str());
    }
    return 0;
  }
  if (strcmp(argv[1], "animhunt") == 0 && argc >= 4) {  // animhunt <Controller> <state>: find the animation clock.
    // PLAYTEST-5q: when the controller enters <state> (e.g. s_HoistingAboveLedge, ~2 s), snapshot Sam's MeshInstance
    // object (0x800 bytes) and the memory behind every pointer in it (0x1000 bytes each) every 100 ms for 1.8 s, then
    // print the floats that rose steadily the whole time (an animation's frame/position), with their per-second rate.
    uint32_t ctrl = 0, offPawn = 0, offMI = 0;
    for (uint32_t o : objs) {
      if (!o) continue;
      const std::string n = ObjName(o);
      if (n == argv[2]) ctrl = o;
      if (n == "Pawn" && ObjName(Rd<uint32_t>(o + kOuter)) == "Controller") offPawn = Rd<uint32_t>(o + 0x44);
      if (n == "MeshInstance" && ObjName(Rd<uint32_t>(o + kOuter)) == "Actor") offMI = Rd<uint32_t>(o + 0x44);
    }
    if (!ctrl || !offPawn || !offMI) { fprintf(stderr, "controller/offsets not found\n"); return 1; }
    auto stateOf = [](uint32_t o) { return ObjName(Rd<uint32_t>(Rd<uint32_t>(o + 0xC) + 0x1C)); };
    const DWORD deadline = GetTickCount() + 600000;
    int found = 0;
    while (GetTickCount() < deadline && found < 3) {
      Sleep(10);
      if (stateOf(ctrl) != argv[3]) continue;
      const uint32_t pawn = Rd<uint32_t>(ctrl + offPawn), mi = Rd<uint32_t>(pawn + offMI), actor = pawn;
      std::vector<uint32_t> bases = {mi, actor};
      for (uint32_t off = 0; off < 0x800; off += 4) {
        const uint32_t p = Rd<uint32_t>(mi + off);
        if (p > 0x01000000 && p < 0x7FFF0000 && (p & 3) == 0) bases.push_back(p);
      }
      std::sort(bases.begin(), bases.end());
      bases.erase(std::unique(bases.begin(), bases.end()), bases.end());
      const int kSnaps = 18, kBytes = 0x1000;
      std::vector<std::vector<float>> snaps(kSnaps, std::vector<float>(bases.size() * kBytes / 4));
      for (int s = 0; s < kSnaps; ++s) {
        for (size_t b = 0; b < bases.size(); ++b)
          ReadProcessMemory(g_proc, reinterpret_cast<LPCVOID>(static_cast<uintptr_t>(bases[b])), &snaps[s][b * kBytes / 4], kBytes, nullptr);
        Sleep(100);
      }
      printf("== %s #%d: %zu regions\n", argv[3], found + 1, bases.size());
      for (size_t i = 0; i < snaps[0].size(); ++i) {
        bool rising = true;
        for (int s = 1; s < kSnaps && rising; ++s)
          rising = std::isfinite(snaps[s][i]) && snaps[s][i] > snaps[s - 1][i] && snaps[s][i] - snaps[s - 1][i] < 50.f;
        const float span = snaps[kSnaps - 1][i] - snaps[0][i];
        if (!rising || span < 0.05f || std::fabs(snaps[0][i]) > 1e5f) continue;
        const size_t b = i / (kBytes / 4), off = (i % (kBytes / 4)) * 4;
        printf("  %08X (+0x%03zX in %s%08X) %.3f -> %.3f (%.3f/s)\n", bases[b] + static_cast<uint32_t>(off), off,
               bases[b] == mi ? "MeshInstance " : bases[b] == actor ? "Sam " : "", bases[b], snaps[0][i], snaps[kSnaps - 1][i],
               span / 1.7f);
      }
      fflush(stdout);
      ++found;
      while (stateOf(ctrl) == argv[3] && GetTickCount() < deadline) Sleep(20);  // Wait for the next one.
    }
    return 0;
  }
  if (strcmp(argv[1], "animwatch") == 0 && argc >= 4) {  // animwatch <Controller> <seconds>: Sam's anim channels.
    // PLAYTEST-5q recon: SkeletalMeshInstance (Actor.MeshInstance) has a TArray of 15 channels (0x9C each) at +0xA4.
    // Outside walking, every 50 ms: the state and every channel's dwords (+0x00..+0x98) that changed since last time.
    uint32_t ctrl = 0;
    for (uint32_t o : objs)
      if (o && ObjName(o) == argv[2]) ctrl = o;
    uint32_t offPawn = 0, offMI = 0;
    for (uint32_t o : objs) {
      if (!o) continue;
      if (ObjName(o) == "Pawn" && ObjName(Rd<uint32_t>(o + kOuter)) == "Controller") offPawn = Rd<uint32_t>(o + 0x44);
      if (ObjName(o) == "MeshInstance" && ObjName(Rd<uint32_t>(o + kOuter)) == "Actor") offMI = Rd<uint32_t>(o + 0x44);
    }
    if (!ctrl || !offPawn || !offMI) { fprintf(stderr, "controller/offsets not found\n"); return 1; }
    auto stateOf = [](uint32_t o) { return ObjName(Rd<uint32_t>(Rd<uint32_t>(o + 0xC) + 0x1C)); };
    const DWORD start = GetTickCount(), end = start + static_cast<DWORD>(atof(argv[3]) * 1000);
    static uint32_t last[32][39] = {};
    std::string lastState;
    while (GetTickCount() < end) {
      Sleep(50);
      const uint32_t pawn = Rd<uint32_t>(ctrl + offPawn), mi = Rd<uint32_t>(pawn + offMI);
      const uint32_t chans = Rd<uint32_t>(mi + 0xA4), num = Rd<uint32_t>(mi + 0xA8);
      const std::string st = stateOf(ctrl);
      const double t = (GetTickCount() - start) / 1000.0;
      if (st != lastState) printf("%7.2f STATE %s (channels %u)\n", t, st.c_str(), num), lastState = st;
      if (st == "s_PlayerWalking" || !chans || num > 64) continue;
      for (uint32_t c = 0; c < 32 && c < num; ++c) {
        std::string line;
        for (int i = 0; i < 39; ++i) {
          const uint32_t v = Rd<uint32_t>(chans + c * 0x9C + i * 4);
          if (v != last[c][i]) {
            float f;
            memcpy(&f, &v, 4);
            char b[64];
            snprintf(b, sizeof b, " +%02X=%08X(%.3g)", i * 4, v, f);
            line += b;
            last[c][i] = v;
          }
        }
        if (!line.empty()) printf("%7.2f   ch%u%s\n", t, c, line.c_str());
      }
      fflush(stdout);
    }
    return 0;
  }
  if (strcmp(argv[1], "pawns") == 0) {  // pawns: every controller in the level's list, its pawn, states and physics.
    auto propOff = [&](const char* cls, const char* prop) -> uint32_t {
      for (uint32_t o : objs)
        if (o && ObjName(o) == prop && ObjName(Rd<uint32_t>(o + kOuter)) == cls) return Rd<uint32_t>(o + 0x44);
      return 0;
    };
    const uint32_t offList = propOff("LevelInfo", "ControllerList"), offNext = propOff("Controller", "nextController"),
                   offPawn = propOff("Controller", "Pawn"), offPhys = propOff("Actor", "Physics");
    auto stateOf = [](uint32_t o) { return ObjName(Rd<uint32_t>(Rd<uint32_t>(o + 0xC) + 0x1C)); };
    uint32_t level = 0;
    for (uint32_t o : objs)
      if (o && ObjName(Rd<uint32_t>(o + kClass)).find("LevelInfo") != std::string::npos && ObjName(Rd<uint32_t>(o + kOuter)) != "Echelon" &&
          ObjName(Rd<uint32_t>(o + kOuter)) != "Engine")
        level = o;
    for (uint32_t c = Rd<uint32_t>(level + offList), n = 0; c && n < 128; c = Rd<uint32_t>(c + offNext), ++n) {
      const uint32_t p = Rd<uint32_t>(c + offPawn);
      printf("%-24s %-22s | pawn %-18s %-14s %-24s phys %u @%08X at (%.0f, %.0f, %.0f)\n", ObjName(c).c_str(), stateOf(c).c_str(),
             p ? ObjName(p).c_str() : "-", p ? ObjName(Rd<uint32_t>(p + kClass)).c_str() : "", p ? stateOf(p).c_str() : "",
             p ? Rd<uint8_t>(p + offPhys) : 0, p, Rd<float>(p + 0xE8), Rd<float>(p + 0xEC), Rd<float>(p + 0xF0));
    }
    return 0;
  }
  if (strcmp(argv[1], "inst") == 0 && argc >= 3) {  // inst <Class>: every object of that class (name, outer, owner).
    for (uint32_t o : objs)
      if (o && ObjName(Rd<uint32_t>(o + kClass)) == argv[2])
        printf("%08X %s in %s\n", o, ObjName(o).c_str(), ObjName(Rd<uint32_t>(o + kOuter)).c_str());
    return 0;
  }
  if (strcmp(argv[1], "outer") == 0 && argc >= 3) {  // outer <ObjName>: every object with that name and its outer/class.
    for (uint32_t o : objs)
      if (o && ObjName(o) == argv[2])
        printf("%08X %s (%s) in %s\n", o, argv[2], ObjName(Rd<uint32_t>(o + kClass)).c_str(), ObjName(Rd<uint32_t>(o + kOuter)).c_str());
    return 0;
  }
  if (strcmp(argv[1], "enums") == 0 && argc >= 3) {  // enums <Class>: the enums declared in a class, with their names.
    for (uint32_t o : objs) {
      if (!o || ObjName(Rd<uint32_t>(o + kClass)) != "Enum" || ObjName(Rd<uint32_t>(o + kOuter)) != argv[2]) continue;
      const uint32_t data = Rd<uint32_t>(o + 0x34), num = Rd<uint32_t>(o + 0x38);  // UEnum.Names (PLAYTEST-5c)
      printf("%s:", ObjName(o).c_str());
      for (uint32_t i = 0; i < num && i < 32; ++i) printf(" %u=%s", i, NameOf(Rd<int32_t>(data + i * 4)).c_str());
      printf("\n");
    }
    return 0;
  }
  if (strcmp(argv[1], "doors") == 0 && argc >= 4) {  // doors <lockedOff hex> <statusOff hex>: every live door's bytes.
    const uint32_t lockedOff = strtoul(argv[2], nullptr, 16), statusOff = strtoul(argv[3], nullptr, 16);
    for (uint32_t o : objs) {
      const std::string cls = o ? ObjName(Rd<uint32_t>(o + kClass)) : "";
      if (cls != "ESwingingDoor" && cls != "EFireDoor" && cls != "ESlidingDoor") continue;
      printf("%-28s %-14s locked %u status %u (outer %s)\n", ObjName(o).c_str(), cls.c_str(), Rd<uint8_t>(o + lockedOff),
             Rd<uint8_t>(o + statusOff), ObjName(Rd<uint32_t>(o + kOuter)).c_str());
    }
    return 0;
  }
  if (strcmp(argv[1], "state") == 0 && argc >= 3) {  // state <ObjName>: current script state (UObject StateFrame->StateNode).
    for (uint32_t o : objs) {
      if (!o || ObjName(o) != argv[2]) continue;
      const uint32_t frame = Rd<uint32_t>(o + 0xC);
      printf("%s @%08X frame %08X:", argv[2], o, frame);
      for (int off = 0; off <= 0x20; off += 4) {
        const uint32_t p = Rd<uint32_t>(frame + off);
        printf(" +%X=%08X(%s)", off, p, p > 0x10000 ? ObjName(p).c_str() : "");
      }
      printf("\n");
    }
    return 0;
  }
  if (strcmp(argv[1], "states") == 0 && argc >= 4) {  // states <Controller> <seconds>: controller/pawn state changes,
    // and outside walking the pawn's position/physics every 50 ms (PLAYTEST-5f traversal recon; works without VR).
    auto propOff = [&](const char* cls, const char* prop) -> uint32_t {
      for (uint32_t o : objs)
        if (o && ObjName(o) == prop && ObjName(Rd<uint32_t>(o + kOuter)) == cls) return Rd<uint32_t>(o + 0x44);
      return 0;
    };
    uint32_t ctrl = 0;
    for (uint32_t o : objs)
      if (o && ObjName(o) == argv[2]) ctrl = o;
    const uint32_t offPawn = propOff("Controller", "Pawn"), offPhys = propOff("Actor", "Physics"), offBase = propOff("Actor", "Base");
    if (!ctrl || !offPawn) { fprintf(stderr, "controller or Controller.Pawn not found\n"); return 1; }
    auto stateOf = [](uint32_t o) { return ObjName(Rd<uint32_t>(Rd<uint32_t>(o + 0xC) + 0x1C)); };
    const DWORD start = GetTickCount(), end = start + static_cast<DWORD>(atof(argv[3]) * 1000);
    std::string lastC, lastP;
    DWORD lastPos = 0;
    while (GetTickCount() < end) {
      Sleep(10);
      const uint32_t pawn = Rd<uint32_t>(ctrl + offPawn);
      const std::string c = stateOf(ctrl), p = pawn ? stateOf(pawn) : "";
      const float x = Rd<float>(pawn + 0xE8), y = Rd<float>(pawn + 0xEC), z = Rd<float>(pawn + 0xF0);
      const double t = (GetTickCount() - start) / 1000.0;
      if (c != lastC && argc > 4 && strstr(argv[4], c.c_str())) {  // [states...]: dump vectors on entering them.
        for (uint32_t obj : {ctrl, pawn}) {
          for (uint32_t cls = Rd<uint32_t>(obj + kClass); cls; cls = Rd<uint32_t>(cls + 0x28)) {
            for (uint32_t pr : objs) {
              if (!pr || Rd<uint32_t>(pr + kOuter) != cls || ObjName(Rd<uint32_t>(pr + kClass)) != "StructProperty") continue;
              if (ObjName(Rd<uint32_t>(pr + 0x54)) != "Vector") continue;
              const uint32_t off = Rd<uint32_t>(pr + 0x44);
              printf("    VEC %s.%s = (%.1f, %.1f, %.1f)\n", ObjName(cls).c_str(), ObjName(pr).c_str(), Rd<float>(obj + off),
                     Rd<float>(obj + off + 4), Rd<float>(obj + off + 8));
            }
          }
        }
      }
      if (c != lastC || p != lastP) {
        printf("%8.2f  STATE ctrl %-24s pawn %-24s phys %u base %s  at (%.0f, %.0f, %.0f) yaw %d\n", t, c.c_str(), p.c_str(),
               Rd<uint8_t>(pawn + offPhys), ObjName(Rd<uint32_t>(pawn + offBase)).c_str(), x, y, z, Rd<int32_t>(pawn + 0xF8) & 0xFFFF);
        lastC = c, lastP = p;
      } else if (c != "s_PlayerWalking" && GetTickCount() - lastPos >= 50) {
        printf("%8.2f    pos (%.1f, %.1f, %.1f) yaw %d phys %u\n", t, x, y, z, Rd<int32_t>(pawn + 0xF8) & 0xFFFF, Rd<uint8_t>(pawn + offPhys));
        lastPos = GetTickCount();
      }
      fflush(stdout);
    }
    return 0;
  }
  if (strcmp(argv[1], "watch") == 0 && argc >= 4) {  // watch <Controller> <seconds>: pawn position/yaw at ~100 Hz.
    uint32_t ctrl = 0, pawnProp = 0;
    for (uint32_t o : objs) {
      if (!o) continue;
      const std::string n = ObjName(o);
      if (n == argv[2]) ctrl = o;
      if (n == "Pawn" && ObjName(Rd<uint32_t>(o + kOuter)) == "Controller") pawnProp = o;
    }
    if (!ctrl || !pawnProp) { fprintf(stderr, "controller or Controller.Pawn not found\n"); return 1; }
    const uint32_t pawn = Rd<uint32_t>(ctrl + Rd<uint32_t>(pawnProp + 0x44));
    printf("pawn %s @%08X\n", ObjName(pawn).c_str(), pawn);
    const DWORD end = GetTickCount() + static_cast<DWORD>(atof(argv[3]) * 1000);
    LARGE_INTEGER f, t0, t;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    float lastX = Rd<float>(pawn + 0xE8), lastY = Rd<float>(pawn + 0xEC);
    while (GetTickCount() < end) {
      Sleep(10);
      QueryPerformanceCounter(&t);
      const float x = Rd<float>(pawn + 0xE8), y = Rd<float>(pawn + 0xEC);
      const int32_t yaw = Rd<int32_t>(pawn + 0xF8), cyaw = Rd<int32_t>(ctrl + 0xF8);
      if (x != lastX || y != lastY)
        printf("%7.3f  x %8.1f y %8.1f  d(%6.1f,%6.1f)  pawn yaw %6d  ctrl yaw %6d\n", double(t.QuadPart - t0.QuadPart) / f.QuadPart,
               x, y, x - lastX, y - lastY, yaw & 0xFFFF, cyaw & 0xFFFF);
      lastX = x;
      lastY = y;
    }
    return 0;
  }
  if (strcmp(argv[1], "func") == 0 && argc >= 4) {  // func <Class> <Function>: its parameters (offset, type).
    for (uint32_t f : objs) {
      if (!f || ObjName(f) != argv[3] || ObjName(Rd<uint32_t>(f + kOuter)) != argv[2]) continue;
      printf("%s.%s (%s) @%08X\n", argv[2], argv[3], ObjName(Rd<uint32_t>(f + kClass)).c_str(), f);
      for (uint32_t p : objs)
        if (p && Rd<uint32_t>(p + kOuter) == f)
          printf("  %-24s +0x%02X  %s\n", ObjName(p).c_str(), Rd<uint32_t>(p + 0x44), ObjName(Rd<uint32_t>(p + kClass)).c_str());
    }
    return 0;
  }
  if (strcmp(argv[1], "props") == 0) {
    std::string cls = argv[2];
    for (int a = 3; a < argc; ++a) {
      for (uint32_t o : objs) {
        if (!o || ObjName(o) != argv[a]) continue;
        uint32_t outer = Rd<uint32_t>(o + kOuter);
        if (ObjName(outer) != cls) continue;
        printf("%s.%s (%s) @%08X", cls.c_str(), argv[a], ObjName(Rd<uint32_t>(o + kClass)).c_str(), o);
        Dump(o, 0x80);
        break;
      }
    }
  } else if (strcmp(argv[1], "obj") == 0) {
    int bytes = argc > 3 ? atoi(argv[3]) : 0x100;
    for (uint32_t o : objs) {
      if (!o || ObjName(o) != argv[2]) continue;
      printf("%s (%s) @%08X", argv[2], ObjName(Rd<uint32_t>(o + kClass)).c_str(), o);
      Dump(o, bytes);
      break;
    }
  }
  return 0;
}
