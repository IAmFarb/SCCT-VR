#pragma once
#include <string>

// Structured mod log: timestamp, severity, subsystem tag, message.
// One file per launch (SCCTVR.log); the previous launch is kept as SCCTVR.prev.log.
namespace scctvr::log {

enum class Level { Error = 0, Warn, Info, Debug, Trace };

// Opens the log in `dir`, falling back to %LOCALAPPDATA%\SCCT-VR if `dir` isn't writable.
bool Open(const std::wstring& dir);
void Close();
void SetLevel(Level level);
Level ParseLevel(const std::string& name, Level fallback);
std::wstring Path();

void Write(Level level, const char* tag, const char* fmt, ...);

}  // namespace scctvr::log

#define LOG_E(tag, ...) ::scctvr::log::Write(::scctvr::log::Level::Error, tag, __VA_ARGS__)
#define LOG_W(tag, ...) ::scctvr::log::Write(::scctvr::log::Level::Warn, tag, __VA_ARGS__)
#define LOG_I(tag, ...) ::scctvr::log::Write(::scctvr::log::Level::Info, tag, __VA_ARGS__)
#define LOG_D(tag, ...) ::scctvr::log::Write(::scctvr::log::Level::Debug, tag, __VA_ARGS__)
