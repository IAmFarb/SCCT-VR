#include "input/dinput_inject.h"

#define DIRECTINPUT_VERSION 0x0800
#include <windows.h>

#include <dinput.h>

#include <atomic>
#include <map>
#include <mutex>
#include <thread>

#include "MinHook.h"
#include "diagnostics/log.h"

namespace scctvr::dinput {
namespace {

// IDirectInputDevice8 vtable slots (dinput.h order): ... 9 GetDeviceState, 10 GetDeviceData,
// 15 GetDeviceInfo.
constexpr int kSlotGetDeviceState = 9, kSlotGetDeviceData = 10;

using GetDeviceState_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8A*, DWORD, LPVOID);
using GetDeviceData_t = HRESULT(STDMETHODCALLTYPE*)(IDirectInputDevice8A*, DWORD, LPDIDEVICEOBJECTDATA, LPDWORD, DWORD);

// Up to two distinct implementations each (ANSI and wide interfaces may differ).
struct Hooked {
  void* target = nullptr;
  void* original = nullptr;
};
Hooked g_state[2], g_data[2];

std::mutex g_mutex;
long g_pendingDx = 0, g_pendingDy = 0;
long g_pendingDz = 0;  // 8o: the wheel (the EEV's zoom), in WHEEL_DELTA units of 120.
bool g_button[3] = {};
bool g_key[256] = {};
long g_observedDx = 0, g_observedDy = 0;

enum class Kind { Unknown, Mouse, Keyboard, Other };
std::map<void*, Kind> g_kind;  // device -> type
struct Sent {  // What buffered reads have already reported per device, to emit edges only.
  bool button[3] = {};
  bool key[256] = {};
};
std::map<void*, Sent> g_sent;

Kind KindOf(IDirectInputDevice8A* dev) {
  auto it = g_kind.find(dev);
  if (it != g_kind.end()) return it->second;
  DIDEVICEINSTANCEA info{};
  info.dwSize = sizeof(info);
  Kind k = Kind::Other;
  if (SUCCEEDED(dev->GetDeviceInfo(&info))) {
    const BYTE type = GET_DIDEVICE_TYPE(info.dwDevType);
    k = type == DI8DEVTYPE_MOUSE ? Kind::Mouse : type == DI8DEVTYPE_KEYBOARD ? Kind::Keyboard : Kind::Other;
  }
  g_kind[dev] = k;
  return k;
}

void LogFirst(const char* how, Kind k, DWORD size) {
  static bool seen[2][4] = {};
  bool& s = seen[how[9] == 'D' ? 1 : 0][static_cast<int>(k)];  // "GetDeviceData" vs "GetDeviceState"
  if (s) return;
  s = true;
  LOG_I("dinput", "game reads %s via %s (size %lu)",
        k == Kind::Mouse ? "the MOUSE" : k == Kind::Keyboard ? "the KEYBOARD" : "another device", how, size);
}

template <int I>
HRESULT STDMETHODCALLTYPE HookGetDeviceState(IDirectInputDevice8A* dev, DWORD size, LPVOID data) {
  HRESULT hr = reinterpret_cast<GetDeviceState_t>(g_state[I].original)(dev, size, data);
  if (FAILED(hr) || !data) return hr;
  std::lock_guard lock(g_mutex);
  const Kind k = KindOf(dev);
  LogFirst("GetDeviceState", k, size);
  if (k == Kind::Mouse && size >= sizeof(DIMOUSESTATE)) {
    auto* m = static_cast<DIMOUSESTATE*>(data);
    m->lX += g_pendingDx;
    m->lY += g_pendingDy;
    m->lZ += g_pendingDz;
    g_pendingDx = g_pendingDy = g_pendingDz = 0;
    for (int b = 0; b < 3; ++b)
      if (g_button[b]) m->rgbButtons[b] |= 0x80;
    g_observedDx += m->lX;
    g_observedDy += m->lY;
  } else if (k == Kind::Keyboard && size >= 256) {
    auto* keys = static_cast<BYTE*>(data);
    for (int i = 0; i < 256; ++i)
      if (g_key[i]) keys[i] |= 0x80;
  }
  return hr;
}

template <int I>
HRESULT STDMETHODCALLTYPE HookGetDeviceData(IDirectInputDevice8A* dev, DWORD stride, LPDIDEVICEOBJECTDATA events,
                                            LPDWORD inOut, DWORD flags) {
  const DWORD capacity = inOut ? *inOut : 0;
  HRESULT hr = reinterpret_cast<GetDeviceData_t>(g_data[I].original)(dev, stride, events, inOut, flags);
  if (FAILED(hr) || !events || !inOut || (flags & DIGDD_PEEK) || stride < 16) return hr;
  std::lock_guard lock(g_mutex);
  const Kind k = KindOf(dev);
  LogFirst("GetDeviceData", k, stride);
  auto* base = reinterpret_cast<BYTE*>(events);
  DWORD n = *inOut;
  DWORD seq = n ? reinterpret_cast<DIDEVICEOBJECTDATA*>(base + (n - 1) * stride)->dwSequence + 1 : GetTickCount();
  auto add = [&](DWORD ofs, DWORD value) {
    if (n >= capacity) return;
    auto* e = reinterpret_cast<DIDEVICEOBJECTDATA*>(base + n * stride);
    e->dwOfs = ofs;
    e->dwData = value;
    e->dwTimeStamp = GetTickCount();
    e->dwSequence = seq++;
    if (stride >= sizeof(DIDEVICEOBJECTDATA)) e->uAppData = 0;
    ++n;
  };
  if (k == Kind::Mouse) {
    for (DWORD i = 0; i < n; ++i) {  // Track real motion in the events already there.
      const auto* e = reinterpret_cast<DIDEVICEOBJECTDATA*>(base + i * stride);
      if (e->dwOfs == DIMOFS_X) g_observedDx += static_cast<LONG>(e->dwData);
      if (e->dwOfs == DIMOFS_Y) g_observedDy += static_cast<LONG>(e->dwData);
    }
    if (g_pendingDx) add(DIMOFS_X, static_cast<DWORD>(g_pendingDx)), g_observedDx += g_pendingDx;
    if (g_pendingDy) add(DIMOFS_Y, static_cast<DWORD>(g_pendingDy)), g_observedDy += g_pendingDy;
    if (g_pendingDz) add(DIMOFS_Z, static_cast<DWORD>(g_pendingDz));
    g_pendingDx = g_pendingDy = g_pendingDz = 0;
    Sent& s = g_sent[dev];
    for (int b = 0; b < 3; ++b)
      if (g_button[b] != s.button[b]) {
        add(DIMOFS_BUTTON0 + b, g_button[b] ? 0x80 : 0);
        s.button[b] = g_button[b];
      }
  } else if (k == Kind::Keyboard) {
    Sent& s = g_sent[dev];
    for (int i = 0; i < 256; ++i)
      if (g_key[i] != s.key[i]) {
        add(static_cast<DWORD>(i), g_key[i] ? 0x80 : 0);
        s.key[i] = g_key[i];
      }
  }
  *inOut = n;
  return hr;
}

bool HookSlot(void** vtbl, int slot, Hooked (&table)[2], void* detour0, void* detour1, const char* name) {
  void* fn = vtbl[slot];
  for (int i = 0; i < 2; ++i) {
    if (table[i].target == fn) return true;  // Already hooked (A and W share it).
    if (table[i].target) continue;
    table[i].target = fn;
    MH_STATUS st = MH_CreateHook(fn, i == 0 ? detour0 : detour1, &table[i].original);
    if (st == MH_OK) st = MH_EnableHook(fn);
    LOG_I("dinput", "%s hook %d at %p: %s", name, i, fn, MH_StatusToString(st));
    return st == MH_OK;
  }
  return false;
}

// --- Input-path recon (PLAYTEST-3b): the game never called the DirectInput read methods, yet the
// real mouse moves its menu pointer. Count which user32 input APIs it uses instead.
using GetCursorPos_t = BOOL(WINAPI*)(LPPOINT);
using GetRawInputData_t = UINT(WINAPI*)(HRAWINPUT, UINT, LPVOID, PUINT, UINT);
using GetRawInputBuffer_t = UINT(WINAPI*)(PRAWINPUT, PUINT, UINT);
using RegisterRawInputDevices_t = BOOL(WINAPI*)(PCRAWINPUTDEVICE, UINT, UINT);
using GetAsyncKeyState_t = SHORT(WINAPI*)(int);
using SetCursorPos_t = BOOL(WINAPI*)(int, int);
SetCursorPos_t g_origSetCursorPos = nullptr;
std::atomic<unsigned> g_nGameSetCursorPos{0};
std::atomic<long> g_gameCursorX{-1}, g_gameCursorY{-1};
std::atomic<DWORD> g_gameCursorTick{0};
thread_local bool t_ourSetCursorPos = false;  // Our own calls aren't the game's pointer.

BOOL WINAPI HookSetCursorPos(int x, int y) {
  if (!t_ourSetCursorPos) {
    ++g_nGameSetCursorPos;
    g_gameCursorX = x;
    g_gameCursorY = y;
    g_gameCursorTick = GetTickCount();
  }
  return g_origSetCursorPos(x, y);
}
GetCursorPos_t g_origGetCursorPos = nullptr;
GetRawInputData_t g_origGetRawInputData = nullptr;
GetRawInputBuffer_t g_origGetRawInputBuffer = nullptr;
RegisterRawInputDevices_t g_origRegisterRawInputDevices = nullptr;
GetAsyncKeyState_t g_origGetAsyncKeyState = nullptr;
std::atomic<unsigned> g_nGetCursorPos{0}, g_nRawData{0}, g_nRawBuffer{0}, g_nAsyncKey{0}, g_nRawRepeat{0};
POINT g_lastCursor{-1, -1};

BOOL WINAPI HookGetCursorPos(LPPOINT p) {
  ++g_nGetCursorPos;
  BOOL r = g_origGetCursorPos(p);
  if (r && p) g_lastCursor = *p;
  return r;
}
// The game's mouse is raw input (PLAYTEST-3b). Sum the relative motion it receives (real mouse and
// our SendInput moves alike) so the pointer can dead-reckon the menu's internal cursor.
std::atomic<long> g_rawDx{0}, g_rawDy{0};

UINT WINAPI HookGetRawInputData(HRAWINPUT h, UINT cmd, LPVOID data, PUINT size, UINT hdr) {
  ++g_nRawData;
  UINT r = g_origGetRawInputData(h, cmd, data, size, hdr);
  if (cmd == RID_INPUT && data && r != static_cast<UINT>(-1) && r >= sizeof(RAWINPUTHEADER)) {
    const auto* ri = static_cast<const RAWINPUT*>(data);
    // 9c (user: the menu cursor "still wasn't following the pointer on boot up"; the log: 828 reads in 5 s at boot, ~200 later):
    // one input may be read twice in a row (the game and the Widescreen Fix both reading it) - a read of the same handle as the
    // one just before, within 2 ms, is counted once (handles can be reused later, so only back-to-back), and the repeats logged.
    static HRAWINPUT last = nullptr;
    static LARGE_INTEGER lastAt{}, freq{};
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    const bool seen = h == last && (now.QuadPart - lastAt.QuadPart) * 1000 < freq.QuadPart * 2;
    last = h, lastAt = now;
    if (seen) ++g_nRawRepeat;
    if (!seen && ri->header.dwType == RIM_TYPEMOUSE && !(ri->data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
      g_rawDx += ri->data.mouse.lLastX;
      g_rawDy += ri->data.mouse.lLastY;
    }
  }
  return r;
}
UINT WINAPI HookGetRawInputBuffer(PRAWINPUT data, PUINT size, UINT hdr) {
  ++g_nRawBuffer;
  return g_origGetRawInputBuffer(data, size, hdr);
}
BOOL WINAPI HookRegisterRawInputDevices(PCRAWINPUTDEVICE devs, UINT n, UINT size) {
  for (UINT i = 0; i < n; ++i)
    LOG_I("input-recon", "RegisterRawInputDevices: usage page 0x%X usage 0x%X flags 0x%lX", devs[i].usUsagePage,
          devs[i].usUsage, devs[i].dwFlags);
  return g_origRegisterRawInputDevices(devs, n, size);
}
SHORT WINAPI HookGetAsyncKeyState(int vk) {
  ++g_nAsyncKey;
  // 8p: a video loop reads Escape this way (500 times a second): the mod's skip (A, its DirectInput Escape) shows here too,
  // so it works whichever window has focus.
  if (vk == VK_ESCAPE) {
    std::lock_guard lock(g_mutex);
    if (g_key[0x01]) return static_cast<SHORT>(0x8001);
  }
  return g_origGetAsyncKeyState(vk);
}

template <typename T>
void HookExport(HMODULE mod, const char* name, void* detour, T& original) {
  void* fn = reinterpret_cast<void*>(GetProcAddress(mod, name));
  if (!fn) return;
  MH_STATUS st = MH_CreateHook(fn, detour, reinterpret_cast<void**>(&original));
  if (st == MH_OK) st = MH_EnableHook(fn);
  LOG_I("input-recon", "hooked %s: %s", name, MH_StatusToString(st));
}

void ReconThread() {
  for (;;) {
    Sleep(5000);
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    LOG_D("input-recon", "last 5 s: GetCursorPos %u (last %ld,%ld), game SetCursorPos %u (last %ld,%ld), "
          "GetRawInputData %u (%u back-to-back repeats, counted once), GetRawInputBuffer %u, GetAsyncKeyState %u | game focused: %s",
          g_nGetCursorPos.exchange(0), g_lastCursor.x, g_lastCursor.y, g_nGameSetCursorPos.exchange(0),
          g_gameCursorX.load(), g_gameCursorY.load(), g_nRawData.exchange(0), g_nRawRepeat.exchange(0), g_nRawBuffer.exchange(0),
          g_nAsyncKey.exchange(0), pid == GetCurrentProcessId() ? "YES" : "no");
  }
}

}  // namespace

bool Install() {
  if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
    MH_Initialize();
    HookExport(user32, "GetCursorPos", reinterpret_cast<void*>(&HookGetCursorPos), g_origGetCursorPos);
    HookExport(user32, "GetRawInputData", reinterpret_cast<void*>(&HookGetRawInputData), g_origGetRawInputData);
    HookExport(user32, "GetRawInputBuffer", reinterpret_cast<void*>(&HookGetRawInputBuffer), g_origGetRawInputBuffer);
    HookExport(user32, "RegisterRawInputDevices", reinterpret_cast<void*>(&HookRegisterRawInputDevices),
               g_origRegisterRawInputDevices);
    HookExport(user32, "GetAsyncKeyState", reinterpret_cast<void*>(&HookGetAsyncKeyState), g_origGetAsyncKeyState);
    HookExport(user32, "SetCursorPos", reinterpret_cast<void*>(&HookSetCursorPos), g_origSetCursorPos);
    std::thread(ReconThread).detach();
  }
  HMODULE dll = LoadLibraryW(L"dinput8.dll");  // The game already has it loaded; this just pins it.
  auto create = dll ? reinterpret_cast<decltype(&DirectInput8Create)>(GetProcAddress(dll, "DirectInput8Create")) : nullptr;
  if (!create) {
    LOG_E("dinput", "dinput8.dll/DirectInput8Create not available");
    return false;
  }
  MH_STATUS st = MH_Initialize();
  if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) return false;
  bool ok = false;
  // A throwaway DirectInput object and mouse device, only to find the shared method addresses
  // (both the ANSI and wide interfaces, in case the game uses either). Never acquired.
  const IID* iids[2] = {&IID_IDirectInput8A, &IID_IDirectInput8W};
  for (const IID* iid : iids) {
    IDirectInput8A* di = nullptr;
    if (FAILED(create(GetModuleHandleW(nullptr), DIRECTINPUT_VERSION, *iid, reinterpret_cast<void**>(&di), nullptr))) continue;
    IDirectInputDevice8A* mouse = nullptr;
    if (SUCCEEDED(di->CreateDevice(GUID_SysMouse, &mouse, nullptr))) {
      void** vtbl = *reinterpret_cast<void***>(mouse);
      ok |= HookSlot(vtbl, kSlotGetDeviceState, g_state, reinterpret_cast<void*>(&HookGetDeviceState<0>),
                     reinterpret_cast<void*>(&HookGetDeviceState<1>), "GetDeviceState");
      ok |= HookSlot(vtbl, kSlotGetDeviceData, g_data, reinterpret_cast<void*>(&HookGetDeviceData<0>),
                     reinterpret_cast<void*>(&HookGetDeviceData<1>), "GetDeviceData");
      mouse->Release();
    }
    di->Release();
  }
  LOG_I("dinput", "virtual mouse/keyboard %s", ok ? "ready" : "NOT available");
  return ok;
}

void AddMouseDelta(int dx, int dy) {
  std::lock_guard lock(g_mutex);
  g_pendingDx += dx;
  g_pendingDy += dy;
}

void SetMouseButton(int button, bool down) {
  if (button < 0 || button > 2) return;
  std::lock_guard lock(g_mutex);
  g_button[button] = down;
}

void SetKey(uint8_t dik, bool down) {
  std::lock_guard lock(g_mutex);
  g_key[dik] = down;
}

bool GameCursor(long& x, long& y) {
  if (GetTickCount() - g_gameCursorTick > 1000 || g_gameCursorX < 0) return false;
  x = g_gameCursorX;
  y = g_gameCursorY;
  return true;
}

unsigned long GameCursorTick() { return g_gameCursorTick; }

void TakeObservedMouseMotion(long& dx, long& dy) {
  std::lock_guard lock(g_mutex);
  dx = g_observedDx;
  dy = g_observedDy;
  g_observedDx = g_observedDy = 0;
}

void TakeRawMouseMotion(long& dx, long& dy) {
  dx = g_rawDx.exchange(0);
  dy = g_rawDy.exchange(0);
}

}  // namespace scctvr::dinput

namespace scctvr::dinput {
void AddMouseWheel(int dz) {  // 8o.
  std::lock_guard lock(g_mutex);
  g_pendingDz += dz;
}
}  // namespace scctvr::dinput
