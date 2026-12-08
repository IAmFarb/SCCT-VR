#include "diagnostics/stack.h"

#include <windows.h>

#include <cstdio>

#include "core/ue_reflect.h"
#include "diagnostics/log.h"

namespace scctvr::stack {
namespace {

bool TextSection(uintptr_t& begin, uintptr_t& end) {
  uintptr_t module = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(module);
  auto nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(module + dos->e_lfanew);
  auto sec = IMAGE_FIRST_SECTION(nt);
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
    if (strncmp(reinterpret_cast<const char*>(sec->Name), ".text", 8) == 0) {
      begin = module + sec->VirtualAddress;
      end = begin + sec->Misc.VirtualSize;
      return true;
    }
  }
  return false;
}

// Describes the CALL ending right before `ret`, or "" if there isn't one.
std::string CallBefore(uintptr_t ret, uintptr_t textBegin, uintptr_t textEnd) {
  uint8_t b[7] = {};
  if (!ue::SafeRead(ret - 7, b, 7)) return "";
  char buf[64];
  if (b[2] == 0xE8) {  // call rel32
    int32_t rel;
    memcpy(&rel, &b[3], 4);
    uintptr_t target = ret + rel;
    if (target < textBegin || target >= textEnd) return "";
    snprintf(buf, sizeof(buf), "call 0x%08X", static_cast<unsigned>(target));
    return buf;
  }
  if (b[1] == 0xFF && (b[2] == 0x15 || (b[2] & 0xF8) == 0x90)) return "call [mem/reg+disp32]";  // FF 15 / FF 9x
  if (b[4] == 0xFF && (b[5] & 0xF8) == 0x50) {                                                 // FF 5x disp8
    snprintf(buf, sizeof(buf), "call [reg+0x%02X] (vtable slot %d?)", b[6], b[6] / 4);
    return buf;
  }
  if (b[5] == 0xFF && (b[6] & 0xF8) == 0xD0) return "call reg";  // FF Dx
  if (b[5] == 0xFF && (b[6] & 0xF8) == 0x10) return "call [reg]";  // FF 1x
  return "";
}

}  // namespace

uintptr_t CurrentEsp() {
  uintptr_t v;
  __asm { mov v, esp }
  return v;
}

void LogCallers(const char* label, uintptr_t esp, size_t bytes, int max) {
  uintptr_t tb = 0, te = 0;
  if (!TextSection(tb, te)) return;
  std::string out;
  int found = 0;
  char line[160];
  for (size_t off = 0; off + 4 <= bytes && found < max; off += 4) {
    uintptr_t v = 0;
    if (!ue::SafeRead(esp + off, &v, 4) || v < tb || v >= te) continue;
    std::string call = CallBefore(v, tb, te);
    if (call.empty()) continue;
    snprintf(line, sizeof(line), "\r\n    [esp+0x%03X] ret 0x%08X  after %s", static_cast<unsigned>(off),
             static_cast<unsigned>(v), call.c_str());
    out += line;
    ++found;
  }
  LOG_I("stack", "%s: %d return address(es) in the exe%s", label, found, out.c_str());
}

}  // namespace scctvr::stack
