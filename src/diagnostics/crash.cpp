// Crash reporter: if the game dies with an unhandled exception, write what, where (module + offset)
// and the call chain into SCCTVR.log before Windows ends the process. Map offsets in our own DLL
// with build/x86/Release/d3d9.pdb. Chains to any filter the game installed.
#include <windows.h>
#include <psapi.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <string>
#include <thread>

#include "diagnostics/crash.h"
#include "diagnostics/log.h"
#include "diagnostics/stack.h"

namespace scctvr::crash {
namespace {

LPTOP_LEVEL_EXCEPTION_FILTER g_previous = nullptr;

void ModuleOf(uintptr_t addr, char* name, size_t size, uintptr_t& base) {
  HMODULE mod = nullptr;
  base = 0;
  snprintf(name, size, "unknown");
  if (addr && GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                 reinterpret_cast<LPCWSTR>(addr), &mod)) {
    char path[MAX_PATH];
    GetModuleFileNameA(mod, path, MAX_PATH);
    const char* slash = strrchr(path, '\\');
    snprintf(name, size, "%s", slash ? slash + 1 : path);
    base = reinterpret_cast<uintptr_t>(mod);
  }
}

LONG WINAPI Filter(EXCEPTION_POINTERS* info) {
  static volatile LONG once = 0;
  if (InterlockedExchange(&once, 1) == 0) {
    const EXCEPTION_RECORD* rec = info->ExceptionRecord;
    const CONTEXT* ctx = info->ContextRecord;
    char mod[MAX_PATH];
    uintptr_t base = 0;
    ModuleOf(ctx->Eip, mod, sizeof(mod), base);
    LOG_E("crash", "UNHANDLED EXCEPTION 0x%08lX at EIP 0x%08lX (%s+0x%X)%s", rec->ExceptionCode, ctx->Eip, mod,
          static_cast<unsigned>(ctx->Eip - base),
          rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2 ? "" : "");
    if (rec->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && rec->NumberParameters >= 2)
      LOG_E("crash", "  access violation: %s address 0x%08X", rec->ExceptionInformation[0] ? "writing" : "reading",
            static_cast<unsigned>(rec->ExceptionInformation[1]));
    LOG_E("crash", "  EAX %08lX EBX %08lX ECX %08lX EDX %08lX ESI %08lX EDI %08lX EBP %08lX ESP %08lX", ctx->Eax,
          ctx->Ebx, ctx->Ecx, ctx->Edx, ctx->Esi, ctx->Edi, ctx->Ebp, ctx->Esp);
    // The return address on top of the stack tells who made a call that jumped to a bad pointer.
    uintptr_t top = *reinterpret_cast<const uintptr_t*>(ctx->Esp);
    ModuleOf(top, mod, sizeof(mod), base);
    LOG_E("crash", "  [esp] 0x%08X (%s+0x%X)", static_cast<unsigned>(top), mod, static_cast<unsigned>(top - base));
    stack::LogCallers("crash call chain", ctx->Esp, 8192, 30);
  }
  return g_previous ? g_previous(info) : EXCEPTION_CONTINUE_SEARCH;
}


// ---- Freeze watchdog ----
std::atomic<DWORD> g_beatAt{0};
std::atomic<DWORD> g_gameThread{0};

// A value on the stack that is a return address: in executable memory, right after a CALL.
bool LooksLikeReturn(uintptr_t v) {
  if (v < 0x10000) return false;
  MEMORY_BASIC_INFORMATION mbi{};
  if (!VirtualQuery(reinterpret_cast<void*>(v), &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT ||
      !(mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
    return false;
  if (v - 7 < reinterpret_cast<uintptr_t>(mbi.BaseAddress)) return false;
  uint8_t b[7];
  SIZE_T got = 0;
  if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(v - 7), b, 7, &got) || got != 7) return false;
  return b[2] == 0xE8 ||                                  // call rel32
         (b[1] == 0xFF && (b[2] == 0x15 || (b[2] & 0xF8) == 0x90)) ||  // call [mem] / [reg+disp32]
         (b[4] == 0xFF && (b[5] & 0xF8) == 0x50) ||       // call [reg+disp8]
         (b[5] == 0xFF && ((b[6] & 0xF8) == 0xD0 || (b[6] & 0xF8) == 0x10));  // call reg / [reg]
}

// Stops the game thread just long enough to copy its registers and stack (no allocation or locks while it's
// stopped - it may hold the heap's), then logs where it is.
void LogGameThread(DWORD tid, DWORD stalledMs) {
  static uint32_t stack[4096];  // 16 KB from ESP
  HANDLE th = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, tid);
  if (!th) return;
  CONTEXT ctx{};
  ctx.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
  SIZE_T got = 0;
  bool ok = false;
  if (SuspendThread(th) != static_cast<DWORD>(-1)) {
    ok = GetThreadContext(th, &ctx) != 0;
    if (ok) {
      // Stop at the end of the stack's committed memory.
      MEMORY_BASIC_INFORMATION mbi{};
      SIZE_T want = sizeof(stack);
      if (VirtualQuery(reinterpret_cast<void*>(ctx.Esp), &mbi, sizeof(mbi)))
        want = std::min<SIZE_T>(want, reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize - ctx.Esp);
      ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<void*>(ctx.Esp), stack, want, &got);
    }
    ResumeThread(th);
  }
  CloseHandle(th);
  if (!ok) return;
  char mod[MAX_PATH];
  uintptr_t base = 0;
  ModuleOf(ctx.Eip, mod, sizeof(mod), base);
  LOG_W("freeze", "the game thread hasn't finished a frame for %.1f s: it is at 0x%08lX (%s+0x%X)", stalledMs / 1000.0,
        ctx.Eip, mod, static_cast<unsigned>(ctx.Eip - base));
  std::string out;
  int found = 0;
  char line[200];
  for (size_t i = 0; i < got / 4 && found < 32; ++i) {
    const uintptr_t v = stack[i];
    if (!LooksLikeReturn(v)) continue;
    ModuleOf(v, mod, sizeof(mod), base);
    snprintf(line, sizeof(line), "\r\n    [esp+0x%04X] %s+0x%X", static_cast<unsigned>(i * 4), mod, static_cast<unsigned>(v - base));
    out += line;
    ++found;
  }
  LOG_W("freeze", "  calls on its stack (newest first, may include stale ones):%s", out.c_str());
}

void Watchdog() {
  DWORD reported = 0;  // the beat whose stall was reported, and how many times
  int reports = 0;
  DWORD lastStalled = 0;
  for (;;) {
    Sleep(500);
    const DWORD beat = g_beatAt.load(), tid = g_gameThread.load();
    if (!beat || !tid) continue;
    const DWORD now = GetTickCount(), stalled = now - beat;
    if (beat == reported) lastStalled = stalled;
    if (beat != reported) {
      if (reports) LOG_I("freeze", "the game thread is back: a frame finished after %.1f s or more", lastStalled / 1000.0);
      reported = beat, reports = 0;
    }
    if ((reports == 0 && stalled >= 4000) || (reports == 1 && stalled >= 15000)) {
      LogGameThread(tid, stalled);
      ++reports;
    }
  }
}
}  // namespace

void Install() {
  g_previous = SetUnhandledExceptionFilter(Filter);
  LOG_I("crash", "crash reporter installed%s", g_previous ? " (chained to the game's own handler)" : "");
  std::thread(Watchdog).detach();  // Detached: the game hard-exits (BUG-003).
}

void Heartbeat() {
  if (!g_gameThread.load()) g_gameThread = GetCurrentThreadId();
  g_beatAt = GetTickCount();
}

}  // namespace scctvr::crash
