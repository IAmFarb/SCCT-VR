// "Until" timers on GetTickCount (milliseconds since Windows started, wrapping every 49.7 days).
// A timer is a DWORD deadline; 0 means never set. The comparison is wrap-safe, and a timer that was never set is
// never running - the old check, (int32_t)(until - now) > 0, read 0 as running whenever Windows had been up for more
// than 24.8 days (user, 2026-12-07: every game button held at once - fire and crouch stopped working).
#pragma once

#include <windows.h>

#include <cstdint>

namespace scctvr::ticks {

// True while `until` is still ahead of `now`.
inline bool Before(DWORD until, DWORD now) { return until != 0 && static_cast<int32_t>(until - now) > 0; }
inline bool Before(DWORD until) { return Before(until, GetTickCount()); }

// A deadline `ms` from now (never 0, so it reads as set).
inline DWORD In(DWORD ms) {
  const DWORD t = GetTickCount() + ms;
  return t ? t : 1;
}

}  // namespace scctvr::ticks
