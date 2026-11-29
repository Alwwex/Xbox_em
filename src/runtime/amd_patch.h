#pragma once

#include <cstddef>
#include <cstdint>

namespace xbem::rt {

// The console CPU (Zen 2) has CLZERO; Intel hosts trap on it, and GTA VI
// clears memory with loops of one CLZERO per 64-byte line - a signal per
// line. Each such loop in [code, code + size) (`start: ... clzero ... jb
// start`, with plain register arithmetic around it) is replaced by a jump to
// a stub near the image that zeroes the lines with ordinary stores. Returns
// the number of loops rewritten; others stay with the SIGILL emulation.
size_t patch_clzero_loops(uint8_t* code, size_t size, uint64_t image_end);

}  // namespace xbem::rt
