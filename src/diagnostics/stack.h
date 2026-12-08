#pragma once
#include <cstdint>
#include <string>

// Who called us? Recon helper for an exe without symbols or reliable frame pointers: scans the raw
// stack for values that point into the exe's code section right after a CALL instruction (return
// addresses), and, for direct calls (E8 rel32), the function that was called.
namespace scctvr::stack {

// Logs up to `max` return addresses found in the `bytes` above `esp`, tagged with `label`.
void LogCallers(const char* label, uintptr_t esp, size_t bytes = 4096, int max = 40);

// Current stack pointer of the caller.
uintptr_t CurrentEsp();

}  // namespace scctvr::stack
