#pragma once
#include <windows.h>

#include <memory>
#include <string>

#include "core/config.h"

struct IDirect3D9;

// Mod lifecycle. DllMain only records the module; real start-up happens on the game's
// first Direct3DCreate9 call, outside the loader lock.
namespace scctvr::mod {

void OnProcessAttach(HMODULE self);
void OnProcessDetach();

// Idempotent. Opens the log, loads config, checks the exe, decides active vs. flat.
void EnsureInit();

// True when the mod is doing anything beyond forwarding d3d9 (not safe mode, known exe, enabled).
bool Active();

// Current config snapshot; replaced atomically by hot reload.
std::shared_ptr<const config::Config> Cfg();
// 8p: goes up by one each time a new set of settings is published (a reload or a save) - for caches of settings.
unsigned CfgGeneration();

// <game>\System\SCCTVR — config, log and flag files.
const std::wstring& DataDir();

void OnDirect3DCreated(IDirect3D9* d3d);

// Smoke-line inputs, reported by subsystems as they come up.
void ReportFirstPresent(unsigned width, unsigned height);
void ReportOpenXR(const std::string& summary);

}  // namespace scctvr::mod

namespace scctvr::proxy {
bool ResolveRealD3D9();
void ReleaseRealD3D9();
}  // namespace scctvr::proxy
