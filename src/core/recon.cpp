// Stage 1a recon: read-only. Finds the engine's object and name tables, then logs everything
// the camera work needs: the camera classes and functions with their parameters, raw memory of
// the UFunctions, and the live camera/controller/pawn instances once a level is loaded.
// Changes nothing in the game. Feature flag: stage1.reflection_recon.
#include <windows.h>

#include <atomic>
#include <string>
#include <thread>

#include "core/mod.h"
#include "core/ue_reflect.h"
#include "diagnostics/log.h"

namespace scctvr::camera {
bool Install();
}
namespace scctvr::stereo {
bool Install();
}

namespace scctvr::recon {
namespace {

std::atomic<bool> g_started{false};

const char* kFunctions[] = {"PlayerCalcView", "CalcView", "UpdateView", "UpdateRotation", "FollowingCalcView",
                            "FollowingRotation", "PlayerTick", "Shake", "Tilt", "Hit", "SetMode"};
const char* kClasses[] = {"EPlayerCam", "EPlayerController", "ESam", "PlayerController", "Object"};

void LogMembers(uintptr_t owner, const char* label) {
  // Parameters and locals are objects whose Outer is the function; their class names the type.
  std::string list;
  int count = 0;
  const int n = ue::ObjectCount();
  for (int i = 0; i < n; ++i) {
    uintptr_t o = ue::ObjectAt(i);
    if (!o || ue::ObjOuter(o) != owner) continue;
    if (count++) list += ", ";
    list += ue::ObjName(o) + ":" + ue::ObjName(ue::ObjClass(o));
  }
  LOG_I("recon", "  %s members (%d): %s", label, count, list.c_str());
}

void DumpFunctions() {
  const int n = ue::ObjectCount();
  for (const char* fname : kFunctions) {
    for (int i = 0; i < n; ++i) {
      uintptr_t o = ue::ObjectAt(i);
      if (!o || ue::ObjName(o) != fname || ue::ObjName(ue::ObjClass(o)) != "Function") continue;
      LOG_I("recon", "function %s @0x%08X%s", ue::ObjPath(o).c_str(), static_cast<unsigned>(o),
            ue::HexDump(o, 0xA0).c_str());
      LogMembers(o, "  params/locals");
    }
  }
}

void DumpClasses() {
  for (const char* cname : kClasses) {
    uintptr_t cls = ue::FindObject(cname, "Class");
    if (!cls) {
      LOG_W("recon", "class %s not found", cname);
      continue;
    }
    uintptr_t vtbl = ue::Read<uintptr_t>(cls);
    LOG_I("recon", "class %s @0x%08X vtable 0x%08X%s", ue::ObjPath(cls).c_str(), static_cast<unsigned>(cls),
          static_cast<unsigned>(vtbl), ue::HexDump(cls, 0xC0).c_str());
  }
}

void DumpInstance(uintptr_t obj, size_t bytes) {
  uintptr_t vtbl = ue::Read<uintptr_t>(obj);
  LOG_I("recon", "instance %s (%s) @0x%08X vtable 0x%08X%s", ue::ObjPath(obj).c_str(),
        ue::ObjName(ue::ObjClass(obj)).c_str(), static_cast<unsigned>(obj), static_cast<unsigned>(vtbl),
        ue::HexDump(obj, bytes).c_str());
  LOG_I("recon", "  vtable slots 0-15:%s", ue::HexDump(vtbl, 64).c_str());
}

void Run() {
  // Wait for the engine to finish booting; retry discovery quietly.
  int attempts = 0;
  while (!ue::Discover()) {
    if (++attempts == 1 || attempts % 15 == 0) LOG_D("recon", "engine tables not found yet (attempt %d)", attempts);
    if (attempts > 150) {
      LOG_E("recon", "gave up finding GNames/GObjObjects after %d attempts", attempts);
      return;
    }
    Sleep(2000);
  }
  LOG_I("recon", "engine tables: %d names, %d object slots", ue::NameCount(), ue::ObjectCount());
  // The Draw hook drives the headset frame loop in mono and stereo alike (BUG-007), so it's
  // installed whenever the camera is; stage2.stereo only decides whether it draws twice.
  if (mod::Cfg()->Feature("stage1.camera_hook") && camera::Install()) stereo::Install();
  if (mod::Cfg()->Feature("stage2.recon")) {
    // The engine object drives each frame (Tick -> Draw). Its vtable plus the call chains logged
    // at PlayerCalcView/Present identify the per-frame draw function (Stage 2 H1).
    for (const char* cls : {"GameEngine", "Engine", "Viewport", "WindowsViewport", "Client", "WindowsClient"}) {
      uintptr_t c = ue::FindObject(cls, "Class");
      for (uintptr_t inst : ue::FindInstancesOf(c, 2)) {
        uintptr_t vt = ue::Read<uintptr_t>(inst);
        LOG_I("recon", "engine object %s (%s) @0x%08X vtable 0x%08X, slots 0-63:%s", ue::ObjPath(inst).c_str(), cls,
              static_cast<unsigned>(inst), static_cast<unsigned>(vt), ue::HexDump(vt, 256).c_str());
      }
    }
  }
  if (!mod::Cfg()->Feature("stage1.reflection_recon")) return;
  DumpClasses();
  DumpFunctions();

  // Then watch levels come and go. Each actor is dumped when it first appears: Sam spawns
  // after the camera, so they're tracked separately.
  struct Watched {
    const char* name;
    size_t bytes;
    uintptr_t cls = 0, last = 0;
  } watched[] = {{"EPlayerCam", 0x400}, {"EPlayerController", 0x600}, {"ESam", 0x600}};
  for (auto& w : watched) w.cls = ue::FindObject(w.name, "Class");
  LOG_I("recon", "watching for EPlayerCam / EPlayerController / ESam instances...");
  for (;;) {
    Sleep(2000);
    for (auto& w : watched) {
      auto found = ue::FindInstancesOf(w.cls, 1);
      uintptr_t obj = found.empty() ? 0 : found.front();
      if (obj == w.last) continue;
      w.last = obj;
      if (!obj) {
        LOG_I("recon", "%s instance gone (level unloaded)", w.name);
        continue;
      }
      LOG_I("recon", "new %s instance (%d object slots)", w.name, ue::ObjectCount());
      DumpInstance(obj, w.bytes);
    }
  }
}

}  // namespace

void Start() {
  if (g_started.exchange(true)) return;
  std::thread(Run).detach();
}

}  // namespace scctvr::recon
