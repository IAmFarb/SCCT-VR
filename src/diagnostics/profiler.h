#pragma once

// 2026-12-08 (user: "rewrite anything that could allow more framerates"): a sampling profiler of the game thread.
// About once a millisecond a helper thread stops the game thread for a few microseconds, notes where it is (its
// instruction pointer and the calls on its stack) and what the frame was doing (the phase below), and lets it go.
// Every 10 s the totals are logged (perf): the share of time in each phase and module, and the game's and the mod's
// busiest functions - so the next change aims at what actually costs the frame. Setting: diag.profile.
namespace scctvr::profiler {

enum Phase : int {
  kTick = 0,     // The game's own tick (AI, physics, scripts) - everything outside UGameEngine::Draw.
  kMod,          // The mod's work inside Draw (input, poses, eye copies, headset layers).
  kLeftEye,      // The game drawing the left eye.
  kRightEye,     // The game drawing the right eye.
  kOneView,      // One pass only (menus, cinematics, mono).
  kHeadsetWait,  // xrWaitFrame: waiting for the headset's next frame.
  kPhases
};

// From the game thread every frame: the first call picks the thread to sample and starts the sampler (if diag.profile).
void OnGameThread();
// The game thread's current phase; returns the one it replaces (to put back).
int SetPhase(int phase);

struct PhaseScope {
  int was;
  explicit PhaseScope(int phase) : was(SetPhase(phase)) {}
  ~PhaseScope() { SetPhase(was); }
};

}  // namespace scctvr::profiler
