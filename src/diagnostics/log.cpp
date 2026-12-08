#include "diagnostics/log.h"

#include <windows.h>
#include <shlobj.h>

#include <share.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>

namespace scctvr::log {
namespace {

std::mutex g_mutex;
FILE* g_file = nullptr;
Level g_level = Level::Info;
std::wstring g_path;

const char* LevelName(Level level) {
  switch (level) {
    case Level::Error: return "ERROR";
    case Level::Warn:  return "WARN ";
    case Level::Info:  return "INFO ";
    case Level::Debug: return "DEBUG";
    default:           return "TRACE";
  }
}

bool TryOpen(const std::wstring& dir) {
  CreateDirectoryW(dir.c_str(), nullptr);
  const std::wstring path = dir + L"\\SCCTVR.log";
  const std::wstring prev = dir + L"\\SCCTVR.prev.log";
  // 8h (a crash's log was gone two launches later): a launch that ended in a crash is also kept as SCCTVR.crash.log.
  if (FILE* old = _wfsopen(path.c_str(), L"rb", _SH_DENYNO)) {
    bool crashed = false;
    static char buf[1 << 16];
    for (size_t n; !crashed && (n = fread(buf, 1, sizeof buf - 1, old)) > 0;) buf[n] = 0, crashed = strstr(buf, "UNHANDLED EXCEPTION") != nullptr;
    fclose(old);
    if (crashed) CopyFileW(path.c_str(), (dir + L"\\SCCTVR.crash.log").c_str(), FALSE);
  }
  MoveFileExW(path.c_str(), prev.c_str(), MOVEFILE_REPLACE_EXISTING);
  // Deny other writers but allow readers, so the log can be read while the game runs (BUG-001).
  FILE* f = _wfsopen(path.c_str(), L"wb", _SH_DENYWR);
  if (!f) return false;
  g_file = f;
  g_path = path;
  return true;
}

}  // namespace

bool Open(const std::wstring& dir) {
  std::lock_guard lock(g_mutex);
  if (g_file) return true;
  if (TryOpen(dir)) return true;
  wchar_t* local = nullptr;
  if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
    std::wstring fallback = std::wstring(local) + L"\\SCCT-VR";
    CoTaskMemFree(local);
    return TryOpen(fallback);
  }
  return false;
}

void Close() {
  std::lock_guard lock(g_mutex);
  if (g_file) fclose(g_file);
  g_file = nullptr;
}

void SetLevel(Level level) { g_level = level; }

Level ParseLevel(const std::string& name, Level fallback) {
  if (name == "error") return Level::Error;
  if (name == "warn") return Level::Warn;
  if (name == "info") return Level::Info;
  if (name == "debug") return Level::Debug;
  if (name == "trace") return Level::Trace;
  return fallback;
}

std::wstring Path() { return g_path; }

void Write(Level level, const char* tag, const char* fmt, ...) {
  if (level > g_level) return;
  char msg[2048];
  va_list args;
  va_start(args, fmt);
  vsnprintf(msg, sizeof(msg), fmt, args);
  va_end(args);

  SYSTEMTIME t;
  GetLocalTime(&t);
  std::lock_guard lock(g_mutex);
  if (!g_file) return;
  fprintf(g_file, "%02u:%02u:%02u.%03u [%s] [%-6s] [t%05lu] %s\r\n", t.wHour, t.wMinute, t.wSecond,
          t.wMilliseconds, LevelName(level), tag, GetCurrentThreadId(), msg);
  fflush(g_file);  // A crash must not lose the lines leading up to it.
}

}  // namespace scctvr::log
