#pragma once
#include <string>

// The mod is built against one exact splintercell3.exe. Every hook address assumes it.
namespace scctvr::exe_check {

// SHA-256 of the v1.05 Ubisoft Connect exe recorded in docs/TARGET_PROFILE.md.
inline constexpr const char* kKnownSha256 =
    "78898D3946381360BB0E14DC672E24F371624998C5E59E853CF44499AA7B5905";

// Uppercase hex SHA-256 of a file, or "" if it can't be read.
std::string Sha256File(const std::wstring& path);

}  // namespace scctvr::exe_check
