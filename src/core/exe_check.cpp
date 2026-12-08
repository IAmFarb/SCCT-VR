#include "core/exe_check.h"

#include <windows.h>
#include <bcrypt.h>

#include <cstdio>
#include <vector>

namespace scctvr::exe_check {

std::string Sha256File(const std::wstring& path) {
  FILE* f = nullptr;
  if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return "";

  BCRYPT_ALG_HANDLE alg = nullptr;
  BCRYPT_HASH_HANDLE hash = nullptr;
  std::string result;
  if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0 &&
      BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
    std::vector<unsigned char> buf(1 << 16);
    size_t got;
    bool ok = true;
    while ((got = fread(buf.data(), 1, buf.size(), f)) > 0)
      ok &= BCryptHashData(hash, buf.data(), static_cast<ULONG>(got), 0) == 0;
    unsigned char digest[32];
    if (ok && BCryptFinishHash(hash, digest, sizeof(digest), 0) == 0) {
      char hex[65];
      for (int i = 0; i < 32; ++i) snprintf(hex + i * 2, 3, "%02X", digest[i]);
      result = hex;
    }
  }
  if (hash) BCryptDestroyHash(hash);
  if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  fclose(f);
  return result;
}

}  // namespace scctvr::exe_check
