// d3d9.dll proxy: loads Windows' real d3d9.dll and forwards every export to it.
// Only Direct3DCreate9/Ex are intercepted; everything else is a raw jump.
#include <windows.h>
#include <d3d9.h>
#include "debug/debug_menu.h"

#include "core/mod.h"
#include "diagnostics/log.h"

namespace {

HMODULE g_real = nullptr;

// One pointer per forwarded export, filled by ResolveRealD3D9().
#define FORWARDED(X)                                                                  \
  X(D3DPERF_BeginEvent) X(D3DPERF_EndEvent) X(D3DPERF_GetStatus)                      \
  X(D3DPERF_QueryRepeatFrame) X(D3DPERF_SetMarker) X(D3DPERF_SetOptions)              \
  X(D3DPERF_SetRegion) X(DebugSetLevel) X(DebugSetMute)                               \
  X(Direct3D9EnableMaximizedWindowedModeShim) X(Direct3DCreate9On12)                  \
  X(Direct3DCreate9On12Ex) X(Direct3DShaderValidatorCreate9) X(PSGPError)             \
  X(PSGPSampleTexture)
#define BY_ORDINAL(X) X(16) X(17) X(18) X(19) X(22) X(23)

#define DECLARE_PTR(name) FARPROC g_##name = nullptr;
#define DECLARE_ORD_PTR(n) FARPROC g_Ordinal##n = nullptr;
FORWARDED(DECLARE_PTR)
BY_ORDINAL(DECLARE_ORD_PTR)

using Direct3DCreate9_t = IDirect3D9*(WINAPI*)(UINT);
using Direct3DCreate9Ex_t = HRESULT(WINAPI*)(UINT, IDirect3D9Ex**);
Direct3DCreate9_t g_Direct3DCreate9 = nullptr;
Direct3DCreate9Ex_t g_Direct3DCreate9Ex = nullptr;

}  // namespace

namespace scctvr::proxy {

// Called from DllMain. Loads the real d3d9.dll by full path so we never load ourselves.
bool ResolveRealD3D9() {
  if (g_real) return true;
  wchar_t path[MAX_PATH];
  UINT len = GetSystemDirectoryW(path, MAX_PATH);  // SysWOW64 for this 32-bit process.
  if (len == 0 || len > MAX_PATH - 12) return false;
  lstrcatW(path, L"\\d3d9.dll");
  g_real = LoadLibraryW(path);
  if (!g_real) return false;
#define RESOLVE(name) g_##name = GetProcAddress(g_real, #name);
#define RESOLVE_ORD(n) g_Ordinal##n = GetProcAddress(g_real, MAKEINTRESOURCEA(n));
  FORWARDED(RESOLVE)
  BY_ORDINAL(RESOLVE_ORD)
  g_Direct3DCreate9 = reinterpret_cast<Direct3DCreate9_t>(GetProcAddress(g_real, "Direct3DCreate9"));
  g_Direct3DCreate9Ex = reinterpret_cast<Direct3DCreate9Ex_t>(GetProcAddress(g_real, "Direct3DCreate9Ex"));
  return g_Direct3DCreate9 != nullptr;
}

void ReleaseRealD3D9() {
  // Deliberately not FreeLibrary'd: the game may still hold d3d9 objects at process exit.
}

}  // namespace scctvr::proxy

// Raw forwarding stubs. Naked so the caller's stack and registers reach the real function untouched.
#define DEFINE_STUB(name) \
  extern "C" __declspec(naked) void Stub_##name() { __asm { jmp dword ptr [g_##name] } }
#define DEFINE_ORD_STUB(n) \
  extern "C" __declspec(naked) void Stub_Ordinal##n() { __asm { jmp dword ptr [g_Ordinal##n] } }
FORWARDED(DEFINE_STUB)
BY_ORDINAL(DEFINE_ORD_STUB)

extern "C" IDirect3D9* WINAPI Proxy_Direct3DCreate9(UINT sdkVersion) {
  scctvr::mod::EnsureInit();
  scctvr::debugmenu::SyncFrameRateCap();  // 7a: for the next launch if the game reads its ini before this.
  IDirect3D9* d3d = nullptr;
  // 8k (user: 100 fps on the monitor, 60 in the headset - each eye copied GPU -> CPU -> GPU, ~5 ms a frame): a 9Ex factory
  // instead, so the eye images can be shared with the headset on the GPU. IDirect3D9Ex is an IDirect3D9 to the game; its
  // managed pool is stood in for (render/managed_pool). vr.gpu_eye_copy false: the plain factory, as before.
  if (g_Direct3DCreate9Ex && scctvr::mod::Cfg()->GetBool("vr.gpu_eye_copy", true)) {
    IDirect3D9Ex* ex = nullptr;
    const HRESULT hr = g_Direct3DCreate9Ex(sdkVersion, &ex);
    if (SUCCEEDED(hr) && ex) d3d = ex;
    LOG_I("d3d9", "Direct3DCreate9(sdk=%u): made as 9Ex for GPU eye copies -> 0x%08lX %p", sdkVersion, hr, ex);
  }
  if (!d3d) d3d = g_Direct3DCreate9 ? g_Direct3DCreate9(sdkVersion) : nullptr;
  LOG_I("d3d9", "Direct3DCreate9(sdk=%u) -> %p", sdkVersion, d3d);
  if (d3d) scctvr::mod::OnDirect3DCreated(d3d);
  return d3d;
}

extern "C" HRESULT WINAPI Proxy_Direct3DCreate9Ex(UINT sdkVersion, IDirect3D9Ex** out) {
  scctvr::mod::EnsureInit();
  if (!g_Direct3DCreate9Ex) return D3DERR_NOTAVAILABLE;
  HRESULT hr = g_Direct3DCreate9Ex(sdkVersion, out);
  LOG_I("d3d9", "Direct3DCreate9Ex(sdk=%u) -> 0x%08lX", sdkVersion, hr);
  if (SUCCEEDED(hr) && out && *out) scctvr::mod::OnDirect3DCreated(*out);
  return hr;
}
