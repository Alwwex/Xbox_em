// Load-time rewriting of AMD-only CLZERO loops (see amd_patch.h).

#include "runtime/amd_patch.h"

#include <cstring>
#include <vector>

#include "common/log.h"
#include "platform/memory.h"

namespace xbem::rt {

namespace {

struct Insn {
  size_t offset = 0;  // from the loop start
  size_t length = 0;
  bool clzero = false;
  bool sets_flags = false;
};

// The few instruction forms GTA VI's clearing loops use around CLZERO:
// REX.W add/cmp reg, imm8; REX.W add/sub/cmp/mov reg, reg. Collects the
// general-purpose registers they name. Returns 0 for anything else.
size_t decode(const uint8_t* p, Insn& out, uint32_t& regs) {
  if (p[0] == 0x0F && p[1] == 0x01 && p[2] == 0xFC) {
    out.clzero = true;
    regs |= 1u;  // rax
    return 3;
  }
  if ((p[0] & 0xF8) != 0x48) return 0;  // REX.W required
  const uint8_t rex = p[0], op = p[1], modrm = p[2];
  if ((modrm >> 6) != 3) return 0;
  const int reg = ((modrm >> 3) & 7) | ((rex & 4) ? 8 : 0), rm = (modrm & 7) | ((rex & 1) ? 8 : 0);
  if (op == 0x83) {
    const int ext = (modrm >> 3) & 7;
    if (ext != 0 && ext != 5 && ext != 7) return 0;  // add, sub, cmp
    regs |= 1u << rm;
    out.sets_flags = true;
    return 4;
  }
  if (op == 0x01 || op == 0x03 || op == 0x29 || op == 0x2B || op == 0x39 || op == 0x3B) {
    out.sets_flags = true;
  } else if (op != 0x89 && op != 0x8B) {
    return 0;
  }
  regs |= (1u << reg) | (1u << rm);
  return 3;
}

struct Loop {
  uint8_t* start;
  size_t length;  // through the jb
  std::vector<Insn> body;  // without the jb
  uint32_t regs = 0;
};

// A loop `start: ... clzero ... jb start` with only decodable instructions,
// exactly one CLZERO and a flag-setting instruction after it.
bool match_loop(uint8_t* clz, const uint8_t* end, Loop& loop) {
  for (size_t jb = 3; jb <= 16; ++jb) {
    uint8_t* q = clz + jb;
    if (q + 2 > end || q[0] != 0x72) continue;
    uint8_t* target = q + 2 + static_cast<int8_t>(q[1]);
    if (target > clz || clz - target > 16) continue;
    loop = Loop{target, static_cast<size_t>(q + 2 - target), {}, 0};
    size_t at = 0;
    int clzeros = 0;
    bool flags_after = false;
    while (target + at < q) {
      Insn insn;
      insn.offset = at;
      insn.length = decode(target + at, insn, loop.regs);
      if (!insn.length) break;
      if (insn.clzero) ++clzeros;
      else if (clzeros && insn.sets_flags) flags_after = true;
      loop.body.push_back(insn);
      at += insn.length;
    }
    if (target + at == q && clzeros == 1 && flags_after && loop.length >= 5 && !(loop.regs & (1u << 4)))
      return true;
  }
  return false;
}

// Near the image (rel32 reach): a page of stubs.
uint8_t* stub_page(uint64_t image_end, size_t size) {
  for (uint64_t a = (image_end + 0xFFFF) & ~0xFFFFull; a < image_end + (1ull << 30); a += 0x10000)
    if (void* p = platform::map_fixed(a, size, platform::Prot::RWX)) return static_cast<uint8_t*>(p);
  return nullptr;
}

}  // namespace

size_t patch_clzero_loops(uint8_t* code, size_t size, uint64_t image_end) {
  std::vector<Loop> loops;
  for (size_t i = 0; i + 3 <= size; ++i) {
    if (code[i] != 0x0F || code[i + 1] != 0x01 || code[i + 2] != 0xFC) continue;
    Loop loop;
    if (match_loop(code + i, code + size, loop)) loops.push_back(loop);
  }
  if (loops.empty()) return 0;
  constexpr size_t kStubMax = 160;
  uint8_t* stubs = stub_page(image_end, (loops.size() * kStubMax + 0xFFFF) & ~size_t{0xFFFF});
  if (!stubs) {
    XBEM_WARN("cpu", "no memory near the image for CLZERO stubs - left to the SIGILL handler");
    return 0;
  }
  size_t patched = 0;
  for (size_t n = 0; n < loops.size(); ++n) {
    const Loop& loop = loops[n];
    // Scratch register: one the loop does not name (not rsp, rbp, r12, r13:
    // their memory forms need a SIB byte or a displacement of their own).
    int s = -1;
    for (int r : {1, 2, 3, 6, 7, 8, 9, 10, 11, 14, 15})
      if (!(loop.regs & (1u << r))) {
        s = r;
        break;
      }
    if (s < 0) continue;
    uint8_t* st = stubs + n * kStubMax;
    size_t k = 0;
    auto emit = [&](std::initializer_list<uint8_t> b) {
      for (uint8_t x : b) st[k++] = x;
    };
    const uint8_t rexb = s >= 8 ? 0x41 : 0x00, low = static_cast<uint8_t>(s & 7);
    if (rexb) emit({rexb});
    emit({static_cast<uint8_t>(0x50 | low)});  // push s
    const size_t head = k;
    for (const Insn& insn : loop.body) {
      if (!insn.clzero) {
        std::memcpy(st + k, loop.start + insn.offset, insn.length);
        k += insn.length;
        continue;
      }
      emit({static_cast<uint8_t>(0x48 | (s >= 8 ? 1 : 0)), 0x89, static_cast<uint8_t>(0xC0 | low)});  // mov s, rax
      emit({static_cast<uint8_t>(0x48 | (s >= 8 ? 1 : 0)), 0x83, static_cast<uint8_t>(0xE0 | low), 0xC0});  // and s, -64
      for (uint8_t d = 0; d < 64; d += 8)  // mov qword [s+d], 0
        emit({static_cast<uint8_t>(0x48 | (s >= 8 ? 1 : 0)), 0xC7, static_cast<uint8_t>(0x40 | low), d, 0, 0, 0, 0});
    }
    const int32_t back = static_cast<int32_t>(static_cast<int64_t>(head) - static_cast<int64_t>(k + 6));
    emit({0x0F, 0x82});  // jb head
    std::memcpy(st + k, &back, 4);
    k += 4;
    if (rexb) emit({rexb});
    emit({static_cast<uint8_t>(0x58 | low)});  // pop s
    const int64_t resume = reinterpret_cast<int64_t>(loop.start + loop.length) - reinterpret_cast<int64_t>(st + k + 5);
    emit({0xE9});
    const int32_t r32 = static_cast<int32_t>(resume);
    std::memcpy(st + k, &r32, 4);
    k += 4;
    // The loop itself: a jump to the stub, the rest int3 (nothing jumps into it).
    const int64_t to = reinterpret_cast<int64_t>(st) - reinterpret_cast<int64_t>(loop.start + 5);
    if (to != static_cast<int32_t>(to) || resume != r32) continue;
    uint8_t jmp[5] = {0xE9};
    const int32_t to32 = static_cast<int32_t>(to);
    std::memcpy(jmp + 1, &to32, 4);
    std::memcpy(loop.start, jmp, 5);
    std::memset(loop.start + 5, 0xCC, loop.length - 5);
    ++patched;
  }
  platform::protect(stubs, (loops.size() * kStubMax + 0xFFFF) & ~size_t{0xFFFF}, platform::Prot::RX);
  return patched;
}

}  // namespace xbem::rt
