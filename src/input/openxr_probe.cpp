// Stage 0 OpenXR probe (H2): can this 32-bit process reach the active OpenXR runtime in-process?
// Talks to the runtime directly through the loader-runtime negotiation interface, so no OpenXR
// loader DLL is needed yet. Creates an instance, looks for an HMD, logs, and destroys it.
// Runs on its own thread: the runtime may take seconds to start and the game must not wait.
#include <windows.h>

#include <cstdint>
#include <string>
#include <thread>

#include "core/json.h"
#include "core/mod.h"
#include "diagnostics/log.h"

namespace scctvr::xr {
namespace {

// --- The handful of OpenXR 1.0 declarations the probe needs (from openxr.h / openxr_loader_negotiation.h).
// Handles and atoms are 64-bit even in a 32-bit process. XRAPI_CALL is __stdcall on Windows.
using XrResult = int32_t;
using XrVersion = uint64_t;
using XrInstance = uint64_t;
using XrSystemId = uint64_t;
using XrBool32 = uint32_t;
using PFN_xrVoidFunction = void(__stdcall*)();
using PFN_xrGetInstanceProcAddr = XrResult(__stdcall*)(XrInstance, const char*, PFN_xrVoidFunction*);

constexpr XrVersion MakeVersion(uint64_t major, uint64_t minor, uint64_t patch) {
  return (major << 48) | (minor << 32) | patch;
}

enum : int32_t {
  XR_TYPE_EXTENSION_PROPERTIES = 2,
  XR_TYPE_INSTANCE_CREATE_INFO = 3,
  XR_TYPE_SYSTEM_GET_INFO = 4,
  XR_TYPE_SYSTEM_PROPERTIES = 5,
  XR_TYPE_INSTANCE_PROPERTIES = 32,
  XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY = 1,
  XR_LOADER_INTERFACE_STRUCT_LOADER_INFO = 1,
  XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST = 3,
};

struct XrNegotiateLoaderInfo {
  int32_t structType;
  uint32_t structVersion;
  size_t structSize;
  uint32_t minInterfaceVersion, maxInterfaceVersion;
  XrVersion minApiVersion, maxApiVersion;
};
struct XrNegotiateRuntimeRequest {
  int32_t structType;
  uint32_t structVersion;
  size_t structSize;
  uint32_t runtimeInterfaceVersion;
  XrVersion runtimeApiVersion;
  PFN_xrGetInstanceProcAddr getInstanceProcAddr;
};
using PFN_Negotiate = XrResult(__stdcall*)(const XrNegotiateLoaderInfo*, XrNegotiateRuntimeRequest*);

struct XrApplicationInfo {
  char applicationName[128];
  uint32_t applicationVersion;
  char engineName[128];
  uint32_t engineVersion;
  XrVersion apiVersion;
};
struct XrInstanceCreateInfo {
  int32_t type;
  const void* next;
  uint64_t createFlags;
  XrApplicationInfo applicationInfo;
  uint32_t enabledApiLayerCount;
  const char* const* enabledApiLayerNames;
  uint32_t enabledExtensionCount;
  const char* const* enabledExtensionNames;
};
struct XrInstanceProperties {
  int32_t type;
  void* next;
  XrVersion runtimeVersion;
  char runtimeName[128];
};
struct XrExtensionProperties {
  int32_t type;
  void* next;
  char extensionName[128];
  uint32_t extensionVersion;
};
struct XrSystemGetInfo {
  int32_t type;
  const void* next;
  int32_t formFactor;
};
struct XrSystemProperties {
  int32_t type;
  void* next;
  XrSystemId systemId;
  uint32_t vendorId;
  char systemName[256];
  uint32_t maxSwapchainImageHeight, maxSwapchainImageWidth, maxLayerCount;
  XrBool32 orientationTracking, positionTracking;
};

using PFN_EnumExt = XrResult(__stdcall*)(const char*, uint32_t, uint32_t*, XrExtensionProperties*);
using PFN_CreateInstance = XrResult(__stdcall*)(const XrInstanceCreateInfo*, XrInstance*);
using PFN_DestroyInstance = XrResult(__stdcall*)(XrInstance);
using PFN_GetInstanceProperties = XrResult(__stdcall*)(XrInstance, XrInstanceProperties*);
using PFN_GetSystem = XrResult(__stdcall*)(XrInstance, const XrSystemGetInfo*, XrSystemId*);
using PFN_GetSystemProperties = XrResult(__stdcall*)(XrInstance, XrSystemId, XrSystemProperties*);

// Names for the XrResult codes the probe can plausibly hit (from openxr.h).
std::string ResultName(XrResult r) {
  switch (r) {
    case -1: return "XR_ERROR_VALIDATION_FAILURE";
    case -2: return "XR_ERROR_RUNTIME_FAILURE";
    case -3: return "XR_ERROR_OUT_OF_MEMORY";
    case -4: return "XR_ERROR_API_VERSION_UNSUPPORTED";
    case -6: return "XR_ERROR_INITIALIZATION_FAILED";
    case -7: return "XR_ERROR_FUNCTION_UNSUPPORTED";
    case -9: return "XR_ERROR_EXTENSION_NOT_PRESENT";
    case -13: return "XR_ERROR_INSTANCE_LOST";
    case -50: return "XR_ERROR_FORM_FACTOR_UNSUPPORTED";
    case -51: return "XR_ERROR_FORM_FACTOR_UNAVAILABLE";
    case -52: return "XR_ERROR_API_LAYER_NOT_PRESENT";
    default: return "XrResult " + std::to_string(r);
  }
}

std::wstring Widen(const std::string& s) {
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
  std::wstring w(n > 0 ? n - 1 : 0, L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
  return w;
}
std::string Narrow(const std::wstring& w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
  std::string s(n > 0 ? n - 1 : 0, '\0');
  if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
  return s;
}

std::wstring ReadActiveRuntime(REGSAM view) {
  wchar_t buf[1024];
  DWORD size = sizeof(buf);
  if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Khronos\\OpenXR\\1", L"ActiveRuntime",
                   RRF_RT_REG_SZ | (view == KEY_WOW64_64KEY ? RRF_SUBKEY_WOW6464KEY : RRF_SUBKEY_WOW6432KEY),
                   nullptr, buf, &size) != ERROR_SUCCESS)
    return L"";
  return buf;
}

std::string Probe() {
  // Which runtime would an OpenXR loader pick for us? XR_RUNTIME_JSON overrides the registry.
  std::wstring manifest;
  wchar_t env[1024];
  if (GetEnvironmentVariableW(L"XR_RUNTIME_JSON", env, 1024) > 0) {
    manifest = env;
    LOG_I("openxr", "XR_RUNTIME_JSON override: %s", Narrow(manifest).c_str());
  } else {
    manifest = ReadActiveRuntime(KEY_WOW64_32KEY);
  }
  LOG_I("openxr", "active runtime (32-bit view): %s", manifest.empty() ? "<none>" : Narrow(manifest).c_str());
  LOG_I("openxr", "active runtime (64-bit view): %s", Narrow(ReadActiveRuntime(KEY_WOW64_64KEY)).c_str());
  if (manifest.empty()) return "openxr=no 32-bit runtime registered";

  const bool isSteamVR = manifest.find(L"SteamVR") != std::wstring::npos;
  if (!isSteamVR)
    LOG_W("openxr", "the active runtime is not SteamVR; the target setup is Steam Link -> SteamVR (Q-005)");

  json::Value doc;
  std::string err;
  if (!json::ParseFile(manifest, doc, err)) return "openxr=manifest unreadable (" + err + ")";
  const json::Value* runtime = doc.Find("runtime");
  const json::Value* lib = runtime ? runtime->Find("library_path") : nullptr;
  if (!lib || lib->type != json::Value::Type::String) return "openxr=manifest has no library_path";
  std::wstring libPath = Widen(lib->s);
  if (libPath.size() < 2 || libPath[1] != L':') libPath = manifest.substr(0, manifest.find_last_of(L"\\/") + 1) + libPath;
  LOG_I("openxr", "runtime library: %s", Narrow(libPath).c_str());

  HMODULE rt = LoadLibraryExW(libPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
  if (!rt) return "openxr=runtime DLL failed to load (error " + std::to_string(GetLastError()) + ")";
  auto negotiate = reinterpret_cast<PFN_Negotiate>(GetProcAddress(rt, "xrNegotiateLoaderRuntimeInterface"));
  if (!negotiate) return "openxr=runtime has no negotiation entry point";

  XrNegotiateLoaderInfo info{XR_LOADER_INTERFACE_STRUCT_LOADER_INFO, 1, sizeof(info), 1, 1,
                             MakeVersion(1, 0, 0), MakeVersion(1, 0x3ff, 0xfff)};
  XrNegotiateRuntimeRequest req{XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST, 1, sizeof(req), 0, 0, nullptr};
  XrResult r = negotiate(&info, &req);
  if (r < 0 || !req.getInstanceProcAddr) return "openxr=negotiation failed (" + std::to_string(r) + ")";
  auto gipa = req.getInstanceProcAddr;
  auto get = [&](XrInstance inst, const char* name) {
    PFN_xrVoidFunction fn = nullptr;
    gipa(inst, name, &fn);
    return fn;
  };

  auto enumExt = reinterpret_cast<PFN_EnumExt>(get(0, "xrEnumerateInstanceExtensionProperties"));
  auto createInstance = reinterpret_cast<PFN_CreateInstance>(get(0, "xrCreateInstance"));
  if (!enumExt || !createInstance) return "openxr=runtime missing core functions";

  uint32_t count = 0;
  enumExt(nullptr, 0, &count, nullptr);
  std::string graphics;
  if (count > 0 && count < 512) {
    auto* props = new XrExtensionProperties[count];
    for (uint32_t i = 0; i < count; ++i) props[i] = {XR_TYPE_EXTENSION_PROPERTIES, nullptr, {}, 0};
    if (enumExt(nullptr, count, &count, props) >= 0) {
      for (uint32_t i = 0; i < count; ++i) {
        LOG_D("openxr", "extension %s v%u", props[i].extensionName, props[i].extensionVersion);
        std::string name = props[i].extensionName;
        if (name == "XR_KHR_D3D11_enable" || name == "XR_KHR_D3D12_enable" || name == "XR_KHR_vulkan_enable2")
          graphics += (graphics.empty() ? "" : ",") + name.substr(7, name.find("_enable") - 7);
      }
    }
    delete[] props;
  }
  LOG_I("openxr", "%u extensions; graphics bindings: %s", count, graphics.empty() ? "<none>" : graphics.c_str());

  XrInstanceCreateInfo ci{};
  ci.type = XR_TYPE_INSTANCE_CREATE_INFO;
  strcpy_s(ci.applicationInfo.applicationName, "SCCT-VR probe");
  strcpy_s(ci.applicationInfo.engineName, "Unreal Engine 2");
  ci.applicationInfo.apiVersion = MakeVersion(1, 0, 0);
  XrInstance instance = 0;
  r = createInstance(&ci, &instance);
  if (r < 0) {
    // SteamVR returns RUNTIME_FAILURE when the headset isn't connected; its own log
    // (Steam\logs\vrserver.txt) says why. Point there rather than guessing.
    LOG_W("openxr", "xrCreateInstance -> %s; see Steam\\logs\\vrserver.txt for the runtime's reason "
          "(often: headset not connected)", ResultName(r).c_str());
    return "openxr=xrCreateInstance failed (" + ResultName(r) + ")";
  }

  std::string summary;
  XrInstanceProperties ip{XR_TYPE_INSTANCE_PROPERTIES, nullptr, 0, {}};
  if (auto f = reinterpret_cast<PFN_GetInstanceProperties>(get(instance, "xrGetInstanceProperties")); f && f(instance, &ip) >= 0) {
    LOG_I("openxr", "instance OK: runtime '%s' %u.%u.%u", ip.runtimeName, static_cast<unsigned>(ip.runtimeVersion >> 48),
          static_cast<unsigned>((ip.runtimeVersion >> 32) & 0xffff), static_cast<unsigned>(ip.runtimeVersion & 0xffffffff));
    summary = std::string("openxr=") + ip.runtimeName + " (32-bit in-process OK)";
  } else {
    summary = "openxr=instance OK (32-bit in-process)";
  }

  XrSystemGetInfo sgi{XR_TYPE_SYSTEM_GET_INFO, nullptr, XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
  XrSystemId system = 0;
  auto getSystem = reinterpret_cast<PFN_GetSystem>(get(instance, "xrGetSystem"));
  r = getSystem ? getSystem(instance, &sgi, &system) : -1;
  if (r >= 0) {
    XrSystemProperties sp{};
    sp.type = XR_TYPE_SYSTEM_PROPERTIES;
    if (auto f = reinterpret_cast<PFN_GetSystemProperties>(get(instance, "xrGetSystemProperties")); f && f(instance, system, &sp) >= 0) {
      LOG_I("openxr", "headset: '%s' vendor=0x%X max swapchain %ux%u tracking rot=%u pos=%u", sp.systemName, sp.vendorId,
            sp.maxSwapchainImageWidth, sp.maxSwapchainImageHeight, sp.orientationTracking, sp.positionTracking);
      summary += std::string(", headset '") + sp.systemName + "'";
    }
  } else {
    LOG_W("openxr", "xrGetSystem(HMD) -> %s: headset not connected or not streaming yet", ResultName(r).c_str());
    summary += ", no headset";
  }

  if (auto destroy = reinterpret_cast<PFN_DestroyInstance>(get(instance, "xrDestroyInstance"))) destroy(instance);
  LOG_I("openxr", "probe instance destroyed");
  return summary;
}

}  // namespace

void StartProbe() {
  std::thread([] {
    std::string summary = Probe();
    LOG_I("openxr", "probe result: %s", summary.c_str());
    mod::ReportOpenXR(summary);
  }).detach();
}

}  // namespace scctvr::xr
