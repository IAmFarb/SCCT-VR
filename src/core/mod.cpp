#include "core/mod.h"

#include <atomic>
#include <mutex>
#include <thread>

#include "core/exe_check.h"
#include "debug/debug_menu.h"
#include "diagnostics/crash.h"
#include "diagnostics/log.h"

namespace scctvr::render {
void InstallD3D9Hooks(IDirect3D9* d3d);
}
namespace scctvr::xr {
void StartProbe();
}
namespace scctvr::recon {
void Start();
}

namespace scctvr::mod {
namespace {

constexpr const char* kVersion = "0.2.0-stage0";

HMODULE g_self = nullptr;
std::wstring g_systemDir;  // Folder holding our d3d9.dll (the game's System folder).
std::wstring g_dataDir;
std::once_flag g_initOnce;
std::atomic<bool> g_active{false};

std::mutex g_cfgMutex;
std::shared_ptr<const config::Config> g_cfg = std::make_shared<config::Config>();
std::atomic<unsigned> g_cfgGeneration{1};  // 8p.

// Hot reload.
std::atomic<bool> g_stop{false};
std::thread g_watcher;

// Smoke line: one summary per launch once the first frame and the OpenXR probe have reported.
std::mutex g_smokeMutex;
bool g_haveFrame = false, g_haveXr = false, g_smokeDone = false;
std::string g_frameInfo, g_xrInfo;

std::string Narrow(const std::wstring& w) {
  if (w.empty()) return {};
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
  std::string s(n - 1, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
  return s;
}

bool FileExists(const std::wstring& path) { return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES; }

FILETIME WriteTime(const std::wstring& path) {
  WIN32_FILE_ATTRIBUTE_DATA d{};
  GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &d);
  return d.ftLastWriteTime;
}

void LogWarnings(const config::Config& cfg) {
  for (const auto& w : cfg.warnings) LOG_W("config", "%s", w.c_str());
}

void Publish(std::shared_ptr<const config::Config> cfg) {
  log::SetLevel(log::ParseLevel(cfg->GetEnum("diag.log_level"), log::Level::Info));
  std::lock_guard lock(g_cfgMutex);
  g_cfg = std::move(cfg);
  ++g_cfgGeneration;
}

void MaybeLogSmoke() {
  std::lock_guard lock(g_smokeMutex);
  if (g_smokeDone || !g_haveFrame || !g_haveXr) return;
  g_smokeDone = true;
  auto cfg = Cfg();
  size_t on = 0;
  for (const auto& [name, enabled] : cfg->features) on += enabled;
  LOG_I("smoke", "SMOKE stage0 | mod=%s | exe=known | flags=%u/%u on | %s | %s", kVersion,
        static_cast<unsigned>(on), static_cast<unsigned>(cfg->features.size()), g_frameInfo.c_str(),
        g_xrInfo.c_str());
}

void WatchConfig() {
  const std::wstring userPath = g_dataDir + L"\\user.json";
  const std::wstring defaultsPath = g_dataDir + L"\\defaults.json";
  FILETIME lastUser = WriteTime(userPath), lastDefaults = WriteTime(defaultsPath);
  while (!g_stop) {
    Sleep(250);  // 8h: the desktop hand tool's sliders show in the game within a quarter second.
    FILETIME u = WriteTime(userPath), d = WriteTime(defaultsPath);
    if (CompareFileTime(&u, &lastUser) == 0 && CompareFileTime(&d, &lastDefaults) == 0) continue;
    lastUser = u;
    lastDefaults = d;
    Sleep(100);  // Let the editor finish writing.
    auto next = std::make_shared<config::Config>();
    std::string err;
    if (!config::LoadFromDir(g_dataDir, *next, err)) {
      LOG_W("config", "hot reload failed (%s); keeping the previous settings", err.c_str());
      continue;
    }
    LogWarnings(*next);
    // A half-saved or mistyped user.json must not throw away the player's settings mid-game.
    if (next->userFileBroken) {
      LOG_W("config", "hot reload skipped: keeping your previous settings until user.json is fixed");
      continue;
    }
    auto changes = config::Diff(*Cfg(), *next);
    LOG_I("config", "hot reload: %u change(s)", static_cast<unsigned>(changes.size()));
    for (const auto& c : changes) LOG_I("config", "  %s", c.c_str());
    // Settings that need a restart are only read at start-up (core.enabled, safe mode, features
    // that install hooks). Say so instead of silently ignoring the edit.
    for (const auto& c : changes)
      if (c.rfind("core.", 0) == 0 || c.rfind("feature ", 0) == 0)
        LOG_W("config", "  '%s' takes effect next launch", c.c_str());
    Publish(std::move(next));
  }
}

void Init() {
  log::Open(g_dataDir);
  wchar_t exePath[MAX_PATH] = {};
  GetModuleFileNameW(nullptr, exePath, MAX_PATH);
  LOG_I("core", "SCCT-VR %s loaded into %s (pid %lu)", kVersion, Narrow(exePath).c_str(), GetCurrentProcessId());
  LOG_I("core", "log: %s", Narrow(log::Path()).c_str());

  // Config first: it decides everything else. A broken schema means stay flat.
  auto cfg = std::make_shared<config::Config>();
  std::string err;
  if (!config::LoadFromDir(g_dataDir, *cfg, err)) {
    LOG_E("config", "can't load settings (%s); running flat", err.c_str());
    return;
  }
  LogWarnings(*cfg);
  Publish(cfg);
  LOG_I("config", "loaded %u settings, %u feature flags, profile '%s'", static_cast<unsigned>(cfg->settings.size()),
        static_cast<unsigned>(cfg->features.size()), cfg->profile.c_str());

  // Safe mode: the flag file needs no editing skills — create it, and the game runs flat.
  if (FileExists(g_dataDir + L"\\SAFE_MODE") || cfg->GetBool("core.safe_mode")) {
    LOG_W("core", "SAFE MODE (SAFE_MODE file or core.safe_mode): forwarding d3d9 only, game runs flat");
    return;
  }
  if (!cfg->GetBool("core.enabled", true)) {
    LOG_W("core", "core.enabled is off: forwarding d3d9 only, game runs flat");
    return;
  }
  if (cfg->GetBool("core.exe_hash_check", true)) {
    std::string sha = exe_check::Sha256File(exePath);
    if (sha != exe_check::kKnownSha256) {
      LOG_E("core", "unknown game exe (sha256 %s, expected %s): hooks would be wrong, running flat",
            sha.empty() ? "unreadable" : sha.c_str(), exe_check::kKnownSha256);
      return;
    }
    LOG_I("core", "game exe matches v1.05 Ubisoft Connect (sha256 %.12s...)", sha.c_str());
  } else {
    LOG_W("core", "exe hash check disabled by config");
  }

  g_active = true;
  crash::Install();
  for (const auto& [name, on] : cfg->features) LOG_D("config", "feature %s = %s", name.c_str(), on ? "on" : "off");
  if (cfg->GetBool("core.hot_reload", true)) g_watcher = std::thread(WatchConfig);
  if (cfg->Feature("stage0.openxr_probe"))
    xr::StartProbe();
  else
    ReportOpenXR("openxr=probe off");
}

}  // namespace

void OnProcessAttach(HMODULE self) {
  g_self = self;
  wchar_t path[MAX_PATH] = {};
  GetModuleFileNameW(self, path, MAX_PATH);
  g_systemDir = path;
  g_systemDir.resize(g_systemDir.find_last_of(L"\\/"));
  g_dataDir = g_systemDir + L"\\SCCTVR";
}

void OnProcessDetach() {
  g_stop = true;
  if (g_watcher.joinable()) g_watcher.detach();  // Never join inside DllMain.
  if (g_active) debugmenu::SyncFrameRateCap();  // 8h: after the widescreen fix's last ini write, for the next launch.
  LOG_I("core", "process exiting");
  log::Close();
}

void EnsureInit() { std::call_once(g_initOnce, Init); }

bool Active() { return g_active; }

std::shared_ptr<const config::Config> Cfg() {
  std::lock_guard lock(g_cfgMutex);
  return g_cfg;
}
unsigned CfgGeneration() { return g_cfgGeneration.load(); }

const std::wstring& DataDir() { return g_dataDir; }

void OnDirect3DCreated(IDirect3D9* d3d) {
  if (Active() && Cfg()->Feature("stage0.device_hooks")) render::InstallD3D9Hooks(d3d);
}

void ReportFirstPresent(unsigned width, unsigned height) {
  {
    std::lock_guard lock(g_smokeMutex);
    g_haveFrame = true;
    g_frameInfo = "first frame " + std::to_string(width) + "x" + std::to_string(height);
  }
  MaybeLogSmoke();
  // The engine's object tables are complete once it's drawing.
  if (Active() && (Cfg()->Feature("stage1.reflection_recon") || Cfg()->Feature("stage1.camera_hook"))) recon::Start();
}

void ReportOpenXR(const std::string& summary) {
  {
    std::lock_guard lock(g_smokeMutex);
    g_haveXr = true;
    g_xrInfo = summary;
  }
  MaybeLogSmoke();
}

}  // namespace scctvr::mod
