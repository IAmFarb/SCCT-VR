#include "diagnostics/profiler.h"

#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/mod.h"
#include "core/ue_reflect.h"
#include "diagnostics/log.h"

namespace scctvr::profiler {
namespace {

std::atomic<int> g_phase{kTick};
std::atomic<bool> g_started{false};
HANDLE g_thread = nullptr;     // The game thread (suspend, get context).
uintptr_t g_stackTop = 0;      // Its stack's highest address (from its TIB).

// What a module is, for the totals.
enum Kind { kGame, kModDll, kGraphics, kHeadset, kWindows, kOther, kKinds };
const char* const kKindNames[kKinds] = {"game", "mod", "graphics driver", "headset runtime", "Windows (mostly waiting)", "other"};
const char* const kPhaseNames[kPhases] = {"game tick", "mod work", "left eye", "right eye", "one view", "waiting for the headset"};

struct Module {
  uintptr_t base = 0, end = 0;
  std::string name;
  Kind kind = kOther;
};
std::vector<Module> g_modules;  // Sorted by base (the sampler thread's own).
uintptr_t g_exeBase = 0, g_exeEnd = 0, g_modBase = 0, g_modEnd = 0;

bool Contains(const std::string& s, const char* part) { return s.find(part) != std::string::npos; }

Kind KindOf(const std::string& lower, const std::string& path, uintptr_t base) {
  if (base == g_exeBase || lower == "msvcr71.dll" || lower == "msvcp71.dll" || lower == "mfc71.dll") return kGame;
  if (base == g_modBase) return kModDll;
  if (lower == "d3d9.dll" || lower == "d3d11.dll" || lower == "dxgi.dll" || lower == "d3d9on12.dll" || lower == "d3d12.dll" ||
      lower == "d3d12core.dll" || lower.rfind("nv", 0) == 0 || lower.rfind("ati", 0) == 0 || lower.rfind("amd", 0) == 0 ||
      lower.rfind("igd", 0) == 0 || lower.rfind("igc", 0) == 0 || lower == "gdi32.dll" || lower == "gdi32full.dll")
    return kGraphics;
  if (Contains(path, "steamvr") || lower.rfind("vrclient", 0) == 0 || lower.rfind("openxr", 0) == 0 || Contains(lower, "steamxr"))
    return kHeadset;
  if (lower == "ntdll.dll" || lower == "kernel32.dll" || lower == "kernelbase.dll" || lower == "win32u.dll" || lower == "user32.dll" ||
      lower == "ucrtbase.dll" || lower == "msvcrt.dll" || lower == "combase.dll" || lower == "rpcrt4.dll")
    return kWindows;
  return kOther;
}

void RefreshModules() {
  HMODULE mods[512];
  DWORD bytes = 0;
  if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &bytes)) return;
  std::vector<Module> list;
  for (DWORD i = 0; i < bytes / sizeof(HMODULE) && i < 512; ++i) {
    MODULEINFO mi{};
    char path[MAX_PATH] = {};
    if (!K32GetModuleInformation(GetCurrentProcess(), mods[i], &mi, sizeof(mi))) continue;
    K32GetModuleFileNameExA(GetCurrentProcess(), mods[i], path, MAX_PATH);
    std::string p = path;
    for (char& c : p) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    const size_t slash = p.find_last_of("\\/");
    Module m;
    m.base = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll), m.end = m.base + mi.SizeOfImage;
    m.name = slash == std::string::npos ? p : p.substr(slash + 1);
    m.kind = KindOf(m.name, p, m.base);
    list.push_back(m);
  }
  std::sort(list.begin(), list.end(), [](const Module& a, const Module& b) { return a.base < b.base; });
  g_modules.swap(list);
}

const Module* ModuleAt(uintptr_t a) {
  auto it = std::upper_bound(g_modules.begin(), g_modules.end(), a, [](uintptr_t v, const Module& m) { return v < m.base; });
  if (it == g_modules.begin()) return nullptr;
  --it;
  return a < it->end ? &*it : nullptr;
}

// A value on the stack that is a return address right after a direct call (E8 rel32): the function it called.
// 0 for anything else (an indirect call's target isn't known from the code).
uintptr_t CalledFrom(uintptr_t ret, uintptr_t lo, uintptr_t hi) {
  if (ret < lo + 5 || ret >= hi) return 0;
  uint8_t b[5];
  if (!ue::SafeRead(ret - 5, b, 5) || b[0] != 0xE8) return 0;
  int32_t rel;
  memcpy(&rel, b + 1, 4);
  const uintptr_t target = ret + rel;
  return target >= lo && target < hi ? target : 0;
}
// A return address after any call form (for walking the stack past indirect calls).
bool AfterCall(uintptr_t v) {
  uint8_t b[7];
  if (!ue::SafeRead(v - 7, b, 7)) return false;
  return b[2] == 0xE8 || (b[1] == 0xFF && (b[2] == 0x15 || (b[2] & 0xF8) == 0x90)) || (b[4] == 0xFF && (b[5] & 0xF8) == 0x50) ||
         (b[5] == 0xFF && ((b[6] & 0xF8) == 0xD0 || (b[6] & 0xF8) == 0x10));
}

constexpr size_t kStackWords = 512;  // 2 KB of stack from ESP: the innermost dozen calls or so.
struct Sample {
  uintptr_t eip = 0;
  int phase = kTick;
  size_t words = 0;
  uint32_t stack[kStackWords];
};

// Stops the game thread just long enough to copy its registers and the top of its stack (no allocation, locks or
// logging while it's stopped - it may hold the heap's lock).
bool TakeSample(Sample& s) {
  if (SuspendThread(g_thread) == static_cast<DWORD>(-1)) return false;
  CONTEXT ctx{};
  ctx.ContextFlags = CONTEXT_CONTROL;
  bool ok = GetThreadContext(g_thread, &ctx) != 0;
  if (ok) {
    s.eip = ctx.Eip, s.phase = g_phase.load(std::memory_order_relaxed);
    const uintptr_t esp = ctx.Esp;
    s.words = esp && g_stackTop > esp ? std::min<size_t>(kStackWords, (g_stackTop - esp) / 4) : 0;
    if (s.words && !ue::SafeRead(esp, s.stack, s.words * 4)) s.words = 0;
  }
  ResumeThread(g_thread);
  return ok;
}

struct Totals {
  unsigned samples = 0;
  unsigned phase[kPhases] = {};
  unsigned kind[kPhases][kKinds] = {};
  std::unordered_map<uintptr_t, unsigned> self;          // Game function (or code spot) the thread was in.
  std::unordered_map<uintptr_t, unsigned> drawIncl;      // Game functions on the stack while drawing an eye.
  std::unordered_map<uintptr_t, unsigned> tickIncl;      // ... during the game's tick.
  std::unordered_map<uintptr_t, unsigned> modIncl;       // Mod functions on the stack (any phase).
  std::unordered_map<std::string, unsigned> modules;     // Where the thread was, by module.
};

void Add(Totals& t, const Sample& s) {
  ++t.samples;
  const int ph = s.phase >= 0 && s.phase < kPhases ? s.phase : kTick;
  ++t.phase[ph];
  const Module* m = ModuleAt(s.eip);
  ++t.kind[ph][m ? m->kind : kOther];
  ++t.modules[m ? m->name : "?"];
  // The calls on the stack, newest first: their targets (direct calls into the game or the mod).
  std::unordered_set<uintptr_t> seenGame, seenMod;
  uintptr_t innermost = 0;
  bool first = true;
  for (size_t i = 0; i < s.words; ++i) {
    const uintptr_t v = s.stack[i];
    const bool inGame = v > g_exeBase && v < g_exeEnd, inMod = v > g_modBase && v < g_modEnd;
    if (!inGame && !inMod) continue;
    if (!AfterCall(v)) continue;
    const uintptr_t fn = inGame ? CalledFrom(v, g_exeBase, g_exeEnd) : CalledFrom(v, g_modBase, g_modEnd);
    if (first) {  // The call that entered the function the thread is in (if it's that function's own frame).
      first = false;
      if (fn && s.eip >= fn && s.eip - fn < 0x4000) innermost = fn;
    }
    if (!fn) continue;
    if (inGame) seenGame.insert(fn);
    else seenMod.insert(fn);
  }
  if (s.eip > g_exeBase && s.eip < g_exeEnd) ++t.self[innermost ? innermost : (s.eip | 1)];  // Odd: a spot, not a start.
  auto& incl = ph == kLeftEye || ph == kRightEye || ph == kOneView ? t.drawIncl : t.tickIncl;
  if (ph != kMod && ph != kHeadsetWait)
    for (const uintptr_t f : seenGame) ++incl[f];
  for (const uintptr_t f : seenMod) ++t.modIncl[f];
}

std::string Top(const std::unordered_map<uintptr_t, unsigned>& m, unsigned total, size_t n, uintptr_t relTo, const char* prefix) {
  std::vector<std::pair<uintptr_t, unsigned>> v(m.begin(), m.end());
  std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
  std::string out;
  char buf[96];
  for (size_t i = 0; i < v.size() && i < n; ++i) {
    const double pct = 100.0 * v[i].second / total;
    if (pct < 0.5) break;
    if (relTo)
      snprintf(buf, sizeof(buf), "%s%s+0x%X %.1f%%", out.empty() ? "" : ", ", prefix, static_cast<unsigned>(v[i].first - relTo), pct);
    else if (v[i].first & 1)
      snprintf(buf, sizeof(buf), "%sat 0x%08X %.1f%%", out.empty() ? "" : ", ", static_cast<unsigned>(v[i].first & ~uintptr_t(1)), pct);
    else
      snprintf(buf, sizeof(buf), "%s0x%08X %.1f%%", out.empty() ? "" : ", ", static_cast<unsigned>(v[i].first), pct);
    out += buf;
  }
  return out.empty() ? "none over 0.5%" : out;
}

void Report(const Totals& t, double seconds) {
  if (t.samples < 100) return;
  const double n = t.samples;
  std::string phases, kinds;
  char buf[160];
  unsigned kindAll[kKinds] = {};
  for (int p = 0; p < kPhases; ++p) {
    for (int k = 0; k < kKinds; ++k) kindAll[k] += t.kind[p][k];
    if (!t.phase[p]) continue;
    snprintf(buf, sizeof(buf), "%s%s %.0f%%", phases.empty() ? "" : ", ", kPhaseNames[p], 100.0 * t.phase[p] / n);
    phases += buf;
  }
  for (int k = 0; k < kKinds; ++k) {
    if (!kindAll[k]) continue;
    snprintf(buf, sizeof(buf), "%s%s %.0f%%", kinds.empty() ? "" : ", ", kKindNames[k], 100.0 * kindAll[k] / n);
    kinds += buf;
  }
  LOG_I("perf", "game thread, last %.0f s (%u samples): %s | in: %s", seconds, t.samples, phases.c_str(), kinds.c_str());
  for (int p : {kLeftEye, kRightEye, kTick}) {  // What each big phase is made of.
    if (!t.phase[p]) continue;
    std::string line;
    for (int k = 0; k < kKinds; ++k) {
      if (!t.kind[p][k]) continue;
      snprintf(buf, sizeof(buf), "%s%s %.0f%%", line.empty() ? "" : ", ", kKindNames[k], 100.0 * t.kind[p][k] / t.phase[p]);
      line += buf;
    }
    LOG_I("perf", "  %s is spent in: %s", kPhaseNames[p], line.c_str());
  }
  std::vector<std::pair<std::string, unsigned>> mods(t.modules.begin(), t.modules.end());
  std::sort(mods.begin(), mods.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
  std::string modLine;
  for (size_t i = 0; i < mods.size() && i < 10; ++i) {
    snprintf(buf, sizeof(buf), "%s%s %.1f%%", modLine.empty() ? "" : ", ", mods[i].first.c_str(), 100.0 * mods[i].second / n);
    modLine += buf;
  }
  LOG_I("perf", "  by module: %s", modLine.c_str());
  LOG_I("perf", "  game functions while drawing the eyes (with what they call): %s", Top(t.drawIncl, t.samples, 16, 0, "").c_str());
  LOG_I("perf", "  game functions in the game tick (with what they call): %s", Top(t.tickIncl, t.samples, 16, 0, "").c_str());
  LOG_I("perf", "  game functions by own time: %s", Top(t.self, t.samples, 16, 0, "").c_str());
  LOG_I("perf", "  mod functions (with what they call): %s", Top(t.modIncl, t.samples, 12, g_modBase, "mod").c_str());
}

void Sampler() {
  SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
  HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  RefreshModules();
  auto* sample = new Sample;  // 2 KB: kept off this thread's stack.
  Totals totals;
  DWORD since = GetTickCount();
  bool on = true;
  LOG_I("perf", "profiler: sampling the game thread about once a millisecond (diag.profile), logged every 10 s");
  for (;;) {
    if (timer) {
      LARGE_INTEGER due;
      due.QuadPart = -10000;  // 1 ms, relative.
      if (SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 50);
      else Sleep(1);
    } else {
      Sleep(1);
    }
    if (on && TakeSample(*sample)) Add(totals, *sample);
    const DWORD now = GetTickCount();
    if (now - since >= 10000) {
      if (on) Report(totals, (now - since) / 1000.0);
      totals = Totals{};
      since = now;
      const bool want = mod::Cfg()->GetBool("diag.profile", true);
      if (want != on) LOG_I("perf", "profiler %s (diag.profile)", want ? "on" : "off");
      on = want;
      if (on) RefreshModules();  // Modules loaded since (the headset runtime, a level's DLLs).
    }
  }
}

}  // namespace

void OnGameThread() {
  if (g_started.load(std::memory_order_relaxed)) return;
  g_started = true;
  if (!mod::Cfg()->GetBool("diag.profile", true)) {
    LOG_I("perf", "profiler off (diag.profile)");
    return;
  }
  g_thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, GetCurrentThreadId());
  g_stackTop = reinterpret_cast<uintptr_t>(reinterpret_cast<NT_TIB*>(NtCurrentTeb())->StackBase);
  HMODULE exe = GetModuleHandleW(nullptr), self = nullptr;
  GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                     reinterpret_cast<LPCWSTR>(&OnGameThread), &self);
  MODULEINFO mi{};
  if (K32GetModuleInformation(GetCurrentProcess(), exe, &mi, sizeof(mi)))
    g_exeBase = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll), g_exeEnd = g_exeBase + mi.SizeOfImage;
  if (self && K32GetModuleInformation(GetCurrentProcess(), self, &mi, sizeof(mi)))
    g_modBase = reinterpret_cast<uintptr_t>(mi.lpBaseOfDll), g_modEnd = g_modBase + mi.SizeOfImage;
  if (!g_thread || !g_stackTop || !g_exeBase) {
    LOG_W("perf", "profiler: couldn't open the game thread (%lu)", GetLastError());
    return;
  }
  std::thread(Sampler).detach();  // Detached: the game hard-exits (BUG-003).
}

int SetPhase(int phase) { return g_phase.exchange(phase, std::memory_order_relaxed); }

}  // namespace scctvr::profiler
