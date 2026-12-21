#include "input/xr_session.h"
#include "body/sam_hands.h"
#include "render/copy16.h"
#include "render/fxaa.h"
#include "render/gloves.h"
#include "render/hud_font.h"
#include "ui/action_wheel_logic.h"
#include "ui/wrist.h"
#include "weapons/weapons.h"

#include <windows.h>
#include <d3d11.h>
#include <d3d9.h>
#include <dxgi.h>

#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_NO_PROTOTYPES
#include <openxr/openxr.h>
#include <openxr/openxr_loader_negotiation.h>
#include <openxr/openxr_platform.h>
#include <wincodec.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/json.h"
#include "core/mod.h"
#include "debug/debug_menu.h"
#include "diagnostics/crash.h"
#include "diagnostics/log.h"
#include "diagnostics/profiler.h"
#include "sim/sim.h"

namespace scctvr::render {
IDirect3DSurface9* HudSurface();  // 8b: the game's HUD of the last left-eye pass (device_hooks).
HWND GameWindow();
}
namespace scctvr::camera {
bool ScreenContext();
}

namespace scctvr::pointer {
bool CursorInGame(double& u, double& v);
void FrameOutsideDraw();  // 8j/8k: for frames presented outside Draw (videos), when Draw isn't running.
}

namespace scctvr::xr {
namespace {
bool g_frameExt = false;  // 8g: XR_VALVE_frame_controller_interaction enabled (CreateInstance).
bool g_refreshExt = false;  // XR_FB_display_refresh_rate enabled (CreateInstance; RequestRefreshRate).

// --- Runtime functions, loaded through xrGetInstanceProcAddr after direct loader negotiation
// (same path the Stage 0 probe proved; no loader DLL shipped).
PFN_xrGetInstanceProcAddr gipa = nullptr;
#define XR_FUNCS(X)                                                                            \
  X(xrCreateInstance) X(xrDestroyInstance) X(xrGetInstanceProperties) X(xrGetSystem)           \
  X(xrPollEvent) X(xrCreateSession) X(xrDestroySession) X(xrBeginSession) X(xrEndSession)      \
  X(xrCreateReferenceSpace) X(xrLocateSpace) X(xrEnumerateSwapchainFormats)                     \
  X(xrCreateSwapchain) X(xrDestroySwapchain) X(xrEnumerateSwapchainImages)                      \
  X(xrAcquireSwapchainImage) X(xrWaitSwapchainImage) X(xrReleaseSwapchainImage)                 \
  X(xrWaitFrame) X(xrBeginFrame) X(xrEndFrame) X(xrResultToString)                              \
  X(xrGetD3D11GraphicsRequirementsKHR) X(xrRequestExitSession) X(xrEnumerateViewConfigurationViews)    \
  X(xrLocateViews) X(xrStringToPath) X(xrPathToString) X(xrCreateActionSet) X(xrCreateAction)           \
  X(xrSuggestInteractionProfileBindings) X(xrAttachSessionActionSets) X(xrSyncActions)                   \
  X(xrGetActionStateFloat) X(xrGetActionStateBoolean) X(xrGetActionStateVector2f) X(xrCreateActionSpace) \
  X(xrGetCurrentInteractionProfile) X(xrApplyHapticFeedback)
#define DECLARE(name) PFN_##name name = nullptr;
XR_FUNCS(DECLARE)

enum class State { Idle, Failed, NoHeadset, Created, Running };
State g_state = State::Idle;
DWORD g_nextRetry = 0;

XrInstance g_instance = XR_NULL_HANDLE;
XrSystemId g_system = XR_NULL_SYSTEM_ID;
XrSession g_session = XR_NULL_HANDLE;
XrSpace g_local = XR_NULL_HANDLE, g_view = XR_NULL_HANDLE;
XrSessionState g_sessionState = XR_SESSION_STATE_UNKNOWN;
std::atomic<bool> g_sessionRunning{false};

ID3D11Device* g_d3d11 = nullptr;
ID3D11DeviceContext* g_ctx = nullptr;

// One swapchain per eye (mono uses eye 0 for both views).
struct Chain {
  XrSwapchain handle = XR_NULL_HANDLE;
  std::vector<XrSwapchainImageD3D11KHR> images;
  uint32_t width = 0, height = 0;
};
Chain g_chain[2];
int64_t g_format = 0;
bool g_swizzle = false;  // Swapchain is RGBA; game frames are BGRX.

// Stereo (Stage 2): the Draw hook renders the scene twice per tick and tells us which eye each
// pass is for. -1 = mono / not in a stereo frame.
int g_pass = -1;
bool g_eyeCopied[2] = {false, false};
XrView g_eyes[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
bool g_eyesValid = false;
double g_stereoHFov = 118.0;  // Symmetric horizontal FOV that contains both eyes' asymmetric FOVs.
double g_tilt = 0.0;          // Render-axis pitch relative to the eye (radians, negative = down).
double g_aspect = 16.0 / 9.0; // Aspect of the image the game renders (copy target).

// D3D9 side of the copy. 7h (user: "the framerate is pretty low for a VR title"): one scaled render target per eye, so
// each eye is staged on the GPU right after its pass (StretchRect, no wait) and read back at the frame's end, the left
// eye's GPU work overlapping the right eye's game rendering instead of the CPU waiting for it.
IDirect3DDevice9* g_dev9 = nullptr;
IDirect3DSurface9* g_rt[2] = {nullptr, nullptr};
IDirect3DSurface9* g_sys = nullptr;
bool g_staged[2] = {false, false};  // Staged this frame, not yet read back.
int g_stagedPass[2] = {-1, -1};     // The stereo pass it was rendered in (-1 mono / screen).
std::vector<uint8_t> g_swizzleBuf;

// BUG-005: while the headset isn't showing us (session READY/SYNCHRONIZED), SteamVR throttles
// xrWaitFrame hard. Running the frame loop on the game thread then dragged the game to ~2 fps.
// So the loop has two drivers: Present while VISIBLE/FOCUSED, a background thread otherwise.
// g_loopMutex serialises them; each driver only begins a frame it will also end.
// The frame the game began while VISIBLE is the game's to end - unless the headset stops showing us first (taken off, standby):
// the game then never ends it, so the idle thread does, empty (2026-11-12: the game froze seconds after that, twice).
std::mutex g_loopMutex;
std::atomic<bool> g_visible{false};
std::atomic<bool> g_idleThreadStop{false};
bool g_idleThreadStarted = false;  // Detached: the game hard-exits (BUG-003), and a joinable thread would abort it.

std::atomic<bool> g_frameBegun{false};  // Read by the idle thread without the lock.
XrFrameState g_frameState{XR_TYPE_FRAME_STATE};
XrPosef g_renderPose{{0, 0, 0, 1}, {0, 0, 0}};
HeadPose g_head;
double g_hfov = 100.0;
bool g_recenter = false;
bool g_f8Down = false;
unsigned g_framesSubmitted = 0;

const char* Str(XrResult r) {
  static char buf[XR_MAX_RESULT_STRING_SIZE];
  if (xrResultToString && g_instance && XR_SUCCEEDED(xrResultToString(g_instance, r, buf))) return buf;
  snprintf(buf, sizeof(buf), "XrResult %d", r);
  return buf;
}

bool CreateActions();  // Controllers (Stage 3), defined further down.
bool AttachActions();

#define XR_CHECK(call)                                            \
  do {                                                              \
    XrResult r_ = (call);                                           \
    if (XR_FAILED(r_)) {                                            \
      LOG_E("xr", "%s failed: %s", #call, Str(r_));                 \
      return false;                                                 \
    }                                                               \
  } while (0)

std::wstring ActiveRuntimeManifest() {
  wchar_t buf[1024];
  if (GetEnvironmentVariableW(L"XR_RUNTIME_JSON", buf, 1024) > 0) return buf;
  DWORD size = sizeof(buf);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime",
                   RRF_RT_REG_SZ | RRF_SUBKEY_WOW6432KEY, nullptr, buf, &size) != ERROR_SUCCESS)
    return L"";
  return buf;
}

bool LoadRuntime() {
  std::wstring manifest = ActiveRuntimeManifest();
  if (manifest.empty()) {
    LOG_E("xr", "no 32-bit OpenXR runtime is active");
    return false;
  }
  json::Value doc;
  std::string err;
  if (!json::ParseFile(manifest, doc, err)) return false;
  const json::Value* rt = doc.Find("runtime");
  const json::Value* lib = rt ? rt->Find("library_path") : nullptr;
  if (!lib) return false;
  std::wstring path(lib->s.begin(), lib->s.end());
  if (path.size() < 2 || path[1] != L':') path = manifest.substr(0, manifest.find_last_of(L"\\/") + 1) + path;
  HMODULE dll = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!dll) {
    LOG_E("xr", "runtime DLL failed to load (error %lu)", GetLastError());
    return false;
  }
  auto negotiate = reinterpret_cast<PFN_xrNegotiateLoaderRuntimeInterface>(
      GetProcAddress(dll, "xrNegotiateLoaderRuntimeInterface"));
  if (!negotiate) return false;
  XrNegotiateLoaderInfo info{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, XR_LOADER_INFO_STRUCT_VERSION,
                             sizeof(XrNegotiateLoaderInfo), 1, XR_CURRENT_LOADER_RUNTIME_VERSION,
                             XR_MAKE_VERSION(1, 0, 0), XR_MAKE_VERSION(1, 0x3ff, 0xfff)};
  XrNegotiateRuntimeRequest req{XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST, XR_RUNTIME_INFO_STRUCT_VERSION,
                                sizeof(XrNegotiateRuntimeRequest)};
  if (XR_FAILED(negotiate(&info, &req)) || !req.getInstanceProcAddr) return false;
  gipa = req.getInstanceProcAddr;
  gipa(XR_NULL_HANDLE, "xrCreateInstance", reinterpret_cast<PFN_xrVoidFunction*>(&xrCreateInstance));
  return xrCreateInstance != nullptr;
}

bool CreateInstance() {
  // 8g (user: "Have right menu button be pause"): through the Touch layout SteamVR gives the Steam Frame's right Menu
  // button to no one. With the Frame's own profile (XR_VALVE_frame_controller_interaction, when the runtime has it and
  // input.native_frame_profile is on) its buttons are bound the way SteamVR remaps Touch (Valve's docs: X = d-pad down,
  // Y = d-pad left/up/right, A = A, B = X/Y/B, left Menu = View) plus the right Menu.
  const char* exts[3] = {XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
  uint32_t extCount = 1;
  // 2026-12-08 (user: frame rate drops; SteamVR set to 120 Hz, the game can't hold 8.3 ms frames, the headset flips
  // 120/60): XR_FB_display_refresh_rate, when the runtime offers it, lets the game ask for its own rate (vr.headset_hz).
  bool offersFrame = false;
  {
    PFN_xrEnumerateInstanceExtensionProperties enumExt = nullptr;
    gipa(XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties", reinterpret_cast<PFN_xrVoidFunction*>(&enumExt));
    uint32_t n = 0;
    if (enumExt && XR_SUCCEEDED(enumExt(nullptr, 0, &n, nullptr)) && n) {
      std::vector<XrExtensionProperties> props(n, {XR_TYPE_EXTENSION_PROPERTIES});
      if (XR_SUCCEEDED(enumExt(nullptr, n, &n, props.data()))) {
        std::string all;
        for (const auto& p : props) {
          if (strcmp(p.extensionName, "XR_VALVE_frame_controller_interaction") == 0) offersFrame = true;
          if (strcmp(p.extensionName, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME) == 0) g_refreshExt = true;
          all += all.empty() ? "" : " ", all += p.extensionName;
        }
        LOG_I("xr", "runtime extensions: %s", all.c_str());
      }
    }
  }
  if (mod::Cfg()->GetBool("input.native_frame_profile", true)) {
    if (offersFrame) g_frameExt = true, exts[extCount++] = "XR_VALVE_frame_controller_interaction";
    LOG_I("xr", "Steam Frame controller profile: %s", g_frameExt ? "available (its own buttons bound)" : "not offered by the runtime");
  }
  if (g_refreshExt) exts[extCount++] = XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME;
  LOG_I("xr", "choosing the headset's refresh rate: %s", g_refreshExt ? "offered by the runtime" : "not offered by the runtime");
  XrInstanceCreateInfo ci{XR_TYPE_INSTANCE_CREATE_INFO};
  strcpy_s(ci.applicationInfo.applicationName, "SCCT-VR");
  ci.applicationInfo.applicationVersion = 2;
  strcpy_s(ci.applicationInfo.engineName, "Unreal Engine 2");
  ci.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
  ci.enabledExtensionCount = extCount;
  ci.enabledExtensionNames = exts;
  XR_CHECK(xrCreateInstance(&ci, &g_instance));
#define LOAD(name) gipa(g_instance, #name, reinterpret_cast<PFN_xrVoidFunction*>(&name));
  XR_FUNCS(LOAD)
  XrInstanceProperties props{XR_TYPE_INSTANCE_PROPERTIES};
  if (XR_SUCCEEDED(xrGetInstanceProperties(g_instance, &props)))
    LOG_I("xr", "instance: %s %u.%u.%u", props.runtimeName, XR_VERSION_MAJOR(props.runtimeVersion),
          XR_VERSION_MINOR(props.runtimeVersion), XR_VERSION_PATCH(props.runtimeVersion));
  return true;
}

bool GetSystem() {
  XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO};
  gi.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
  XrResult r = xrGetSystem(g_instance, &gi, &g_system);
  if (XR_FAILED(r)) {
    LOG_D("xr", "no headset yet (%s); retrying in 5 s", Str(r));
    return false;
  }
  return true;
}

bool CreateD3D11() {
  XrGraphicsRequirementsD3D11KHR req{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
  XR_CHECK(xrGetD3D11GraphicsRequirementsKHR(g_instance, g_system, &req));
  IDXGIFactory1* factory = nullptr;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) return false;
  IDXGIAdapter1* adapter = nullptr;
  for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
    DXGI_ADAPTER_DESC1 d;
    adapter->GetDesc1(&d);
    if (memcmp(&d.AdapterLuid, &req.adapterLuid, sizeof(LUID)) == 0) break;
    adapter->Release();
    adapter = nullptr;
  }
  factory->Release();
  if (!adapter) {
    LOG_E("xr", "the headset's GPU (LUID from the runtime) wasn't found");
    return false;
  }
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  HRESULT hr = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, levels, 2, D3D11_SDK_VERSION, &g_d3d11,
                                 nullptr, &g_ctx);
  DXGI_ADAPTER_DESC1 d;
  adapter->GetDesc1(&d);
  adapter->Release();
  if (FAILED(hr)) {
    LOG_E("xr", "D3D11CreateDevice failed 0x%08lX", hr);
    return false;
  }
  char name[128];
  WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, name, sizeof(name), nullptr, nullptr);
  LOG_I("xr", "D3D11 device on %s", name);
  return true;
}

bool CreateSession() {
  XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
  binding.device = g_d3d11;
  XrSessionCreateInfo ci{XR_TYPE_SESSION_CREATE_INFO};
  ci.next = &binding;
  ci.systemId = g_system;
  XR_CHECK(xrCreateSession(g_instance, &ci, &g_session));
  XrReferenceSpaceCreateInfo sci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
  sci.poseInReferenceSpace = {{0, 0, 0, 1}, {0, 0, 0}};
  sci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
  XR_CHECK(xrCreateReferenceSpace(g_session, &sci, &g_local));
  sci.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
  XR_CHECK(xrCreateReferenceSpace(g_session, &sci, &g_view));
  LOG_I("xr", "session created; waiting for the runtime to say READY");
  // Controllers are optional for the view: a failure here leaves VR running without them.
  if (mod::Cfg()->Feature("stage3.controllers") && !(CreateActions() && AttachActions()))
    LOG_W("xr", "controller actions unavailable; the view still works");
  return true;
}

bool CreateSwapchain(int eye, uint32_t w, uint32_t h) {
  Chain& c = g_chain[eye];
  if (c.handle) {
    xrDestroySwapchain(c.handle);
    c = Chain{};
  }
  uint32_t n = 0;
  XR_CHECK(xrEnumerateSwapchainFormats(g_session, 0, &n, nullptr));
  std::vector<int64_t> formats(n);
  XR_CHECK(xrEnumerateSwapchainFormats(g_session, n, &n, formats.data()));
  g_format = 0;
  for (int64_t want : {static_cast<int64_t>(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB), static_cast<int64_t>(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)})
    for (int64_t f : formats)
      if (!g_format && f == want) g_format = f;
  if (!g_format) {
    LOG_E("xr", "runtime offers neither BGRA nor RGBA sRGB swapchains");
    return false;
  }
  g_swizzle = g_format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
  ci.format = g_format;
  ci.sampleCount = 1;
  ci.width = w;
  ci.height = h;
  ci.faceCount = 1;
  ci.arraySize = 1;
  ci.mipCount = 1;
  XR_CHECK(xrCreateSwapchain(g_session, &ci, &c.handle));
  XR_CHECK(xrEnumerateSwapchainImages(c.handle, 0, &n, nullptr));
  c.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
  XR_CHECK(xrEnumerateSwapchainImages(c.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(c.images.data())));
  c.width = w;
  c.height = h;
  LOG_I("xr", "eye %d swapchain %ux%u, format %lld%s, %u images", eye, w, h, g_format,
        g_swizzle ? " (RGBA, swizzling)" : "", n);
  return true;
}

// 7h: the copy format - R5G6B5 (vr.copy_16bit, half the bytes read back and uploaded; render/copy16 turns it back into
// the 32-bit swapchain image) when both sides support it, else X8R8G8B8. g_copy16Failed: an upload failed, 32-bit
// from then on.
bool g_copy16 = false, g_copy16Failed = false;
IDirect3DQuery9* g_done[2] = {nullptr, nullptr};  // Per eye: the GPU has finished its staging (splits wait from transfer).
// 8k: GPU eye copies (vr.gpu_eye_copy, on a 9Ex device): each eye's render target is a texture shared with the D3D11
// device, copied straight into the swapchain image - no read back, no upload. g_shareFailed: back to the read back for good.
bool g_share = false, g_shareFailed = false;
IDirect3DTexture9* g_rtTex[2] = {nullptr, nullptr};
ID3D11Texture2D* g_rt11[2] = {nullptr, nullptr};
double NowMs();

void ReleaseHudRegions();  // 8b, below.
void ReleaseCopyResources() {
  fxaa::Release();  // 9b: its views hold the eye images and swapchain images.
  ReleaseHudRegions();
  for (auto& rt : g_rt)
    if (rt) rt->Release(), rt = nullptr;
  for (auto& t : g_rtTex)
    if (t) t->Release(), t = nullptr;
  for (auto& t : g_rt11)
    if (t) t->Release(), t = nullptr;
  g_share = false;
  for (auto& q : g_done)
    if (q) q->Release(), q = nullptr;
  if (g_sys) g_sys->Release();
  g_sys = nullptr;
  g_dev9 = nullptr;
  g_staged[0] = g_staged[1] = false;
}

// 8k: the eye render targets as textures shared with the D3D11 device (a 9Ex device only). False (and the read back
// is used) if that can't be done; a failure is logged once and not tried again.
bool ShareTargets(IDirect3DDevice9* dev, UINT w, UINT h) {
  if (!mod::Cfg()->GetBool("vr.gpu_eye_copy", true) || g_shareFailed || !g_d3d11) return false;
  IDirect3DDevice9Ex* ex = nullptr;
  if (FAILED(dev->QueryInterface(__uuidof(IDirect3DDevice9Ex), reinterpret_cast<void**>(&ex))) || !ex) return false;
  ex->Release();
  for (int e = 0; e < 2; ++e) {
    HANDLE handle = nullptr;
    HRESULT hr = dev->CreateTexture(w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_rtTex[e], &handle);
    const char* step = "a shared render texture";
    if (SUCCEEDED(hr)) step = "its surface", hr = g_rtTex[e]->GetSurfaceLevel(0, &g_rt[e]);
    if (SUCCEEDED(hr)) step = "D3D11 OpenSharedResource", hr = g_d3d11->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&g_rt11[e]));
    if (FAILED(hr)) {
      LOG_W("xr", "GPU eye copies unavailable (%s: 0x%08lX): reading back as before", step, hr);
      g_shareFailed = true;
      for (int k = 0; k < 2; ++k) {
        if (g_rt[k]) g_rt[k]->Release(), g_rt[k] = nullptr;
        if (g_rtTex[k]) g_rtTex[k]->Release(), g_rtTex[k] = nullptr;
        if (g_rt11[k]) g_rt11[k]->Release(), g_rt11[k] = nullptr;
      }
      return false;
    }
  }
  g_share = true;
  return true;
}

// Back buffer -> eye `eye`'s scaled render target (queued on the GPU; nothing waits).
bool StageBackBuffer(IDirect3DDevice9* dev, int eye) {
  IDirect3DSurface9* bb = nullptr;
  if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return false;
  D3DSURFACE_DESC desc;
  bb->GetDesc(&desc);
  // Re-create the copy surfaces on a new device, a new back buffer size, or a changed
  // vr.max_copy_width / vr.copy_16bit (apply live).
  double maxW = mod::Cfg()->GetFloat("vr.max_copy_width", 4096);  // 7s: room for the headset's width.
  // 8g: a supersampled back buffer (vr.supersample) is scaled down to the headset's width on the GPU here, so the read-back
  // costs what it did.
  if (const double hw = mod::Cfg()->GetFloat("vr.headset_width", 0); hw >= 320) maxW = std::min(maxW, hw);
  bool want16 = mod::Cfg()->GetBool("vr.copy_16bit", true) && !g_copy16Failed && g_d3d11 && copy16::Supported(g_d3d11);
  static double lastMaxW = 0;
  static UINT lastBbW = 0, lastBbH = 0;
  static bool last16 = false, lastShareFailed = false;
  if (dev != g_dev9 || !g_rt[0] || maxW != lastMaxW || desc.Width != lastBbW || desc.Height != lastBbH || want16 != last16 ||
      g_shareFailed != lastShareFailed) {
    lastShareFailed = g_shareFailed;
    ReleaseCopyResources();
    lastMaxW = maxW;
    lastBbW = desc.Width;
    lastBbH = desc.Height;
    last16 = want16;
    IDirect3D9* d3d = nullptr;
    if (want16 && SUCCEEDED(dev->GetDirect3D(&d3d))) {
      want16 = SUCCEEDED(d3d->CheckDeviceFormatConversion(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, desc.Format, D3DFMT_R5G6B5));
      d3d->Release();
    }
    const D3DFORMAT fmt = want16 ? D3DFMT_R5G6B5 : D3DFMT_X8R8G8B8;
    double scale = desc.Width > maxW ? maxW / desc.Width : 1.0;
    UINT w = static_cast<UINT>(desc.Width * scale) & ~1u, h = static_cast<UINT>(desc.Height * scale) & ~1u;
    const bool share = ShareTargets(dev, w, h);  // 8k: on the GPU, when it can be.
    if (!share && (FAILED(dev->CreateRenderTarget(w, h, fmt, D3DMULTISAMPLE_NONE, 0, FALSE, &g_rt[0], nullptr)) ||
                   FAILED(dev->CreateRenderTarget(w, h, fmt, D3DMULTISAMPLE_NONE, 0, FALSE, &g_rt[1], nullptr)) ||
                   FAILED(dev->CreateOffscreenPlainSurface(w, h, fmt, D3DPOOL_SYSTEMMEM, &g_sys, nullptr)))) {
      LOG_E("xr", "couldn't create %ux%u copy surfaces", w, h);
      ReleaseCopyResources();
      bb->Release();
      return false;
    }
    for (auto& q : g_done) dev->CreateQuery(D3DQUERYTYPE_EVENT, &q);
    g_dev9 = dev;
    g_copy16 = want16 && !share;
    g_aspect = double(w) / h;
    LOG_I("xr", "copying %ux%u back buffer at %ux%u, %s (aspect %.3f)", desc.Width, desc.Height, w, h,
          share ? "on the GPU (shared with the headset)" : g_copy16 ? "16-bit" : "32-bit", g_aspect);
  }
  const bool ok = SUCCEEDED(dev->StretchRect(bb, nullptr, g_rt[eye], nullptr, D3DTEXF_LINEAR));
  if (ok && g_done[eye]) g_done[eye]->Issue(D3DISSUE_END);
  bb->Release();
  return ok;
}

// Eye `eye`'s staged image -> system memory, locked: first waits for the GPU to finish it (`waitMs`), then copies.
bool ReadBackStaged(IDirect3DDevice9* dev, int eye, D3DLOCKED_RECT& locked, double& waitMs) {
  if (dev != g_dev9 || !g_rt[eye] || !g_sys) return false;
  const double t0 = NowMs();
  if (g_done[eye])
    while (g_done[eye]->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE && NowMs() - t0 < 50) {}
  waitMs = NowMs() - t0;
  // Locked writable: menu frames get the pointer drawn in (it's the Windows cursor, not in the image).
  return SUCCEEDED(dev->GetRenderTargetData(g_rt[eye], g_sys)) && SUCCEEDED(g_sys->LockRect(&locked, nullptr, 0));
}

// A classic arrow pointer (1 = white fill, 2 = black outline), 12 x 19, tip at (0, 0).
const char* const kArrow[19] = {
    "2           ", "22          ", "212         ", "2112        ", "21112       ", "211112      ", "2111112     ",
    "21111112    ", "211111112   ", "2111111112  ", "21111111112 ", "211111122222", "2111211112  ", "211202111 2 ",
    "21202 2112  ", "2202  21112 ", "202    2112 ", "        212 ", "         2  "};

// Draws the pointer at (u, v) of a BGRX image, scaled for its height (one arrow pixel per 1080/18 rows).
void DrawPointer(uint8_t* bits, int pitch, int w, int h, double u, double v) {
  const int scale = std::max(1, h / 540);
  const int x0 = static_cast<int>(u * w), y0 = static_cast<int>(v * h);
  for (int ay = 0; ay < 19; ++ay)
    for (int ax = 0; ax < 12; ++ax) {
      const char c = kArrow[ay][ax];
      if (c != '1' && c != '2') continue;
      const uint8_t val = c == '1' ? 255 : 0;
      for (int sy = 0; sy < scale; ++sy)
        for (int sx = 0; sx < scale; ++sx) {
          const int x = x0 + ax * scale + sx, y = y0 + ay * scale + sy;
          if (x < 0 || y < 0 || x >= w || y >= h) continue;
          uint8_t* px = bits + y * pitch + x * 4;
          px[0] = px[1] = px[2] = val;
        }
    }
}


// 8b: pieces of the game's own HUD (drawn into a hidden texture, render/device_hooks) for the wrist: 0 the meters'
// corner (the watch), 1 the quick inventory (the menu panel). Copied on the GPU with the left eye, read back with it,
// uploaded at the frame's end. Where each piece is on the screen: hud.meter_* / hud.menu_* (fractions of the screen).
struct HudRegion {
  IDirect3DSurface9* rt = nullptr;
  IDirect3DSurface9* sys = nullptr;
  UINT w = 0, h = 0;
  Chain chain;
  bool staged = false, ready = false, failed = false, uploaded = false;
  std::vector<uint8_t> px;
  std::vector<uint8_t> lastRaw;  // The pixels last uploaded, as read back (unchanged: no new upload).
  int lastBackA = -1, lastSwizzle = -1;
  double aspect = 2;  // Width / height of the piece on the screen.
};
HudRegion g_hudR[4];  // 8c: 0 the meters, 1 the quick inventory, 2 the interaction menu (wrist::Mode); 8g: 3 the health bar (right wrist).
bool g_hudDump = false;
void ReleaseHudRegions() {
  for (HudRegion& r : g_hudR) {
    if (r.rt) r.rt->Release(), r.rt = nullptr;
    if (r.sys) r.sys->Release(), r.sys = nullptr;
    r.staged = false;
  }
}
void HudRect(int i, double out[4]) {
  auto cfg = mod::Cfg();
  const char* p = i == 0 ? "hud.meter_" : i == 1 ? "hud.menu_" : i == 2 ? "hud.interact_" : "hud.health_";
  // Placed from the saved HUD picture (2644x1486): the meters panel bottom right; the interaction menu under the
  // health bar, top right; the quick inventory (its boxes and the line naming them) bottom middle.
  // 8g: the health bar, top right (980-1300 x 38-72 of the 1322x743 picture).
  const double d[4][4] = {{0.795, 0.765, 0.985, 0.972}, {0.37, 0.80, 0.675, 0.968}, {0.745, 0.09, 0.982, 0.27}, {0.738, 0.045, 0.985, 0.102}};
  const char* k[4] = {"x0", "y0", "x1", "y1"};
  for (int j = 0; j < 4; ++j) out[j] = cfg->GetFloat(std::string(p) + k[j], d[i][j]);
}
// 9b (the squarer picture): the places above were measured on a 16:9 screen, where the widescreen fix moves the HUD's
// side pieces out to the screen's edges at the HUD's own size (it scales with the height). On a screen of another shape
// (`aspect`) the pieces keep their distance from their edge in heights: the meters, the interaction menu and the health
// bar from the right edge, the quick inventory from the middle.
void HudRectFor(int i, double aspect, double out[4]) {
  HudRect(i, out);
  constexpr double kMeasured = 2644.0 / 1486.0;
  if (aspect <= 0 || std::fabs(aspect - kMeasured) < 0.01) return;
  const double k = kMeasured / aspect;
  for (int j : {0, 2}) out[j] = i == 1 ? 0.5 + (out[j] - 0.5) * k : 1.0 - (1.0 - out[j]) * k;
}
void StageHud(IDirect3DDevice9* dev) {
  IDirect3DSurface9* s = render::HudSurface();
  if (!s || !mod::Cfg()->GetBool("hud.wrist", true)) return;
  D3DSURFACE_DESC d;
  s->GetDesc(&d);
  static unsigned frame = 0;
  ++frame;
  const bool healthOn = mod::Cfg()->GetBool("hud.health_wrist", true);
  for (int i = 0; i < 4; ++i) {
    HudRegion& r = g_hudR[i];
    if (i < 3 && i != wrist::CurrentMode()) continue;  // Only the piece on show.
    if (i == 0 && (frame & 1)) continue;  // The meters at half rate.
    if (i == 3 && (!healthOn || (frame & 3) != 1)) continue;  // 8g: the health bar, every fourth frame.
    const UINT w = 512, h = i == 0 ? 512 : i == 1 ? 384 : i == 2 ? 512 : 64;
    if (!r.rt) {
      if (FAILED(dev->CreateRenderTarget(w, h, D3DFMT_A8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &r.rt, nullptr)) ||
          FAILED(dev->CreateOffscreenPlainSurface(w, h, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &r.sys, nullptr))) {
        if (!r.failed) r.failed = true, LOG_W("xr", "HUD piece %d: copy surfaces couldn't be made", i);
        ReleaseHudRegions();
        return;
      }
      r.w = w, r.h = h;
    }
    double f[4];
    HudRectFor(i, double(d.Width) / d.Height, f);  // 9b: any screen shape.
    const RECT src{static_cast<LONG>(f[0] * d.Width), static_cast<LONG>(f[1] * d.Height), static_cast<LONG>(f[2] * d.Width), static_cast<LONG>(f[3] * d.Height)};
    if (src.right <= src.left || src.bottom <= src.top) continue;
    r.aspect = double(src.right - src.left) / double(src.bottom - src.top);
    if (i < 3) wrist::SetAspect(static_cast<wrist::Mode>(i), r.aspect);
    r.staged = SUCCEEDED(dev->StretchRect(s, &src, r.rt, nullptr, D3DTEXF_LINEAR));
  }
  // diag.hud_dump (and once, 20 s into play): the whole HUD texture saved as SCCTVR\hud_dump.bmp, to place the pieces.
  static DWORD firstSeen = 0;
  if (!firstSeen) firstSeen = GetTickCount();
  // 8c: once each with the quick inventory and the interaction menu up (0.7 s after they open, so they're drawn).
  static bool autoDumped = false, invDumped = false, interactDumped = false;
  static DWORD modeSince = 0;
  static int lastMode = 0;
  const int mode = wrist::CurrentMode();
  if (mode != lastMode) lastMode = mode, modeSince = GetTickCount();
  const bool settled = GetTickCount() - modeSince > 700;
  const bool forMenu = settled && ((mode == wrist::kInventory && !invDumped) || (mode == wrist::kInteract && !interactDumped));
  const bool want = mod::Cfg()->GetBool("diag.hud_dump", false) || (!autoDumped && GetTickCount() - firstSeen > 20000) || forMenu;
  if (want) {
    if (!autoDumped && GetTickCount() - firstSeen > 20000) autoDumped = true;
    if (forMenu) (mode == wrist::kInventory ? invDumped : interactDumped) = true;
    IDirect3DSurface9* sys = nullptr;
    if (SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr))) {
      D3DLOCKED_RECT lr;
      if (SUCCEEDED(dev->GetRenderTargetData(s, sys)) && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
        const std::wstring path = mod::DataDir() + (!forMenu ? L"/hud_dump.bmp" : mode == wrist::kInventory ? L"/hud_dump_inventory.bmp" : L"/hud_dump_interact.bmp");
        FILE* fp = nullptr;
        _wfopen_s(&fp, path.c_str(), L"wb");
        if (fp) {
          const uint32_t rowBytes = d.Width * 4, size = 54 + rowBytes * d.Height;
          uint8_t hdr[54] = {'B', 'M'};
          auto put32 = [&](int at, uint32_t v) { memcpy(hdr + at, &v, 4); };
          put32(2, size), put32(10, 54), put32(14, 40), put32(18, d.Width), put32(22, static_cast<uint32_t>(-static_cast<int32_t>(d.Height)));
          hdr[26] = 1, hdr[28] = 32;
          fwrite(hdr, 1, 54, fp);
          for (UINT y = 0; y < d.Height; ++y) fwrite(static_cast<uint8_t*>(lr.pBits) + size_t(y) * lr.Pitch, 1, rowBytes, fp);
          fclose(fp);
          LOG_I("hud", "HUD texture saved (%ux%u)%s", d.Width, d.Height, forMenu ? " with the quick inventory open" : "");
        }
        sys->UnlockRect();
      }
      sys->Release();
    }
  }
}
void ReadHud(IDirect3DDevice9* dev) {
  for (HudRegion& r : g_hudR) {
    if (!r.staged || !r.rt || !r.sys) continue;
    r.staged = false;
    D3DLOCKED_RECT lr;
    if (FAILED(dev->GetRenderTargetData(r.rt, r.sys)) || FAILED(r.sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) continue;
    r.px.resize(size_t(r.w) * r.h * 4);
    for (UINT y = 0; y < r.h; ++y) memcpy(&r.px[size_t(y) * r.w * 4], static_cast<uint8_t*>(lr.pBits) + size_t(y) * lr.Pitch, r.w * 4);
    r.sys->UnlockRect();
    r.ready = true;
  }
}
// Render side: the piece's swapchain, refreshed when new pixels came back. False until it has an image.
bool UploadHud(int i) {
  HudRegion& r = g_hudR[i];
  if (!g_format || !r.w) return false;
  if (!r.chain.handle) {
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = g_format;
    ci.sampleCount = 1;
    ci.width = r.w, ci.height = r.h;
    ci.faceCount = ci.arraySize = ci.mipCount = 1;
    uint32_t n = 0;
    if (XR_FAILED(xrCreateSwapchain(g_session, &ci, &r.chain.handle)) || XR_FAILED(xrEnumerateSwapchainImages(r.chain.handle, 0, &n, nullptr))) {
      r.chain = Chain{};
      return false;
    }
    r.chain.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    xrEnumerateSwapchainImages(r.chain.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(r.chain.images.data()));
    r.chain.width = r.w, r.chain.height = r.h;
  }
  if (r.ready) {
    r.ready = false;
    std::vector<uint8_t>& px = r.px;
    // 8c: the HUD texture's alpha isn't the HUD's (the game writes colour over black, alpha left 0), so the watch goes by
    // brightness: lit HUD shows solid, the dark rest is a dark backing (hud.backing_alpha) so it reads as a screen.
    const uint8_t backA = static_cast<uint8_t>(std::clamp(mod::Cfg()->GetFloat("hud.backing_alpha", 190), 0.0, 255.0));
    // 2026-12-08 (frame rate at 120 Hz): the same pixels as last time (a still meter, an unchanged menu) aren't converted
    // or uploaded again; the conversion goes through tables (the same values as the per-pixel max/min it replaces).
    if (r.uploaded && backA == r.lastBackA && int(g_swizzle) == r.lastSwizzle && px == r.lastRaw) return true;
    r.lastRaw = px, r.lastBackA = backA, r.lastSwizzle = g_swizzle;
    static uint8_t alphaOf[256], floorOf[256];
    static int tableBackA = -1;
    if (tableBackA != backA) {
      for (int v = 0; v < 256; ++v)
        alphaOf[v] = static_cast<uint8_t>(std::max<int>(backA, std::min(255, v * 3))), floorOf[v] = static_cast<uint8_t>(std::max(v, 10));
      tableBackA = backA;
    }
    uint8_t brightest = 0;
    uint8_t* q = px.data();
    for (uint8_t* end = q + (px.size() & ~size_t(3)); q != end; q += 4) {
      const uint8_t b0 = q[0], b1 = q[1], b2 = q[2];
      const uint8_t lum = std::max(b0, std::max(b1, b2));
      if (lum > brightest) brightest = lum;
      q[0] = floorOf[g_swizzle ? b2 : b0], q[1] = floorOf[b1], q[2] = floorOf[g_swizzle ? b0 : b2], q[3] = alphaOf[lum];
    }
    static DWORD lastLog[4] = {0, 0, 0, 0};
    if (GetTickCount() - lastLog[i] > 10000) lastLog[i] = GetTickCount(), LOG_I("hud", "wrist piece %d: brightest %d of 255 (0 = nothing drawn there)", i, brightest);
    uint32_t index = 0;
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    if (XR_SUCCEEDED(xrAcquireSwapchainImage(r.chain.handle, &ai, &index))) {
      xrWaitSwapchainImage(r.chain.handle, &wi);
      g_ctx->UpdateSubresource(r.chain.images[index].texture, 0, nullptr, px.data(), r.w * 4, 0);
      XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
      xrReleaseSwapchainImage(r.chain.handle, &ri);
      r.uploaded = true;
    }
  }
  return r.uploaded;
}
bool g_drawPointerNext = false;  // Set by CaptureEye's caller for menu frames.

bool GlovesInto(const Chain& c, uint32_t index, int eye);  // Sam's gloves into a stereo eye image (defined below).

// Copies the current back buffer into eye `eye`'s swapchain. Returns false if nothing was copied.
// 6z (performance: "why CPU times are so noticeably high"): what each eye copy costs, logged every 10 s - the wait for the
// GPU and the read back to memory (ReadBackBuffer), and the upload to the headset's texture.
struct CopyStats {
  LARGE_INTEGER freq{};
  double waitMs = 0, readMs = 0, uploadMs = 0, glovesMs = 0;
  unsigned copies = 0;
  DWORD since = 0;
} g_copyStats;
double NowMs() {
  if (!g_copyStats.freq.QuadPart) QueryPerformanceFrequency(&g_copyStats.freq);
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return double(t.QuadPart) * 1000.0 / g_copyStats.freq.QuadPart;
}

// 9h (user's clip, 2026-12-08: "the right eye is still jittering"; measured in it: the left picture moved a steady 17 px a
// recorded frame while the head turned, the right 17, 9, 25, 17, 9, 25 - every third frame the whole right picture a
// headset frame behind, though both eyes were drawn from the same pose): the eye copies and gloves were queued on the D3D11
// context and never flushed, and the right eye's, the last queued before xrEndFrame, could still be unrun when the
// compositor took the image - it showed the eye's previous one. Each eye's work is now flushed with a marker after it, and
// xrEndFrame waits (up to vr.eye_copy_wait_ms) until both markers are passed; how often one wasn't is logged.
ID3D11Query* g_eyeCopyDone[2] = {nullptr, nullptr};
bool g_eyeCopyIssued[2] = {false, false};
struct HandOverStats {
  unsigned frames = 0, late = 0, gaveUp = 0;
  double waitMs = 0, maxMs = 0;
  DWORD since = 0;
} g_handOver;
void MarkEyeCopied(int eye) {
  if (!g_d3d11 || !g_ctx) return;
  if (!g_eyeCopyDone[eye]) {
    D3D11_QUERY_DESC qd{D3D11_QUERY_EVENT, 0};
    if (FAILED(g_d3d11->CreateQuery(&qd, &g_eyeCopyDone[eye]))) return g_ctx->Flush();
  }
  g_ctx->End(g_eyeCopyDone[eye]);
  g_ctx->Flush();
  g_eyeCopyIssued[eye] = true;
}
void WaitEyeCopies() {
  if (!g_ctx || !(g_eyeCopyIssued[0] || g_eyeCopyIssued[1])) return;
  const double cap = std::clamp(static_cast<double>(mod::Cfg()->GetFloat("vr.eye_copy_wait_ms", 3)), 0.0, 10.0);
  const double t0 = NowMs();
  bool late = false, gaveUp = false;
  for (int eye = 0; eye < 2; ++eye) {
    if (!g_eyeCopyIssued[eye]) continue;
    g_eyeCopyIssued[eye] = false;
    BOOL done = FALSE;
    while (g_ctx->GetData(g_eyeCopyDone[eye], &done, sizeof done, 0) == S_FALSE) {
      late = true;
      if (NowMs() - t0 >= cap) {
        gaveUp = true;
        break;
      }
      YieldProcessor();
    }
  }
  const double ms = NowMs() - t0;
  ++g_handOver.frames, g_handOver.late += late, g_handOver.gaveUp += gaveUp, g_handOver.waitMs += ms, g_handOver.maxMs = std::max(g_handOver.maxMs, ms);
  if (!g_handOver.since) g_handOver.since = GetTickCount();
  if (GetTickCount() - g_handOver.since > 10000) {
    LOG_I("perf", "eye copies at the hand-over to the headset: %u of %u frames still copying (%u past the %.1f ms wait), wait %.2f ms avg, %.2f max",
          g_handOver.late, g_handOver.frames, g_handOver.gaveUp, cap, g_handOver.waitMs / g_handOver.frames, g_handOver.maxMs);
    g_handOver = {};
    g_handOver.since = GetTickCount();
  }
}

// Reads eye `eye`'s staged image back and uploads it into its swapchain (gloves drawn in for a stereo pass).
// 8k: eye `eye` on the GPU - once the game's GPU is done with its copy (the event query), the shared texture is copied
// straight into the swapchain image by the D3D11 device. B8G8R8A8_UNORM into the _SRGB swapchain: the same bits, as the
// read back put there (tools/d3d9share checked it).
bool FinishEyeShared(IDirect3DDevice9* dev, int eye) {
  if (dev != g_dev9 || !g_rt11[eye]) return false;
  const double t0 = NowMs();
  if (g_done[eye])
    while (g_done[eye]->GetData(nullptr, 0, D3DGETDATA_FLUSH) == S_FALSE && NowMs() - t0 < 50) {}
  const double waitMs = NowMs() - t0;
  if (eye == 0) ReadHud(dev);  // 8b.
  D3D11_TEXTURE2D_DESC d{};
  g_rt11[eye]->GetDesc(&d);
  Chain& c = g_chain[eye];
  bool ok = (c.handle && c.width == d.Width && c.height == d.Height) || CreateSwapchain(eye, d.Width, d.Height);
  if (ok && g_swizzle) {
    LOG_W("xr", "GPU eye copies: the headset only takes RGBA images - reading back as before");
    g_shareFailed = true;
    return false;
  }
  uint32_t index = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = XR_INFINITE_DURATION;
  ok = ok && XR_SUCCEEDED(xrAcquireSwapchainImage(c.handle, &ai, &index)) && XR_SUCCEEDED(xrWaitSwapchainImage(c.handle, &wi));
  if (!ok) return false;
  const double u0 = NowMs();
  // 9b: smoothed by FXAA and/or sharpened on the way in (vr.fxaa, vr.sharpen), else copied as it is.
  const fxaa::Params aa = fxaa::Settings();
  if (!(aa.Any() && fxaa::Apply(g_d3d11, g_ctx, g_rt11[eye], c.images[index].texture, static_cast<DXGI_FORMAT>(g_format), c.width, c.height, aa)))
    g_ctx->CopyResource(c.images[index].texture, g_rt11[eye]);
  const double u1 = NowMs();
  if (g_stagedPass[eye] >= 0) GlovesInto(c, index, eye);
  g_copyStats.waitMs += waitMs, g_copyStats.uploadMs += u1 - u0, g_copyStats.glovesMs += NowMs() - u1, ++g_copyStats.copies;
  if (!g_copyStats.since) g_copyStats.since = GetTickCount();
  if (GetTickCount() - g_copyStats.since > 10000 && g_copyStats.copies) {
    const double n = g_copyStats.copies;
    LOG_I("perf", "eye copy (on the GPU), average per eye: GPU wait %.2f ms, copy %.2f ms, gloves %.2f ms (%u copies)", g_copyStats.waitMs / n,
          g_copyStats.uploadMs / n, g_copyStats.glovesMs / n, g_copyStats.copies);
    g_copyStats = {g_copyStats.freq};
    g_copyStats.since = GetTickCount();
  }
  MarkEyeCopied(eye);  // 9h.
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xrReleaseSwapchainImage(c.handle, &ri);
  return true;
}

bool FinishEye(IDirect3DDevice9* dev, int eye) {
  if (!g_staged[eye]) return false;
  g_staged[eye] = false;
  if (g_share) return FinishEyeShared(dev, eye);  // 8k.
  D3DLOCKED_RECT locked{};
  const double t0 = NowMs();
  double waitMs = 0;
  if (!ReadBackStaged(dev, eye, locked, waitMs)) return false;
  if (eye == 0) ReadHud(dev);  // 8b (the GPU is done with this frame's copies now).
  const double t1 = NowMs();
  g_copyStats.waitMs += waitMs, g_copyStats.readMs += t1 - t0 - waitMs;
  D3DSURFACE_DESC d;
  g_sys->GetDesc(&d);
  if (g_drawPointerNext && !g_copy16) {  // (16-bit: the calibration arrow isn't drawn.)
    double u = 0, v = 0;
    if (pointer::CursorInGame(u, v))
      DrawPointer(static_cast<uint8_t*>(locked.pBits), locked.Pitch, static_cast<int>(d.Width), static_cast<int>(d.Height), u, v);
  }
  Chain& c = g_chain[eye];
  bool ok = (c.handle && c.width == d.Width && c.height == d.Height) || CreateSwapchain(eye, d.Width, d.Height);
  uint32_t index = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = XR_INFINITE_DURATION;
  ok = ok && XR_SUCCEEDED(xrAcquireSwapchainImage(c.handle, &ai, &index)) && XR_SUCCEEDED(xrWaitSwapchainImage(c.handle, &wi));
  if (ok) {
    const void* src = locked.pBits;
    UINT pitch = static_cast<UINT>(locked.Pitch);
    if (g_swizzle && !g_copy16) {
      g_swizzleBuf.resize(size_t(d.Width) * d.Height * 4);
      for (UINT y = 0; y < d.Height; ++y) {
        const uint8_t* s = static_cast<const uint8_t*>(locked.pBits) + y * locked.Pitch;
        uint8_t* o = g_swizzleBuf.data() + size_t(y) * d.Width * 4;
        for (UINT x = 0; x < d.Width; ++x, s += 4, o += 4) { o[0] = s[2]; o[1] = s[1]; o[2] = s[0]; o[3] = 255; }
      }
      src = g_swizzleBuf.data();
      pitch = d.Width * 4;
    }
    const double u0 = NowMs();
    if (!g_copy16) {
      g_ctx->UpdateSubresource(c.images[index].texture, 0, nullptr, src, pitch, 0);
    } else if (!copy16::Upload(g_d3d11, g_ctx, c.images[index].texture, static_cast<DXGI_FORMAT>(g_format), d.Width, d.Height, src, pitch)) {
      g_copy16Failed = true;  // 32-bit from the next frame (the surfaces are made again).
      LOG_W("xr", "16-bit eye copy failed: back to 32-bit");
    }
    const double u1 = NowMs();
    if (g_stagedPass[eye] >= 0) GlovesInto(c, index, eye);
    g_copyStats.uploadMs += u1 - u0, g_copyStats.glovesMs += NowMs() - u1, ++g_copyStats.copies;
    if (!g_copyStats.since) g_copyStats.since = GetTickCount();
    if (GetTickCount() - g_copyStats.since > 10000 && g_copyStats.copies) {
      const double n = g_copyStats.copies;
      LOG_I("perf", "eye copy (%s), average per eye: GPU wait %.2f ms, read back %.2f ms, upload %.2f ms, gloves %.2f ms (%u copies)",
            g_copy16 ? "16-bit" : "32-bit", g_copyStats.waitMs / n, g_copyStats.readMs / n, g_copyStats.uploadMs / n, g_copyStats.glovesMs / n,
            g_copyStats.copies);
      g_copyStats = {g_copyStats.freq};
      g_copyStats.since = GetTickCount();
    }
    MarkEyeCopied(eye);  // 9h.
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    xrReleaseSwapchainImage(c.handle, &ri);
  }
  g_sys->UnlockRect();
  return ok;
}

// --- Controllers (Stage 3). The OpenXR side only knows generic per-hand controls; which game
// action a control triggers is the action map's job (input/action_map, config/bindings.json), so
// rebinding and hand swaps never touch these bindings.
XrActionSet g_actionSet = XR_NULL_HANDLE;
XrPath g_handPath[2] = {XR_NULL_PATH, XR_NULL_PATH};
XrAction g_aStick = XR_NULL_HANDLE, g_aStickClick = XR_NULL_HANDLE, g_aTrigger = XR_NULL_HANDLE,
         g_aGrip = XR_NULL_HANDLE, g_aPrimary = XR_NULL_HANDLE, g_aSecondary = XR_NULL_HANDLE,
         g_aMenu = XR_NULL_HANDLE, g_aGripPose = XR_NULL_HANDLE, g_aAimPose = XR_NULL_HANDLE,
         g_aHaptic = XR_NULL_HANDLE;
XrSpace g_gripSpace[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE}, g_aimSpace[2] = {XR_NULL_HANDLE, XR_NULL_HANDLE};
bool g_actionsReady = false;
input::HandControls g_controls[2];
HandPoses g_handPoses[2];
std::string g_profile[2];
std::string g_family = "touch";

XrPath P(const char* s) {
  XrPath p = XR_NULL_PATH;
  xrStringToPath(g_instance, s, &p);
  return p;
}

XrAction MakeAction(const char* name, const char* label, XrActionType type) {
  XrActionCreateInfo ci{XR_TYPE_ACTION_CREATE_INFO};
  strcpy_s(ci.actionName, name);
  strcpy_s(ci.localizedActionName, label);
  ci.actionType = type;
  ci.countSubactionPaths = 2;
  ci.subactionPaths = g_handPath;
  XrAction a = XR_NULL_HANDLE;
  XrResult r = xrCreateAction(g_actionSet, &ci, &a);
  if (XR_FAILED(r)) LOG_E("xr", "xrCreateAction(%s): %s", name, Str(r));
  return a;
}

// Suggests bindings for one interaction profile; a profile the runtime doesn't know is skipped.
void Suggest(const char* profile, const std::vector<std::pair<XrAction, const char*>>& list) {
  std::vector<XrActionSuggestedBinding> b;
  for (const auto& [action, path] : list) b.push_back({action, P(path)});
  XrInteractionProfileSuggestedBinding s{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
  s.interactionProfile = P(profile);
  s.countSuggestedBindings = static_cast<uint32_t>(b.size());
  s.suggestedBindings = b.data();
  XrResult r = xrSuggestInteractionProfileBindings(g_instance, &s);
  LOG_I("xr", "bindings for %s: %s", profile, XR_SUCCEEDED(r) ? "ok" : Str(r));
}

bool CreateActions() {
  XrActionSetCreateInfo si{XR_TYPE_ACTION_SET_CREATE_INFO};
  strcpy_s(si.actionSetName, "scctvr");
  strcpy_s(si.localizedActionSetName, "Splinter Cell VR");
  XR_CHECK(xrCreateActionSet(g_instance, &si, &g_actionSet));
  g_handPath[0] = P("/user/hand/left");
  g_handPath[1] = P("/user/hand/right");
  g_aStick = MakeAction("thumbstick", "Thumbstick", XR_ACTION_TYPE_VECTOR2F_INPUT);
  g_aStickClick = MakeAction("thumbstick_click", "Thumbstick click", XR_ACTION_TYPE_BOOLEAN_INPUT);
  g_aTrigger = MakeAction("trigger", "Trigger", XR_ACTION_TYPE_FLOAT_INPUT);
  g_aGrip = MakeAction("grip", "Grip", XR_ACTION_TYPE_FLOAT_INPUT);
  g_aPrimary = MakeAction("primary", "A / X", XR_ACTION_TYPE_BOOLEAN_INPUT);
  g_aSecondary = MakeAction("secondary", "B / Y", XR_ACTION_TYPE_BOOLEAN_INPUT);
  g_aMenu = MakeAction("menu", "Menu", XR_ACTION_TYPE_BOOLEAN_INPUT);
  g_aGripPose = MakeAction("grip_pose", "Hand (grip) pose", XR_ACTION_TYPE_POSE_INPUT);
  g_aAimPose = MakeAction("aim_pose", "Hand (aim) pose", XR_ACTION_TYPE_POSE_INPUT);
  g_aHaptic = MakeAction("haptic", "Vibration", XR_ACTION_TYPE_VIBRATION_OUTPUT);

  // Meta Touch: the primary layout (works on most PC headsets; SteamVR remaps it to Steam Frame).
  Suggest("/interaction_profiles/oculus/touch_controller",
          {{g_aStick, "/user/hand/left/input/thumbstick"}, {g_aStick, "/user/hand/right/input/thumbstick"},
           {g_aStickClick, "/user/hand/left/input/thumbstick/click"}, {g_aStickClick, "/user/hand/right/input/thumbstick/click"},
           {g_aTrigger, "/user/hand/left/input/trigger/value"}, {g_aTrigger, "/user/hand/right/input/trigger/value"},
           {g_aGrip, "/user/hand/left/input/squeeze/value"}, {g_aGrip, "/user/hand/right/input/squeeze/value"},
           {g_aPrimary, "/user/hand/left/input/x/click"}, {g_aPrimary, "/user/hand/right/input/a/click"},
           {g_aSecondary, "/user/hand/left/input/y/click"}, {g_aSecondary, "/user/hand/right/input/b/click"},
           {g_aMenu, "/user/hand/left/input/menu/click"},
           {g_aGripPose, "/user/hand/left/input/grip/pose"}, {g_aGripPose, "/user/hand/right/input/grip/pose"},
           {g_aAimPose, "/user/hand/left/input/aim/pose"}, {g_aAimPose, "/user/hand/right/input/aim/pose"},
           {g_aHaptic, "/user/hand/left/output/haptic"}, {g_aHaptic, "/user/hand/right/output/haptic"}});
  // Valve Index: same layout with A/B on both hands; no menu button (system is reserved).
  Suggest("/interaction_profiles/valve/index_controller",
          {{g_aStick, "/user/hand/left/input/thumbstick"}, {g_aStick, "/user/hand/right/input/thumbstick"},
           {g_aStickClick, "/user/hand/left/input/thumbstick/click"}, {g_aStickClick, "/user/hand/right/input/thumbstick/click"},
           {g_aTrigger, "/user/hand/left/input/trigger/value"}, {g_aTrigger, "/user/hand/right/input/trigger/value"},
           {g_aGrip, "/user/hand/left/input/squeeze/value"}, {g_aGrip, "/user/hand/right/input/squeeze/value"},
           {g_aPrimary, "/user/hand/left/input/a/click"}, {g_aPrimary, "/user/hand/right/input/a/click"},
           {g_aSecondary, "/user/hand/left/input/b/click"}, {g_aSecondary, "/user/hand/right/input/b/click"},
           {g_aGripPose, "/user/hand/left/input/grip/pose"}, {g_aGripPose, "/user/hand/right/input/grip/pose"},
           {g_aAimPose, "/user/hand/left/input/aim/pose"}, {g_aAimPose, "/user/hand/right/input/aim/pose"},
           {g_aHaptic, "/user/hand/left/output/haptic"}, {g_aHaptic, "/user/hand/right/output/haptic"}});
  if (g_frameExt)  // 8g: Steam Frame, laid out as SteamVR remaps Touch, plus the right Menu.
    Suggest("/interaction_profiles/valve/frame_controller_valve",
            {{g_aStick, "/user/hand/left/input/thumbstick"}, {g_aStick, "/user/hand/right/input/thumbstick"},
             {g_aStickClick, "/user/hand/left/input/thumbstick/click"}, {g_aStickClick, "/user/hand/right/input/thumbstick/click"},
             {g_aTrigger, "/user/hand/left/input/trigger/value"}, {g_aTrigger, "/user/hand/right/input/trigger/value"},
             {g_aGrip, "/user/hand/left/input/squeeze/value"}, {g_aGrip, "/user/hand/right/input/squeeze/value"},
             {g_aPrimary, "/user/hand/left/input/dpad_down/click"}, {g_aPrimary, "/user/hand/right/input/a/click"},
             {g_aSecondary, "/user/hand/left/input/dpad_up/click"}, {g_aSecondary, "/user/hand/left/input/dpad_left/click"},
             {g_aSecondary, "/user/hand/left/input/dpad_right/click"}, {g_aSecondary, "/user/hand/right/input/b/click"},
             {g_aSecondary, "/user/hand/right/input/x/click"}, {g_aSecondary, "/user/hand/right/input/y/click"},
             {g_aMenu, "/user/hand/left/input/view/click"}, {g_aMenu, "/user/hand/right/input/menu/click"},
             {g_aGripPose, "/user/hand/left/input/grip/pose"}, {g_aGripPose, "/user/hand/right/input/grip/pose"},
             {g_aAimPose, "/user/hand/left/input/aim/pose"}, {g_aAimPose, "/user/hand/right/input/aim/pose"},
             {g_aHaptic, "/user/hand/left/output/haptic"}, {g_aHaptic, "/user/hand/right/output/haptic"}});
  // Khronos simple controller: the universal minimum (select, menu, poses).
  Suggest("/interaction_profiles/khr/simple_controller",
          {{g_aTrigger, "/user/hand/left/input/select/click"}, {g_aTrigger, "/user/hand/right/input/select/click"},
           {g_aMenu, "/user/hand/left/input/menu/click"}, {g_aMenu, "/user/hand/right/input/menu/click"},
           {g_aGripPose, "/user/hand/left/input/grip/pose"}, {g_aGripPose, "/user/hand/right/input/grip/pose"},
           {g_aAimPose, "/user/hand/left/input/aim/pose"}, {g_aAimPose, "/user/hand/right/input/aim/pose"},
           {g_aHaptic, "/user/hand/left/output/haptic"}, {g_aHaptic, "/user/hand/right/output/haptic"}});
  return true;
}

bool AttachActions() {
  XrSessionActionSetsAttachInfo ai{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
  ai.countActionSets = 1;
  ai.actionSets = &g_actionSet;
  XR_CHECK(xrAttachSessionActionSets(g_session, &ai));
  for (int h = 0; h < 2; ++h) {
    XrActionSpaceCreateInfo ci{XR_TYPE_ACTION_SPACE_CREATE_INFO};
    ci.subactionPath = g_handPath[h];
    ci.poseInActionSpace = {{0, 0, 0, 1}, {0, 0, 0}};
    ci.action = g_aGripPose;
    XR_CHECK(xrCreateActionSpace(g_session, &ci, &g_gripSpace[h]));
    ci.action = g_aAimPose;
    XR_CHECK(xrCreateActionSpace(g_session, &ci, &g_aimSpace[h]));
  }
  g_actionsReady = true;
  LOG_I("xr", "controller actions attached (Touch, Index, simple bindings suggested)");
  return true;
}

std::string FamilyOf(const std::string& profile) {
  if (profile.find("oculus/touch") != std::string::npos || profile.find("meta/touch") != std::string::npos) return "touch";
  if (profile.find("valve/index") != std::string::npos) return "index";
  if (profile.find("valve/frame") != std::string::npos) return "frame";
  if (profile.find("htc/vive") != std::string::npos) return "vive";
  if (profile.find("microsoft/motion") != std::string::npos || profile.find("hp/mixed") != std::string::npos) return "wmr";
  if (profile.find("bytedance") != std::string::npos || profile.find("pico") != std::string::npos) return "pico";
  if (profile.find("khr/simple") != std::string::npos) return "generic";
  return "touch";  // Unknown: Touch-style mapping (skill fallback order).
}

void RefreshProfiles() {
  for (int h = 0; h < 2; ++h) {
    XrInteractionProfileState st{XR_TYPE_INTERACTION_PROFILE_STATE};
    char buf[XR_MAX_PATH_LENGTH] = "";
    uint32_t n = 0;
    if (XR_SUCCEEDED(xrGetCurrentInteractionProfile(g_session, g_handPath[h], &st)) && st.interactionProfile != XR_NULL_PATH)
      xrPathToString(g_instance, st.interactionProfile, sizeof(buf), &n, buf);
    g_profile[h] = buf;
  }
  g_family = FamilyOf(g_profile[1].empty() ? g_profile[0] : g_profile[1]);
  LOG_I("xr", "controller profile: left '%s', right '%s' -> family '%s'", g_profile[0].c_str(), g_profile[1].c_str(),
        g_family.c_str());
}

void SyncControls() {
  if (!g_actionsReady) return;
  XrActiveActionSet active{g_actionSet, XR_NULL_PATH};
  XrActionsSyncInfo si{XR_TYPE_ACTIONS_SYNC_INFO};
  si.countActiveActionSets = 1;
  si.activeActionSets = &active;
  if (XR_FAILED(xrSyncActions(g_session, &si))) return;
  for (int h = 0; h < 2; ++h) {
    XrActionStateGetInfo gi{XR_TYPE_ACTION_STATE_GET_INFO};
    gi.subactionPath = g_handPath[h];
    auto f = [&](XrAction a) {
      XrActionStateFloat s{XR_TYPE_ACTION_STATE_FLOAT};
      gi.action = a;
      return XR_SUCCEEDED(xrGetActionStateFloat(g_session, &gi, &s)) && s.isActive ? s.currentState : 0.f;
    };
    auto b = [&](XrAction a) {
      XrActionStateBoolean s{XR_TYPE_ACTION_STATE_BOOLEAN};
      gi.action = a;
      return XR_SUCCEEDED(xrGetActionStateBoolean(g_session, &gi, &s)) && s.isActive && s.currentState;
    };
    input::HandControls& c = g_controls[h];
    XrActionStateVector2f v{XR_TYPE_ACTION_STATE_VECTOR2F};
    gi.action = g_aStick;
    const bool stick = XR_SUCCEEDED(xrGetActionStateVector2f(g_session, &gi, &v)) && v.isActive;
    c.stickX = stick ? v.currentState.x : 0.f;
    c.stickY = stick ? v.currentState.y : 0.f;
    c.stickClick = b(g_aStickClick);
    c.trigger = f(g_aTrigger);
    c.grip = f(g_aGrip);
    c.primary = b(g_aPrimary);
    c.secondary = b(g_aSecondary);
    c.menu = b(g_aMenu);
    {  // 9f (user: "the hug walls button got disabled"; no X press in any snapshot below): every face-button change, at once.
      static bool was[2][3] = {};
      const bool now[3] = {c.primary, c.secondary, c.menu};
      static const char* names[2][3] = {{"X", "Y", "MENU"}, {"A", "B", "MENU"}};
      for (int k = 0; k < 3; ++k)
        if (now[k] != was[h][k]) was[h][k] = now[k], LOG_I("input", "%s %s %s", h ? "right" : "left", names[h][k], now[k] ? "pressed" : "let go");
    }
    for (int k = 0; k < 2; ++k) {
      XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
      HeadPose& out = k == 0 ? g_handPoses[h].grip : g_handPoses[h].aim;
      out.valid = XR_SUCCEEDED(xrLocateSpace(k == 0 ? g_gripSpace[h] : g_aimSpace[h], g_local,
                                             g_frameState.predictedDisplayTime, &loc)) &&
                  (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) &&
                  (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT);
      if (out.valid) {
        out.orientation = {loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w};
        out.position = {loc.pose.position.x, loc.pose.position.y, loc.pose.position.z};
      }
    }
  }
  // Every ~2 s at debug level: what the controllers report (Stage 3a recon).
  static DWORD last = 0;
  if (GetTickCount() - last > 2000) {
    last = GetTickCount();
    for (int h = 0; h < 2; ++h) {
      const input::HandControls& c = g_controls[h];
      const xrmath::Vec3& p = g_handPoses[h].grip.position;
      LOG_D("input", "%s: stick (%.2f, %.2f)%s trigger %.2f grip %.2f%s%s%s | grip pose %s (%.2f, %.2f, %.2f)",
            h ? "right" : "left ", c.stickX, c.stickY, c.stickClick ? " CLICK" : "", c.trigger, c.grip,
            c.primary ? (h ? " A" : " X") : "", c.secondary ? (h ? " B" : " Y") : "", c.menu ? " MENU" : "",
            g_handPoses[h].grip.valid ? "ok" : "--", p.x, p.y, p.z);
    }
  }
}

// BUG-011 virtual screen: menus, loading, video and in-engine cinematics go to a flat panel in
// LOCAL space, placed in front of where the head faced when the screen moment began (yaw only, so
// it stands upright) at ui.screen_distance_m, ui.screen_width_m wide. Re-anchored on every new
// screen moment and on F8.
bool g_screenAnchored = false;
XrPosef g_screenPose{{0, 0, 0, 1}, {0, 0, -2.5f}};
DWORD g_lastScreenFrame = 0;

bool g_floating = false;  // Lockpicking (5t): a small screen close in front instead of the menu screen.

void AnchorScreen() {
  const XrPosef& head = g_renderPose;
  // Yaw of the head's forward vector (OpenXR forward is -Z) on the horizontal plane.
  xrmath::Vec3 f = xrmath::Rotate({head.orientation.x, head.orientation.y, head.orientation.z, head.orientation.w}, {0, 0, -1});
  const double yaw = std::atan2(-f.x, -f.z);  // Rotation about +Y that maps -Z to f.
  const double dist = g_floating ? mod::Cfg()->GetFloat("ui.lockpick_screen_distance_m", 0.75) : mod::Cfg()->GetFloat("ui.screen_distance_m", 2.5);
  g_screenPose.orientation = {0, static_cast<float>(std::sin(yaw / 2)), 0, static_cast<float>(std::cos(yaw / 2))};
  g_screenPose.position = {head.position.x - static_cast<float>(std::sin(yaw) * dist), head.position.y,
                           head.position.z - static_cast<float>(std::cos(yaw) * dist)};
  g_screenAnchored = true;
  LOG_I("xr", "virtual screen anchored %.1f m ahead (yaw %.0f deg)", dist, yaw * 180.0 / xrmath::kPi);
}

// --- Laser pointer visuals (menus): a thin beam from the dominant hand and a dot where it hits the
// virtual screen, as two more quad layers with static images uploaded once.
Chain g_beamChain, g_dotChain;
bool g_laserReady = false, g_laserFailed = false;

// Creates a static (write-once) swapchain and fills it with `pixels` (BGRA, unpremultiplied).
bool MakeStaticChain(Chain& c, uint32_t w, uint32_t h, const std::vector<uint8_t>& bgra) {
  XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  ci.createFlags = XR_SWAPCHAIN_CREATE_STATIC_IMAGE_BIT;
  ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
  ci.format = g_format;
  ci.sampleCount = 1;
  ci.width = w;
  ci.height = h;
  ci.faceCount = 1;
  ci.arraySize = 1;
  ci.mipCount = 1;
  XR_CHECK(xrCreateSwapchain(g_session, &ci, &c.handle));
  uint32_t n = 0;
  XR_CHECK(xrEnumerateSwapchainImages(c.handle, 0, &n, nullptr));
  c.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
  XR_CHECK(xrEnumerateSwapchainImages(c.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(c.images.data())));
  c.width = w;
  c.height = h;
  uint32_t index = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = XR_INFINITE_DURATION;
  XR_CHECK(xrAcquireSwapchainImage(c.handle, &ai, &index));
  XR_CHECK(xrWaitSwapchainImage(c.handle, &wi));
  std::vector<uint8_t> px = bgra;
  if (g_swizzle)
    for (size_t i = 0; i + 3 < px.size(); i += 4) std::swap(px[i], px[i + 2]);
  g_ctx->UpdateSubresource(c.images[index].texture, 0, nullptr, px.data(), w * 4, 0);
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  XR_CHECK(xrReleaseSwapchainImage(c.handle, &ri));
  return true;
}

bool EnsureLaser() {
  if (g_laserReady || g_laserFailed) return g_laserReady;
  if (!g_format) return false;  // Known once the screen's own swapchain exists.
  // Beam: 16 x 4, cyan, opaque in the middle fading to clear at the long edges.
  std::vector<uint8_t> beam(16 * 4 * 4);
  for (int y = 0; y < 4; ++y)
    for (int x = 0; x < 16; ++x) {
      const double d = std::fabs((x + 0.5) / 16.0 - 0.5) * 2;  // 0 centre .. 1 edge
      uint8_t* p = &beam[(y * 16 + x) * 4];
      p[0] = 255, p[1] = 230, p[2] = 90;  // B G R
      p[3] = static_cast<uint8_t>(std::clamp(255.0 * (1.0 - d * d), 0.0, 255.0));
    }
  // Dot: 32 x 32, white centre with a cyan rim, round.
  std::vector<uint8_t> dot(32 * 32 * 4);
  for (int y = 0; y < 32; ++y)
    for (int x = 0; x < 32; ++x) {
      const double r = std::hypot(x + 0.5 - 16, y + 0.5 - 16) / 16.0;
      uint8_t* p = &dot[(y * 32 + x) * 4];
      const bool rim = r > 0.6;
      p[0] = 255, p[1] = rim ? 230 : 255, p[2] = rim ? 90 : 255;
      p[3] = static_cast<uint8_t>(r < 0.9 ? 255 : r < 1.0 ? 255 * (1.0 - r) * 10 : 0);
    }
  g_laserReady = MakeStaticChain(g_beamChain, 16, 4, beam) && MakeStaticChain(g_dotChain, 32, 32, dot);
  g_laserFailed = !g_laserReady;
  LOG_I("xr", "laser pointer visuals %s", g_laserReady ? "ready" : "FAILED (pointer still works, invisible beam)");
  return g_laserReady;
}

// --- Debug menu panel (user, 2026-11-02): to the right of the virtual screen in menus (main menu, pause), its rows
// from debugmenu::Rows(), drawn with GDI into a texture that is rebuilt only when the menu's Version() changes; a
// faint bar marks the row under the laser. The pointer module asks PointerOnDebugPanel() and clicks rows itself.
Chain g_panelChain, g_panelHi;
unsigned g_panelVersion = 0;
size_t g_panelRows = 0;
bool g_panelFailed = false;
constexpr uint32_t kPanelW = 512, kRowPx = 30;
constexpr float kPanelWidthM = 0.9f;
XrPosef g_panelPose{};
float g_panelHeightM = 0;
bool g_panelShown = false;

bool BuildPanel() {
  if (g_panelFailed || !g_format) return false;
  const unsigned version = debugmenu::Version();
  if (g_panelChain.handle && version == g_panelVersion) return true;
  const std::vector<debugmenu::Row> rows = debugmenu::Rows();
  const uint32_t h = static_cast<uint32_t>(rows.size()) * kRowPx;
  BITMAPINFO bi{};
  bi.bmiHeader = {sizeof(BITMAPINFOHEADER), static_cast<LONG>(kPanelW), -static_cast<LONG>(h), 1, 32, BI_RGB};
  void* bits = nullptr;
  HDC dc = CreateCompatibleDC(nullptr);
  HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
  if (!bmp || !bits) {
    if (dc) DeleteDC(dc);
    g_panelFailed = true;
    return false;
  }
  HGDIOBJ old = SelectObject(dc, bmp);
  memset(bits, 0, kPanelW * h * 4);
  HFONT font = CreateFontW(22, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
  HGDIOBJ oldFont = SelectObject(dc, font);
  SetBkMode(dc, TRANSPARENT);
  for (size_t i = 0; i < rows.size(); ++i) {
    RECT rc{14, static_cast<LONG>(i * kRowPx), static_cast<LONG>(kPanelW) - 14, static_cast<LONG>((i + 1) * kRowPx)};
    const debugmenu::Row& r = rows[i];
    SetTextColor(dc, i == 0 ? RGB(150, 230, 120) : RGB(235, 235, 235));
    std::wstring t(r.text.begin(), r.text.end());
    DrawTextW(dc, t.c_str(), -1, &rc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    if (r.toggle) {
      SetTextColor(dc, r.on ? RGB(120, 230, 120) : RGB(150, 150, 150));
      DrawTextW(dc, r.on ? L"ON" : L"OFF", -1, &rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }
    if (r.slider) {  // Value on the right, between arrows (the left half of the row lowers it, the right half raises it).
      SetTextColor(dc, RGB(140, 200, 255));
      std::wstring v(r.value.begin(), r.value.end());
      DrawTextW(dc, v.c_str(), -1, &rc, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }
  }
  GdiFlush();
  // BGRA: a dark backing at 85%, text opaque (GDI leaves alpha 0; any lit pixel becomes text).
  std::vector<uint8_t> px(kPanelW * h * 4);
  const uint8_t* src = static_cast<const uint8_t*>(bits);
  for (uint32_t i = 0; i < kPanelW * h; ++i) {
    const uint8_t b = src[i * 4], g = src[i * 4 + 1], r = src[i * 4 + 2];
    const bool lit = b | g | r;
    px[i * 4] = lit ? b : 22, px[i * 4 + 1] = lit ? g : 24, px[i * 4 + 2] = lit ? r : 20, px[i * 4 + 3] = lit ? 255 : 218;
  }
  SelectObject(dc, oldFont);
  DeleteObject(font);
  SelectObject(dc, old);
  DeleteObject(bmp);
  DeleteDC(dc);
  if (g_panelChain.handle) xrDestroySwapchain(g_panelChain.handle), g_panelChain = Chain{};
  if (!MakeStaticChain(g_panelChain, kPanelW, h, px)) {
    g_panelFailed = true;
    LOG_W("xr", "debug panel unavailable");
    return false;
  }
  if (!g_panelHi.handle) {
    std::vector<uint8_t> hi(4 * 4 * 4);
    for (size_t i = 0; i < 16; ++i) hi[i * 4] = 120, hi[i * 4 + 1] = 230, hi[i * 4 + 2] = 120, hi[i * 4 + 3] = 70;
    MakeStaticChain(g_panelHi, 4, 4, hi);
  }
  g_panelVersion = version;
  g_panelRows = rows.size();
  return true;
}

// The panel's pose: right of the screen, same facing, top aligned with the screen's top.
void PlacePanel(float screenW, float screenH) {
  g_panelHeightM = kPanelWidthM * g_panelChain.height / g_panelChain.width;
  const xrmath::Quat sq{g_screenPose.orientation.x, g_screenPose.orientation.y, g_screenPose.orientation.z, g_screenPose.orientation.w};
  const xrmath::Vec3 off = xrmath::Rotate(sq, {screenW * 0.5 + 0.08 + kPanelWidthM * 0.5, screenH * 0.5 - g_panelHeightM * 0.5, 0.0});
  g_panelPose = {g_screenPose.orientation,
                 {g_screenPose.position.x + static_cast<float>(off.x), g_screenPose.position.y + static_cast<float>(off.y),
                  g_screenPose.position.z + static_cast<float>(off.z)}};
}

bool PanelHit(const HeadPose& aim, double& u, double& v) {
  if (!g_panelShown || !aim.valid) return false;
  const XrPosef& p = g_panelPose;
  return xrmath::RayHitsQuad(aim.position, aim.orientation, {p.position.x, p.position.y, p.position.z},
                             {p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}, kPanelWidthM, g_panelHeightM, u, v);
}

void ForgetEyeViews();  // 9g (below).
void EndFrameScreen() {
  ForgetEyeViews();  // 9g: eye 0's image is the screen now.
  const DWORD now = GetTickCount();
  if (now - g_lastScreenFrame > 500) g_screenAnchored = false;  // A new screen moment: place it anew.
  g_lastScreenFrame = now;
  if (g_recenter) {
    g_recenter = false;
    g_screenAnchored = false;
  }
  if (!g_screenAnchored) AnchorScreen();

  XrCompositionLayerQuad quad{XR_TYPE_COMPOSITION_LAYER_QUAD};
  XrCompositionLayerQuad beam{XR_TYPE_COMPOSITION_LAYER_QUAD}, dot{XR_TYPE_COMPOSITION_LAYER_QUAD};
  XrCompositionLayerQuad panel{XR_TYPE_COMPOSITION_LAYER_QUAD}, hiBar{XR_TYPE_COMPOSITION_LAYER_QUAD};
  std::vector<XrCompositionLayerBaseHeader*> layers;
  if (g_frameState.shouldRender && g_eyeCopied[0]) {
    const Chain& c = g_chain[0];
    const float width = static_cast<float>(g_floating ? mod::Cfg()->GetFloat("ui.lockpick_screen_width_m", 0.8)
                                                      : mod::Cfg()->GetFloat("ui.screen_width_m", 2.6));
    const float height = width * c.height / c.width;
    quad.space = g_local;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage.swapchain = c.handle;
    quad.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(c.width), static_cast<int32_t>(c.height)}};
    quad.pose = g_screenPose;
    quad.size = {width, height};
    layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&quad));
    // The debug menu panel (debug.menu), and a bar on the row the laser is on.
    g_panelShown = !g_floating && mod::Cfg()->GetBool("debug.menu", false) && BuildPanel();
    if (g_panelShown) {
      PlacePanel(width, height);
      panel.space = g_local;
      panel.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      panel.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
      panel.subImage.swapchain = g_panelChain.handle;
      panel.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(g_panelChain.width), static_cast<int32_t>(g_panelChain.height)}};
      panel.pose = g_panelPose;
      panel.size = {kPanelWidthM, g_panelHeightM};
      layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&panel));
      const int handI = mod::Cfg()->GetEnum("input.dominant_hand", "right") == "left" ? 0 : 1;
      double pu = 0, pv = 0;
      if (g_panelHi.handle && PanelHit(g_handPoses[handI].aim, pu, pv) && g_panelRows) {
        const int row = std::min(static_cast<int>(pv * g_panelRows), static_cast<int>(g_panelRows) - 1);
        const xrmath::Quat pq{g_panelPose.orientation.x, g_panelPose.orientation.y, g_panelPose.orientation.z, g_panelPose.orientation.w};
        const double rowH = g_panelHeightM / g_panelRows;
        const xrmath::Vec3 o = xrmath::Rotate(pq, {0, g_panelHeightM * 0.5 - rowH * (row + 0.5), 0.001});
        hiBar = panel;
        hiBar.subImage.swapchain = g_panelHi.handle;
        hiBar.subImage.imageRect = {{0, 0}, {4, 4}};
        hiBar.pose.position = {g_panelPose.position.x + static_cast<float>(o.x), g_panelPose.position.y + static_cast<float>(o.y),
                               g_panelPose.position.z + static_cast<float>(o.z)};
        hiBar.size = {kPanelWidthM, static_cast<float>(rowH)};
        layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&hiBar));
      }
    }

    // Laser beam from the dominant hand, and a dot where it meets the screen.
    const int hand = mod::Cfg()->GetEnum("input.dominant_hand", "right") == "left" ? 0 : 1;
    const HeadPose& aim = g_handPoses[hand].aim;
    if (mod::Cfg()->GetBool("ui.pointer_laser", true) && g_actionsReady && aim.valid && EnsureLaser()) {
      const xrmath::Quat sq{g_screenPose.orientation.x, g_screenPose.orientation.y, g_screenPose.orientation.z,
                            g_screenPose.orientation.w};
      const xrmath::Vec3 sc{g_screenPose.position.x, g_screenPose.position.y, g_screenPose.position.z};
      double u = 0, v = 0;
      double pu = 0, pv = 0;
      const bool onPanel = PanelHit(aim, pu, pv);
      const bool hit = !onPanel && xrmath::RayHitsQuad(aim.position, aim.orientation, sc, sq, width, height, u, v);
      xrmath::Vec3 end;
      if (hit) {
        const xrmath::Vec3 local{(u - 0.5) * width, (0.5 - v) * height, 0.002};  // 2 mm in front of the screen.
        const xrmath::Vec3 w = xrmath::Rotate(sq, local);
        end = {sc.x + w.x, sc.y + w.y, sc.z + w.z};
      } else if (onPanel) {  // The beam ends on the debug panel.
        const xrmath::Quat pq{g_panelPose.orientation.x, g_panelPose.orientation.y, g_panelPose.orientation.z, g_panelPose.orientation.w};
        const xrmath::Vec3 w = xrmath::Rotate(pq, {(pu - 0.5) * kPanelWidthM, (0.5 - pv) * g_panelHeightM, 0.002});
        end = {g_panelPose.position.x + w.x, g_panelPose.position.y + w.y, g_panelPose.position.z + w.z};
      } else {
        const xrmath::Vec3 d = xrmath::Rotate(aim.orientation, {0, 0, -1});
        end = {aim.position.x + d.x * 3, aim.position.y + d.y * 3, aim.position.z + d.z * 3};
      }
      xrmath::Vec3 centre;
      xrmath::Quat rot;
      double length = 0;
      const xrmath::Vec3 eye{g_renderPose.position.x, g_renderPose.position.y, g_renderPose.position.z};
      xrmath::BeamPose(aim.position, end, eye, centre, rot, length);
      const XrCompositionLayerFlags blend =
          XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
      beam.layerFlags = blend;
      beam.space = g_local;
      beam.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      beam.subImage.swapchain = g_beamChain.handle;
      beam.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(g_beamChain.width), static_cast<int32_t>(g_beamChain.height)}};
      beam.pose = {{static_cast<float>(rot.x), static_cast<float>(rot.y), static_cast<float>(rot.z), static_cast<float>(rot.w)},
                   {static_cast<float>(centre.x), static_cast<float>(centre.y), static_cast<float>(centre.z)}};
      beam.size = {0.005f, static_cast<float>(length)};  // 5 mm wide.
      layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&beam));
      if (hit) {
        dot = beam;
        dot.subImage.swapchain = g_dotChain.handle;
        dot.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(g_dotChain.width), static_cast<int32_t>(g_dotChain.height)}};
        dot.pose = {g_screenPose.orientation,
                    {static_cast<float>(end.x), static_cast<float>(end.y), static_cast<float>(end.z)}};
        dot.size = {0.025f, 0.025f};  // 2.5 cm.
        layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&dot));
      }
    }
  }
  g_eyeCopied[0] = g_eyeCopied[1] = false;
  // 8a: SteamVR takes at most 16 layers a frame (more fails the whole frame); the last ones (markers) are dropped.
  const size_t maxLayers = static_cast<size_t>(mod::Cfg()->GetFloat("vr.max_layers", 16));
  if (layers.size() > maxLayers) {
    static int logs = 0;
    if (logs++ < 3) LOG_W("xr", "%zu layers this frame: the last %zu dropped", layers.size(), layers.size() - maxLayers);
    layers.resize(maxLayers);
  }
  XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
  ei.displayTime = g_frameState.predictedDisplayTime;
  ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  ei.layerCount = static_cast<uint32_t>(layers.size());
  ei.layers = layers.data();
  XrResult r = xrEndFrame(g_session, &ei);
  if (XR_FAILED(r)) LOG_W("xr", "xrEndFrame (screen): %s", Str(r));
}

// Ends the current headset frame. Stereo: each view shows its own eye's image from that eye's
// pose. Mono: both views show eye 0's image from the head centre. Either way the frustum is the
// symmetric one the game rendered with (FovAngle + image aspect), so geometry is exact.
// --- Comfort overlay (Stage 4a): a black quad fixed to the view, its alpha rising with the angle
// from the view centre (vignette) and overall (fade). One small dynamic image, redrawn only when
// the quantized amounts change; the runtime keeps showing the last released image in between.
Chain g_overlayChain;
bool g_overlayFailed = false;
float g_vignette = 0, g_fade = 0;  // Requested, 0..1.
int g_overlayKey = -1;             // Quantized (vignette, fade) last drawn.
constexpr uint32_t kOverlaySize = 128;
constexpr float kOverlayHalf = 3.0f;  // Half-size in metres at 1 m: covers ~143 degrees across.

bool EnsureOverlay() {
  if (g_overlayChain.handle || g_overlayFailed) return g_overlayChain.handle != XR_NULL_HANDLE;
  if (!g_format) return false;
  XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
  ci.format = g_format;
  ci.sampleCount = 1;
  ci.width = ci.height = kOverlaySize;
  ci.faceCount = ci.arraySize = ci.mipCount = 1;
  uint32_t n = 0;
  if (XR_FAILED(xrCreateSwapchain(g_session, &ci, &g_overlayChain.handle)) ||
      XR_FAILED(xrEnumerateSwapchainImages(g_overlayChain.handle, 0, &n, nullptr))) {
    g_overlayFailed = true;
    LOG_W("xr", "comfort overlay unavailable (vignette and fades off)");
    return false;
  }
  g_overlayChain.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
  xrEnumerateSwapchainImages(g_overlayChain.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(g_overlayChain.images.data()));
  g_overlayChain.width = g_overlayChain.height = kOverlaySize;
  return true;
}

// Redraws the overlay image if the amounts changed. Vignette v: the clear centre shrinks from 60
// to 25 degrees off-axis as v goes 0 -> 1, with a soft 15-degree edge. Fade f: uniform black.
void UpdateOverlay() {
  const int key = static_cast<int>(std::lround(g_vignette * 20)) * 100 + static_cast<int>(std::lround(g_fade * 20));
  if (key == g_overlayKey) return;
  g_overlayKey = key;
  const double v = std::lround(g_vignette * 20) / 20.0, f = std::lround(g_fade * 20) / 20.0;
  const double inner = (60.0 - 35.0 * v) * xrmath::kPi / 180, edge = 15.0 * xrmath::kPi / 180;
  std::vector<uint8_t> px(kOverlaySize * kOverlaySize * 4, 0);
  for (uint32_t y = 0; y < kOverlaySize; ++y)
    for (uint32_t x = 0; x < kOverlaySize; ++x) {
      const double u = ((x + 0.5) / kOverlaySize * 2 - 1) * kOverlayHalf, w = ((y + 0.5) / kOverlaySize * 2 - 1) * kOverlayHalf;
      const double angle = std::atan(std::hypot(u, w));  // Off-axis angle of this texel seen from 1 m.
      const double a = v > 0 ? std::clamp((angle - inner) / edge, 0.0, 1.0) : 0.0;
      px[(y * kOverlaySize + x) * 4 + 3] = static_cast<uint8_t>(255 * std::max(a * a * (3 - 2 * a), f));  // Black, alpha.
    }
  uint32_t index = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = XR_INFINITE_DURATION;
  if (XR_FAILED(xrAcquireSwapchainImage(g_overlayChain.handle, &ai, &index))) return;
  xrWaitSwapchainImage(g_overlayChain.handle, &wi);
  g_ctx->UpdateSubresource(g_overlayChain.images[index].texture, 0, nullptr, px.data(), kOverlaySize * 4, 0);
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xrReleaseSwapchainImage(g_overlayChain.handle, &ri);
}

// --- Stand-in hands (Stage 5, user: "could you give me some kind of stand in hands?"): a glove
// silhouette (palm, four fingers, thumb up) at each controller's grip pose, as two crossed quads (the
// hand seen from the side, plus a thin one for thickness) so it reads from any angle. Dark body, bright
// green rim, visible in dark and night-vision scenes. Quad layers have no depth, so the hands draw over
// the world (not hidden by walls) until Stage 7's real body.
Chain g_handChain;
bool g_handsFailed = false;
constexpr uint32_t kHandW = 64, kHandH = 128;          // Image: fingers at the top.
constexpr float kHandLengthM = 0.19f, kHandWidthM = 0.095f, kHandThickM = 0.035f;

// Signed distance to a rounded rectangle (negative inside), in pixels.
double RoundRect(double x, double y, double x0, double y0, double x1, double y1, double r) {
  const double cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
  const double qx = std::fabs(x - cx) - ((x1 - x0) / 2 - r), qy = std::fabs(y - cy) - ((y1 - y0) / 2 - r);
  return std::hypot(std::max(qx, 0.0), std::max(qy, 0.0)) + std::min(std::max(qx, qy), 0.0) - r;
}

bool EnsureHands() {
  if (g_handChain.handle || g_handsFailed) return g_handChain.handle != XR_NULL_HANDLE;
  if (!g_format) return false;
  std::vector<uint8_t> px(kHandW * kHandH * 4, 0);
  for (uint32_t py = 0; py < kHandH; ++py)
    for (uint32_t pxx = 0; pxx < kHandW; ++pxx) {
      const double x = pxx + 0.5, y = py + 0.5;
      double d = RoundRect(x, y, 14, 62, 54, 124, 11);                // Palm.
      d = std::min(d, RoundRect(x, y, 15, 16, 24, 72, 4.5));         // Index.
      d = std::min(d, RoundRect(x, y, 25, 8, 34, 72, 4.5));          // Middle.
      d = std::min(d, RoundRect(x, y, 35, 11, 44, 72, 4.5));         // Ring.
      d = std::min(d, RoundRect(x, y, 45, 22, 53, 72, 4.5));         // Little.
      d = std::min(d, RoundRect(x, y, 2, 58, 15, 100, 5.5));         // Thumb (up, at the image's left).
      uint8_t* p = &px[(py * kHandW + pxx) * 4];
      if (d > 1) continue;
      const bool rim = d > -2.5;
      p[0] = rim ? 140 : 55, p[1] = rim ? 230 : 72, p[2] = rim ? 120 : 52;  // B G R
      p[3] = static_cast<uint8_t>(d > 0 ? 255 * (1 - d) : rim ? 255 : 235);
    }
  if (!MakeStaticChain(g_handChain, kHandW, kHandH, px)) {
    g_handsFailed = true;
    LOG_W("xr", "stand-in hands unavailable");
    return false;
  }
  LOG_I("xr", "stand-in hands ready");
  return true;
}

XrPosef ToXrPose(const xrmath::Quat& q, const xrmath::Vec3& p) {
  return {{static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z), static_cast<float>(q.w)},
          {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)}};
}

// Two quads for one hand, from its grip pose (LOCAL space; -z forward along the fist, palm normal x).
void AddHandQuads(const HeadPose& grip, XrCompositionLayerQuad out[2]) {
  // Fingers (image up) point forward; the main quad faces sideways (palm normal), the thin one up.
  static const xrmath::Quat kSide = xrmath::QuatFromBasis({0, -1, 0}, {0, 0, -1}, {1, 0, 0});
  static const xrmath::Quat kTop = xrmath::QuatFromBasis({1, 0, 0}, {0, 0, -1}, {0, 1, 0});
  const xrmath::Vec3 fwd = xrmath::Rotate(grip.orientation, {0, 0, -0.05});  // Centre the hand ahead of the fist.
  const xrmath::Vec3 c{grip.position.x + fwd.x, grip.position.y + fwd.y, grip.position.z + fwd.z};
  for (int i = 0; i < 2; ++i) {
    out[i] = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    out[i].layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    out[i].space = g_local;
    out[i].eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    out[i].subImage.swapchain = g_handChain.handle;
    out[i].subImage.imageRect = {{0, 0}, {static_cast<int32_t>(kHandW), static_cast<int32_t>(kHandH)}};
    out[i].pose = ToXrPose(xrmath::Mul(grip.orientation, i == 0 ? kSide : kTop), c);
    out[i].size = {i == 0 ? kHandWidthM : kHandThickM, kHandLengthM};
  }
}

// --- Stand-in knife (PLAYTEST-5o: "the punch when holding a guard worked but I didn't see a knife"): while the
// takedown code says the knife is drawn, a combat knife (dark grip, steel blade, tapered tip) sticks out of the
// right fist, drawn like the stand-in hands (two crossed quads).
Chain g_knifeChain;
bool g_knifeFailed = false;
DWORD g_knifeAt = 0;  // Set each tick while the knife is drawn (game thread).
constexpr uint32_t kKnifeW = 32, kKnifeH = 192;
constexpr float kKnifeLengthM = 0.30f, kKnifeWidthM = 0.045f;

bool EnsureKnife() {
  if (g_knifeChain.handle || g_knifeFailed) return g_knifeChain.handle != XR_NULL_HANDLE;
  if (!g_format) return false;
  std::vector<uint8_t> px(kKnifeW * kKnifeH * 4, 0);
  for (uint32_t py = 0; py < kKnifeH; ++py)
    for (uint32_t x = 0; x < kKnifeW; ++x) {
      uint8_t* p = &px[(py * kKnifeW + x) * 4];
      const double v = (py + 0.5) / kKnifeH;    // 0 = tip (image top), 1 = pommel.
      const double u = std::fabs((x + 0.5) / kKnifeW - 0.5) * 2;  // 0 = centre line, 1 = edge.
      if (v > 0.62) {  // Grip: dark, a little narrower, with a guard at its top.
        const bool guard = v < 0.66;
        if (u > (guard ? 0.95 : 0.62)) continue;
        p[0] = p[1] = p[2] = guard ? 70 : 34, p[3] = 255;
      } else {  // Blade: steel, tapering to the tip over its top quarter, a bright edge on one side.
        const double half = v < 0.25 ? 0.85 * v / 0.25 : 0.85;
        if (u > half) continue;
        const bool edge = (x + 0.5) / kKnifeW > 0.5 && u > half - 0.18;
        p[0] = p[1] = p[2] = edge ? 225 : 160, p[3] = 255;
      }
    }
  if (!MakeStaticChain(g_knifeChain, kKnifeW, kKnifeH, px)) {
    g_knifeFailed = true;
    LOG_W("xr", "stand-in knife unavailable");
    return false;
  }
  LOG_I("xr", "stand-in knife ready");
  return true;
}

void AddKnifeQuads(const HeadPose& grip, XrCompositionLayerQuad out[2]) {
  static const xrmath::Quat kSide = xrmath::QuatFromBasis({0, -1, 0}, {0, 0, -1}, {1, 0, 0});
  static const xrmath::Quat kTop = xrmath::QuatFromBasis({1, 0, 0}, {0, 0, -1}, {0, 1, 0});
  // Held in the fist: the grip sits in the hand, the blade points forward along it.
  const xrmath::Vec3 fwd = xrmath::Rotate(grip.orientation, {0, 0, -(kKnifeLengthM * 0.5 - 0.06)});
  const xrmath::Vec3 c{grip.position.x + fwd.x, grip.position.y + fwd.y, grip.position.z + fwd.z};
  for (int i = 0; i < 2; ++i) {
    out[i] = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    out[i].layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    out[i].space = g_local;
    out[i].eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    out[i].subImage.swapchain = g_knifeChain.handle;
    out[i].subImage.imageRect = {{0, 0}, {static_cast<int32_t>(kKnifeW), static_cast<int32_t>(kKnifeH)}};
    out[i].pose = ToXrPose(xrmath::Mul(grip.orientation, i == 0 ? kSide : kTop), c);
    out[i].size = {kKnifeWidthM, kKnifeLengthM};
  }
}

// --- Interaction markers (Stage 5, user: "a logo like this appears around interactable objects that
// aren't doors ... to make them more spottable in VR"). The user's logo (SCCTVR\markers\interact.png,
// dark lines on light) becomes a light-green-on-clear texture; each marker is a quad at the object,
// turned to face the head and sized with distance. Drawn over the world (layers have no depth).
// 7h (user: "Replace interaction indicator related to grabbing guards with this logo"): guards you can grab get the
// user's hands logo (markers\grab.png: light cyan lines on a dark background), drawn in its own cyan. Index 0 the
// interaction logo, 1 the grab logo.
Chain g_markerChain[2];
bool g_markerFailed[2] = {false, false};
std::vector<Marker> g_markers;  // Tracking-space positions (LOCAL), set by the game thread each tick.
struct HandOverride {
  DWORD at = 0;
  xrmath::Vec3 pos{};
} g_handOverride[2];  // Grab takedowns: a stand-in hand pinned somewhere else (set by the game thread each tick).
constexpr uint32_t kMarkerSize = 128;
constexpr size_t kMaxMarkers = 8;     // SteamVR composits a limited number of layers.

// Decodes the logo with WIC, crops to its ink, and makes a square light-green texture with alpha =
// how dark the source is (so black lines on white or on clear both work). The grab logo: ink = how cyan the source is
// (its lines are light cyan on dark brown), drawn light cyan.
bool LoadMarkerImage(std::vector<uint8_t>& out, bool grab) {
  const HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
  bool ok = false;
  IWICImagingFactory* factory = nullptr;
  IWICBitmapDecoder* decoder = nullptr;
  IWICBitmapFrameDecode* frame = nullptr;
  IWICFormatConverter* conv = nullptr;
  const std::wstring path = mod::DataDir() + (grab ? L"\\markers\\grab.png" : L"\\markers\\interact.png");
  UINT w = 0, h = 0;
  std::vector<uint8_t> src;
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
      SUCCEEDED(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) &&
      SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(factory->CreateFormatConverter(&conv)) &&
      SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
      SUCCEEDED(conv->GetSize(&w, &h)) && w && h) {
    src.resize(size_t(w) * h * 4);
    ok = SUCCEEDED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(src.size()), src.data()));
  }
  if (conv) conv->Release();
  if (frame) frame->Release();
  if (decoder) decoder->Release();
  if (factory) factory->Release();
  if (co == S_OK || co == S_FALSE) CoUninitialize();
  if (!ok) {
    LOG_W("xr", "interaction marker image not loaded (%ls)", path.c_str());
    return false;
  }
  // Ink = dark and not transparent. Crop to its bounding box, squared, with a small margin.
  auto ink = [&](UINT x, UINT y) {
    const uint8_t* p = &src[(size_t(y) * w + x) * 4];
    if (grab) return std::clamp(((p[1] + p[2]) / 2.0 - p[0] - 10.0) / 50.0, 0.0, 1.0) * (p[3] / 255.0);
    const double lum = (0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2]) / 255.0;
    return (1.0 - lum) * (p[3] / 255.0);
  };
  UINT x0 = w, y0 = h, x1 = 0, y1 = 0;
  for (UINT y = 0; y < h; ++y)
    for (UINT x = 0; x < w; ++x)
      if (ink(x, y) > 0.25) x0 = std::min(x0, x), y0 = std::min(y0, y), x1 = std::max(x1, x), y1 = std::max(y1, y);
  if (x1 <= x0 || y1 <= y0) return false;
  const double cx = (x0 + x1) / 2.0, cy = (y0 + y1) / 2.0, half = std::max(x1 - x0, y1 - y0) / 2.0 * 1.08;
  out.assign(kMarkerSize * kMarkerSize * 4, 0);
  const int ss = 4;  // Supersampling per output pixel.
  for (uint32_t oy = 0; oy < kMarkerSize; ++oy)
    for (uint32_t ox = 0; ox < kMarkerSize; ++ox) {
      double a = 0;
      for (int sy = 0; sy < ss; ++sy)
        for (int sx = 0; sx < ss; ++sx) {
          const double fx = cx - half + (ox + (sx + 0.5) / ss) / kMarkerSize * 2 * half;
          const double fy = cy - half + (oy + (sy + 0.5) / ss) / kMarkerSize * 2 * half;
          if (fx >= 0 && fy >= 0 && fx < w && fy < h) a += ink(static_cast<UINT>(fx), static_cast<UINT>(fy));
        }
      a /= ss * ss;
      uint8_t* p = &out[(oy * kMarkerSize + ox) * 4];
      if (grab) p[0] = 235, p[1] = 240, p[2] = 165;  // B G R: light cyan.
      else p[0] = 170, p[1] = 255, p[2] = 190;       // Light green.
      p[3] = static_cast<uint8_t>(std::clamp(a * 1.6, 0.0, 1.0) * 255);
    }
  LOG_I("xr", "%s marker image %ux%u, ink box %ux%u", grab ? "grab" : "interaction", w, h, x1 - x0, y1 - y0);
  return true;
}

bool EnsureMarker(int kind) {
  if (g_markerChain[kind].handle || g_markerFailed[kind]) return g_markerChain[kind].handle != XR_NULL_HANDLE;
  if (!g_format) return false;
  std::vector<uint8_t> px;
  g_markerFailed[kind] = !LoadMarkerImage(px, kind == 1) || !MakeStaticChain(g_markerChain[kind], kMarkerSize, kMarkerSize, px);
  return !g_markerFailed[kind];
}

// --- 9c: the door action wheel and the tarp cut guide (ui/action_wheel), drawn with ui/action_wheel_logic's canvas. The
// wheel's picture is rebuilt only when its set of lenses changes (a dynamic swapchain); the highlight, the hand's dot,
// the guide and the circle's frames are static pictures made once. Set by the game thread every tick (under a lock).
std::mutex g_actionMutex;
WheelView g_wheel;
CutGuideView g_cutGuide;
DWORD g_wheelAt = 0, g_cutAt = 0;
// 9c (the log: "xrCreateSwapchain ... XR_ERROR_LIMIT_REACHED", then "gun laser visuals FAILED", no ammo counter, no
// stand-in hands - the user: "no laser pointers"): the runtime allows only so many swapchains, and the wheel and the cut
// guide had taken six. Their fixed pictures now share one atlas (one swapchain), and the wheel's own picture is let go
// of a few seconds after the wheel goes.
// 9g (user: "the wheel for doors is entirely missing now"; the log: "door action wheel: no swapchain for it now (given
// up)" the first time it opened - the atlas had taken the last one the runtime allows): the wheel's own picture is drawn
// into the atlas too (its right-hand 512x512), which is a dynamic swapchain uploaded again when the wheel's lenses change.
Chain g_actionAtlas;
std::vector<uint8_t> g_atlasPx;  // The atlas's picture (BGRA), kept to redraw the wheel's part of it.
std::string g_wheelKey;
bool g_atlasFailed = false;
constexpr uint32_t kWheelPx = 512, kWheelHiPx = 160, kWheelDotPx = 32;
// The atlas: the highlight, the hand's dot and the progress bar along the top; the guide and the circle's frames below;
// the wheel at the right.
constexpr int32_t kAtlasBaseW = wheel::kGuideW + (wheel::kPulseFrames + 2) * wheel::kCircleCell;
constexpr int32_t kAtlasW = kAtlasBaseW + static_cast<int32_t>(kWheelPx);
constexpr int32_t kAtlasH = std::max(static_cast<int32_t>(kWheelHiPx) + wheel::kGuideH, static_cast<int32_t>(kWheelPx));
constexpr XrRect2Di kWheelRect{{kAtlasBaseW, 0}, {static_cast<int32_t>(kWheelPx), static_cast<int32_t>(kWheelPx)}};
constexpr XrRect2Di kHiRect{{0, 0}, {static_cast<int32_t>(kWheelHiPx), static_cast<int32_t>(kWheelHiPx)}};
constexpr XrRect2Di kDotRect{{static_cast<int32_t>(kWheelHiPx), 0}, {static_cast<int32_t>(kWheelDotPx), static_cast<int32_t>(kWheelDotPx)}};
constexpr XrRect2Di kBarRect{{static_cast<int32_t>(kWheelHiPx + kWheelDotPx) + 2, 2}, {4, 4}};
constexpr XrRect2Di kGuideRect{{0, static_cast<int32_t>(kWheelHiPx)}, {wheel::kGuideW, wheel::kGuideH}};
constexpr int32_t kCirclesX = wheel::kGuideW, kCirclesY = static_cast<int32_t>(kWheelHiPx);

// One canvas copied into the atlas picture at (x, y).
void Blit(std::vector<uint8_t>& atlas, const wheel::Canvas& c, int32_t x, int32_t y) {
  const std::vector<uint8_t> px = c.Bgra();
  for (int r = 0; r < c.H() && y + r < kAtlasH; ++r)
    memcpy(&atlas[(size_t(y + r) * kAtlasW + x) * 4], &px[size_t(r) * c.W() * 4], size_t(std::min(c.W(), kAtlasW - x)) * 4);
}

bool CreateDynamicChain(Chain& c, uint32_t w, uint32_t h);
bool UploadDynamic(Chain& c, std::vector<uint8_t> px);

bool EnsureAtlas() {
  if (g_actionAtlas.handle || g_atlasFailed) return g_actionAtlas.handle != XR_NULL_HANDLE;
  if (!g_format) return false;
  std::vector<uint8_t>& atlas = g_atlasPx;
  atlas.assign(size_t(kAtlasW) * kAtlasH * 4, 0);
  wheel::Canvas hi(kWheelHiPx, kWheelHiPx), dot(kWheelDotPx, kWheelDotPx), bar(8, 8), guide(wheel::kGuideW, wheel::kGuideH),
      circles((wheel::kPulseFrames + 2) * wheel::kCircleCell, wheel::kCircleCell);
  wheel::DrawHighlight(hi), wheel::DrawCursor(dot), wheel::DrawGuide(guide), wheel::DrawCircleAtlas(circles);
  bar.Disc(4, 4, 8, {0.79f, 0.95f, 0.64f, 0.92f});  // (Its middle 4x4 is used: solid.)
  Blit(atlas, hi, kHiRect.offset.x, kHiRect.offset.y), Blit(atlas, dot, kDotRect.offset.x, kDotRect.offset.y);
  Blit(atlas, bar, kBarRect.offset.x - 2, 0), Blit(atlas, guide, kGuideRect.offset.x, kGuideRect.offset.y), Blit(atlas, circles, kCirclesX, kCirclesY);
  // Tried again each time it's needed (at most every 2 s) rather than given up: another overlay may free one.
  static DWORD lastTry = 0;
  if (lastTry && GetTickCount() - lastTry < 2000) return false;
  lastTry = GetTickCount();
  const bool ok = CreateDynamicChain(g_actionAtlas, kAtlasW, kAtlasH) && UploadDynamic(g_actionAtlas, atlas);
  if (!ok && g_actionAtlas.handle) xrDestroySwapchain(g_actionAtlas.handle), g_actionAtlas = Chain{};
  g_wheelKey.clear();
  LOG_I("xr", "door wheel and tarp cut pictures %s (one %dx%d atlas)", ok ? "ready" : "UNAVAILABLE (no swapchain now)", kAtlasW, kAtlasH);
  return ok;
}

bool CreateDynamicChain(Chain& c, uint32_t w, uint32_t h) {
  XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
  ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
  ci.format = g_format;
  ci.sampleCount = 1;
  ci.width = w, ci.height = h;
  ci.faceCount = ci.arraySize = ci.mipCount = 1;
  uint32_t n = 0;
  if (XR_FAILED(xrCreateSwapchain(g_session, &ci, &c.handle)) || XR_FAILED(xrEnumerateSwapchainImages(c.handle, 0, &n, nullptr))) {
    c = Chain{};
    return false;
  }
  c.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
  xrEnumerateSwapchainImages(c.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(c.images.data()));
  c.width = w, c.height = h;
  return true;
}

bool UploadDynamic(Chain& c, std::vector<uint8_t> px) {
  if (g_swizzle)
    for (size_t i = 0; i + 3 < px.size(); i += 4) std::swap(px[i], px[i + 2]);
  uint32_t index = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = XR_INFINITE_DURATION;
  if (XR_FAILED(xrAcquireSwapchainImage(c.handle, &ai, &index))) return false;
  xrWaitSwapchainImage(c.handle, &wi);
  g_ctx->UpdateSubresource(c.images[index].texture, 0, nullptr, px.data(), c.width * 4, 0);
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xrReleaseSwapchainImage(c.handle, &ri);
  return true;
}

bool EnsureWheel(const WheelView& v) {
  if (!g_format || !EnsureAtlas()) return false;
  if (v.key == g_wheelKey) return true;
  const auto t0 = std::chrono::steady_clock::now();
  wheel::Canvas c(kWheelPx, kWheelPx);
  std::vector<wheel::Icon> icons;
  std::vector<wheel::Label> labels(v.labels.size());
  for (int i : v.icons) icons.push_back(static_cast<wheel::Icon>(std::clamp(i, 0, wheel::kIcons - 1)));
  for (size_t i = 0; i < v.labels.size(); ++i) hudfont::MenuLine(v.labels[i], false, labels[i].coverage, labels[i].w, labels[i].h);
  wheel::DrawWheel(c, icons, labels);
  Blit(g_atlasPx, c, kWheelRect.offset.x, kWheelRect.offset.y);
  if (!UploadDynamic(g_actionAtlas, g_atlasPx)) return false;
  g_wheelKey = v.key;
  LOG_I("xr", "door action wheel drawn: %zu lenses (%.1f ms)", icons.size(), std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
  return true;
}


// Up to 3 (wheel) + 4 (cut guide) quads into `q`, pointers added to `layers`.
void AddActionLayers(std::vector<XrCompositionLayerBaseHeader*>& layers, XrCompositionLayerQuad (&q)[7]) {
  WheelView wv;
  CutGuideView cv;
  bool wheelOn, cutOn;
  {
    std::lock_guard<std::mutex> lock(g_actionMutex);
    const DWORD now = GetTickCount();
    wheelOn = g_wheelAt && now - g_wheelAt < 200, cutOn = g_cutAt && now - g_cutAt < 200;
    if (wheelOn) wv = g_wheel;
    if (cutOn) cv = g_cutGuide;
  }
  int used = 0;
  auto add = [&](const Chain& c, XrRect2Di rect, const xrmath::Quat& o, const xrmath::Vec3& p, double w, double h) {
    XrCompositionLayerQuad& l = q[used++];
    l = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    l.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
    l.space = g_local;
    l.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    l.subImage.swapchain = c.handle;
    l.subImage.imageRect = rect;
    l.pose = ToXrPose(o, p);
    l.size = {static_cast<float>(w), static_cast<float>(h)};
    layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&l));
  };
  auto plus = [](const xrmath::Vec3& a, const xrmath::Vec3& b) { return xrmath::Vec3{a.x + b.x, a.y + b.y, a.z + b.z}; };
  if (wheelOn && !wv.icons.empty() && EnsureWheel(wv)) {
    add(g_actionAtlas, kWheelRect, wv.orientation, wv.centre, wv.size, wv.size);
    const int n = static_cast<int>(wv.icons.size());
    const double radius = wv.size / 2 * 0.97;
    if (wv.highlight >= 0 && wv.highlight < n) {
      const wheel::Lens l = wheel::LensAt(wv.highlight, n);
      const double across = 2 * l.r * radius / 0.86;
      add(g_actionAtlas, kHiRect, wv.orientation, plus(wv.centre, xrmath::Rotate(wv.orientation, {l.x * radius, l.y * radius, 0.003})), across, across);
    }
    add(g_actionAtlas, kDotRect, wv.orientation, plus(wv.cursor, xrmath::Rotate(wv.orientation, {0, 0, 0.006})), 0.024, 0.024);
  }
  if (cutOn && EnsureAtlas()) {
    const xrmath::Vec3 d = xrmath::Sub(cv.bottom, cv.top);
    const double len = xrmath::Length(d);
    if (len > 0.05) {
      const xrmath::Vec3 down = xrmath::Scale(d, 1 / len);
      const double s = len / (wheel::kGuideBottom - wheel::kGuideTop);  // Metres per pixel.
      const xrmath::Quat o{0, std::sin(cv.yaw / 2), 0, std::cos(cv.yaw / 2)};
      const xrmath::Vec3 out = xrmath::Rotate(o, {0, 0, 1});
      add(g_actionAtlas, kGuideRect, o, plus(cv.top, xrmath::Scale(down, (wheel::kGuideH / 2.0 - wheel::kGuideTop) * s)), wheel::kGuideW * s, wheel::kGuideH * s);
      const int32_t cell = wheel::kCircleCell;
      const int frame = static_cast<int>(GetTickCount() / 110 % wheel::kPulseFrames);
      if (!cv.plunged) add(g_actionAtlas, {{kCirclesX + frame * cell, kCirclesY}, {cell, cell}}, o, plus(cv.top, xrmath::Scale(out, 0.002)), cell * s, cell * s);
      add(g_actionAtlas, {{kCirclesX + (wheel::kPulseFrames + (cv.plunged ? 1 : 0)) * cell, kCirclesY}, {cell, cell}}, o, plus(cv.top, xrmath::Scale(out, 0.004)),
          cell * s, cell * s);
      if (cv.progress > 0.01)
        add(g_actionAtlas, kBarRect, o, plus(cv.top, plus(xrmath::Scale(down, cv.progress * len / 2), xrmath::Scale(out, 0.006))), 0.008, cv.progress * len);
    }
  }
}

// Sam's gloves (render/gloves): drawn into each stereo eye image as the game's frame lands in it, seen from the pose and
// field of view that image is declared with (EndFrame), at the grip poses (the left one pinned while Sam holds a guard).
bool g_glovesDrawn = false;
bool GlovesInto(const Chain& c, uint32_t index, int eye) {
  auto cfg = mod::Cfg();
  // 7c: with the gloves off this still runs for the body gear (the ammo pouch), with no hands drawn.
  const bool glovesOn = cfg->GetBool("body.gloves", true);
  if (!cfg->Feature("stage5.hands") || !g_eyesValid || !ControllersReady()) return false;
  const XrQuaternionf& o = g_eyes[eye].pose.orientation;
  const xrmath::Quat q = xrmath::Mul({o.x, o.y, o.z, o.w}, xrmath::PitchQuat(g_tilt));
  const XrVector3f& ep = g_eyes[eye].pose.position;
  const double hh = g_stereoHFov * xrmath::kPi / 360.0;
  const double vh = xrmath::VerticalFovDeg(g_stereoHFov, double(c.width) / c.height) * xrmath::kPi / 360.0;
  // 7h (performance, "gloves 2 ms per eye"): the hands and guns are built once a frame; the second eye draws them again.
  static XrTime builtFor = 0;
  static bool builtAny = false;
  if (eye == 1 && builtFor == g_frameState.predictedDisplayTime && g_frameState.predictedDisplayTime) {
    const gloves::Hand none[2] = {};
    g_glovesDrawn = builtAny && gloves::Draw(g_d3d11, g_ctx, c.images[index].texture, static_cast<DXGI_FORMAT>(g_format), c.width, c.height, q,
                                             {ep.x, ep.y, ep.z}, std::tan(hh), std::tan(vh), none, nullptr, true);
    return g_glovesDrawn;
  }
  builtFor = g_frameState.predictedDisplayTime, builtAny = false;
  gloves::Hand hands[2];
  for (int k = 0; k < 2; ++k) {
    HeadPose grip = Hand(k).grip;  // 8o: with a gun hand's offset (the gun drawn where the game has it).
    if (g_handOverride[k].at && GetTickCount() - g_handOverride[k].at < 200) grip.position = g_handOverride[k].pos;
    hands[k] = {grip.valid, grip.orientation, grip.position, g_controls[k].grip, g_controls[k].trigger};
  }
  // Stage 6a: Sam's guns (held and holstered) and the holding poses.
  std::vector<mesh::Vertex> guns;
  weapons::Pose aim[2], head{g_head.valid, g_head.orientation, g_head.position};
  for (int k = 0; k < 2; ++k) aim[k] = {Hand(k).aim.valid, Hand(k).aim.orientation, Hand(k).aim.position};
  weapons::Compose(hands, aim, head, guns);
  if (!glovesOn) {
    if (guns.empty()) return false;
    hands[0].valid = hands[1].valid = false;
  }
  g_glovesDrawn = gloves::Draw(g_d3d11, g_ctx, c.images[index].texture, static_cast<DXGI_FORMAT>(g_format), c.width, c.height, q,
                               {ep.x, ep.y, ep.z}, std::tan(hh), std::tan(vh), hands, &guns);
  builtAny = g_glovesDrawn;
  return g_glovesDrawn;
}

// 7g: the guns' aiming laser (replaces the SC-20K's red dot; see weapons::Laser): a thin beam from the muzzle to where
// the shot lands and a dot there, red, or green when the gun is at its most accurate. Index 0 red, 1 green.
// 9c (the swapchain limit): the four pictures share one swapchain - beams (16x4) at y 0 (red) and 8 (green), dots
// (32x32) at x 16 (red) and 48 (green); and a failure is tried again 5 s later, not for good.
Chain g_gunLaser;
bool g_gunLaserReady = false;
DWORD g_gunLaserFailedAt = 0;
constexpr int32_t kGunLaserW = 80, kGunLaserH = 32;
XrRect2Di GunBeamRect(int c) { return {{0, c * 8}, {16, 4}}; }
XrRect2Di GunDotRect(int c) { return {{16 + 32 * c, 0}, {32, 32}}; }
bool EnsureGunLaser() {
  if (g_gunLaserReady) return true;
  if (!g_format || (g_gunLaserFailedAt && GetTickCount() - g_gunLaserFailedAt < 5000)) return false;
  const uint8_t bgr[2][3] = {{40, 40, 255}, {60, 255, 60}};
  std::vector<uint8_t> px(size_t(kGunLaserW) * kGunLaserH * 4, 0);
  for (int c = 0; c < 2; ++c) {
    for (int y = 0; y < 4; ++y)
      for (int x = 0; x < 16; ++x) {
        const double d = std::fabs((x + 0.5) / 16.0 - 0.5) * 2;  // 0 centre .. 1 edge
        uint8_t* p = &px[(size_t(c * 8 + y) * kGunLaserW + x) * 4];
        p[0] = bgr[c][0], p[1] = bgr[c][1], p[2] = bgr[c][2];
        p[3] = static_cast<uint8_t>(std::clamp(200.0 * (1.0 - d * d), 0.0, 255.0));
      }
    for (int y = 0; y < 32; ++y)
      for (int x = 0; x < 32; ++x) {
        const double r = std::hypot(x + 0.5 - 16, y + 0.5 - 16) / 16.0;  // 0 centre, 1 edge.
        uint8_t* p = &px[(size_t(y) * kGunLaserW + 16 + 32 * c + x) * 4];
        p[0] = bgr[c][0], p[1] = bgr[c][1], p[2] = bgr[c][2];
        p[3] = static_cast<uint8_t>(std::clamp((1.0 - r) * 3.0, 0.0, 1.0) * 255);
      }
  }
  const bool ok = MakeStaticChain(g_gunLaser, kGunLaserW, kGunLaserH, px);
  if (!ok && g_gunLaser.handle) xrDestroySwapchain(g_gunLaser.handle), g_gunLaser = Chain{};
  g_gunLaserReady = ok, g_gunLaserFailedAt = ok ? 0 : GetTickCount();
  LOG_I("xr", "gun laser visuals %s", ok ? "ready" : "FAILED (tried again in 5 s)");
  return ok;
}

// 7c: the ammo count beside the gun in hand, in the game's HUD font, redrawn when the numbers change.
// A line of text in the game's HUD font on its own swapchain, redrawn when it changes (7c: the ammo count; 8h: the
// mission prompt on the watch). backA: the alpha of the empty background (0 = clear).
struct TextPanel {
  Chain chain;
  bool failed = false;
  std::string text;
  uint32_t w = 0, h = 0;
  uint8_t backA = 0;
  const char* what = "";
  DWORD failedAt = 0;  // 9c: a swapchain refused (the runtime's limit) - tried again 5 s later.
};
bool UpdateText(TextPanel& p, const std::string& text) {
  if (p.failed && p.failedAt && GetTickCount() - p.failedAt > 5000) p.failed = false, p.failedAt = 0;
  if (p.failed || !g_format) return false;
  if (p.chain.handle && text == p.text) return true;
  if (!p.chain.handle) {
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = g_format;
    ci.sampleCount = 1;
    ci.width = p.w, ci.height = p.h;
    ci.faceCount = ci.arraySize = ci.mipCount = 1;
    uint32_t n = 0;
    if (XR_FAILED(xrCreateSwapchain(g_session, &ci, &p.chain.handle)) || XR_FAILED(xrEnumerateSwapchainImages(p.chain.handle, 0, &n, nullptr))) {
      p.failed = true, p.failedAt = GetTickCount(), p.chain = Chain{};
      LOG_W("xr", "%s unavailable (tried again in 5 s)", p.what);
      return false;
    }
    p.chain.images.assign(n, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    xrEnumerateSwapchainImages(p.chain.handle, n, &n, reinterpret_cast<XrSwapchainImageBaseHeader*>(p.chain.images.data()));
    p.chain.width = p.w, p.chain.height = p.h;
  }
  std::vector<uint8_t> px;
  if (!hudfont::Render(text, p.w, p.h, px)) {
    p.failed = true;
    return false;
  }
  for (size_t i = 0; i + 3 < px.size(); i += 4) {
    if (p.backA && px[i + 3] < p.backA) px[i + 3] = p.backA;  // A dark backing (the text's colour stays).
    if (g_swizzle) std::swap(px[i], px[i + 2]);
  }
  uint32_t index = 0;
  XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
  XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
  wi.timeout = XR_INFINITE_DURATION;
  if (XR_FAILED(xrAcquireSwapchainImage(p.chain.handle, &ai, &index))) return !p.text.empty();
  xrWaitSwapchainImage(p.chain.handle, &wi);
  g_ctx->UpdateSubresource(p.chain.images[index].texture, 0, nullptr, px.data(), p.w * 4, 0);
  XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
  xrReleaseSwapchainImage(p.chain.handle, &ri);
  p.text = text;
  return true;
}
constexpr uint32_t kAmmoW = 320, kAmmoH = 64;
TextPanel g_ammo{{}, false, "", kAmmoW, kAmmoH, 0, "ammo counter"};
TextPanel g_prompt{{}, false, "", 512, 96, 200, "mission prompt panel"};
bool UpdateAmmoText(const std::string& text) { return UpdateText(g_ammo, text); }
// 9b (user, EEV clip: "Zoom function isn't working correctly" - the zoomed view streaked with the EEV's radial zoom blur,
// which the game draws while its view angle is narrowed): the EEV's zoom is done here instead - the eye images are
// declared to the headset as covering z times the angle (tan), so it shows them magnified; the game draws as normal.
std::atomic<double> g_viewZoom{1.0};



double g_xrEndFrameMs = 0;  // How long the last xrEndFrame took (the frame-split perf line).
// 9g (user: "jittering in the right eye, any possible ideas for a fix?"): a stereo tick with one eye's image missing
// (its pass didn't present, or its copy failed) used to go to the headset as the left image in both eyes, from the head
// centre at the mono FOV - one frame of the right eye jumped sideways. Now the missing eye shows its last image, declared
// at the pose and FOV it was drawn with (the compositor reprojects it); counted in the perf log.
XrCompositionLayerProjectionView g_lastView[2];
bool g_lastViewValid[2] = {};
unsigned g_staleEye[2] = {}, g_stereoTicks = 0;
void ForgetEyeViews() { g_lastViewValid[0] = g_lastViewValid[1] = false; }
void EndFrame(bool stereo) {
  std::vector<XrCompositionLayerBaseHeader*> layers;
  XrCompositionLayerProjectionView views[2];
  XrCompositionLayerProjection layer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
  if (!stereo) ForgetEyeViews();  // A mono frame: eye 0's image isn't the left eye's.
  if (stereo) {
    ++g_stereoTicks;
    for (int i = 0; i < 2; ++i) {
      const Chain& c = g_chain[i];
      const bool same = g_lastViewValid[i] && g_lastView[i].subImage.swapchain == c.handle &&
                        g_lastView[i].subImage.imageRect.extent.width == static_cast<int32_t>(c.width) &&
                        g_lastView[i].subImage.imageRect.extent.height == static_cast<int32_t>(c.height);
      if (!g_eyeCopied[i] && same && g_eyeCopied[1 - i]) ++g_staleEye[i];
      g_lastViewValid[i] = same;
    }
    static DWORD since = GetTickCount();
    if (GetTickCount() - since > 10000) {
      if (g_staleEye[0] || g_staleEye[1])
        LOG_I("perf", "stereo frames with an eye's image missing: left %u, right %u of %u (its last image shown again)", g_staleEye[0],
              g_staleEye[1], g_stereoTicks);
      g_staleEye[0] = g_staleEye[1] = g_stereoTicks = 0, since = GetTickCount();
    }
  }
  const bool reuse = stereo && g_frameState.shouldRender && (g_eyeCopied[0] || g_eyeCopied[1]) &&
                     (g_eyeCopied[0] || g_lastViewValid[0]) && (g_eyeCopied[1] || g_lastViewValid[1]);
  if (stereo && !(g_eyeCopied[0] && g_eyeCopied[1]) && !reuse) stereo = false;  // Nothing to stand in: as before (left image).
  const int imgEye[2] = {0, stereo ? 1 : 0};
  if (g_frameState.shouldRender && (stereo ? reuse || (g_eyeCopied[0] && g_eyeCopied[1]) : g_eyeCopied[0])) {
    const double hfov = stereo ? g_stereoHFov : g_hfov;
    for (int i = 0; i < 2; ++i) {
      if (stereo && !g_eyeCopied[i]) {  // 9g: its last image, where it was drawn.
        views[i] = g_lastView[i];
        continue;
      }
      const Chain& c = g_chain[imgEye[i]];
      const float hh = static_cast<float>(hfov * xrmath::kPi / 360.0);
      const float vh = static_cast<float>(xrmath::VerticalFovDeg(hfov, double(c.width) / c.height) * xrmath::kPi / 360.0);
      views[i] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
      views[i].pose = stereo ? g_eyes[i].pose : g_renderPose;
      if (stereo) {  // The image was rendered along the tilted axis; declare exactly that.
        const XrQuaternionf& o = g_eyes[i].pose.orientation;
        xrmath::Quat q = xrmath::Mul({o.x, o.y, o.z, o.w}, xrmath::PitchQuat(g_tilt));
        views[i].pose.orientation = {static_cast<float>(q.x), static_cast<float>(q.y), static_cast<float>(q.z),
                                     static_cast<float>(q.w)};
      }
      const double z = g_viewZoom.load();  // 9b: the EEV's zoom (1: none).
      const float zh = z > 1.001 ? static_cast<float>(std::atan(std::tan(hh) * z)) : hh, zv = z > 1.001 ? static_cast<float>(std::atan(std::tan(vh) * z)) : vh;
      views[i].fov = {-zh, zh, zv, -zv};
      views[i].subImage.swapchain = c.handle;
      views[i].subImage.imageRect = {{0, 0}, {static_cast<int32_t>(c.width), static_cast<int32_t>(c.height)}};
      if (stereo) g_lastView[i] = views[i], g_lastViewValid[i] = true;
    }
    layer.space = g_local;
    layer.viewCount = 2;
    layer.views = views;
    layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&layer));
  }
  g_eyeCopied[0] = g_eyeCopied[1] = false;

  XrCompositionLayerQuad hands[4];
  auto cfg = mod::Cfg();
  // The green stand-ins only where the gloves aren't drawn (menus, mono frames, or the gloves switched off). 7n (user:
  // "Sams hands did work but the green hands came back on with them"): nor while Sam's own hands are shown in stereo.
  // 7z (user: "when loading into a level the place holder hands don't appear"): with Sam's own hands on, none while his
  // are being readied either.
  const bool gloved = stereo && ((g_glovesDrawn && cfg->GetBool("body.gloves", true)) || body::ShowingSam() || cfg->GetBool("body.sam_hands", false));
  g_glovesDrawn = false;
  if (!layers.empty() && !gloved && cfg->Feature("stage5.hands") && cfg->GetBool("body.stand_in_hands", true) && ControllersReady() &&
      EnsureHands()) {
    for (int k = 0; k < 2; ++k) {
      HeadPose grip = g_handPoses[k].grip;
      if (g_handOverride[k].at && GetTickCount() - g_handOverride[k].at < 200) grip.position = g_handOverride[k].pos;
      if (!grip.valid) continue;
      AddHandQuads(grip, &hands[k * 2]);
      layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&hands[k * 2]));
      layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&hands[k * 2 + 1]));
    }
  }

  XrCompositionLayerQuad knife[2];
  // 7z (user: "You can get rid of the placeholder knife now"): body.stand_in_knife, off.
  if (!layers.empty() && cfg->GetBool("body.stand_in_knife", false) && g_knifeAt && GetTickCount() - g_knifeAt < 200 && g_handPoses[1].grip.valid && EnsureKnife()) {
    AddKnifeQuads(g_handPoses[1].grip, knife);  // The right hand (the takedown knife is always in the right).
    layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&knife[0]));
    layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&knife[1]));
  }

  XrCompositionLayerQuad gunBeam[4], dot{XR_TYPE_COMPOSITION_LAYER_QUAD}, ammo{XR_TYPE_COMPOSITION_LAYER_QUAD};
  {
    weapons::Pose grip[2], aim[2];
    for (int k = 0; k < 2; ++k) {  // 8o (user: "the laser became disconnected to where the bullets actually went"): the
      const HandPoses& hp = Hand(k);  // offset hand, as the game tick aims the gun and its shots.
      grip[k] = {hp.grip.valid, hp.grip.orientation, hp.grip.position}, aim[k] = {hp.aim.valid, hp.aim.orientation, hp.aim.position};
    }
    xrmath::Vec3 from{}, to{};
    bool green = false;
    if (!layers.empty() && stereo && g_head.valid && weapons::Laser(grip, aim, from, to, green) && EnsureGunLaser()) {
      const int c = green ? 1 : 0;
      // 7z (user: "adjust the laser so it's not as inconsistent and popping in and out of existence"): a 2.5 mm strip
      // is under a pixel wide a few metres off, so it broke up. The beam is four pieces, each at least
      // weapons.laser_min_width_deg across as seen from the head (a constant 2.5 mm near the gun).
      const double baseW = cfg->GetFloat("weapons.laser_width_mm", 2.5) / 1000, minTan = std::tan(cfg->GetFloat("weapons.laser_min_width_deg", 0.08) * xrmath::kPi / 180.0);
      for (int i = 0; i < 4; ++i) {
        auto lerp = [&](double u) { return xrmath::Vec3{from.x + (to.x - from.x) * u, from.y + (to.y - from.y) * u, from.z + (to.z - from.z) * u}; };
        const xrmath::Vec3 a = lerp(i / 4.0), b = lerp((i + 1) / 4.0);
        xrmath::Vec3 centre;
        xrmath::Quat rot;
        double length = 0;
        xrmath::BeamPose(a, b, g_head.position, centre, rot, length);
        const double farD = std::max(xrmath::Length(xrmath::Sub(a, g_head.position)), xrmath::Length(xrmath::Sub(b, g_head.position)));
        XrCompositionLayerQuad& q = gunBeam[i];
        q = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        q.space = g_local;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = g_gunLaser.handle;
        q.subImage.imageRect = GunBeamRect(c);
        q.pose = ToXrPose(rot, centre);
        q.size = {static_cast<float>(std::max(baseW, farD * minTan)), static_cast<float>(length)};
        if (length > 0.005) layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&q));
      }
      // The dot where it lands, facing the head, a fixed angle across (so it reads at any distance).
      const double dx = g_head.position.x - to.x, dy = g_head.position.y - to.y, dz = g_head.position.z - to.z;
      const double dist = std::sqrt(dx * dx + dy * dy + dz * dz), yaw = std::atan2(dx, dz), pitch = -std::atan2(dy, std::hypot(dx, dz));
      const float size = static_cast<float>(dist * std::tan(cfg->GetFloat("weapons.laser_dot_deg", 0.4) * xrmath::kPi / 180.0) * 2);
      dot.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
      dot.space = g_local;
      dot.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      dot.subImage.swapchain = g_gunLaser.handle;
      dot.subImage.imageRect = GunDotRect(c);
      dot.pose = ToXrPose(xrmath::Mul({0, std::sin(yaw / 2), 0, std::cos(yaw / 2)}, {std::sin(pitch / 2), 0, 0, std::cos(pitch / 2)}), to);
      dot.size = {size, size};
      layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&dot));
    }
    xrmath::Vec3 at{};
    std::string text;
    if (!layers.empty() && stereo && g_head.valid && weapons::AmmoLabel(grip, aim, at, text) && UpdateAmmoText(text)) {
      // Turned to face the head (yaw, then pitch so it tilts up at you when held low).
      const double dx = g_head.position.x - at.x, dy = g_head.position.y - at.y, dz = g_head.position.z - at.z;
      const double yaw = std::atan2(dx, dz), pitch = -std::atan2(dy, std::hypot(dx, dz));
      const xrmath::Quat q = xrmath::Mul({0, std::sin(yaw / 2), 0, std::cos(yaw / 2)}, {std::sin(pitch / 2), 0, 0, std::cos(pitch / 2)});
      const float wM = static_cast<float>(cfg->GetFloat("weapons.ammo_counter_width_m", 0.11));
      ammo.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
      ammo.space = g_local;
      ammo.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      ammo.subImage.swapchain = g_ammo.chain.handle;
      ammo.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(kAmmoW), static_cast<int32_t>(kAmmoH)}};
      ammo.pose = ToXrPose(q, at);
      ammo.size = {wM, wM * kAmmoH / kAmmoW};
      layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&ammo));
    }
  }

  // 8b: the watch on the left wrist (the game's light and sound meters) and, held open, its quick inventory.
  XrCompositionLayerQuad watch{XR_TYPE_COMPOSITION_LAYER_QUAD}, menu{XR_TYPE_COMPOSITION_LAYER_QUAD}, health{XR_TYPE_COMPOSITION_LAYER_QUAD};
  {
    wrist::View wv;
    if (!layers.empty() && stereo && wrist::Get(wv)) {
      auto quad = [&](XrCompositionLayerQuad& q, const HudRegion& r, const xrmath::Quat& o, const xrmath::Vec3& p, double w, double h) {
        q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        q.space = g_local;
        q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        q.subImage.swapchain = r.chain.handle;
        q.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(r.w), static_cast<int32_t>(r.h)}};
        q.pose = ToXrPose(o, p);
        q.size = {static_cast<float>(w), static_cast<float>(h)};
        layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&q));
      };
      // 8c: one piece at a time on the watch: the meters, the quick inventory, or the interaction menu (wrist::Mode).
      const int m = wv.mode;
      (void)menu;
      if (UploadHud(m)) quad(watch, g_hudR[m], wv.orientation, wv.position, wv.width, wv.width / std::max(0.2, g_hudR[m].aspect));
      std::string promptText;  // 8h: a mission prompt: its words drawn on the watch (the game draws no panel for it).
      if (m == wrist::kInteract && wrist::PromptText(promptText) && UpdateText(g_prompt, promptText)) {
        watch.subImage.swapchain = g_prompt.chain.handle;
        watch.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(g_prompt.w), static_cast<int32_t>(g_prompt.h)}};
        watch.size = {static_cast<float>(wv.width), static_cast<float>(wv.width * g_prompt.h / g_prompt.w)};
        if (std::find(layers.begin(), layers.end(), reinterpret_cast<XrCompositionLayerBaseHeader*>(&watch)) == layers.end()) {
          watch.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
          watch.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
          watch.space = g_local, watch.eyeVisibility = XR_EYE_VISIBILITY_BOTH, watch.pose = ToXrPose(wv.orientation, wv.position);
          layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&watch));
        }
      }
      wrist::View hv;  // 8g: the health bar on the right wrist.
      if (wrist::GetHealth(hv) && UploadHud(3)) quad(health, g_hudR[3], hv.orientation, hv.position, hv.width, hv.width / std::max(0.2, g_hudR[3].aspect));
    }
  }

  XrCompositionLayerQuad actionQuads[7];  // 9c: the door action wheel and the tarp cut guide (before the markers).
  if (!layers.empty() && stereo) AddActionLayers(layers, actionQuads);

  XrCompositionLayerQuad markers[kMaxMarkers];
  if (!layers.empty() && !g_markers.empty() && g_head.valid) {
    for (size_t i = 0; i < g_markers.size() && i < kMaxMarkers; ++i) {
      const xrmath::Vec3& m = g_markers[i].pos;
      // A guard's marker falls back to the interaction logo if the grab logo can't be loaded.
      const int kind = g_markers[i].grab && EnsureMarker(1) ? 1 : 0;
      if (!EnsureMarker(kind)) continue;
      const double dx = g_head.position.x - m.x, dz = g_head.position.z - m.z;
      const double dist = std::sqrt(dx * dx + dz * dz + (g_head.position.y - m.y) * (g_head.position.y - m.y));
      const double yaw = std::atan2(dx, dz);  // Face the head (the quad's +z towards it), upright.
      const float size = static_cast<float>(std::clamp(dist * 0.07, 0.12, 0.45));
      markers[i] = {XR_TYPE_COMPOSITION_LAYER_QUAD};
      markers[i].layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
      markers[i].space = g_local;
      markers[i].eyeVisibility = XR_EYE_VISIBILITY_BOTH;
      markers[i].subImage.swapchain = g_markerChain[kind].handle;
      markers[i].subImage.imageRect = {{0, 0}, {static_cast<int32_t>(kMarkerSize), static_cast<int32_t>(kMarkerSize)}};
      markers[i].pose = ToXrPose({0, std::sin(yaw / 2), 0, std::cos(yaw / 2)}, m);
      markers[i].size = {size, size};
      layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&markers[i]));
    }
  }

  XrCompositionLayerQuad overlay{XR_TYPE_COMPOSITION_LAYER_QUAD};
  if (!layers.empty() && (g_vignette > 0.02f || g_fade > 0.02f) && EnsureOverlay()) {
    UpdateOverlay();
    overlay.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    overlay.space = g_view;
    overlay.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    overlay.subImage.swapchain = g_overlayChain.handle;
    overlay.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(kOverlaySize), static_cast<int32_t>(kOverlaySize)}};
    overlay.pose = {{0, 0, 0, 1}, {0, 0, -1}};
    overlay.size = {2 * kOverlayHalf, 2 * kOverlayHalf};
    layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&overlay));
  }

  {  // 8a: at most vr.max_layers (SteamVR: 16; more fails the whole frame) - the last ones (markers) dropped.
    const size_t maxLayers = static_cast<size_t>(mod::Cfg()->GetFloat("vr.max_layers", 16));
    if (layers.size() > maxLayers) {
      static int logs = 0;
      if (logs++ < 3) LOG_W("xr", "%zu layers this frame: the last %zu dropped", layers.size(), layers.size() - maxLayers);
      layers.resize(maxLayers);
    }
  }
  XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
  ei.displayTime = g_frameState.predictedDisplayTime;
  ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
  ei.layerCount = static_cast<uint32_t>(layers.size());
  ei.layers = layers.data();
  WaitEyeCopies();  // 9h: both eyes' pictures finished before the compositor takes them.
  LARGE_INTEGER x0, x1, qpf;
  QueryPerformanceCounter(&x0);
  XrResult r = xrEndFrame(g_session, &ei);
  QueryPerformanceCounter(&x1);
  QueryPerformanceFrequency(&qpf);
  g_xrEndFrameMs = double(x1.QuadPart - x0.QuadPart) * 1000.0 / qpf.QuadPart;
  if (XR_FAILED(r)) LOG_W("xr", "xrEndFrame: %s", Str(r));
  else if (!layers.empty() && ++g_framesSubmitted == 1) LOG_I("xr", "first frame shown in the headset (%s)", stereo ? "stereo" : "mono");
  static bool lastStereo = false;
  if (!layers.empty() && stereo != lastStereo) {
    LOG_I("xr", "now submitting %s frames (horizontal FOV %.0f)", stereo ? "STEREO" : "mono", stereo ? g_stereoHFov : g_hfov);
    lastStereo = stereo;
  }
}

// Stage 2a recon: the headset's per-eye geometry (FOV half-angles, eye offsets from the head
// centre → IPD) and the runtime's recommended per-eye resolution. Logged once per session.
void LogEyesOnce() {
  static bool done = false;
  if (done) return;
  done = true;
  uint32_t n = 0;
  if (XR_SUCCEEDED(xrEnumerateViewConfigurationViews(g_instance, g_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0,
                                                     &n, nullptr)) && n) {
    std::vector<XrViewConfigurationView> cfg(n, {XR_TYPE_VIEW_CONFIGURATION_VIEW});
    xrEnumerateViewConfigurationViews(g_instance, g_system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, n, &n, cfg.data());
    for (uint32_t i = 0; i < n; ++i)
      LOG_I("xr", "eye %u: recommended %ux%u (max %ux%u), %u samples", i, cfg[i].recommendedImageRectWidth,
            cfg[i].recommendedImageRectHeight, cfg[i].maxImageRectWidth, cfg[i].maxImageRectHeight,
            cfg[i].recommendedSwapchainSampleCount);
    debugmenu::SetHeadsetResolution(static_cast<int>(cfg[0].recommendedImageRectWidth), static_cast<int>(cfg[0].recommendedImageRectHeight));
  }
  XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
  li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
  li.displayTime = g_frameState.predictedDisplayTime;
  li.space = g_view;  // Relative to the head centre: positions are the eye offsets.
  XrViewState vs{XR_TYPE_VIEW_STATE};
  XrView views[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
  uint32_t count = 0;
  if (XR_FAILED(xrLocateViews(g_session, &li, &vs, 2, &count, views)) || count != 2) return;
  constexpr double kDeg = 180.0 / xrmath::kPi;
  for (uint32_t i = 0; i < 2; ++i) {
    const XrFovf& f = views[i].fov;
    const XrPosef& p = views[i].pose;
    LOG_I("xr", "eye %u FOV: left %.1f right %.1f up %.1f down %.1f deg | offset (%.4f, %.4f, %.4f) m | rot (%.4f %.4f %.4f %.4f)",
          i, f.angleLeft * kDeg, f.angleRight * kDeg, f.angleUp * kDeg, f.angleDown * kDeg, p.position.x, p.position.y,
          p.position.z, p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w);
  }
  const XrVector3f& a = views[0].pose.position;
  const XrVector3f& b = views[1].pose.position;
  LOG_I("xr", "IPD %.1f mm", 1000.0 * std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)));
}

// 8l (user: "If the 100 fps mode is selected just cap the framerate to 100 in the headset"): with vr.fps_limit at 90 or
// more (the debug menu's 100 fps mode), frames to the headset start no closer than 1/limit apart. A high-resolution
// waitable timer sleeps most of the gap (Sleep is ~15 ms coarse) and the last half millisecond is spun.
// 2026-12-07 (user: "check for what could've been causing high CPU timing and inconsistent framerates"; the log: the
// headset at 144 Hz, dropping to 72 and back, ~93 fps sent): the game's MAXFPS and the Widescreen Fix already hold the
// game at the limit, and xrWaitFrame paces frames to the headset. When the headset's rate is at or below the limit, this
// cap can't do anything but add its own sleep (which SteamVR counts as the game's CPU time), so it steps aside.
double g_displayHz = 0;  // The headset's rate from the last xrWaitFrame (0 = not known yet).
// 2026-12-07 (head-turn jitter at 90 Hz; SteamVR's stream: 1-3 frames a second late, "AppSlow"): the time SteamVR counts
// for a frame runs from xrWaitFrame's return (at the end of the previous frame) to the frame being sent - the game's whole
// tick (AI, physics, animation) and then the drawing of both eyes. The two parts are measured apart.
LARGE_INTEGER g_waitReturnedAt{}, g_drawStartedAt{};
// 9h (user: "When I first loaded in the right eye jitter was happening but after I reloaded it went away"; the clips: the
// right picture a headset frame off every third recorded frame - 20 times a second, the beat of 100 fps on a 120 Hz
// headset; the log: the eye copies done, both eyes drawn from the same pose): with the 100 fps cap each frame started at
// its own point in the headset's refresh, so over every 50 ms one frame reached SteamVR just as it took the eyes' pictures,
// one eye at a time - the right one then a frame behind the left. Frames now start where xrWaitFrame itself would let
// them go (a point in the refresh known from a wait that had to wait: g_refreshAnchor), still 100 a second on average
// (vr.fps_limit_on_refresh; how often a frame started on the refresh is logged with the headset's rate).
LARGE_INTEGER g_refreshAnchor{};  // When an xrWaitFrame that waited returned (a point the headset's refresh lets frames go).
void CapFrameRate() {
  const double limit = mod::Cfg()->GetFloat("vr.fps_limit", 0);
  static LARGE_INTEGER qpf{}, last{};
  if (!qpf.QuadPart) QueryPerformanceFrequency(&qpf);
  LARGE_INTEGER now;
  QueryPerformanceCounter(&now);
  if (limit < 90 || !last.QuadPart || (g_displayHz > 0 && g_displayHz <= limit + 0.5)) {
    last = now;
    return;
  }
  const LONGLONG period = static_cast<LONGLONG>(qpf.QuadPart / limit), ideal = last.QuadPart + period;
  LONGLONG due = ideal;
  if (g_refreshAnchor.QuadPart && now.QuadPart - g_refreshAnchor.QuadPart < 2 * qpf.QuadPart && g_displayHz > 0 && mod::Cfg()->GetBool("vr.fps_limit_on_refresh", true)) {
    // The refresh point nearest the frame's time, a little before it so xrWaitFrame (not this sleep) lets it go there.
    const double refresh = qpf.QuadPart / g_displayHz;
    const double n = std::floor((ideal - g_refreshAnchor.QuadPart) / refresh + 0.5);
    due = g_refreshAnchor.QuadPart + static_cast<LONGLONG>(n * refresh) - qpf.QuadPart / 1000;  // 1 ms early.
  }
  static HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
  const LONGLONG spin = qpf.QuadPart / 2000;  // 0.5 ms
  if (timer && due - now.QuadPart > spin) {
    LARGE_INTEGER rel;
    rel.QuadPart = -((due - now.QuadPart - spin) * 10000000 / qpf.QuadPart);  // 100 ns units, relative
    if (SetWaitableTimer(timer, &rel, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 20);
  }
  do QueryPerformanceCounter(&now);
  while (now.QuadPart < due);
  // A frame far behind (a load, a stall) starts the count again rather than racing to catch up.
  last.QuadPart = now.QuadPart - ideal > period ? now.QuadPart : ideal;  // 9h: the 100-a-second schedule kept, not the refresh points.
}

void BeginNextFrame() {
  XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
  g_frameState = {XR_TYPE_FRAME_STATE};
  // 8h (user: 100 fps chosen, "Still feels like 60"): SteamVR runs the Steam Frame at 120 Hz, and xrWaitFrame holds a
  // frame that misses a refresh to the next one - so a game frame of 8.4-16.6 ms shows at 60. Logged every 10 s: the
  // headset's rate, the game's own time per frame (from one wait's return to the next wait) and the time spent waiting.
  static LARGE_INTEGER qpf{}, lastEnd{};
  static double workSum = 0, waitSum = 0;
  static unsigned onRefresh = 0;  // 9h.
  static unsigned frames = 0;
  static DWORD lastLog = GetTickCount();
  if (!qpf.QuadPart) QueryPerformanceFrequency(&qpf);
  const profiler::PhaseScope waiting(profiler::kHeadsetWait);  // The profiler's "waiting for the headset".
  CapFrameRate();  // 8l: the 100 fps mode.
  LARGE_INTEGER t0;
  QueryPerformanceCounter(&t0);
  const XrResult wr = xrWaitFrame(g_session, &wi, &g_frameState);
  LARGE_INTEGER t1;
  QueryPerformanceCounter(&t1);
  if (lastEnd.QuadPart) workSum += double(t0.QuadPart - lastEnd.QuadPart) * 1000.0 / qpf.QuadPart, ++frames;
  waitSum += double(t1.QuadPart - t0.QuadPart) * 1000.0 / qpf.QuadPart;
  lastEnd = t1;
  g_waitReturnedAt = t1;
  if (t1.QuadPart - t0.QuadPart >= qpf.QuadPart / 3333) g_refreshAnchor = t1, ++onRefresh;  // 9h: a wait that waited (0.3 ms or more).
  if (XR_SUCCEEDED(wr) && g_frameState.predictedDisplayPeriod > 0) g_displayHz = 1e9 / g_frameState.predictedDisplayPeriod;
  if (GetTickCount() - lastLog > 10000 && frames > 0) {
    LOG_I("perf", "headset %.1f Hz: %.1f fps to it, game %.2f ms a frame, waiting for the headset %.2f ms; %u of %u frames let go by the headset (on its refresh)", g_frameState.predictedDisplayPeriod > 0 ? 1e9 / g_frameState.predictedDisplayPeriod : 0.0,
          frames * 1000.0 / (GetTickCount() - lastLog), workSum / frames, waitSum / frames, onRefresh, frames);
    lastLog = GetTickCount(), workSum = waitSum = 0, frames = 0, onRefresh = 0;
  }
  if (XR_FAILED(wr)) return;
  XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
  if (XR_FAILED(xrBeginFrame(g_session, &bi))) return;
  g_frameBegun = true;

  LogEyesOnce();
  XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
  if (XR_SUCCEEDED(xrLocateSpace(g_view, g_local, g_frameState.predictedDisplayTime, &loc)) &&
      (loc.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT)) {
    g_renderPose = loc.pose;
    g_head.valid = true;
    g_head.orientation = {loc.pose.orientation.x, loc.pose.orientation.y, loc.pose.orientation.z, loc.pose.orientation.w};
    g_head.position = (loc.locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)
                          ? xrmath::Vec3{loc.pose.position.x, loc.pose.position.y, loc.pose.position.z}
                          : xrmath::Vec3{0, 0, 0};
  } else {
    g_head.valid = false;
  }

  SyncControls();

  // Per-eye poses and FOVs in LOCAL space, for stereo. The symmetric render FOV must contain each
  // eye's widest horizontal half-angle (Steam Frame: 59 deg outward), so neither eye loses its edge.
  XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
  li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
  li.displayTime = g_frameState.predictedDisplayTime;
  li.space = g_local;
  XrViewState vs{XR_TYPE_VIEW_STATE};
  uint32_t count = 0;
  g_eyes[0] = {XR_TYPE_VIEW};
  g_eyes[1] = {XR_TYPE_VIEW};
  g_eyesValid = XR_SUCCEEDED(xrLocateViews(g_session, &li, &vs, 2, &count, g_eyes)) && count == 2 &&
                (vs.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT);
  if (g_eyesValid) {
    // vr.fov_fit = full: tilt the render axis to the middle of the eyes' vertical FOV (Steam Frame:
    // 5.5 deg down) and widen until the symmetric frustum covers all of it at this aspect.
    // width_only: no tilt, cover the horizontal FOV only (D-007's original behaviour; top/bottom cut).
    const bool full = mod::Cfg()->GetEnum("vr.fov_fit", "full") == "full";
    double halfH = 0, tilt = 0;
    for (const XrView& v : g_eyes) {
      xrmath::FrustumFit f = xrmath::FitSymmetric(v.fov.angleLeft, v.fov.angleRight, full ? v.fov.angleUp : 0,
                                                 full ? v.fov.angleDown : 0, g_aspect, 75.0 * xrmath::kPi / 180.0);
      halfH = std::max(halfH, f.halfH);
      tilt += full ? f.tilt / 2 : 0;
    }
    const double prevH = g_stereoHFov, prevTilt = g_tilt;
    g_stereoHFov = 2.0 * halfH * 180.0 / xrmath::kPi;
    g_tilt = tilt;
    if (std::fabs(prevH - g_stereoHFov) > 0.5 || std::fabs(prevTilt - g_tilt) > 0.002)
      LOG_I("xr", "stereo frustum: %.1f x %.1f deg, tilted %.1f deg (%s, aspect %.3f)", g_stereoHFov,
            xrmath::VerticalFovDeg(g_stereoHFov, g_aspect), g_tilt * 180.0 / xrmath::kPi, full ? "full" : "width only",
            g_aspect);
  }
}

// Background driver for the idle states: an empty frame (no layers) at the runtime's own pace, so
// the runtime can still move us to VISIBLE when the headset is put on.
void IdleLoop() {
  while (!g_idleThreadStop) {
    if (!g_sessionRunning || g_visible) {
      Sleep(50);
      continue;
    }
    std::lock_guard lock(g_loopMutex);
    if (g_visible || !g_sessionRunning) continue;
    // A frame the game began while visible: once the headset stops showing us, the game skips TickEnd (TickBegin says
    // no before using it), so it would stay open for good - this loop spun on it, the runtime never got another
    // xrWaitFrame. Visibility only changes on the game thread between its ticks, so here the frame is no longer in use.
    if (g_frameBegun) {
      XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
      ei.displayTime = g_frameState.predictedDisplayTime;
      ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
      const XrResult r = xrEndFrame(g_session, &ei);
      g_frameBegun = false;
      LOG_I("xr", "the game's open frame ended empty, as the headset stopped showing the game (%s)", Str(r));
      continue;
    }
    XrFrameWaitInfo wi{XR_TYPE_FRAME_WAIT_INFO};
    XrFrameState fs{XR_TYPE_FRAME_STATE};
    if (XR_FAILED(xrWaitFrame(g_session, &wi, &fs))) { Sleep(100); continue; }
    XrFrameBeginInfo bi{XR_TYPE_FRAME_BEGIN_INFO};
    if (XR_FAILED(xrBeginFrame(g_session, &bi))) continue;
    XrFrameEndInfo ei{XR_TYPE_FRAME_END_INFO};
    ei.displayTime = fs.predictedDisplayTime;
    ei.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
    xrEndFrame(g_session, &ei);
  }
}

// The headset's rate, asked for by the game (XR_FB_display_refresh_rate): the fastest the headset offers at or under
// vr.headset_hz (0 = leave SteamVR's choice). At most once every 5 s, so it can't fight the runtime in a loop.
void RequestRefreshRate(const char* why) {
  const double want = mod::Cfg()->GetFloat("vr.headset_hz", 90);
  if (!g_refreshExt || !g_session || want <= 0) return;
  static DWORD lastAsk = 0;
  if (lastAsk && GetTickCount() - lastAsk < 5000) return;
  static PFN_xrEnumerateDisplayRefreshRatesFB enumRates = nullptr;
  static PFN_xrGetDisplayRefreshRateFB getRate = nullptr;
  static PFN_xrRequestDisplayRefreshRateFB requestRate = nullptr;
  if (!enumRates) {
    gipa(g_instance, "xrEnumerateDisplayRefreshRatesFB", reinterpret_cast<PFN_xrVoidFunction*>(&enumRates));
    gipa(g_instance, "xrGetDisplayRefreshRateFB", reinterpret_cast<PFN_xrVoidFunction*>(&getRate));
    gipa(g_instance, "xrRequestDisplayRefreshRateFB", reinterpret_cast<PFN_xrVoidFunction*>(&requestRate));
  }
  if (!enumRates || !getRate || !requestRate) return;
  uint32_t n = 0;
  if (XR_FAILED(enumRates(g_session, 0, &n, nullptr)) || !n) return;
  std::vector<float> rates(n);
  if (XR_FAILED(enumRates(g_session, n, &n, rates.data()))) return;
  float now = 0, pick = 0, lowest = 0;
  getRate(g_session, &now);
  std::string list;
  for (float r : rates) {
    char b[16];
    snprintf(b, sizeof b, "%s%.0f", list.empty() ? "" : " ", r);
    list += b;
    if (r <= want + 0.5 && r > pick) pick = r;
    if (!lowest || r < lowest) lowest = r;
  }
  if (!pick) pick = lowest;
  lastAsk = GetTickCount();
  if (std::fabs(now - pick) < 0.5f) {
    LOG_I("xr", "headset refresh rate %.0f Hz (offered: %s; wanted %.0f) - %s", now, list.c_str(), want, why);
    return;
  }
  const XrResult r = requestRate(g_session, pick);
  float after = 0;
  getRate(g_session, &after);
  LOG_I("xr", "headset refresh rate %.0f Hz -> asked for %.0f (offered: %s; vr.headset_hz %.0f): %s, now %.0f - %s", now, pick, list.c_str(),
        want, Str(r), after, why);
}

void PollEvents() {
  XrEventDataBuffer ev{XR_TYPE_EVENT_DATA_BUFFER};
  while (xrPollEvent(g_instance, &ev) == XR_SUCCESS) {
    if (ev.type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED) {
      auto* s = reinterpret_cast<XrEventDataSessionStateChanged*>(&ev);
      g_sessionState = s->state;
      LOG_I("xr", "session state -> %d", s->state);
      const bool visible = s->state == XR_SESSION_STATE_VISIBLE || s->state == XR_SESSION_STATE_FOCUSED;
      if (visible != g_visible) LOG_I("xr", "frame loop driven by %s", visible ? "the game (Present)" : "the idle thread");
      g_visible = visible;
      if (s->state == XR_SESSION_STATE_READY) {
        XrSessionBeginInfo bi{XR_TYPE_SESSION_BEGIN_INFO};
        bi.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        XrResult r = xrBeginSession(g_session, &bi);
        g_sessionRunning = XR_SUCCEEDED(r);
        LOG_I("xr", "xrBeginSession: %s", Str(r));
        if (g_sessionRunning) RequestRefreshRate("session started");
        if (g_sessionRunning && !g_idleThreadStarted) {
          g_idleThreadStarted = true;
          std::thread(IdleLoop).detach();
        }
      } else if (s->state == XR_SESSION_STATE_STOPPING) {
        std::lock_guard lock(g_loopMutex);
        xrEndSession(g_session);
        g_sessionRunning = false;
        g_frameBegun = false;
        g_head.valid = false;
      } else if (s->state == XR_SESSION_STATE_EXITING || s->state == XR_SESSION_STATE_LOSS_PENDING) {
        LOG_W("xr", "runtime is ending the session; the game continues flat");
        g_sessionRunning = false;
        g_frameBegun = false;
        g_head.valid = false;
        g_state = State::Failed;
      }
    } else if (ev.type == XR_TYPE_EVENT_DATA_DISPLAY_REFRESH_RATE_CHANGED_FB) {
      const auto* c = reinterpret_cast<const XrEventDataDisplayRefreshRateChangedFB*>(&ev);
      LOG_I("xr", "headset refresh rate changed: %.0f -> %.0f Hz", c->fromDisplayRefreshRate, c->toDisplayRefreshRate);
      RequestRefreshRate("the rate changed");
    } else if (ev.type == XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED) {
      if (g_actionsReady) RefreshProfiles();
    } else if (ev.type == XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING) {
      LOG_W("xr", "instance loss pending (SteamVR closing?); the game continues flat");
      g_sessionRunning = false;
      g_head.valid = false;
      g_state = State::Failed;
    }
    ev = {XR_TYPE_EVENT_DATA_BUFFER};
  }
}

bool TryStart() {
  if (g_state == State::Idle) {
    if (!LoadRuntime() || !CreateInstance()) {
      g_state = State::Failed;
      LOG_E("xr", "OpenXR unavailable; the game continues flat");
      return false;
    }
    g_state = State::NoHeadset;
  }
  if (g_state == State::NoHeadset) {
    if (GetTickCount() < g_nextRetry) return false;
    g_nextRetry = GetTickCount() + 5000;
    if (!GetSystem()) return false;
    if (!CreateD3D11() || !CreateSession()) {
      g_state = State::Failed;
      LOG_E("xr", "couldn't start the VR session; the game continues flat");
      return false;
    }
    g_state = State::Created;
  }
  return g_state == State::Created;
}

}  // namespace

// BUG-007: UGameEngine::Draw presents the *previous* frame near its start (0x10A3E581, before any
// scene drawing), so the back buffer at Present time holds the last Draw's image. Capturing there
// sent each eye the other eye's image one tick late (cross-eyed strain in stereo, jitter in mono).
// So all headset work happens around Draw instead: TickBegin before it, CaptureEye right after
// each pass (the image just drawn, not yet presented), TickEnd after the last pass.

bool g_inDraw = false;  // Set by the Draw hook around its passes.
DWORD g_outsideDrawAt = 0;  // 8g: the last frame presented outside Draw (a video or loading screen).

bool OnPresent(IDirect3DDevice9* device) {
  // In a stereo tick, the Present inside the right pass shows the left image just drawn: skip it so
  // the monitor only ever shows right-eye images (presented at the start of the next tick's left pass).
  if (g_inDraw) return g_pass == 1;

  // BUG-010: frames presented outside UGameEngine::Draw (Bink cutscenes, loading screens) never
  // reached the headset after BUG-007 moved capture into Draw. Here the back buffer holds the frame
  // being presented, so capture it now and submit it mono (Stage 8 adds a proper virtual screen).
  crash::Heartbeat();                // Videos and loading screens present outside Draw.
  g_outsideDrawAt = GetTickCount();  // 8g: A skips the video.
  // 8p (user: the game "crashed" hopping between levels; Windows: "stopped interacting with Windows and was closed" at a
  // mission's opening video - its loop presented frames and read the keys but never looked at its window's messages, so
  // after 5 s Windows took it for hung, put a ghost window in its place (focus gone, A's skip lost) and closed it). On
  // the game's own thread, a look at the queue (nothing taken out) every 250 ms tells Windows it's alive.
  {
    static DWORD lastPeek = 0;
    const HWND wnd = render::GameWindow();
    if (wnd && GetTickCount() - lastPeek > 250 && GetWindowThreadProcessId(wnd, nullptr) == GetCurrentThreadId() &&
        mod::Cfg()->GetBool("ui.keep_window_responsive", true)) {
      lastPeek = GetTickCount();
      MSG m;
      PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE);
    }
  }
  // 8j (user: "skip cutscene button didn't work"): during a video the game doesn't run Draw, where the pointer (and its
  // A-skips check) runs every frame - so A was never looked at. Its frame runs here too (never both: this is outside Draw).
  pointer::FrameOutsideDraw();
  if (TickBegin()) {
    CaptureEye(device, 0);
    TickEnd(mod::Cfg()->Feature("stage2.virtual_screen") ? FrameKind::Screen : FrameKind::Mono);
    static bool logged = false;
    if (!logged) LOG_I("xr", "frame presented outside Draw (video/loading): sent to the headset's virtual screen");
    logged = true;
  }
  return false;
}

void SetInDraw(bool inDraw) { g_inDraw = inDraw; }

bool TickBegin() {
  auto cfg = mod::Cfg();
  if (!cfg->Feature("stage1.xr_view") || !cfg->GetBool("vr.enabled", true) || g_state == State::Failed) return false;
  if (sim::Active()) return false;  // Simulator: no headset frames; the monitor shows the first-person view.
  if (!TryStart()) return false;
  g_hfov = cfg->GetFloat("vr.mono_hfov_deg", 100);

  bool f8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
  if (f8 && !g_f8Down) g_recenter = true;
  g_f8Down = f8;

  PollEvents();
  // Idle (headset not showing us): the background thread paces the runtime, and the game must not
  // wait for it. BUG-005 (reopened): taking g_loopMutex here blocked the game behind the idle
  // thread's throttled xrWaitFrame (7-28 fps). So: check visibility without the lock, then only
  // try the lock; if the idle thread still holds it (the moment we turn visible), skip this tick.
  if (!g_sessionRunning || !g_visible) {
    g_head.valid = false;
    g_eyesValid = false;
    return false;
  }
  std::unique_lock lock(g_loopMutex, std::try_to_lock);
  if (!lock.owns_lock()) return false;
  if (!g_frameBegun) BeginNextFrame();  // Normally already begun by the previous TickEnd.
  QueryPerformanceCounter(&g_drawStartedAt);
  return g_frameBegun;
}

// The frame's parts (see g_waitReturnedAt), logged every 10 s for headset frames drawn in the world: the game's tick,
// drawing and copying both eyes, the mod's own layers (hands, laser, watch, text), and xrEndFrame itself.
void NoteFrameSplit(FrameKind kind, const LARGE_INTEGER& endStartedAt) {
  static LARGE_INTEGER qpf{};
  static double sum[4]{}, top[4]{}, fullMax = 0;
  static unsigned n = 0, over = 0, nearly = 0;
  static DWORD since = GetTickCount();
  if (!qpf.QuadPart) QueryPerformanceFrequency(&qpf);
  if (kind != FrameKind::Screen && g_waitReturnedAt.QuadPart && g_drawStartedAt.QuadPart >= g_waitReturnedAt.QuadPart &&
      endStartedAt.QuadPart >= g_drawStartedAt.QuadPart) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    auto ms = [&](LONGLONG a, LONGLONG b) { return double(b - a) * 1000.0 / qpf.QuadPart; };
    const double full = ms(g_waitReturnedAt.QuadPart, now.QuadPart);
    const double part[4] = {ms(g_waitReturnedAt.QuadPart, g_drawStartedAt.QuadPart), ms(g_drawStartedAt.QuadPart, endStartedAt.QuadPart),
                            std::max(0.0, ms(endStartedAt.QuadPart, now.QuadPart) - g_xrEndFrameMs), g_xrEndFrameMs};
    for (int i = 0; i < 4; ++i) sum[i] += part[i], top[i] = std::max(top[i], part[i]);
    fullMax = std::max(fullMax, full), ++n;
    if (g_displayHz > 0 && full > 1000.0 / g_displayHz) ++over;
    else if (g_displayHz > 0 && full > 800.0 / g_displayHz) ++nearly;
  }
  if (GetTickCount() - since > 10000) {
    if (n)
      LOG_I("perf", "frame split (avg/max ms): game tick %.2f/%.2f, drawing+copying eyes %.2f/%.2f, mod layers %.2f/%.2f, xrEndFrame %.2f/%.2f; "
            "whole %.2f avg, %.2f max; %u of %u over the headset's frame time, %u more within 20%% of it",
            sum[0] / n, top[0], sum[1] / n, top[1], sum[2] / n, top[2], sum[3] / n, top[3], (sum[0] + sum[1] + sum[2] + sum[3]) / n, fullMax, over, n, nearly);
    for (int i = 0; i < 4; ++i) sum[i] = top[i] = 0;
    fullMax = 0, n = over = nearly = 0, since = GetTickCount();
  }
}

void CaptureEye(IDirect3DDevice9* device, int eye, bool drawPointer) {
  if (!device || !g_frameBegun || !g_frameState.shouldRender) return;
  g_staged[eye] = StageBackBuffer(device, eye);
  if (eye == 0) StageHud(device);  // 8b: the wrist's pieces of the game's HUD.
  g_stagedPass[eye] = g_pass;
  // The pointer is drawn into the read-back pixels, so those frames (menus) are finished at once, as is everything with
  // vr.overlap_eye_copy off; otherwise the read back waits for the frame's end (FinishStaged).
  if (drawPointer || !mod::Cfg()->GetBool("vr.overlap_eye_copy", true)) {
    g_drawPointerNext = drawPointer;
    g_eyeCopied[eye] = FinishEye(device, eye);
    g_drawPointerNext = false;
  } else {
    g_eyeCopied[eye] = g_staged[eye];
  }
}

// The frame's end: the staged eyes read back and uploaded, left first.
void FinishStaged() {
  for (int eye = 0; eye < 2; ++eye)
    if (g_staged[eye]) g_eyeCopied[eye] = g_dev9 && FinishEye(g_dev9, eye);
}

void TickEnd(FrameKind kind) {
  std::lock_guard lock(g_loopMutex);
  if (!g_frameBegun) return g_staged[0] = g_staged[1] = false, void();
  FinishStaged();
  LARGE_INTEGER endStartedAt;
  QueryPerformanceCounter(&endStartedAt);
  static FrameKind last = FrameKind::Mono;
  if (kind != last) {
    LOG_I("xr", "headset frames: %s", kind == FrameKind::Screen ? "virtual screen" : kind == FrameKind::Stereo ? "stereo" : "mono");
    last = kind;
  }
  if (kind == FrameKind::Screen)
    EndFrameScreen();
  else
    EndFrame(kind == FrameKind::Stereo);  // 9g: an eye missing is handled there.
  NoteFrameSplit(kind, endStartedAt);
  g_frameBegun = false;
  if (g_visible) BeginNextFrame();  // Pose for the next tick's PlayerCalcView.
}

void OnDeviceLost() { ReleaseCopyResources(); }

bool Running() { return sim::Active() || (g_sessionRunning && g_head.valid); }
const HeadPose& Head() { return sim::Active() ? sim::Head() : g_head; }
double MonoHFovDeg() { return g_hfov; }

bool StereoReady() {
  return g_sessionRunning && g_visible && g_frameBegun && g_head.valid && g_eyesValid &&
         mod::Cfg()->GetEnum("vr.render_mode", "stereo") == "stereo";
}
void SetPass(int pass) { g_pass = pass; }
int Pass() { return g_pass; }
double StereoHFovDeg() { return g_stereoHFov; }

bool PresentedOutsideDraw(unsigned withinMs) { return g_outsideDrawAt && GetTickCount() - g_outsideDrawAt < withinMs; }
bool ControllersReady() { return sim::Active() || (g_actionsReady && g_sessionRunning && g_visible); }

bool PointerOnDebugPanel(int hand, int& row, double* across) {
  double u = 0, v = 0;
  if (sim::Active() || !g_panelRows || GetTickCount() - g_lastScreenFrame > 500 || !PanelHit(g_handPoses[hand == input::kLeft ? 0 : 1].aim, u, v))
    return false;
  row = std::min(static_cast<int>(v * g_panelRows), static_cast<int>(g_panelRows) - 1);
  if (across) *across = u;
  return true;
}

bool PointerOnScreen(int hand, double& u, double& v) {
  if (sim::Active()) {  // Simulator: a screen ui.screen_distance_m straight ahead of the origin, game-window aspect.
    RECT rc;
    HWND wnd = render::GameWindow();
    if (!wnd || !GetClientRect(wnd, &rc) || rc.right <= 0 || !camera::ScreenContext()) return false;
    const double w = mod::Cfg()->GetFloat("ui.screen_width_m", 2.6), h = w * rc.bottom / rc.right;
    const double d = mod::Cfg()->GetFloat("ui.screen_distance_m", 2.5);
    const HeadPose& a = sim::Hand(hand).aim;
    return xrmath::RayHitsQuad(a.position, a.orientation, {0, 0, -d}, {0, 0, 0, 1}, w, h, u, v);
  }
  const HeadPose& aim = g_handPoses[hand == input::kLeft ? 0 : 1].aim;
  if (!aim.valid || !g_screenAnchored || GetTickCount() - g_lastScreenFrame > 500 || !g_chain[0].width) return false;
  const double w = mod::Cfg()->GetFloat("ui.screen_width_m", 2.6);
  const double h = w * g_chain[0].height / g_chain[0].width;
  const XrPosef& s = g_screenPose;
  return xrmath::RayHitsQuad(aim.position, aim.orientation, {s.position.x, s.position.y, s.position.z},
                             {s.orientation.x, s.orientation.y, s.orientation.z, s.orientation.w}, w, h, u, v);
}
void Controls(input::HandControls out[2]) {
  if (sim::Active()) return sim::Controls(out);
  const bool ok = ControllersReady();
  for (int h = 0; h < 2; ++h) out[h] = ok ? g_controls[h] : input::HandControls{};
}
// 8n (user: "when holding a gun I can hold down X to adjust the offset"): a hand holding a gun is moved by its saved
// offset (in the grip's frame) - its grip and aim together, so Sam's hand, the gun and its aim move as one. Set each
// game tick (body::HandAdjustTick); RawHand is the controller itself.
struct {
  std::atomic<bool> on{false}, swingOn{false};
  xrmath::Quat q{0, 0, 0, 1};
  xrmath::Vec3 t{0, 0, 0};
  xrmath::Vec3 swingFront{0, 0, 0};  // 9b: the gun's front in the grip's frame (after the offset), to point at the other hand.
  int swingSupport = -1;
  std::mutex m;
} g_handOff[2];
void SetHandOffset(int hand, bool on, const xrmath::Quat& q, const xrmath::Vec3& t) {
  auto& o = g_handOff[hand == input::kLeft ? 0 : 1];
  if (on) {
    std::lock_guard lock(o.m);
    o.q = q, o.t = t;
  }
  o.on = on;
}
void SetViewZoom(double z) { g_viewZoom = z < 1.0 ? 1.0 : z; }  // 9b: the EEV's zoom, shown by the headset.
void SetHandSwing(int hand, bool on, const xrmath::Vec3& front, int support) {
  auto& o = g_handOff[hand == input::kLeft ? 0 : 1];
  if (on) {
    std::lock_guard lock(o.m);
    o.swingFront = front, o.swingSupport = support;
  }
  o.swingOn = on;
}
const HandPoses& RawHand(int hand) { return sim::Active() ? sim::Hand(hand) : g_handPoses[hand == input::kLeft ? 0 : 1]; }
const HandPoses& HandWith(int hand, bool withSwing) {
  const HandPoses& raw = RawHand(hand);
  auto& o = g_handOff[hand == input::kLeft ? 0 : 1];
  const bool off = o.on, swing = withSwing && o.swingOn;
  if ((!off && !swing) || !raw.grip.valid) return raw;
  xrmath::Quat oq{0, 0, 0, 1};
  xrmath::Vec3 ot{0, 0, 0}, front{0, 0, 0};
  int support = -1;
  {
    std::lock_guard lock(o.m);
    if (off) oq = o.q, ot = o.t;
    if (swing) front = o.swingFront, support = o.swingSupport;
  }
  thread_local HandPoses out[2][2];  // [with the turn][hand]: each kind keeps its own (callers hold references).
  HandPoses& r = out[withSwing ? 1 : 0][hand == input::kLeft ? 0 : 1];
  r = raw;
  const xrmath::Vec3 d = xrmath::Rotate(raw.grip.orientation, ot);
  r.grip.position = {raw.grip.position.x + d.x, raw.grip.position.y + d.y, raw.grip.position.z + d.z};
  r.grip.orientation = xrmath::Mul(raw.grip.orientation, oq);
  // 9b (user: "the rifle feels way too stiff to move around. It doesn't effortlessly follow my hands"): the two-hand turn
  // from where both controllers are right now - the least turn taking the gun's front onto the other hand - instead of
  // one worked out at the game's last tick (a frame or more behind the hands).
  if (swing && support >= 0) {
    const HeadPose& sp = RawHand(support).grip;
    const xrmath::Vec3 a = xrmath::Rotate(r.grip.orientation, front);
    const xrmath::Vec3 b{sp.position.x - r.grip.position.x, sp.position.y - r.grip.position.y, sp.position.z - r.grip.position.z};
    const double la = xrmath::Length(a), lb = xrmath::Length(b);
    if (sp.valid && la > 0.03 && lb > 0.03) {
      const xrmath::Vec3 u = xrmath::Scale(a, 1 / la), v = xrmath::Scale(b, 1 / lb), c = xrmath::Cross(u, v);
      const double dt = xrmath::Dot(u, v);
      if (dt > -0.999) {
        const double n = std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z + (1 + dt) * (1 + dt));
        r.grip.orientation = xrmath::Mul(xrmath::Quat{c.x / n, c.y / n, c.z / n, (1 + dt) / n}, r.grip.orientation);
      }
    }
  }
  if (raw.aim.valid) {  // The aim moved with the grip: the same change in the world.
    const xrmath::Quat turn = xrmath::Mul(r.grip.orientation, xrmath::Conjugate(raw.grip.orientation));
    const xrmath::Vec3 rel = xrmath::Rotate(turn, xrmath::Sub(raw.aim.position, raw.grip.position));
    r.aim.position = {r.grip.position.x + rel.x, r.grip.position.y + rel.y, r.grip.position.z + rel.z};
    r.aim.orientation = xrmath::Mul(turn, raw.aim.orientation);
  }
  return r;
}
const HandPoses& Hand(int hand) { return HandWith(hand, true); }
const HandPoses& HandNoSwing(int hand) { return HandWith(hand, false); }
const std::string& ControllerFamily() {
  static const std::string kSimFamily = "touch";  // The simulator stands in for Touch-style controllers.
  return sim::Active() ? kSimFamily : g_family;
}

void Pulse(int hand, float strength, float seconds) {
  if (sim::Active()) {
    LOG_D("sim", "haptic pulse: %s hand, strength %.2f, %.2f s", hand == input::kLeft ? "left" : "right", strength, seconds);
    return;
  }
  if (!ControllersReady()) return;
  const float scale = static_cast<float>(mod::Cfg()->GetFloat("input.haptic_strength", 0.7));
  XrHapticVibration v{XR_TYPE_HAPTIC_VIBRATION};
  v.amplitude = std::clamp(strength * scale, 0.f, 1.f);
  v.duration = static_cast<XrDuration>(seconds * 1e9);
  v.frequency = XR_FREQUENCY_UNSPECIFIED;
  XrHapticActionInfo hi{XR_TYPE_HAPTIC_ACTION_INFO};
  hi.action = g_aHaptic;
  hi.subactionPath = g_handPath[hand == input::kLeft ? 0 : 1];
  xrApplyHapticFeedback(g_session, &hi, reinterpret_cast<XrHapticBaseHeader*>(&v));
}
double RenderAspect() { return g_aspect; }

HeadPose Eye(int eye) {
  HeadPose p;
  if (!g_eyesValid || eye < 0 || eye > 1) return g_head;
  const XrPosef& e = g_eyes[eye].pose;
  p.valid = true;
  // The render axis, tilted to the middle of the eye's vertical FOV (same as declared in EndFrame).
  p.orientation = xrmath::Mul({e.orientation.x, e.orientation.y, e.orientation.z, e.orientation.w},
                              xrmath::PitchQuat(g_tilt));
  p.position = {e.position.x, e.position.y, e.position.z};
  return p;
}

bool ConsumeRecenterRequest() {
  bool r = g_recenter;
  g_recenter = false;
  return r;
}
void RequestRecenter() { g_recenter = true; }
void SetMarkers(const std::vector<Marker>& markers) { g_markers = markers; }
void ShowKnife() { g_knifeAt = GetTickCount(); }
void SetWheel(const WheelView& view) {
  std::lock_guard<std::mutex> lock(g_actionMutex);
  g_wheel = view, g_wheelAt = GetTickCount();
}
void SetCutGuide(const CutGuideView& view) {
  std::lock_guard<std::mutex> lock(g_actionMutex);
  g_cutGuide = view, g_cutAt = GetTickCount();
}
void SetFloatingScreen(bool floating) {
  if (floating != g_floating) g_screenAnchored = false;  // Placed anew at the switch.
  g_floating = floating;
}
void SetHandOverride(int hand, const xrmath::Vec3& xrPos) {
  if (hand < 0 || hand > 1) return;
  g_handOverride[hand] = {GetTickCount(), xrPos};
}
void SetComfortOverlay(float vignette, float fade) {
  g_vignette = std::clamp(vignette, 0.f, 1.f);
  g_fade = std::clamp(fade, 0.f, 1.f);
}

}  // namespace scctvr::xr
