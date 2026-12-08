#include <windows.h>

#include "core/mod.h"

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID) {
  switch (reason) {
    case DLL_PROCESS_ATTACH:
      DisableThreadLibraryCalls(self);
      if (!scctvr::proxy::ResolveRealD3D9()) return FALSE;  // Without the real d3d9 the game can't run.
      scctvr::mod::OnProcessAttach(self);
      break;
    case DLL_PROCESS_DETACH:
      scctvr::mod::OnProcessDetach();
      scctvr::proxy::ReleaseRealD3D9();
      break;
  }
  return TRUE;
}
