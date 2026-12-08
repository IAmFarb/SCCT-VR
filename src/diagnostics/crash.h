#pragma once

// Crash reporter and freeze watchdog: both write into SCCTVR.log.
namespace scctvr::crash {

void Install();

// Called by the game thread each frame (UGameEngine::Draw, and Presents outside it). If it stops for 4 s, the
// watchdog logs where that thread is (its instruction pointer and the calls on its stack, as module+offset), again
// at 15 s, and how long it was gone once it's back - so a freeze ("not responding") leaves its place in the log.
void Heartbeat();

}  // namespace scctvr::crash
