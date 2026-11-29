#include "gpu/translate.h"

#include <array>

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <set>
#include <string_view>

#include "gpu/guest_memory_layout.h"

namespace xbem::gpu {
namespace {

using rdna2::Format;

// ------------------------------------------------------------ operands

constexpr uint32_t kVccLo = 106, kVccHi = 107, kM0 = 124, kNull = 125, kExecLo = 126, kExecHi = 127,
                   kLiteral = 255, kScc = 253;
// Translator-internal operands: an SDWA source after its byte/word select.
constexpr uint32_t kSdwaSrc0 = 1000, kSdwaSrc1 = 1001;

bool is_sgpr_operand(uint32_t src) { return src <= kExecHi; }

// Inline constants (operand encodings 128-254), as 32-bit patterns.
bool inline_constant(uint32_t src, uint32_t& value) {
  if (src == 128) return value = 0, true;
  if (src >= 129 && src <= 192) return value = src - 128, true;
  if (src >= 193 && src <= 208) return value = static_cast<uint32_t>(-static_cast<int32_t>(src - 192)), true;
  switch (src) {
    case 240: value = 0x3f000000; return true;  // 0.5
    case 241: value = 0xbf000000; return true;
    case 242: value = 0x3f800000; return true;  // 1.0
    case 243: value = 0xbf800000; return true;
    case 244: value = 0x40000000; return true;  // 2.0
    case 245: value = 0xc0000000; return true;
    case 246: value = 0x40800000; return true;  // 4.0
    case 247: value = 0xc0800000; return true;
    case 248: value = 0x3e22f983; return true;  // 1 / (2 pi)
    default: return false;
  }
}

std::string_view name_of(const rdna2::Instruction& i) { return i.name ? i.name : ""; }
bool starts(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }

// Depth compare of four texels against a reference (S# compare function:
// never, less, equal, less-equal, greater, not-equal, greater-equal, always;
// reference OP texel), 1.0 where it passes.
constexpr const char* kCmpDepth =
    "vec4 cmp_depth(float r, vec4 t, uint f) {\n"
    "  bvec4 lt = lessThan(vec4(r), t), eq = equal(vec4(r), t), gt = greaterThan(vec4(r), t);\n"
    "  bvec4 p = bvec4(f == 7u);\n"
    "  if (f == 1u) p = lt; else if (f == 2u) p = eq; else if (f == 3u) p = not(gt);\n"
    "  else if (f == 4u) p = gt; else if (f == 5u) p = not(eq); else if (f == 6u) p = not(lt);\n"
    "  return vec4(p);\n"
    "}\n"
    // Cube map face selection (v_cubeid/ma/sc/tc): major axis z, then y, then x.
    "float cubeid(vec3 v) {\n"
    "  vec3 a = abs(v);\n"
    "  if (a.z >= a.x && a.z >= a.y) return v.z < 0.0 ? 5.0 : 4.0;\n"
    "  if (a.y >= a.x) return v.y < 0.0 ? 3.0 : 2.0;\n"
    "  return v.x < 0.0 ? 1.0 : 0.0;\n"
    "}\n"
    "float cubema(vec3 v) {\n"
    "  vec3 a = abs(v);\n"
    "  if (a.z >= a.x && a.z >= a.y) return 2.0 * v.z;\n"
    "  if (a.y >= a.x) return 2.0 * v.y;\n"
    "  return 2.0 * v.x;\n"
    "}\n"
    "float cubesc(vec3 v) {\n"
    "  vec3 a = abs(v);\n"
    "  if (a.z >= a.x && a.z >= a.y) return v.z < 0.0 ? -v.x : v.x;\n"
    "  if (a.y >= a.x) return v.x;\n"
    "  return v.x < 0.0 ? v.z : -v.z;\n"
    "}\n"
    "float cubetc(vec3 v) {\n"
    "  vec3 a = abs(v);\n"
    "  if (a.z >= a.x && a.z >= a.y) return -v.y;\n"
    "  if (a.y >= a.x) return v.y < 0.0 ? -v.z : v.z;\n"
    "  return -v.y;\n"
    "}\n";

bool is_scalar(Format f) {
  return f == Format::Sop1 || f == Format::Sop2 || f == Format::Sopk || f == Format::Sopc || f == Format::Sopp ||
         f == Format::Smem;
}

// ------------------------------------------------------------ fields

struct Vop {
  uint32_t dst = 0, src[3] = {}, abs = 0, neg = 0, clamp = 0, omod = 0, opsel = 0, opsel_hi = 0, sdst = 0;
  int count = 0;  // sources used by the encoding
  // SDWA (sub-dword addressing): sources and destination select a byte or
  // word (sel 0-3 BYTE0-3, 4-5 WORD0-1, 6 DWORD).
  bool sdwa = false;
  uint32_t sel[2] = {6, 6}, sext[2] = {}, dst_sel = 6, dst_unused = 0;
};

Vop vop_fields(const rdna2::Instruction& i) {
  Vop v;
  const uint32_t w0 = i.words[0], w1 = i.words[1];
  switch (i.format) {
    case Format::Vop2:
      v.src[0] = w0 & 0x1ff;
      v.src[1] = 256 + ((w0 >> 9) & 0xff);
      v.dst = (w0 >> 17) & 0xff;
      v.count = 2;
      break;
    case Format::Vop1:
      v.src[0] = w0 & 0x1ff;
      v.dst = (w0 >> 17) & 0xff;
      v.count = 1;
      break;
    case Format::Vopc:
      v.src[0] = w0 & 0x1ff;
      v.src[1] = 256 + ((w0 >> 9) & 0xff);
      v.dst = kVccLo;
      v.count = 2;
      break;
    case Format::Vop3:
      v.dst = w0 & 0xff;
      v.abs = (w0 >> 8) & 7;
      v.sdst = (w0 >> 8) & 0x7f;
      v.opsel = (w0 >> 11) & 0xf;
      v.clamp = (w0 >> 15) & 1;
      v.src[0] = w1 & 0x1ff;
      v.src[1] = (w1 >> 9) & 0x1ff;
      v.src[2] = (w1 >> 18) & 0x1ff;
      v.omod = (w1 >> 27) & 3;
      v.neg = (w1 >> 29) & 7;
      v.count = 3;
      break;
    case Format::Vop3p:
      v.dst = w0 & 0xff;
      v.opsel = (w0 >> 11) & 7;
      v.opsel_hi = ((w1 >> 27) & 3) | (((w0 >> 14) & 1) << 2);
      v.clamp = (w0 >> 15) & 1;
      v.src[0] = w1 & 0x1ff;
      v.src[1] = (w1 >> 9) & 0x1ff;
      v.src[2] = (w1 >> 18) & 0x1ff;
      v.neg = (w1 >> 29) & 7;
      v.count = 3;
      break;
    default: break;
  }
  if (i.extension == rdna2::Instruction::Extension::Sdwa &&
      (i.format == Format::Vop1 || i.format == Format::Vop2 || i.format == Format::Vopc)) {
    v.sdwa = true;
    v.src[0] = (w1 & 0xff) + (((w1 >> 23) & 1) ? 0 : 256);
    if (i.format != Format::Vop1 && ((w1 >> 31) & 1)) v.src[1] -= 256;  // src1 is an SGPR
    v.sel[0] = (w1 >> 16) & 7;
    v.sext[0] = (w1 >> 19) & 1;
    v.neg = ((w1 >> 20) & 1) | (((w1 >> 28) & 1) << 1);
    v.abs = ((w1 >> 21) & 1) | (((w1 >> 29) & 1) << 1);
    v.sel[1] = (w1 >> 24) & 7;
    v.sext[1] = (w1 >> 27) & 1;
    if (i.format == Format::Vopc) {
      v.sdst = ((w1 >> 15) & 1) ? (w1 >> 8) & 0x7f : kVccLo;
    } else {
      v.dst_sel = (w1 >> 8) & 7;
      v.dst_unused = (w1 >> 11) & 3;
      v.clamp = (w1 >> 13) & 1;
      v.omod = (w1 >> 14) & 3;
    }
  }
  return v;
}

// ------------------------------------------------------------ branches

// SOPP branches: target pc = pc + 4 + simm16 * 4.
bool is_branch(const rdna2::Instruction& i) {
  return i.format == Format::Sopp && i.name && std::string_view(i.name).starts_with("s_") &&
         (std::string_view(i.name) == "s_branch" || std::string_view(i.name).starts_with("s_cbranch_"));
}
uint32_t branch_target(const DecodedInstruction& d) {
  if (d.far_target != ~0u) return d.far_target;
  const int32_t simm = static_cast<int16_t>(d.insn.words[0] & 0xffff);
  return static_cast<uint32_t>(static_cast<int32_t>(d.pc) + 4 + simm * 4);
}

// ------------------------------------------------------------ translation

bool scalar_step(const rdna2::Instruction& insn, ScalarRun& run, bool& scc, bool& stop);

// GLSL fetch_format(address, format, in bounds): a typed buffer element.
std::string fetch_format_glsl() {
  return "uvec4 fetch_format(uint64_t a, uint f, bool inb) {\n"
           "  uint bits = 0u, n = 0u, kind = 0u;\n"  // kind: 0 unorm 1 snorm 2 uint 3 sint 4 float
           "  switch (f) {\n"
           "    case 1u: bits = 8u; n = 1u; kind = 0u; break;   case 2u: bits = 8u; n = 1u; kind = 1u; break;\n"
           "    case 5u: bits = 8u; n = 1u; kind = 2u; break;   case 6u: bits = 8u; n = 1u; kind = 3u; break;\n"
           "    case 7u: bits = 16u; n = 1u; kind = 0u; break;  case 8u: bits = 16u; n = 1u; kind = 1u; break;\n"
           "    case 11u: bits = 16u; n = 1u; kind = 2u; break; case 12u: bits = 16u; n = 1u; kind = 3u; break;\n"
           "    case 13u: bits = 16u; n = 1u; kind = 4u; break;\n"
           "    case 14u: bits = 8u; n = 2u; kind = 0u; break;  case 15u: bits = 8u; n = 2u; kind = 1u; break;\n"
           "    case 18u: bits = 8u; n = 2u; kind = 2u; break;  case 19u: bits = 8u; n = 2u; kind = 3u; break;\n"
           "    case 20u: bits = 32u; n = 1u; kind = 2u; break; case 21u: bits = 32u; n = 1u; kind = 3u; break;\n"
           "    case 22u: bits = 32u; n = 1u; kind = 4u; break;\n"
           "    case 23u: bits = 16u; n = 2u; kind = 0u; break; case 24u: bits = 16u; n = 2u; kind = 1u; break;\n"
           "    case 27u: bits = 16u; n = 2u; kind = 2u; break; case 28u: bits = 16u; n = 2u; kind = 3u; break;\n"
           "    case 29u: bits = 16u; n = 2u; kind = 4u; break;\n"
           "    case 56u: bits = 8u; n = 4u; kind = 0u; break;  case 57u: bits = 8u; n = 4u; kind = 1u; break;\n"
           "    case 60u: bits = 8u; n = 4u; kind = 2u; break;  case 61u: bits = 8u; n = 4u; kind = 3u; break;\n"
           "    case 62u: bits = 32u; n = 2u; kind = 2u; break; case 63u: bits = 32u; n = 2u; kind = 3u; break;\n"
           "    case 64u: bits = 32u; n = 2u; kind = 4u; break;\n"
           "    case 65u: bits = 16u; n = 4u; kind = 0u; break; case 66u: bits = 16u; n = 4u; kind = 1u; break;\n"
           "    case 69u: bits = 16u; n = 4u; kind = 2u; break; case 70u: bits = 16u; n = 4u; kind = 3u; break;\n"
           "    case 71u: bits = 16u; n = 4u; kind = 4u; break;\n"
           "    case 72u: bits = 32u; n = 3u; kind = 2u; break; case 73u: bits = 32u; n = 3u; kind = 3u; break;\n"
           "    case 74u: bits = 32u; n = 3u; kind = 4u; break;\n"
           "    case 75u: bits = 32u; n = 4u; kind = 2u; break; case 76u: bits = 32u; n = 4u; kind = 3u; break;\n"
           "    case 77u: bits = 32u; n = 4u; kind = 4u; break;\n"
           "    default: bits = 32u; n = 1u; kind = 2u; break;\n"
           "  }\n"
           "  bool ints = kind == 2u || kind == 3u;\n"
           "  uvec4 r = uvec4(0u, 0u, 0u, ints ? 1u : 0x3f800000u);\n"
           "  if (!inb) return r;\n"
           // Packed: 2_10_10_10 (R10G10B10A2: unorm 50, snorm 51, uint 54,
           // sint 55) and 10_11_11_FLOAT (36: R11G11B10F).
           "  if (f == 50u || f == 51u || f == 54u || f == 55u) {\n"
           "    uint w = ld32(a);\n"
           "    uvec4 c = uvec4(w & 1023u, (w >> 10) & 1023u, (w >> 20) & 1023u, w >> 30);\n"
           "    if (f == 54u) return c;\n"
           "    if (f == 55u) return uvec4(ivec4(bitfieldExtract(int(w), 0, 10), bitfieldExtract(int(w), 10, 10), bitfieldExtract(int(w), 20, 10), int(w) >> 30));\n"
           "    if (f == 50u) return floatBitsToUint(vec4(c) / vec4(1023.0, 1023.0, 1023.0, 3.0));\n"
           "    ivec4 sv = ivec4(bitfieldExtract(int(w), 0, 10), bitfieldExtract(int(w), 10, 10), bitfieldExtract(int(w), 20, 10), int(w) >> 30);\n"
           "    return floatBitsToUint(max(vec4(sv) / vec4(511.0, 511.0, 511.0, 1.0), vec4(-1.0)));\n"
           "  }\n"
           "  if (f == 36u) {\n"
           "    uint w = ld32(a);\n"
           "    uint e[3] = uint[3]((w >> 6) & 31u, (w >> 17) & 31u, (w >> 27) & 31u);\n"
           "    uint m[3] = uint[3](w & 63u, (w >> 11) & 63u, (w >> 22) & 31u);\n"
           "    uint bits_m[3] = uint[3](6u, 6u, 5u);\n"
           "    for (int i = 0; i < 3; ++i) {\n"
           "      float v = e[i] == 0u ? float(m[i]) / float(1u << bits_m[i]) * exp2(-14.0)\n"
           "              : (1.0 + float(m[i]) / float(1u << bits_m[i])) * exp2(float(e[i]) - 15.0);\n"
           "      r[i] = floatBitsToUint(v);\n"
           "    }\n"
           "    return r;\n"
           "  }\n"
           "  for (uint i = 0u; i < n; ++i) {\n"
           "    uint raw;\n"
           "    if (bits == 32u) raw = ld32(a + uint64_t(i * 4u));\n"
           "    else { uint byte_at = i * bits / 8u; raw = bitfieldExtract(ld32(a + uint64_t(byte_at)), 0, int(bits)); }\n"
           "    uint v;\n"
           "    if (kind == 0u) v = floatBitsToUint(float(raw) / float((1u << bits) - 1u));\n"
           "    else if (kind == 1u) v = floatBitsToUint(max(float(bitfieldExtract(int(raw), 0, int(bits))) / float((1u << (bits - 1u)) - 1u), -1.0));\n"
           "    else if (kind == 2u) v = raw;\n"
           "    else if (kind == 3u) v = uint(bitfieldExtract(int(raw), 0, int(bits)));\n"
           "    else v = bits == 16u ? floatBitsToUint(unpackHalf2x16(raw).x) : raw;\n"
           "    r[i] = v;\n"
           "  }\n"
           "  return r;\n"
           "}\n";
}

// Per-lane mode: basic blocks a program may have (their reached-mask is
// this many slot words).
constexpr uint32_t kBlockWords = 8;

class Translator {
 public:
  Translator(TranslatedShader& out, bool wave) : out_(out), wave_(wave) { out_.wave = wave; }

  // Basic blocks: split at branch targets and after branches. Only forward
  // branches (no loops); each block's code runs when the scalar run (which
  // follows the uniform branches on the CPU) reached it.
  bool split_blocks() {
    auto& insns = out_.program.instructions;
    std::set<uint32_t> leaders{0};
    for (uint32_t k = 0; k < insns.size(); ++k) {
      if (!is_branch(insns[k].insn)) continue;
      const uint32_t target = branch_target(insns[k]);
      if (target <= insns[k].pc && waterfall(k, target)) {
        // A waterfall loop (one pass per distinct value of a per-lane
        // descriptor index: v_readfirstlane, the lanes with that value, the
        // body, those lanes off with s_*_wrexec, again while lanes remain):
        // per lane the body runs once with the lane's own value.
        insns[k].insn.name = "s_nop";
        insns[k].insn.format = Format::Sopp;
        continue;
      }
      if (target <= insns[k].pc) {
        index_ = k;
        if (!lane_loop(k, target)) return false;
        leaders.insert(target);
        if (k + 1 < insns.size()) leaders.insert(insns[k + 1].pc);
        continue;
      }
      static const bool vcc_skips = [] {
        const char* e = std::getenv("XBEM_LANE_VCC");  // 0: no vcc branches per lane (wave mode)
        return !e || *e != '0';
      }();
      if (const std::string_view br = name_of(insns[k].insn); br == "s_cbranch_vccz" || br == "s_cbranch_vccnz") {
        if (!vcc_skips) {
          index_ = k;
          return fail("vcc branch (XBEM_LANE_VCC=0)");
        }
        // A branch on vcc of the whole wave: the scalar run falls through,
        // and the code it jumps over runs when the subgroup's vcc says so
        // (exact for wave32); with an else part (the jumped-over code ends
        // with s_branch past the target) that runs otherwise, the CPU going
        // through both. Only when that code is self-contained: no scalar
        // results the code after it reads, no other branch out of it.
        std::set<uint32_t> writes;
        uint32_t end = target;
        const auto region_ok = [&](uint32_t first, uint32_t until, bool allow_else) -> bool {
          for (uint32_t i = first; i < insns.size() && insns[i].pc < until; ++i) {
            const rdna2::Instruction& b = insns[i].insn;
            const std::string_view bn = name_of(b);
            if (is_branch(b)) {
              const uint32_t t = branch_target(insns[i]);
              if (allow_else && bn == "s_branch" && i + 1 < insns.size() && insns[i + 1].pc == until && t > until) {
                end = t;
                continue;
              }
              if (t <= insns[i].pc || t > until) return fail("vcc branch over a branch out of its code");
              continue;
            }
            if (!is_scalar(b.format)) continue;
            if (bn == "s_waitcnt" || bn == "s_waitcnt_vscnt" || bn == "s_waitcnt_lgkmcnt" || bn == "s_waitcnt_vmcnt" ||
                bn == "s_waitcnt_expcnt" || bn == "s_nop" || bn == "s_inst_prefetch" || bn == "s_setprio" || bn == "s_clause")
              continue;
            // Loads and moves (no scc) run on the CPU anyway: fine while
            // later code does not read what they wrote.
            if (b.format == Format::Sopc) {  // (scc only)
              writes.insert(kScc);
              continue;
            }
            static const std::set<std::string_view> kAlu = {
                "s_add_u32", "s_sub_u32", "s_add_i32", "s_sub_i32", "s_mul_i32", "s_lshl_b32", "s_lshr_b32",
                "s_ashr_i32", "s_and_b32", "s_or_b32", "s_xor_b32", "s_andn2_b32", "s_min_u32", "s_max_u32",
                "s_min_i32", "s_max_i32", "s_bfe_u32", "s_bfe_i32", "s_lshl1_add_u32", "s_lshl2_add_u32",
                "s_lshl3_add_u32", "s_lshl4_add_u32", "s_addk_i32", "s_mulk_i32", "s_mul_hi_u32", "s_not_b32",
                "s_bfm_b32"};
            const bool alu = kAlu.count(bn) != 0;
            // Lane mask operations (exec for WQM and back, saveexec): code
            // on the GPU, skipped with the rest.
            static const std::set<std::string_view> kMask = {
                "s_mov_b64", "s_and_b64", "s_or_b64", "s_xor_b64", "s_andn2_b64", "s_orn2_b64", "s_wqm_b64",
                "s_and_saveexec_b64", "s_or_saveexec_b64", "s_andn2_saveexec_b64", "s_andn1_saveexec_b64",
                "s_and_saveexec_b32", "s_mov_b32", "s_and_b32", "s_or_b32", "s_andn2_b32", "s_wqm_b32"};
            if (kMask.count(bn)) {
              const auto refs = sgpr_refs(insns[i]);
              const std::string text = rdna2::disassemble(b, insns[i].pc);
              if (!refs.empty() && refs.front().second && text.find(" exec") != std::string::npos &&
                  text.find(" exec") == text.find(' ')) {
                if (bn.find("saveexec") != std::string_view::npos || !starts(bn, "s_mov")) writes.insert(kScc);
                continue;  // (into exec)
              }
              if (bn.find("saveexec") != std::string_view::npos && !refs.empty() && !refs.front().first.empty()) {
                writes.insert(refs.front().first.begin(), refs.front().first.end());
                writes.insert(kScc);
                continue;
              }
            }
            if (alu || starts(bn, "s_load_") || starts(bn, "s_buffer_load_") || bn == "s_mov_b32" || bn == "s_mov_b64" ||
                bn == "s_movk_i32") {
              const auto refs = sgpr_refs(insns[i]);
              if (refs.empty() || refs.front().second || refs.front().first.empty())
                return fail(std::format("vcc branch over scalar code ({})", bn));
              writes.insert(refs.front().first.begin(), refs.front().first.end());
              if (alu && bn != "s_mul_i32" && bn != "s_mulk_i32" && bn != "s_mul_hi_u32" && bn != "s_bfm_b32")
                writes.insert(kScc);
              continue;
            }
            return fail(std::format("vcc branch over scalar code ({})", bn));
          }
          return true;
        };
        // Linear scan from pc `from` (no loops): a read of a written SGPR
        // before it is written again.
        const auto unread_from = [&](uint32_t from, std::set<uint32_t> live, bool sgprs) -> bool {
          if (!sgprs) live = live.count(kScc) ? std::set<uint32_t>{kScc} : std::set<uint32_t>{};
          for (uint32_t i = 0; i < insns.size() && !live.empty(); ++i) {
            if (insns[i].pc < from) continue;
            const auto refs = sgpr_refs(insns[i]);
            const Format f = insns[i].insn.format;
            const bool scalar = is_scalar(f) && f != Format::Sopc && f != Format::Sopp;  // (the first operand is written)
            for (size_t o = scalar ? 1 : 0; o < refs.size(); ++o)
              for (uint32_t g : refs[o].first)
                if (live.count(g)) return fail(std::format("vcc branch over code whose s{} is read after it", g));
            if (live.count(kScc)) {
              const std::string_view n = name_of(insns[i].insn);
              if (starts(n, "s_cbranch_scc") || starts(n, "s_cselect") || starts(n, "s_cmov") || n == "s_addc_u32" ||
                  n == "s_subb_u32")
                return fail("vcc branch over code whose scc is read after it");
              if (f == Format::Sopc || (f == Format::Sop2 && !starts(n, "s_cselect") && !starts(n, "s_mul")))
                live.erase(kScc);
            }
            if (scalar && !refs.empty())
              for (uint32_t g : refs.front().first) live.erase(g);
          }
          return true;
        };
        index_ = k;
        if (!region_ok(k + 1, target, true)) return false;
        Skip skip{insns[k].pc, target, target, k, ~0u, 0, {}, {}, br == "s_cbranch_vccnz"};
        uint32_t t = k + 1;
        while (t < insns.size() && insns[t].pc < target) ++t;
        if (end != target) {
          // (then: k + 1 .. the s_branch; else: target .. end)
          const std::set<uint32_t> then_writes = writes;
          writes.clear();
          if (!region_ok(t, end, false)) return false;
          skip.else_writes = writes;
          {
            TranslatedShader::Restore rs{k + 1, t, {}};
            for (uint32_t g : then_writes) rs.sgprs.push_back(g);
            out_.restores.push_back(std::move(rs));
          }
          writes.insert(then_writes.begin(), then_writes.end());
          insns[t - 1].insn.name = "s_nop";  // the CPU goes through the else part too
          insns[t - 1].insn.format = Format::Sopp;
          skip.then_end = t - 1;
          skip.else_to = end;
          leaders.insert(end);
        }
        // SGPRs read after the code: chosen on the GPU (merge, in run()).
        if (!unread_from(end, writes, false)) return false;
        uint32_t m = t;
        while (m < insns.size() && insns[m].pc < end) ++m;
        skip.merge = m;
        // Only the SGPRs read after the code live on the GPU (the code
        // itself sees the scalar run's values of its own path).
        std::set<uint32_t> live = writes, read_after;
        for (uint32_t i = m; i < insns.size() && !live.empty(); ++i) {
          const auto refs = sgpr_refs(insns[i]);
          const Format f = insns[i].insn.format;
          const bool wr = is_scalar(f) && f != Format::Sopc && f != Format::Sopp;
          for (size_t o = wr ? 1 : 0; o < refs.size(); ++o)
            for (uint32_t g : refs[o].first)
              if (live.count(g)) read_after.insert(g), live.erase(g);
          if (wr && !refs.empty())
            for (uint32_t g : refs.front().first) live.erase(g);
        }
        for (uint32_t g : read_after)
          if (g < 106) skip.writes.push_back(g);
        skips_.push_back(std::move(skip));
      }
      leaders.insert(target);
      if (k + 1 < insns.size()) leaders.insert(insns[k + 1].pc);
    }
    out_.program.block_of.assign(insns.size(), 0);
    uint32_t block = 0;
    for (uint32_t k = 0; k < insns.size(); ++k) {
      if (k && leaders.count(insns[k].pc)) ++block;
      out_.program.block_of[k] = block;
    }
    blocks_ = block + 1;
    if (blocks_ > 32 * kBlockWords) return fail(std::format("more than {} basic blocks", 32 * kBlockWords));
    last_leader_pc_ = *leaders.rbegin();
    return true;
  }

  // A uniform loop (backward s_cbranch_scc0/1 at k to pc `target`) per
  // lane: a GLSL loop; the SGPRs it writes live on the GPU from its head on
  // (their values at the first arrival from the scalar run), scc of its
  // compares too (sccg) - the loop ends on the GPU. Branches in it stay
  // inside; the scalar run's decisions there must not change between
  // iterations (they read no SGPR the loop writes - those are GPU-side).
  bool lane_loop(uint32_t k, uint32_t target) {
    static const bool enabled = [] {
      const char* e = std::getenv("XBEM_LANE_LOOPS");  // 0: loops make the shader wave mode
      return !e || *e != '0';
    }();
    auto& insns = out_.program.instructions;
    const std::string_view br = name_of(insns[k].insn);
    if (!enabled) return fail("loop (backward branch)");
    if (br != "s_cbranch_scc0" && br != "s_cbranch_scc1") return fail("loop (backward branch)");
    uint32_t h = 0;
    while (h < k && insns[h].pc < target) ++h;
    if (h >= k || insns[h].pc != target) return fail("loop head");
    for (const Loop& l : loops_)
      if (!(l.k < h || l.h > k)) return fail("nested loops");
    Loop loop{h, k, br == "s_cbranch_scc1", {}};
    std::set<uint32_t> writes;
    for (uint32_t i = h; i < k; ++i) {
      const rdna2::Instruction& b = insns[i].insn;
      const std::string_view bn = name_of(b);
      if (bn == "s_endpgm") return fail("loop with s_endpgm");
      if (is_branch(b)) {
        const uint32_t t = branch_target(insns[i]);
        if (t <= insns[i].pc || t > insns[k].pc) return fail("loop with a branch out of it");
        continue;
      }
      if (!is_scalar(b.format) || b.format == Format::Sopc || b.format == Format::Sopp) continue;
      const auto refs = sgpr_refs(insns[i]);
      if (!refs.empty()) writes.insert(refs.front().first.begin(), refs.front().first.end());
    }
    for (uint32_t g : writes)
      if (g < 106) loop.writes.push_back(g);
    loops_.push_back(std::move(loop));
    out_.fall_through.push_back(k);
    return true;
  }
  struct Loop {
    uint32_t h, k;  // first and last (the backward branch) instruction
    bool scc1;      // loops while scc is 1
    std::vector<uint32_t> writes;
  };
  std::vector<Loop> loops_;
  const Loop* loop_at(uint32_t idx) const {
    for (const Loop& l : loops_)
      if (idx >= l.h && idx <= l.k) return &l;
    return nullptr;
  }

  // Inside the code of a vcc branch, the SGPRs it writes live on the GPU
  // (skipped code leaves them as they were): values the scalar run computes
  // are taken from it after the instruction.
  bool forced_gpu(uint32_t g) const {
    if (const Loop* l = loop_at(index_); l && std::find(l->writes.begin(), l->writes.end(), g) != l->writes.end())
      return true;
    for (const Skip& sk : skips_)
      if (index_ > sk.k && index_ < sk.merge && std::find(sk.writes.begin(), sk.writes.end(), g) != sk.writes.end())
        return true;
    return false;
  }
  void capture_after(uint32_t first, uint32_t n) {
    const uint32_t saved = index_;
    index_ = saved + 1;
    for (uint32_t g = first; g < first + n && g < 106; ++g) {
      line(std::format("sd{} = D({}u);", g, add_slot(SlotKind::Sgpr, g, 1)));
      dyn_[g] = true;
      mask_[g] = false;
    }
    index_ = saved;
  }

  // Where the paths of vcc branches meet (instruction k): the SGPRs their
  // code wrote, as the path the GPU took left them (the scalar run went
  // through all paths: values before the code, at the end of the then
  // part, at the end).
  bool merge_skips(uint32_t) { return true; }  // (the GPU copies already hold the path taken)

  // The SGPRs each operand of an instruction names, from its disassembly
  // (front: the first operand); `second`: the operand is a special register
  // (vcc, exec, m0).
  static std::vector<std::pair<std::vector<uint32_t>, bool>> sgpr_refs(const DecodedInstruction& d) {
    std::vector<std::pair<std::vector<uint32_t>, bool>> out;
    const std::string text = rdna2::disassemble(d.insn, d.pc);
    const size_t sp = text.find(' ');
    if (sp == std::string::npos) return out;
    std::string_view rest(text);
    rest.remove_prefix(sp + 1);
    while (!rest.empty()) {
      const size_t comma = rest.find(", ");
      std::string_view op = rest.substr(0, comma);
      rest = comma == std::string_view::npos ? std::string_view() : rest.substr(comma + 2);
      while (!op.empty() && (op.front() == '-' || op.front() == '|')) op.remove_prefix(1);
      std::vector<uint32_t> regs;
      const bool special = op.starts_with("vcc") || op.starts_with("exec") || op.starts_with("m0");
      if (op.size() > 1 && op[0] == 's' && op[1] == '[') {
        unsigned a = 0, b = 0;
        if (std::sscanf(std::string(op).c_str(), "s[%u:%u]", &a, &b) == 2)
          for (unsigned g = a; g <= b; ++g) regs.push_back(g);
      } else if (op.size() > 1 && op[0] == 's' && op[1] >= '0' && op[1] <= '9') {
        regs.push_back(static_cast<uint32_t>(std::strtoul(std::string(op.substr(1)).c_str(), nullptr, 10)));
      }
      out.push_back({regs, special});
    }
    return out;
  }

  // Is the backward branch at instruction k (to pc `target`) the end of a
  // waterfall loop? Its head reads a lane's value into an SGPR
  // (v_readfirstlane_b32, after waits), and the instruction before the
  // branch turns the handled lanes off (s_andn2_wrexec / s_andn1_wrexec).
  bool waterfall(uint32_t k, uint32_t target) const {
    const auto& insns = out_.program.instructions;
    const std::string_view br = name_of(insns[k].insn);
    if (br != "s_cbranch_scc1" && br != "s_cbranch_execnz") return false;
    if (k == 0 || name_of(insns[k - 1].insn).find("_wrexec_") == std::string_view::npos) return false;
    uint32_t t = 0;
    while (t < k && insns[t].pc < target) ++t;
    if (t >= k || insns[t].pc != target) return false;
    for (uint32_t i = t; i < k && i < t + 4; ++i) {
      const std::string_view n = name_of(insns[i].insn);
      if (n == "v_readfirstlane_b32") return true;
      if (n != "s_waitcnt" && n != "s_nop" && n != "s_waitcnt_vscnt" && n != "s_waitcnt_lgkmcnt") return false;
    }
    return false;
  }

  // Wave64 or wave32: the dispatch's wave size is not in the state the
  // title gives; a program that treats EXEC as 64 bits (s_*_b64 on exec,
  // exec_hi) was built for wave64.
  void detect_wave64() {
    const auto& insns = out_.program.instructions;
    for (const DecodedInstruction& d : insns) {
      const rdna2::Instruction& i = d.insn;
      const std::string_view n = name_of(i);
      const uint32_t w0 = i.words[0];
      if (i.format == Format::Sop1 || i.format == Format::Sop2) {
        const uint32_t dst = (w0 >> 16) & 0x7f, a = w0 & 0xff, b = (w0 >> 8) & 0xff;
        const bool b64 = n.ends_with("_b64");
        if ((b64 && (dst == kExecLo || a == kExecLo || (i.format == Format::Sop2 && b == kExecLo))) || dst == kExecHi ||
            a == kExecHi || (i.format == Format::Sop2 && b == kExecHi))
          wave64_ = true;
      }
      if (i.format == Format::Vop3 && (n == "v_mbcnt_hi_u32_b32") && ((i.words[1] & 0x1ff) == kExecHi)) wave64_ = true;
    }
  }

  bool run() {
    body_.reserve(8192);
    if (wave_) return run_wave();
    // (wave64_ itself names wave-mode VGPR arrays)
    detect_wave64();
    pairs64_ = wave64_;
    wave64_ = false;
    if (!split_blocks()) return false;
    uint32_t mask_slot = 0, open_block = ~0u;
    const auto preds = block_preds();
    std::vector<std::optional<SgprState>> exits(blocks_);
    if (blocks_ > 1) {
      index_ = 0;
      mask_slot = add_slot(SlotKind::Blocks, 0, (blocks_ + 31) / 32);
    }
    for (uint32_t k = 0; k < out_.program.instructions.size(); ++k) {
      index_ = k;
      const rdna2::Instruction& insn = out_.program.instructions[k].insn;
      if (blocks_ > 1 && out_.program.block_of[k] != open_block) {
        close_guard();
        if (open_block != ~0u) line("}");
        if (open_block != ~0u) exits[open_block] = SgprState{dyn_, mask_, poison_};
        {
          // This block's SGPR kinds: those of the blocks that reach it.
          const uint32_t b = out_.program.block_of[k];
          bool first = true;
          // SGPRs GPU-side on some paths and the scalar run's on others:
          // GPU-side here, from the path the run took (a pred with this
          // block its only successor: it ran when its block bit is set).
          std::array<bool, 106> any_dyn{}, any_cpu{}, bad{};
          for (uint32_t p : preds[b]) {
            if (!exits[p]) continue;
            for (uint32_t g = 0; g < 106; ++g) {
              const SgprState& e = *exits[p];
              if (e.poison[g]) bad[g] = true;
              else if (e.dyn[g]) any_dyn[g] = true, bad[g] = bad[g] || e.mask[g];
              else {
                any_cpu[g] = true;
                if (succs_[p] != 1) bad[g] = true;
              }
            }
          }
          materialize_.clear();
          for (uint32_t g = 0; g < 106; ++g)
            if (any_dyn[g] && any_cpu[g] && !bad[g]) {
              for (uint32_t p : preds[b])
                if (exits[p] && !exits[p]->dyn[g]) materialize_.push_back({g, p});
            }
          for (uint32_t p : preds[b]) {
            if (!exits[p]) continue;
            const SgprState& e = *exits[p];
            if (first) {
              dyn_ = e.dyn, mask_ = e.mask, poison_ = e.poison;
              first = false;
              continue;
            }
            for (uint32_t g = 0; g < 106; ++g) {
              if (e.poison[g] || e.dyn[g] != dyn_[g] || (dyn_[g] && e.mask[g] != mask_[g])) {
                if (!poison_[g] && std::getenv("XBEM_POISON_DEBUG"))
                  std::fprintf(stderr, "poison s%u at +%#x: pred block %u dyn %d/%d\n", g, out_.program.instructions[k].pc, p,
                               int(e.dyn[g]), int(dyn_[g]));
                poison_[g] = true;
              }
            }
          }
        }
        for (const Loop& l : loops_)
          if (l.k + 1 == k) line("}  // loop");
        for (const Loop& l : loops_)
          if (l.h == k) {
            // Entry values of the SGPRs the loop writes (first arrival).
            for (uint32_t g : l.writes)
              if (!dyn_[g]) {
                const uint32_t slot = add_slot(SlotKind::Sgpr, g, 1);
                out_.slots.back().first_visit = true;
                line(std::format("sd{} = D({}u);", g, slot));
                dyn_[g] = true;
                mask_[g] = false;
              }
            line("for (uint it = 0u; it < 65536u; ++it) {");
          }
        open_block = out_.program.block_of[k];
        std::string extra;
        for (size_t i = 0; i < skips_.size(); ++i)
          if (const uint32_t pc = out_.program.instructions[k].pc; pc > skips_[i].from && pc < skips_[i].to)
            extra += std::format(" && !skip{}", i);
          else if (pc >= skips_[i].to && pc < skips_[i].else_to)
            extra += std::format(" && skip{}", i);
        line(std::format("if ((D({}) & {:#x}u) != 0u{}) {{", mask_slot + open_block / 32, 1u << (open_block % 32), extra));
        if (!materialize_.empty()) {
          for (const auto& [g, p] : materialize_) poison_[g] = false;
          for (const auto& [g, p] : materialize_) {
            const uint32_t slot = add_slot(SlotKind::Sgpr, g, 1);  // (as the run arrives here)
            line(std::format("if ((D({}) & {:#x}u) != 0u) sd{} = D({}u);", mask_slot + p / 32, 1u << (p % 32), g, slot));
          }
          for (const auto& [g, p] : materialize_) dyn_[g] = true, mask_[g] = false, poison_[g] = false;
          materialize_.clear();
        }
        if (!merge_skips(k)) return false;
      }
      if (is_scalar(insn.format)) {
        if (const Loop* l = loop_at(k); l && l->k == k) {
          if (!scc_dyn_ || !sccg_valid_) return fail("loop condition not from the loop's SGPRs");
          close_guard();
          line(l->scc1 ? "if (!sccg) break;" : "if (sccg) break;");
          continue;
        }
        for (size_t i = 0; i < skips_.size(); ++i)
          if (skips_[i].k == k)
            for (uint32_t g : skips_[i].writes)
              if (!dyn_[g]) {
                close_guard();
                line(std::format("sd{} = D({}u);", g, add_slot(SlotKind::Sgpr, g, 1)));
                dyn_[g] = true;
                mask_[g] = false;
              }
        for (size_t i = 0; i < skips_.size(); ++i)
          if (skips_[i].k == k) {
            close_guard();
            line(std::format("skip{} = {}subgroupAny(vcc);", i, skips_[i].nz ? "" : "!"));
            uses_vote_ = true;
          }
        if (name_of(insn) == "s_endpgm") {
          if (out_.program.instructions[k].pc >= last_leader_pc_) break;
          continue;  // later blocks are reached by branches
        }
        const size_t at = body_.size();
        if (!scalar_on_gpu(insn)) return false;
        if (insn.format != Format::Sopc && insn.format != Format::Sopp) {
          const auto refs = sgpr_refs(out_.program.instructions[k]);
          if (!refs.empty())
            for (uint32_t g : refs.front().first)
              if (g < 106) poison_[g] = false;
        }
        // (scalar code runs whatever exec is)
        if (guard_open_ && body_.size() > at) body_.insert(at, "  }\n"), guard_open_ = false;
        continue;  // runs on the CPU (unless it reads an SGPR only the GPU knows)
      }
      // DPP16 quad_perm in pixel shaders (derivatives by hand): the source
      // from the lanes of this 2x2 quad, read before the instruction and
      // outside the exec guard (all lanes of the quad take part).
      if (insn.extension == rdna2::Instruction::Extension::Dpp16 && out_.stage == ShaderStage::Pixel) {
        const uint32_t w1 = insn.words[1], ctrl = (w1 >> 8) & 0x1ff;
        if (ctrl > 0xff) return fail(std::format("DPP control {:#x}", ctrl));
        close_guard();
        const std::string sv = vreg(w1 & 0xff);
        line(std::format("{{ uint q0 = subgroupQuadBroadcast({0}, 0u), q1 = subgroupQuadBroadcast({0}, 1u), "
                         "q2 = subgroupQuadBroadcast({0}, 2u), q3 = subgroupQuadBroadcast({0}, 3u);", sv));
        line(std::format("  uint sel = ({:#x}u >> ((gl_SubgroupInvocationID & 3u) * 2u)) & 3u;", ctrl));
        line("  dppv = sel == 0u ? q0 : sel == 1u ? q1 : sel == 2u ? q2 : q3; }");
        dpp_ = uses_quad_ = true;
      }
      // Vector instructions run only in lanes exec has on (once the program
      // has changed exec - `ex`, this lane's bit as a mask).
      const size_t mark = body_.size();
      unguarded_ = false;
      if (name_of(insn) == "v_readfirstlane_b32") {
        // The value of the first active lane into an SGPR: the SGPR becomes a
        // GPU-side variable (each lane uses its own value - the title's uses
        // are uniform values that went through a VGPR).
        const uint32_t dst = (insn.words[0] >> 17) & 0xff;
        std::string a;
        if (dst >= 106 || !src(insn.words[0] & 0x1ff, insn, a)) return fail("v_readfirstlane_b32 operands");
        dyn_[dst] = true;
        mask_[dst] = false;
        line(std::format("sd{} = {};", dst, a));
      } else if (!emit(insn)) {
        return false;
      }
      // (consecutive guarded instructions share one `if`)
      if (body_.size() > mark) {
        const bool guard = exec_written_ && !unguarded_;
        if (guard && !guard_open_) body_.insert(mark, "  if (ex != 0u) {\n"), guard_open_ = true;
        else if (!guard && guard_open_) body_.insert(mark, "  }\n"), guard_open_ = false;
      }
    }
    close_guard();
    if (open_block != ~0u) line("}");
    for (const Loop& l : loops_)
      if (l.k + 1 >= out_.program.instructions.size()) line("}  // loop");
    if (poison_read_) return fail("an SGPR differs between the paths into a block: " + poison_what_);
    finish();
    return true;
  }

  // ---------------------------------------------------------- wave mode
  //
  // Compute shaders: each shader invocation is one lane of a wave32 (the
  // Vulkan subgroup, 32 wide on the target device). Scalar instructions run
  // in every lane on the same values, so SGPRs, scc, vcc and exec are
  // ordinary variables that agree across the wave; vector instructions are
  // guarded by the lane's exec bit; lane-crossing operations (compares into
  // masks, readlane) use subgroup operations outside the guards, where all
  // invocations are converged. Control flow is a block-dispatch loop, which
  // is uniform per wave - loops and divergent branches (exec masking) work.
  // Only memory the GPU cannot reach comes from the CPU: user SGPRs and
  // SMEM results (constants, descriptors) are per-dispatch slots, which needs
  // their addresses to be known on the CPU (see known_sgprs()).
  bool run_wave() {
    auto& insns = out_.program.instructions;
    detect_wave64();
    out_.compute.wave64 = wave64_;
    if (!known_sgprs()) return false;
    std::map<uint32_t, uint32_t> block_at;  // pc -> block
    std::set<uint32_t> leaders{0};
    for (uint32_t k = 0; k < insns.size(); ++k) {
      const std::string_view n = name_of(insns[k].insn);
      if (is_branch(insns[k].insn)) leaders.insert(branch_target(insns[k]));
      if ((is_branch(insns[k].insn) || n == "s_endpgm") && k + 1 < insns.size()) leaders.insert(insns[k + 1].pc);
    }
    uint32_t next = 0;
    for (uint32_t pc : leaders) block_at[pc] = next++;
    const auto block_of = [&](uint32_t pc, uint32_t& b) {
      const auto it = block_at.find(pc);
      if (it == block_at.end()) return false;
      b = it->second;
      return true;
    };
    // User SGPRs come from the dispatch.
    for (uint32_t k = 0; k < out_.compute.user_sgprs && k < 32; ++k) {
      index_ = 0;
      line(std::format("{} = D({});", sreg(k), add_slot(SlotKind::Sgpr, k, 1)));
    }
    uint32_t r = out_.compute.user_sgprs;
    for (int k = 0; k < 3; ++k)
      if (out_.compute.tgid[k]) line(std::format("{} = gl_WorkGroupID.{};", sreg(r++), "xyz"[k]));
    if (out_.compute.tg_size) line(std::format("{} = gl_NumSubgroups | (gl_SubgroupID << 6);", sreg(r++)));
    // A loop that never ends (a translation mistake or a value the GPU
    // computes differently) must not hang the GPU: on Windows the device is
    // removed after ~2 s and every later submission fails. The guard ends the
    // program after 2^15 block transitions.
    line("uint blk = 0u, guard = 0u;");
    // The guard counts blocks run (2^17 by default, XBEM_LOOP_GUARD=n for
    // 2^n): a loop that never ends would hang the GPU into a device removal
    // (~1.3 s at 2^17; GTA VI's 1a3bfbc46d1a6fbe needs more than 2^15).
    static const uint32_t limit = [] {
      const char* e = std::getenv("XBEM_LOOP_GUARD");
      const int n = e ? std::atoi(e) : 17;
      return 1u << std::clamp(n, 10, 24);
    }();
    // Vertex/pixel shaders run per vertex or pixel - millions per draw: a
    // lower limit (2^13) keeps a stuck draw below the device-removal timeout.
    // Pixel helper invocations (derivative lanes) get undefined results from
    // subgroup operations on D3D12 and can circle in waterfall loops forever:
    // they stop after 2^9 blocks.
    const uint32_t stage_limit = out_.stage == ShaderStage::Compute ? limit : std::min<uint32_t>(limit, 1u << 13);
    static const uint32_t helper_limit = [] {
      const char* e = std::getenv("XBEM_HELPER_GUARD");
      return e ? static_cast<uint32_t>(std::strtoul(e, nullptr, 10)) : 512u;
    }();
    // Blocks are emitted in program order, each as `if (blk == k)`: a
    // forward branch only sets blk (the blocks in between are skipped), a
    // backward one also restarts the loop around them. Without backward
    // branches there is no loop at all. GPU compilers handle this far
    // better than a dispatch switch inside a loop (registers stay in
    // registers; a light pass of GTA VI took 2 s per draw that way).
    // XBEM_WAVE_SWITCH=1 emits the old dispatch loop.
    static const bool use_switch = [] {
      const char* e = std::getenv("XBEM_WAVE_SWITCH");
      return e && *e == '1';
    }();
    bool backward = false;
    for (uint32_t k = 0; k < insns.size(); ++k)
      if (is_branch(insns[k].insn)) {
        uint32_t t, here = 0;
        for (const auto& [pc, b] : block_at)
          if (pc <= insns[k].pc) here = b;
        if (block_of(branch_target(insns[k]), t) && t <= here) backward = true;
      }
    const bool looped = use_switch || backward;
    const char* stop = use_switch ? " break;" : "";
    if (looped) {
      if (out_.stage == ShaderStage::Pixel)
        line(std::format("while (blk != 0xffffffffu && ++guard < {:#x}u && !(gl_HelperInvocation && guard > {}u)) {{",
                         stage_limit, helper_limit));
      else
        line(std::format("while (blk != 0xffffffffu && ++guard < {:#x}u) {{", stage_limit));
      line(std::format("if (guard == {:#x}u) {{ mem_fb().w[{}u] = {:#x}u; mem_fb().w[{}u] = blk; }}",
                       stage_limit - 1, mem::kGuardWord, out_.tag, mem::kGuardBlockWord));
    }
    if (use_switch) line("switch (blk) {");
    bool open = false;
    uint32_t current = 0;
    // A transfer to block t from block `current`.
    const auto go = [&](uint32_t t) {
      if (use_switch) return std::format("blk = {}u; break;", t);
      if (t <= current) return std::format("blk = {}u; continue;", t);
      return std::format("blk = {}u;", t);
    };
    for (uint32_t k = 0; k < insns.size(); ++k) {
      index_ = k;
      const rdna2::Instruction& insn = insns[k].insn;
      const std::string_view n = name_of(insn);
      if (block_at.count(insns[k].pc)) {
        const uint32_t b = block_at[insns[k].pc];
        if (open) line(go(b) + " }");
        current = b;
        line(use_switch ? std::format("case {}u: {{  // +{:#x}", b, insns[k].pc)
                        : std::format("if (blk == {}u) {{  // +{:#x}", b, insns[k].pc));
        open = true;
      }
      if (!open) continue;  // unreachable code after an unconditional transfer
      if (is_branch(insn)) {
        uint32_t target;
        if (!block_of(branch_target(insns[k]), target)) return fail("branch target outside the program");
        std::string cond;
        if (n == "s_branch") cond = "true";
        else if (n == "s_cbranch_scc0") cond = "!scc";
        else if (n == "s_cbranch_scc1") cond = "scc";
        else if (n == "s_cbranch_vccz") cond = wave64_ ? "(vcc_lo | vcc_hi) == 0u" : "vcc_lo == 0u";
        else if (n == "s_cbranch_vccnz") cond = wave64_ ? "(vcc_lo | vcc_hi) != 0u" : "vcc_lo != 0u";
        else if (n == "s_cbranch_execz") cond = wave64_ ? "(exec_lo | exec_hi) == 0u" : "exec_lo == 0u";
        else if (n == "s_cbranch_execnz") cond = wave64_ ? "(exec_lo | exec_hi) != 0u" : "exec_lo != 0u";
        else return fail("");
        if (cond == "true") {
          line(go(target) + " }");
          open = false;
        } else if (use_switch) {
          line(std::format("if ({}) {{ {} }}", cond, go(target)));
        } else {
          // The fall-through is the next block (a leader follows every branch).
          uint32_t next_block = 0xffffffffu;
          if (k + 1 < insns.size()) block_of(insns[k + 1].pc, next_block);
          line(std::format("if ({}) {{ {} }} else {{ {} }} }}", cond, go(target),
                           next_block == 0xffffffffu ? "blk = 0xffffffffu;" : go(next_block)));
          open = false;
        }
        continue;
      }
      if (n == "s_endpgm") {
        line(std::format("blk = 0xffffffffu;{} }}", stop));
        open = false;
        continue;
      }
      if (is_scalar(insn.format)) {
        if (!emit_scalar_wave(insn, k)) return false;
        continue;
      }
      if (!emit_vector_wave(insn)) return false;
    }
    if (open) line(std::format("blk = 0xffffffffu;{} }}", stop));
    if (use_switch) {
      line("default: blk = 0xffffffffu; break;");
      line("}");
    } else if (looped) {
      line("blk = 0xffffffffu;");  // past the last block
    }
    if (looped) line("}");
    static const bool stats = std::getenv("XBEM_PS_STATS") != nullptr;
    if (stats && out_.stage != ShaderStage::Compute) {
      // Reduced per subgroup first: one atomic per wave, not per pixel.
      const char* helper = out_.stage == ShaderStage::Pixel ? "gl_HelperInvocation" : "false";
      line(std::format("{{ bool sth = {0}; uint stg = sth ? 0u : guard; uint stm = subgroupMax(stg), sts = subgroupAdd(stg), "
                       "stc = subgroupAdd(sth ? 0u : 1u);", helper));
      line(std::format("  if (!sth && gl_SubgroupInvocationID == subgroupBallotFindLSB(subgroupBallot(!sth))) {{ MemT st = "
                       "mem_fb(); uint was = atomicMax(st.w[{}u], stm); atomicAdd(st.w[{}u], sts); atomicAdd(st.w[{}u], "
                       "stc); if (stm > was) st.w[{}u] = {:#x}u; }} }}",
                       mem::kStatWord, mem::kStatWord + 1, mem::kStatWord + 2, mem::kStatWord + 3, out_.tag));
    }
    finish_wave();
    return true;
  }

  // Vector instructions. Wave64: the code runs once per half (lanes lane0
  // and lane0 + 32), except for the lane-crossing ones that handle both
  // halves themselves; lane-mask results (post_) are stored after both.
  bool emit_vector_wave(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    post_.clear();
    const bool both = wave64_ && n != "v_readlane_b32" && n != "v_readfirstlane_b32" && n != "v_writelane_b32" &&
                      n != "ds_bpermute_b32" && n != "ds_permute_b32";
    if (both) line("for (wh = 0u; wh < 2u; ++wh) { lane = lane0 + 32u * wh;");
    if (!emit_vector_lane(insn)) return false;
    if (both) line("if (wh == 0u) cmph0 = cmpv && lane_on(); else cmph1 = cmpv && lane_on(); }");
    for (const std::string& p : post_) line(p);
    post_.clear();
    return true;
  }

  bool emit_vector_lane(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    const Vop v = vop_fields(insn);
    std::string a, b;
    // Wave64: a lane's value is in half (lane >> 5) of the pair; both
    // halves are shuffled (uniformly) and the right one taken.
    const auto from_lane = [&](uint32_t operand, const std::string& index, std::string& e) {
      if (!wave64_) {
        if (!src(operand, insn, e)) return false;
        e = std::format("subgroupShuffle({}, ({}) & 31u)", e, index);
        return true;
      }
      std::string h0, h1;
      half_ = "0";
      const bool ok = src(operand, insn, h0);
      half_ = "1";
      const bool ok1 = src(operand, insn, h1);
      half_ = "wh";
      if (!ok || !ok1) return false;
      e = std::format("((({2}) & 63u) < 32u ? subgroupShuffle({0}, ({2}) & 31u) : subgroupShuffle({1}, ({2}) & 31u))",
                      h0, h1, index);
      return true;
    };
    if (n == "v_readlane_b32") {
      if (!src(v.src[1], insn, b)) return false;
      if (!from_lane(v.src[0], b, a)) return false;
      line(std::format("{} = {};", sreg(v.dst), a));
      return true;
    }
    if (n == "v_readfirstlane_b32") {
      const uint32_t dst = (insn.words[0] >> 17) & 0xff;
      const std::string first = "(exec_lo != 0u ? uint(findLSB(exec_lo)) : exec_hi != 0u ? 32u + uint(findLSB(exec_hi)) : 0u)";
      if (!from_lane(insn.words[0] & 0x1ff, first, a)) return false;
      line(std::format("{} = {};", sreg(dst), a));
      return true;
    }
    if (n == "v_writelane_b32") {
      if (!src(v.src[0], insn, a) || !src(v.src[1], insn, b)) return false;
      if (wave64_) line(std::format("{{ uint wl = {} & 63u; {} = {}; }}", b, std::format("v{}[wl >> 5]", v.dst), a)), max_vgpr_ = std::max(max_vgpr_, v.dst + 1);
      else line(std::format("if (lane == ({} & 31u)) {} = {};", b, vreg(v.dst), a));
      return true;
    }
    if (n == "ds_bpermute_b32" || n == "ds_permute_b32") {
      const uint32_t w1 = insn.words[1];
      const uint32_t addr = w1 & 0xff, data0 = (w1 >> 8) & 0xff, vdst = (w1 >> 24) & 0xff;
      const uint32_t offset = insn.words[0] & 0xffff;
      if (n == "ds_permute_b32") return fail("ds_permute_b32");
      // bpermute: each active lane reads lane (addr + offset) / 4 (inactive sources read as 0).
      if (wave64_) {
        // Both halves shuffle (uniformly); each lane takes its source's half.
        max_vgpr_ = std::max({max_vgpr_, addr + 1, data0 + 1, vdst + 1});
        line("{ uint bsrc[2], bval[2][2];");
        line(std::format("  for (wh = 0u; wh < 2u; ++wh) bsrc[wh] = ((v{}[wh] + {}u) >> 2) & 63u;", addr, offset));
        line("  for (wh = 0u; wh < 2u; ++wh) {");
        line(std::format("    bval[wh][0] = subgroupShuffle(v{}[0], bsrc[wh] & 31u);", data0));
        line(std::format("    bval[wh][1] = subgroupShuffle(v{}[1], bsrc[wh] & 31u); }}", data0));
        line("  for (wh = 0u; wh < 2u; ++wh) { lane = lane0 + 32u * wh;");
        line(std::format("    if (lane_on()) v{}[wh] = lane_active(bsrc[wh]) ? bval[wh][bsrc[wh] >> 5] : 0u; }} }}", vdst));
        return true;
      }
      line(std::format("{{ uint src_lane = (({} + {}u) >> 2) & 31u; uint val = subgroupShuffle({}, src_lane);"
                       " bool src_on = ((exec_lo >> src_lane) & 1u) != 0u;",
                       vreg(addr), offset, vreg(data0)));
      line(std::format("  if (lane_on()) {} = src_on ? val : 0u; }}", vreg(vdst)));
      return true;
    }
    if (n == "v_permlane16_b32" || n == "v_permlanex16_b32") {
      // Lane i of each row of 16 reads lane sel[i] of its row (x16: of the
      // other row); sel[0..7] are nibbles of src1, sel[8..15] of src2.
      // op_sel: bit 0 fetch inactive lanes too, bit 1 bound control.
      std::string s0, s1, s2;
      if (!src(v.src[0], insn, s0) || !src(v.src[1], insn, s1) || !src(v.src[2], insn, s2)) return false;
      const bool fi = v.opsel & 1, bc = (v.opsel >> 1) & 1;
      line(std::format("{{ uint i = lane & 15u; uint sel = i < 8u ? ({} >> (i * 4u)) & 15u : ({} >> ((i - 8u) * 4u)) & 15u;", s1, s2));
      line(std::format("  uint from = ((lane & ~15u) ^ {}u) | sel; uint val = subgroupShuffle({}, from & 31u);",
                       n == "v_permlanex16_b32" ? 16 : 0, s0));
      line(std::format("  bool on = {} || lane_active(from);", fi ? "true" : "false"));
      line(std::format("  if (lane_on()) {} = on ? val : {}; }}", vreg(v.dst), bc ? "0u" : vreg(v.dst)));
      return true;
    }
    // Compare results (cmpv) of inactive lanes are masked where they are
    // read (ballot_store), so no reset here: it would split the lane guards.
    // XBEM_WAVE_LEGACY_GUARDS=1: the reset and one guard per instruction.
    static const bool legacy = std::getenv("XBEM_WAVE_LEGACY_GUARDS") != nullptr;
    if (legacy && (starts(n, "v_cmp") || n.find("_co_") != std::string_view::npos)) line("cmpv = false;");
    // DPP16: the source operand comes from another lane of the row (a
    // shuffle, so outside the lane guard).
    if (insn.extension == rdna2::Instruction::Extension::Dpp16) {
      const uint32_t w1 = insn.words[1];
      const uint32_t src0 = w1 & 0xff, ctrl = (w1 >> 8) & 0x1ff, bound_ctrl = (w1 >> 19) & 1;
      std::string from;
      if (ctrl <= 0xff) from = std::format("(lane & ~3u) | ((0x{:x}u >> ((lane & 3u) * 2u)) & 3u)", ctrl);
      else if (ctrl >= 0x101 && ctrl <= 0x10f) from = std::format("lane + {}u", ctrl & 15);          // row_shl
      else if (ctrl >= 0x111 && ctrl <= 0x11f) from = std::format("lane - {}u", ctrl & 15);          // row_shr
      else if (ctrl >= 0x121 && ctrl <= 0x12f) from = std::format("(lane & ~15u) | ((lane - {}u) & 15u)", ctrl & 15);  // row_ror
      else if (ctrl == 0x140) from = "(lane & ~15u) | (15u - (lane & 15u))";                          // row_mirror
      else if (ctrl == 0x141) from = "(lane & ~7u) | (7u - (lane & 7u))";                             // row_half_mirror
      else if (ctrl >= 0x150 && ctrl <= 0x15f) from = std::format("(lane & ~15u) | {}u", ctrl & 15);  // row_share
      else if (ctrl >= 0x160 && ctrl <= 0x16f) from = std::format("lane ^ {}u", ctrl & 15);          // row_xmask
      else return fail(std::format("DPP control {:#x}", ctrl));
      const bool shift = (ctrl >= 0x101 && ctrl <= 0x11f);
      line(std::format("{{ uint from = {}; dppv = subgroupShuffle({}, from & 31u);", from, vreg(src0)));
      line(std::format("  bool valid = {} && lane_active(from); if (!valid) dppv = {}; }}",
                       shift ? "((from & ~15u) == (lane & ~15u))" : "true",
                       bound_ctrl ? "0u" : vreg(v.dst)));
      dpp_ = true;
    } else if (insn.extension == rdna2::Instruction::Extension::Dpp8) {
      // DPP8: lane i of each group of 8 reads lane sel[i] (3 bits each from
      // bit 8); operand 234 (FI) also reads inactive lanes, 233 gets 0 there.
      const uint32_t w1 = insn.words[1];
      const bool fi = (insn.words[0] & 0x1ff) == 0xEA || (insn.words[0] & 0xff) == 0xEA;
      line(std::format("{{ uint from = (lane & ~7u) | (({:#x}u >> ((lane & 7u) * 3u)) & 7u); dppv = subgroupShuffle({}, from & 31u);",
                       w1 >> 8, vreg(w1 & 0xff)));
      if (!fi) line("  if (!lane_active(from)) dppv = 0u;");
      line("}");
      dpp_ = true;
    }
    // Consecutive vector instructions share one guard (nothing between
    // them changes exec): a separate branch per instruction made programs
    // with tens of thousands of them that drivers take minutes to build.
    static const std::string kGuardEnd = "  }  // lanes\n";
    if (!legacy && body_.ends_with(kGuardEnd)) body_.resize(body_.size() - kGuardEnd.size());
    else line("if (lane_on()) {");
    post_.clear();
    bool ok;
    switch (insn.format) {
      case Format::Ds: ok = emit_ds(insn); break;
      case Format::Mubuf: ok = emit_mubuf(insn); break;
      case Format::Mtbuf: ok = emit_mtbuf(insn); break;
      case Format::Mimg: ok = emit_mimg(insn); break;
      case Format::Global: ok = emit_global(insn); break;
      default: ok = emit(insn); break;
    }
    if (!ok) return false;
    line("}  // lanes");
    return true;
  }

  // A 64-bit scalar operand as a uint64_t expression (inline constants sign-extend).
  bool src64(uint32_t s, const rdna2::Instruction& insn, std::string& e) {
    uint32_t c;
    if (s == kLiteral) return e = std::format("uint64_t({:#x}u)", insn.literal), true;
    if (inline_constant(s, c)) {
      if (s >= 240) return fail("64-bit float inline constant");
      return e = std::format("uint64_t(int64_t(int({:#x}u)))", c), true;
    }
    if (s == kScc) return e = "uint64_t(scc)", true;
    if (s < 106 || s == kVccLo || s == kExecLo) {
      e = std::format("packUint2x32(uvec2({}, {}))", sreg(s), sreg(s + 1));
      return true;
    }
    if (s == kNull) return e = "uint64_t(0)", true;
    return fail(std::format("64-bit operand {}", s));
  }
  void set64(uint32_t d, const std::string& value) {
    line(std::format("{{ uvec2 t64 = unpackUint2x32({}); {} = t64.x; {} = t64.y; }}", value, sreg(d), sreg(d + 1)));
  }

  bool emit_scalar_wave(const rdna2::Instruction& insn, uint32_t k) {
    const std::string_view n = name_of(insn);
    const uint32_t w0 = insn.words[0], w1 = insn.words[1];
    std::string a, b;
    switch (insn.format) {
      case Format::Sopp: {
        if (n == "s_barrier") line("barrier();");
        // waits, hints, messages, priorities: nothing to do
        return true;
      }
      case Format::Smem: {
        const uint32_t sdata = (w0 >> 6) & 0x7f;
        if (n == "s_dcache_inv" || n == "s_gl1_inv" || n == "s_dcache_wb") return true;
        if (n == "s_memtime" || n == "s_memrealtime") {
          line(std::format("{} = 0u; {} = 0u;", sreg(sdata), sreg(sdata + 1)));
          return true;
        }
        int words = 1;
        if (n.ends_with("x2")) words = 2;
        else if (n.ends_with("x4")) words = 4;
        else if (n.ends_with("x8")) words = 8;
        else if (n.ends_with("x16")) words = 16;
        if (!starts(n, "s_load_dword") && !starts(n, "s_buffer_load_dword")) return fail("");
        if (gpu_load_.count(k)) {
          const uint32_t sbase = (w0 & 0x3f) * 2, soffset = (w1 >> 25) & 0x7f;
          const uint32_t imm = w1 & 0x1fffff;
          std::string so;
          if (!src(soffset, insn, so)) return false;
          const bool buffer = starts(n, "s_buffer");
          // s_load: a 64-bit address; s_buffer_load: a V# (48-bit base, records in dword 2).
          line(std::format("{{ uint off = ({} + {:#x}u) & ~3u; uint64_t a = packUint2x32(uvec2({}, {})) + uint64_t(off);", so,
                           imm, sreg(sbase), buffer ? std::format("{} & 0xffffu", sreg(sbase + 1)) : sreg(sbase + 1)));
          for (int i = 0; i < words; ++i)
            line(buffer ? std::format("  {} = off + {}u < {} ? ld32(a + {}ul) : 0u;", sreg(sdata + i), i * 4 + 3, sreg(sbase + 2), i * 4)
                        : std::format("  {} = ld32(a + {}ul);", sreg(sdata + i), i * 4));
          line("}");
          return true;
        }
        if (gpu_smem_.count(k)) {
          const uint32_t sbase = (w0 & 0x3f) * 2, soffset = (w1 >> 25) & 0x7f;
          const uint32_t imm = w1 & 0x1fffff;
          const uint32_t buf = add_slot(SlotKind::Buffer, sbase, 5);
          std::string so;
          if (!src(soffset, insn, so)) return false;
          line(std::format("{{ uint off = ({} + {:#x}u) & ~3u; uint64_t a = packUint2x32(uvec2(D({}), D({} + 1u))) + uint64_t(off);",
                           so, imm, buf, buf));
          for (int i = 0; i < words; ++i)
            line(std::format("  {} = off + {}u < D({} + 3u) ? ld32(a + {}ul) : 0u;", sreg(sdata + i), i * 4 + 3, buf, i * 4));
          line("}");
          return true;
        }
        // The CPU performs the load (its address is known there): the words
        // come in as slots captured right after this instruction.
        index_ = k + 1;
        for (int i = 0; i < words; ++i)
          line(std::format("{} = D({});", sreg(sdata + i), add_slot(SlotKind::Sgpr, sdata + i, 1)));
        index_ = k;
        return true;
      }
      case Format::Sopk: {
        const uint32_t dst = (w0 >> 16) & 0x7f;
        const int32_t imm = static_cast<int16_t>(w0 & 0xffff);
        const std::string d = sreg(dst);
        const std::string si = std::format("int({})", imm), ui = std::format("{:#x}u", static_cast<uint32_t>(w0 & 0xffff));
        if (n == "s_movk_i32") line(std::format("{} = uint({});", d, si));
        else if (n == "s_cmovk_i32") line(std::format("if (scc) {} = uint({});", d, si));
        else if (n == "s_addk_i32")
          line(std::format("{{ int o = int({0}); int r = o + {1}; scc = ((o >= 0) == ({1} >= 0)) && ((r >= 0) != (o >= 0)); {0} = uint(r); }}", d, si));
        else if (n == "s_mulk_i32") line(std::format("{0} = uint(int({0}) * {1});", d, si));
        else if (starts(n, "s_cmpk_")) {
          static const std::pair<std::string_view, const char*> kOps[] = {
              {"eq", "=="}, {"lg", "!="}, {"gt", ">"}, {"ge", ">="}, {"lt", "<"}, {"le", "<="}};
          const std::string_view rest = n.substr(7);
          const std::string_view op = rest.substr(0, 2), type = rest.substr(3);
          const char* c = nullptr;
          for (const auto& [kk, o] : kOps)
            if (op == kk) c = o;
          if (!c) return fail("");
          if (type == "i32") line(std::format("scc = int({}) {} {};", d, c, si));
          else line(std::format("scc = {} {} {};", d, c, ui));
        } else if (n == "s_getreg_b32") line(std::format("{} = 0u;", d));
        else if (n == "s_setreg_b32" || n == "s_setreg_imm32_b32" || n == "s_waitcnt_vscnt" || n == "s_waitcnt_vmcnt" ||
                 n == "s_waitcnt_expcnt" || n == "s_waitcnt_lgkmcnt" || n == "s_version")
          ;
        else return fail("");
        return true;
      }
      case Format::Sopc: {
        const uint32_t s0 = w0 & 0xff, s1 = (w0 >> 8) & 0xff;
        if (n == "s_cmp_eq_u64" || n == "s_cmp_lg_u64") {
          if (!src64(s0, insn, a) || !src64(s1, insn, b)) return false;
          line(std::format("scc = {} {} {};", a, n == "s_cmp_eq_u64" ? "==" : "!=", b));
          return true;
        }
        if (n == "s_bitcmp0_b64" || n == "s_bitcmp1_b64") {
          if (!src64(s0, insn, a) || !src(s1, insn, b)) return false;
          line(std::format("scc = (({} >> ({} & 63u)) & uint64_t(1)) {} uint64_t(0);", a, b, n == "s_bitcmp1_b64" ? "!=" : "=="));
          return true;
        }
        if (!src(s0, insn, a) || !src(s1, insn, b)) return false;
        static const std::pair<std::string_view, const char*> kOps[] = {
            {"eq", "=="}, {"lg", "!="}, {"gt", ">"}, {"ge", ">="}, {"lt", "<"}, {"le", "<="}};
        if (n == "s_bitcmp0_b32" || n == "s_bitcmp1_b32") {
          line(std::format("scc = (({} >> ({} & 31u)) & 1u) {} 0u;", a, b, n == "s_bitcmp1_b32" ? "!=" : "=="));
          return true;
        }
        if (!starts(n, "s_cmp_")) return fail("");
        const std::string_view op = n.substr(6, 2), type = n.substr(9);
        const char* c = nullptr;
        for (const auto& [kk, o] : kOps)
          if (op == kk) c = o;
        if (!c) return fail("");
        if (type == "i32") line(std::format("scc = int({}) {} int({});", a, c, b));
        else line(std::format("scc = {} {} {};", a, c, b));
        return true;
      }
      case Format::Sop1: return emit_sop1_wave(insn);
      case Format::Sop2: return emit_sop2_wave(insn);
      default: return fail("");
    }
  }

  bool emit_sop1_wave(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    const uint32_t w0 = insn.words[0], dst = (w0 >> 16) & 0x7f, s0 = w0 & 0xff;
    const std::string d = sreg(dst);
    std::string a;
    // exec manipulation: (and|or|xor|andn1|andn2|orn1|orn2|nand|nor|xnor)_saveexec, (andn1|andn2)_wrexec
    if (n.find("_saveexec_") != std::string_view::npos || n.find("_wrexec_") != std::string_view::npos) {
      if (!src(s0, insn, a)) return false;
      const std::string_view op = n.substr(2, n.find('_', 2) - 2);
      if (wave64_ && n.ends_with("_b64")) {
        // The 64-lane form: exec and the operand as 64-bit masks.
        std::string a64;
        if (!src64(s0, insn, a64)) return false;
        const std::string x = "ex64";
        std::string e;
        if (op == "and") e = std::format("{} & {}", a64, x);
        else if (op == "or") e = std::format("{} | {}", a64, x);
        else if (op == "xor") e = std::format("{} ^ {}", a64, x);
        else if (op == "andn1") e = std::format("~{} & {}", a64, x);
        else if (op == "andn2") e = std::format("{} & ~{}", a64, x);
        else if (op == "orn1") e = std::format("~{} | {}", a64, x);
        else if (op == "orn2") e = std::format("{} | ~{}", a64, x);
        else if (op == "nand") e = std::format("~({} & {})", a64, x);
        else if (op == "nor") e = std::format("~({} | {})", a64, x);
        else if (op == "xnor") e = std::format("~({} ^ {})", a64, x);
        else return fail("");
        const bool wr = n.find("_wrexec_") != std::string_view::npos;
        line(std::format("{{ uint64_t ex64 = packUint2x32(uvec2(exec_lo, exec_hi)); uint64_t r64 = ({}) & "
                         "packUint2x32(uvec2(wave_lanes, wave_lanes_hi)); uvec2 o = unpackUint2x32({});",
                         e, wr ? "r64" : "ex64"));
        line(std::format("  exec_lo = uint(r64); exec_hi = uint(r64 >> 32); scc = r64 != uint64_t(0); {} = o.x; {} = o.y; }}",
                         d, sreg(dst + 1)));
        return true;
      }
      std::string e;
      if (op == "and") e = std::format("{} & exec_lo", a);
      else if (op == "or") e = std::format("{} | exec_lo", a);
      else if (op == "xor") e = std::format("{} ^ exec_lo", a);
      else if (op == "andn1") e = std::format("~{} & exec_lo", a);
      else if (op == "andn2") e = std::format("{} & ~exec_lo", a);
      else if (op == "orn1") e = std::format("~{} | exec_lo", a);
      else if (op == "orn2") e = std::format("{} | ~exec_lo", a);
      else if (op == "nand") e = std::format("~({} & exec_lo)", a);
      else if (op == "nor") e = std::format("~({} | exec_lo)", a);
      else if (op == "xnor") e = std::format("~({} ^ exec_lo)", a);
      else return fail("");
      const bool wide = n.ends_with("_b64");
      if (n.find("_wrexec_") != std::string_view::npos) {
        line(std::format("exec_lo = ({}) & wave_lanes; scc = exec_lo != 0u; {} = exec_lo;", e, d));
      } else {
        line(std::format("{{ uint old = exec_lo; exec_lo = ({}) & wave_lanes; scc = exec_lo != 0u; {} = old; }}", e, d));
      }
      if (wide) line(std::format("{} = 0u;", sreg(dst + 1)));
      return true;
    }
    if (n == "s_getpc_b64") {
      // The CPU knows the program's address (ScalarRun::code_address):
      // the value arrives as slots captured right after this instruction.
      ++index_;
      line(std::format("{} = D({});", sreg(dst), add_slot(SlotKind::Sgpr, dst, 1)));
      line(std::format("{} = D({});", sreg(dst + 1), add_slot(SlotKind::Sgpr, dst + 1, 1)));
      --index_;
      return true;
    }
    if (n == "s_bitreplicate_b64_b32") {
      // Every bit of the source twice (bit i -> bits 2i and 2i + 1).
      if (!src(s0, insn, a)) return false;
      line(std::format("{{ uint x = {}, lo = 0u, hi = 0u;", a));
      line("  for (uint i = 0u; i < 16u; ++i) { lo |= ((x >> i) & 1u) * (3u << (2u * i)); hi |= ((x >> (i + 16u)) & 1u) * (3u << (2u * i)); }");
      set64(dst, "packUint2x32(uvec2(lo, hi))");
      line("}");
      return true;
    }
    if (n.ends_with("_b64") && n != "s_bcnt1_i32_b64" && n != "s_bcnt0_i32_b64" && n != "s_ff1_i32_b64" &&
        n != "s_ff0_i32_b64" && n != "s_flbit_i32_b64") {
      if (!src64(s0, insn, a)) return false;
      if (n == "s_mov_b64") return set64(dst, a), true;
      if (n == "s_cmov_b64") return line("if (scc) {"), set64(dst, a), line("}"), true;
      if (n == "s_not_b64") return line(std::format("{{ uint64_t r = ~{}; scc = r != uint64_t(0);", a)), set64(dst, "r"), line("}"), true;
      if (n == "s_wqm_b64") {
        line(std::format("{{ uvec2 m = unpackUint2x32({}); uvec2 q = m | (m >> 1u) | (m >> 2u) | (m >> 3u); q &= uvec2(0x11111111u); q *= 15u;", a));
        line("  scc = any(notEqual(q, uvec2(0u)));");
        set64(dst, "packUint2x32(q)");
        line("}");
        return true;
      }
      if (n == "s_brev_b64") {
        line(std::format("{{ uvec2 m = unpackUint2x32({});", a));
        set64(dst, "packUint2x32(uvec2(bitfieldReverse(m.y), bitfieldReverse(m.x)))");
        line("}");
        return true;
      }
      return fail("");
    }
    if (!src(s0, insn, a)) return false;
    if (n == "s_mov_b32") line(std::format("{} = {};", d, a));
    else if (n == "s_cmov_b32") line(std::format("if (scc) {} = {};", d, a));
    else if (n == "s_not_b32") line(std::format("{0} = ~{1}; scc = {0} != 0u;", d, a));
    else if (n == "s_wqm_b32")
      line(std::format("{{ uint m = {1}; uint q = (m | (m >> 1u) | (m >> 2u) | (m >> 3u)) & 0x11111111u; {0} = q * 15u; scc = {0} != 0u; }}", d, a));
    else if (n == "s_brev_b32") line(std::format("{} = bitfieldReverse({});", d, a));
    else if (n == "s_bcnt0_i32_b32") line(std::format("{0} = uint(32 - bitCount({1})); scc = {0} != 0u;", d, a));
    else if (n == "s_bcnt1_i32_b32") line(std::format("{0} = uint(bitCount({1})); scc = {0} != 0u;", d, a));
    else if (n == "s_bcnt1_i32_b64") {
      std::string a64;
      if (!src64(s0, insn, a64)) return false;
      line(std::format("{{ uvec2 m = unpackUint2x32({1}); {0} = uint(bitCount(m.x) + bitCount(m.y)); scc = {0} != 0u; }}", d, a64));
    } else if (n == "s_ff1_i32_b32") line(std::format("{} = uint(findLSB({}));", d, a));
    else if (n == "s_ff0_i32_b32") line(std::format("{} = uint(findLSB(~{}));", d, a));
    else if (n == "s_ff1_i32_b64") {
      std::string a64;
      if (!src64(s0, insn, a64)) return false;
      line(std::format("{{ uvec2 m = unpackUint2x32({1}); {0} = m.x != 0u ? uint(findLSB(m.x)) : m.y != 0u ? uint(findLSB(m.y)) + 32u : 0xffffffffu; }}", d, a64));
    } else if (n == "s_flbit_i32_b64") {
      // Leading zeros counted from bit 63.
      std::string a64;
      if (!src64(s0, insn, a64)) return false;
      line(std::format("{{ uvec2 m = unpackUint2x32({1}); {0} = m.y != 0u ? uint(31 - findMSB(m.y)) : m.x != 0u ? uint(63 - findMSB(m.x)) : 0xffffffffu; }}", d, a64));
    } else if (n == "s_flbit_i32_b32") line(std::format("{{ uint m = {1}; {0} = m == 0u ? 0xffffffffu : uint(31 - findMSB(m)); }}", d, a));
    else if (n == "s_flbit_i32") line(std::format("{{ int m = int({1}); {0} = (m == 0 || m == -1) ? 0xffffffffu : uint(31 - findMSB(m)); }}", d, a));
    else if (n == "s_sext_i32_i8") line(std::format("{} = uint(bitfieldExtract(int({}), 0, 8));", d, a));
    else if (n == "s_sext_i32_i16") line(std::format("{} = uint(bitfieldExtract(int({}), 0, 16));", d, a));
    else if (n == "s_bitset0_b32") line(std::format("{0} &= ~(1u << ({1} & 31u));", d, a));
    else if (n == "s_bitset1_b32") line(std::format("{0} |= 1u << ({1} & 31u);", d, a));
    else if (n == "s_abs_i32") line(std::format("{0} = uint(abs(int({1}))); scc = {0} != 0u;", d, a));
    else if (n == "s_quadmask_b32")
      line(std::format("{{ uint m = {1}, r = 0u; for (int i = 0; i < 8; ++i) if (((m >> (i * 4)) & 15u) != 0u) r |= 1u << i; {0} = r; scc = r != 0u; }}", d, a));
    else return fail("");
    return true;
  }

  bool emit_sop2_wave(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    const uint32_t w0 = insn.words[0], dst = (w0 >> 16) & 0x7f, s0 = w0 & 0xff, s1 = (w0 >> 8) & 0xff;
    std::string a, b;
    const std::string d = sreg(dst);
    if (n.ends_with("_b64") || n.ends_with("_u64") || n.ends_with("_i64")) {
      if (n == "s_lshl_b64" || n == "s_lshr_b64" || n == "s_ashr_i64" || n == "s_bfe_u64" || n == "s_bfe_i64") {
        if (!src64(s0, insn, a) || !src(s1, insn, b)) return false;
        std::string e;
        if (n == "s_lshl_b64") e = std::format("{} << ({} & 63u)", a, b);
        else if (n == "s_lshr_b64") e = std::format("{} >> ({} & 63u)", a, b);
        else if (n == "s_ashr_i64") e = std::format("uint64_t(int64_t({}) >> ({} & 63u))", a, b);
        else return fail("");
        line(std::format("{{ uint64_t r = {}; scc = r != uint64_t(0);", e));
        set64(dst, "r");
        line("}");
        return true;
      }
      if (n == "s_bfm_b64") {
        if (!src(s0, insn, a) || !src(s1, insn, b)) return false;
        line(std::format("{{ uint w = {} & 63u; uint64_t r = (w == 0u ? uint64_t(0) : (uint64_t(0xffffffffffffffffUL) >> (64u - w))) << ({} & 63u);", a, b));
        set64(dst, "r");
        line("}");
        return true;
      }
      if (!src64(s0, insn, a) || !src64(s1, insn, b)) return false;
      std::string e;
      bool sets_scc = true;
      if (n == "s_and_b64") e = std::format("{} & {}", a, b);
      else if (n == "s_or_b64") e = std::format("{} | {}", a, b);
      else if (n == "s_xor_b64") e = std::format("{} ^ {}", a, b);
      else if (n == "s_andn2_b64") e = std::format("{} & ~{}", a, b);
      else if (n == "s_orn2_b64") e = std::format("{} | ~{}", a, b);
      else if (n == "s_nand_b64") e = std::format("~({} & {})", a, b);
      else if (n == "s_nor_b64") e = std::format("~({} | {})", a, b);
      else if (n == "s_xnor_b64") e = std::format("~({} ^ {})", a, b);
      else if (n == "s_cselect_b64") e = std::format("scc ? {} : {}", a, b), sets_scc = false;
      else return fail("");
      line(std::format("{{ uint64_t r = {};{}", e, sets_scc ? " scc = r != uint64_t(0);" : ""));
      set64(dst, "r");
      line("}");
      return true;
    }
    if (!src(s0, insn, a) || !src(s1, insn, b)) return false;
    // Results go through a temporary: the destination may be a source.
    std::string e, scc;
    if (n == "s_add_u32") e = std::format("{} + {}", a, b), scc = std::format("r < {}", a);
    else if (n == "s_addc_u32") e = std::format("{} + {} + uint(scc)", a, b), scc = std::format("(uint64_t({}) + uint64_t({}) + uint64_t(scc)) > uint64_t(0xffffffffu)", a, b);
    else if (n == "s_sub_u32") e = std::format("{} - {}", a, b), scc = std::format("{} > {}", b, a);
    else if (n == "s_subb_u32") e = std::format("{} - {} - uint(scc)", a, b), scc = std::format("uint64_t({}) + uint64_t(scc) > uint64_t({})", b, a);
    else if (n == "s_add_i32") e = std::format("uint(int({}) + int({}))", a, b), scc = std::format("((int({0}) >= 0) == (int({1}) >= 0)) && ((int(r) >= 0) != (int({0}) >= 0))", a, b);
    else if (n == "s_sub_i32") e = std::format("uint(int({}) - int({}))", a, b), scc = std::format("((int({0}) >= 0) != (int({1}) >= 0)) && ((int(r) >= 0) != (int({0}) >= 0))", a, b);
    else if (n == "s_mul_i32") e = std::format("uint(int({}) * int({}))", a, b);
    else if (n == "s_mul_hi_u32") e = std::format("uint((uint64_t({}) * uint64_t({})) >> 32)", a, b);
    else if (n == "s_mul_hi_i32") e = std::format("uint((int64_t(int({})) * int64_t(int({}))) >> 32)", a, b);
    else if (n == "s_and_b32") e = std::format("{} & {}", a, b), scc = "r != 0u";
    else if (n == "s_or_b32") e = std::format("{} | {}", a, b), scc = "r != 0u";
    else if (n == "s_xor_b32") e = std::format("{} ^ {}", a, b), scc = "r != 0u";
    else if (n == "s_andn2_b32") e = std::format("{} & ~{}", a, b), scc = "r != 0u";
    else if (n == "s_orn2_b32") e = std::format("{} | ~{}", a, b), scc = "r != 0u";
    else if (n == "s_nand_b32") e = std::format("~({} & {})", a, b), scc = "r != 0u";
    else if (n == "s_nor_b32") e = std::format("~({} | {})", a, b), scc = "r != 0u";
    else if (n == "s_xnor_b32") e = std::format("~({} ^ {})", a, b), scc = "r != 0u";
    else if (n == "s_lshl_b32") e = std::format("{} << ({} & 31u)", a, b), scc = "r != 0u";
    else if (n == "s_lshr_b32") e = std::format("{} >> ({} & 31u)", a, b), scc = "r != 0u";
    else if (n == "s_ashr_i32") e = std::format("uint(int({}) >> int({} & 31u))", a, b), scc = "r != 0u";
    else if (n == "s_min_u32") e = std::format("min({}, {})", a, b), scc = std::format("{} < {}", a, b);
    else if (n == "s_max_u32") e = std::format("max({}, {})", a, b), scc = std::format("{} > {}", a, b);
    else if (n == "s_min_i32") e = std::format("uint(min(int({}), int({})))", a, b), scc = std::format("int({}) < int({})", a, b);
    else if (n == "s_max_i32") e = std::format("uint(max(int({}), int({})))", a, b), scc = std::format("int({}) > int({})", a, b);
    else if (n == "s_cselect_b32") e = std::format("scc ? {} : {}", a, b);
    else if (n == "s_bfm_b32") e = std::format("bitfieldInsert(0u, 0xffffffffu, int({1} & 31u), int({0} & 31u))", a, b);
    else if (n == "s_bfe_u32")
      e = std::format("(({1} >> 16) & 0x7fu) == 0u ? 0u : bitfieldExtract({0}, int({1} & 31u), int(min((({1} >> 16) & 0x7fu), 32u - ({1} & 31u))))", a, b), scc = "r != 0u";
    else if (n == "s_bfe_i32")
      e = std::format("(({1} >> 16) & 0x7fu) == 0u ? 0u : uint(bitfieldExtract(int({0}), int({1} & 31u), int(min((({1} >> 16) & 0x7fu), 32u - ({1} & 31u)))))", a, b), scc = "r != 0u";
    else if (n == "s_lshl1_add_u32" || n == "s_lshl2_add_u32" || n == "s_lshl3_add_u32" || n == "s_lshl4_add_u32") {
      const int sh = n[6] - '0';
      e = std::format("({} << {}u) + {}", a, sh, b);
      scc = std::format("(uint64_t({}) << {}) + uint64_t({}) > uint64_t(0xffffffffu)", a, sh, b);
    } else if (n == "s_pack_ll_b32_b16") e = std::format("({} & 0xffffu) | ({} << 16)", a, b);
    else if (n == "s_pack_lh_b32_b16") e = std::format("({} & 0xffffu) | ({} & 0xffff0000u)", a, b);
    else if (n == "s_pack_hh_b32_b16") e = std::format("({} >> 16) | ({} & 0xffff0000u)", a, b);
    else if (n == "s_absdiff_i32") e = std::format("uint(abs(int({}) - int({})))", a, b), scc = "r != 0u";
    else return fail("");
    line(std::format("{{ uint r = {};{} {} = r; }}", e, scc.empty() ? "" : std::format(" scc = {};", scc), d));
    return true;
  }

  // Which SGPRs the CPU can know (in program order, ignoring branches):
  // user SGPRs, constants, SMEM results and scalar arithmetic on known
  // values - nothing derived from lane data (compares, readlane), the
  // workgroup id or exec, and at a loop's head nothing the loop writes
  // (values carried round the loop; values the body computes from known
  // inputs are the same every iteration). SMEM addresses and
  // the descriptors of vector memory instructions must be known: the CPU
  // performs those loads and turns descriptors into bindless indices.
  bool known_sgprs() {
    auto& insns = out_.program.instructions;
    std::array<bool, 128> known{};
    std::map<uint32_t, std::array<bool, 128>> loop_writes;  // loop head pc -> SGPRs the loop writes
    const auto scalar_dsts = [](const rdna2::Instruction& i, uint32_t& d, uint32_t& count) {
      const std::string_view n = name_of(i);
      const uint32_t w0 = i.words[0];
      count = 0;
      switch (i.format) {
        case Format::Sop1: case Format::Sop2:
          d = (w0 >> 16) & 0x7f;
          count = (n.ends_with("_b64") || n.ends_with("_u64") || n.ends_with("_i64")) &&
                          !starts(n, "s_bcnt") && !starts(n, "s_ff") && !starts(n, "s_flbit") && !starts(n, "s_bitcmp")
                      ? 2 : 1;
          break;
        case Format::Sopk:
          d = (w0 >> 16) & 0x7f;
          count = starts(n, "s_cmpk_") ? 0 : 1;
          break;
        case Format::Smem: {
          d = (w0 >> 6) & 0x7f;
          count = n.ends_with("x16") ? 16 : n.ends_with("x8") ? 8 : n.ends_with("x4") ? 4 : n.ends_with("x2") ? 2 : 1;
          if (!starts(n, "s_load") && !starts(n, "s_buffer_load")) count = starts(n, "s_mem") ? 2 : 0;
          break;
        }
        case Format::Vop3: case Format::Vop1:
          if (n == "v_readlane_b32") d = i.words[0] & 0xff, count = 1;
          else if (n == "v_readfirstlane_b32") d = (w0 >> 17) & 0xff, count = 1;
          else if (i.format == Format::Vop3 && starts(n, "v_cmp")) d = w0 & 0xff, count = 2;  // VOP3a: vdst
          break;
        case Format::Vopc:  // SDWA: an SGPR destination when SD is set
          if ((w0 & 0x1ff) == 0xf9 && ((i.words[1] >> 15) & 1)) d = (i.words[1] >> 8) & 0x7f, count = 1;
          break;
        default: break;
      }
    };
    for (uint32_t k = 0; k < insns.size(); ++k) {
      if (!is_branch(insns[k].insn)) continue;
      const uint32_t target = branch_target(insns[k]);
      if (target > insns[k].pc) continue;
      auto& w = loop_writes[target];
      for (uint32_t j = 0; j <= k; ++j) {
        if (insns[j].pc < target) continue;
        uint32_t d, c;
        scalar_dsts(insns[j].insn, d, c);
        for (uint32_t x = d; x < d + c && x < 128; ++x) w[x] = true;
      }
    }
    std::array<bool, 128> loopy{};  // (nothing is unknown merely for being written in a loop)
    for (uint32_t k = 0; k < out_.compute.user_sgprs && k < 128; ++k) known[k] = true;
    bool scc_known = false;
    const auto is_known = [&](uint32_t s, bool wide) {
      uint32_t c;
      if (s == kLiteral || inline_constant(s, c) || s == kNull) return true;
      if (s == kScc) return scc_known;
      if (s >= 128) return false;
      return known[s] && (!wide || (s + 1 < 128 && known[s + 1]));
    };
    for (uint32_t k = 0; k < insns.size(); ++k) {
      index_ = k;
      if (const auto it = loop_writes.find(insns[k].pc); it != loop_writes.end()) {
        for (uint32_t x = 0; x < 128; ++x)
          if (it->second[x]) known[x] = false;
        scc_known = false;
      }
      const rdna2::Instruction& i = insns[k].insn;
      const std::string_view n = name_of(i);
      const uint32_t w0 = i.words[0], w1 = i.words[1];
      if (i.format == Format::Smem) {
        uint32_t d, c;
        scalar_dsts(i, d, c);
        if (starts(n, "s_load") || starts(n, "s_buffer_load")) {
          const uint32_t sbase = (w0 & 0x3f) * 2, soffset = (w1 >> 25) & 0x7f;
          const bool buffer = starts(n, "s_buffer");
          bool base_known = true;
          for (uint32_t x = sbase; x < sbase + (buffer ? 4 : 2); ++x) base_known = base_known && is_known(x, false);
          const bool offset_known = soffset == kNull || is_known(soffset, false);
          // Loads whose address the CPU cannot compute run on the GPU (which
          // reads guest memory through its copy): a buffer load at a GPU-side
          // offset reads through a CPU-resolved Buffer slot, anything else
          // from the SGPR values themselves.
          if (!base_known) gpu_load_.insert(k);
          else if (!offset_known) (buffer ? gpu_smem_ : gpu_load_).insert(k);
        }
        for (uint32_t x = d; x < d + c && x < 128; ++x)
          known[x] = !loopy[x] && !gpu_smem_.count(k) && !gpu_load_.count(k);
        continue;
      }
      if (i.format == Format::Sop1 || i.format == Format::Sop2 || i.format == Format::Sopk || i.format == Format::Sopc) {
        const bool wide = n.ends_with("_b64") || n.ends_with("_u64") || n.ends_with("_i64");
        bool in = true;
        if (i.format == Format::Sop1) in = is_known(w0 & 0xff, wide && !starts(n, "s_bcnt") && !starts(n, "s_ff"));
        else if (i.format == Format::Sop2 || i.format == Format::Sopc) {
          const bool shift = starts(n, "s_lshl_b64") || starts(n, "s_lshr_b64") || starts(n, "s_ashr_i64") || starts(n, "s_bitcmp");
          in = is_known(w0 & 0xff, wide) && is_known((w0 >> 8) & 0xff, wide && !shift);
        } else if (i.format == Format::Sopk && n != "s_movk_i32") in = is_known((w0 >> 16) & 0x7f, false);
        if (n.find("cselect") != std::string_view::npos || n == "s_addc_u32" || n == "s_subb_u32" || starts(n, "s_cmov"))
          in = in && scc_known;
        if (n.find("exec") != std::string_view::npos) in = false;
        // Only what the CPU interpreter evaluates.
        ScalarRun probe;
        probe.read = [](uint64_t, void*, size_t) { return false; };
        probe.code_address = uint64_t{1} << 63;  // s_getpc_b64: the renderer provides it
        bool pscc = false, pstop = false;
        if (!scalar_step(i, probe, pscc, pstop)) in = false;
        uint32_t d, c;
        scalar_dsts(i, d, c);
        for (uint32_t x = d; x < d + c && x < 128; ++x) known[x] = in && !loopy[x];
        if (i.format == Format::Sopc || n.find("cmpk") != std::string_view::npos ||
            (i.format != Format::Sopk && n != "s_mov_b32" && n != "s_mov_b64" && n != "s_cselect_b32" && n != "s_cselect_b64" &&
             n != "s_brev_b32" && n != "s_movk_i32" && n != "s_mul_i32"))
          scc_known = in;
        continue;
      }
      if (i.format == Format::Mubuf || i.format == Format::Mtbuf || i.format == Format::Mimg) {
        const uint32_t srsrc = ((w1 >> 16) & 0x1f) * 4;
        const uint32_t words = i.format == Format::Mimg ? 8 : 4;
        for (uint32_t x = srsrc; x < srsrc + words; ++x)
          if (!is_known(x, false)) {
            // A buffer descriptor only the GPU knows holds a guest address
            // the GPU can use as it is.
            // An image descriptor only the GPU knows is looked up in the
            // renderer's table of descriptors (desc_lookup).
            gpu_desc_.insert(k);
            break;
          }
        if (i.format == Format::Mimg && (starts(n, "image_sample") || starts(n, "image_gather"))) {
          const uint32_t ssamp = ((w1 >> 21) & 0x1f) * 4;
          for (uint32_t x = ssamp; x < ssamp + 4; ++x)
            if (!is_known(x, false)) {
              gpu_samp_.insert(k);  // the shader derives the sampler from the S# itself
              break;
            }
        }
        continue;
      }
      uint32_t d, c;
      scalar_dsts(i, d, c);
      for (uint32_t x = d; x < d + c && x < 128; ++x) known[x] = false;
    }
    index_ = 0;
    return true;
  }

  // LDS (ds_*): one shared uint array; addresses are byte offsets.
  // global_load/store_dword[xN]: address = VGPR pair (saddr off) or SGPR
  // pair + 32-bit VGPR offset, plus a signed 12-bit immediate.
  bool emit_global(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    const uint32_t w0 = insn.words[0], w1 = insn.words[1];
    const int32_t imm = static_cast<int32_t>(w0 << 20) >> 20;
    const uint32_t addr = w1 & 0xff, data = (w1 >> 8) & 0xff, saddr = (w1 >> 16) & 0x7f, vdst = w1 >> 24;
    const bool load = starts(n, "global_load_dword"), store = starts(n, "global_store_dword");
    if (!load && !store) return fail("");
    const uint32_t words = n.ends_with("x4") ? 4 : n.ends_with("x3") ? 3 : n.ends_with("x2") ? 2 : 1;
    std::string base;
    if (saddr == 0x7d || saddr == 0x7f) {
      base = std::format("packUint2x32(uvec2({}, {}))", vreg(addr), vreg(addr + 1));
    } else {
      std::string s;
      if (!src64(saddr, insn, s)) return false;
      base = std::format("({} + uint64_t({}))", s, vreg(addr));
    }
    line(std::format("{{ uint64_t ga = {} + uint64_t(int64_t({}));", base, imm));
    for (uint32_t k = 0; k < words; ++k) {
      if (load) line(std::format("  {} = ld32(ga + {}ul);", vreg(vdst + k), k * 4));
      else line(std::format("  st32(ga + {}ul, {});", k * 4, vreg(data + k)));
    }
    line("}");
    return true;
  }

  bool emit_ds(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    const uint32_t w0 = insn.words[0], w1 = insn.words[1];
    const uint32_t offset0 = w0 & 0xff, offset1 = (w0 >> 8) & 0xff, offset = w0 & 0xffff;
    const uint32_t addr = w1 & 0xff, data0 = (w1 >> 8) & 0xff, data1 = (w1 >> 16) & 0xff, vdst = (w1 >> 24) & 0xff;
    const std::string A = vreg(addr);
    lds_words_ = std::max<uint32_t>(lds_words_, 1);
    const auto at = [&](uint32_t off, const std::string& extra = "") {
      return std::format("lds[(({} + {}u{}) >> 2) & LDS_MASK]", A, off, extra);
    };
    const auto two = [&](uint32_t scale, int words, bool write) {
      for (int w = 0; w < words; ++w) {
        const std::string lo = std::format(" + {}u", w * 4);
        if (write) {
          line(std::format("{} = {};", at(offset0 * scale, lo), vreg(data0 + w)));
        } else {
          line(std::format("{} = {};", vreg(vdst + w), at(offset0 * scale, lo)));
        }
      }
      for (int w = 0; w < words; ++w) {
        const std::string lo = std::format(" + {}u", w * 4);
        if (write) line(std::format("{} = {};", at(offset1 * scale, lo), vreg(data1 + w)));
        else line(std::format("{} = {};", vreg(vdst + words + w), at(offset1 * scale, lo)));
      }
      return true;
    };
    if ((n == "ds_append" || n == "ds_consume") && !((w0 >> 17) & 1)) {
      // A wave-wide counter in LDS at M0's base + offset: one atomic for the
      // active lanes, every lane gets the value before it.
      lds_words_ = std::max<uint32_t>(lds_words_, ((offset + 4) >> 2) + 1);
      line(std::format("{{ uint idx = (((m0 & 0xffffu) + {}u) >> 2) & LDS_MASK, old = 0u;", offset));
      if (wave64_) line("  if (wh == 0u) {");  // once per wave: the first half's pass
      line(std::format("  if (subgroupElect()) old = atomicAdd(lds[idx], {}uint(bitCount(exec_lo) + bitCount(exec_hi)));",
                       n == "ds_append" ? "" : "0u - "));
      line("  dsapp = subgroupBroadcastFirst(old);");
      if (wave64_) line("  }");
      line(std::format("  {} = dsapp; }}", vreg(vdst)));
      return true;
    }
    if (n == "ds_read_b32") return line(std::format("{} = {};", vreg(vdst), at(offset))), true;
    if (n == "ds_read_b64" || n == "ds_read_b96" || n == "ds_read_b128") {
      const int words = n == "ds_read_b64" ? 2 : n == "ds_read_b96" ? 3 : 4;
      for (int w = 0; w < words; ++w) line(std::format("{} = {};", vreg(vdst + w), at(offset, std::format(" + {}u", w * 4))));
      return true;
    }
    if (n == "ds_write_b32") return line(std::format("{} = {};", at(offset), vreg(data0))), true;
    if (n == "ds_write_b64" || n == "ds_write_b96" || n == "ds_write_b128") {
      const int words = n == "ds_write_b64" ? 2 : n == "ds_write_b96" ? 3 : 4;
      for (int w = 0; w < words; ++w) line(std::format("{} = {};", at(offset, std::format(" + {}u", w * 4)), vreg(data0 + w)));
      return true;
    }
    if (n == "ds_write_b8") return line(std::format("{{ uint i = ({} + {}u); uint s = (i & 3u) * 8u; atomicAnd(lds[(i >> 2) & LDS_MASK], ~(0xffu << s)); atomicOr(lds[(i >> 2) & LDS_MASK], ({} & 0xffu) << s); }}", A, offset, vreg(data0))), true;
    if (n == "ds_write_b16") return line(std::format("{{ uint i = ({} + {}u); uint s = (i & 2u) * 8u; atomicAnd(lds[(i >> 2) & LDS_MASK], ~(0xffffu << s)); atomicOr(lds[(i >> 2) & LDS_MASK], ({} & 0xffffu) << s); }}", A, offset, vreg(data0))), true;
    if (n == "ds_read_u8" || n == "ds_read_u16" || n == "ds_read_i8" || n == "ds_read_i16") {
      const int bits = n.ends_with("8") ? 8 : 16;
      const bool sign = n[8] == 'i';
      line(std::format("{{ uint i = ({} + {}u); uint w = lds[(i >> 2) & LDS_MASK]; {} = {}; }}", A, offset, vreg(vdst),
                       sign ? std::format("uint(bitfieldExtract(int(w), int((i & 3u) * 8u), {}))", bits)
                            : std::format("bitfieldExtract(w, int((i & 3u) * 8u), {})", bits)));
      return true;
    }
    if (n == "ds_read2_b32") return two(4, 1, false);
    if (n == "ds_read2_b64") return two(8, 2, false);
    if (n == "ds_read2st64_b32") return two(256, 1, false);
    if (n == "ds_read2st64_b64") return two(512, 2, false);
    if (n == "ds_write2_b32") return two(4, 1, true);
    if (n == "ds_write2_b64") return two(8, 2, true);
    if (n == "ds_write2st64_b32") return two(256, 1, true);
    if (n == "ds_write2st64_b64") return two(512, 2, true);
    // atomics: ds_<op>_u32 / _rtn_u32
    static const std::pair<std::string_view, const char*> kAtomics[] = {
        {"add", "atomicAdd"}, {"sub", ""}, {"min_u32", "atomicMin"}, {"max_u32", "atomicMax"},
        {"min_i32", ""}, {"max_i32", ""}, {"and", "atomicAnd"}, {"or", "atomicOr"}, {"xor", "atomicXor"},
        {"wrxchg", "atomicExchange"}};
    std::string_view rest = n.substr(3);
    const bool rtn = rest.find("_rtn") != std::string_view::npos;
    std::string op(rest.substr(0, rest.find('_')));
    if (op == "min" || op == "max") op += std::string(rest.substr(rest.size() - 4));
    for (const auto& [k, f] : kAtomics) {
      if (op != k) continue;
      const std::string place = at(offset);
      std::string call;
      if (op == "sub") call = std::format("atomicAdd({}, uint(-int({})))", place, vreg(data0));
      else if (op == "min_i32" || op == "max_i32") return fail("signed LDS min/max");
      else call = std::format("{}({}, {})", f, place, vreg(data0));
      if (rtn || op == "wrxchg") line(std::format("{} = {};", vreg(vdst), call));
      else line(call + ";");
      return true;
    }
    if (n == "ds_cmpst_rtn_b32" || n == "ds_cmpst_b32") {
      line(std::format("{{ uint r = atomicCompSwap({}, {}, {});{} }}", at(offset), vreg(data0), vreg(data1),
                       n == "ds_cmpst_rtn_b32" ? std::format(" {} = r;", vreg(vdst)) : ""));
      return true;
    }
    if (n == "ds_nop") return true;
    return fail("");
  }

  void finish_wave() {
    const ComputeInfo& c = out_.compute;
    std::string g = "#version 460\n"
                    "#extension GL_EXT_buffer_reference : require\n"
                    "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n"
                    "#extension GL_EXT_nonuniform_qualifier : require\n"
                    "#extension GL_KHR_shader_subgroup_basic : require\n"
                    "#extension GL_KHR_shader_subgroup_ballot : require\n"
                    "#extension GL_KHR_shader_subgroup_shuffle : require\n"
                    "#extension GL_EXT_shader_image_load_formatted : enable\n";
    if (std::getenv("XBEM_PS_STATS")) g += "#extension GL_KHR_shader_subgroup_arithmetic : require\n";
    const uint32_t threads = c.local_size[0] * c.local_size[1] * c.local_size[2];
    const bool graphics = out_.stage != ShaderStage::Compute;
    if (graphics)
      ;  // one invocation per vertex / pixel
    else if (wave64_)  // two lanes per invocation, one 32-wide subgroup per wave64
      g += std::format("layout(local_size_x = {}) in;\n", std::max<uint32_t>((threads + 63) / 64, 1) * 32);
    else
      g += std::format("layout(local_size_x = {}, local_size_y = {}, local_size_z = {}) in;\n", c.local_size[0],
                       c.local_size[1], c.local_size[2]);
    g += "layout(buffer_reference, std430, buffer_reference_align = 4) buffer Words { uint w[]; };\n";
    // Push constants: compute's words and table; the vertex stage's per-draw
    // words at offset 0, the pixel stage's at 8, the table at 16.
    if (!graphics) g += "layout(push_constant) uniform Push { uint64_t data; uint64_t mem; } pc;\n";
    else if (out_.stage == ShaderStage::Vertex)
      g += "layout(push_constant) uniform Push { uint64_t data; layout(offset = 16) uint64_t mem; } pc;\n";
    else g += "layout(push_constant) uniform Push { layout(offset = 8) uint64_t data; uint64_t mem; } pc;\n";
    g += mem::glsl_helpers(true);
    g += ""
         "layout(set = 0, binding = 0) uniform texture2D textures[];\n"
         "layout(set = 0, binding = 2) uniform texture2DArray textures_a[];\n"
         "layout(set = 0, binding = 3) uniform texture3D textures_3d[];\n"
         "layout(set = 0, binding = 1) uniform sampler samplers[];\n"
         "layout(set = 0, binding = 4) uniform image2D images[];\n"
         "layout(set = 0, binding = 5) uniform image2DArray images_a[];\n"
         "layout(set = 0, binding = 6) uniform image3D images_3d[];\n"
         "uint D(uint i) { return Words(pc.data).w[i]; }\n" + std::string(kCmpDepth) +
         "uint ld32(uint64_t a) {\n"
         "  uint64_t al = a & ~uint64_t(3); uint sh = uint(a & uint64_t(3)) * 8u;\n"
         "  uint w0 = Words(gpa(al)).w[0];\n"
         "  if (sh == 0u) return w0;\n"
         "  return (w0 >> sh) | (Words(gpa(al + 4ul)).w[0] << (32u - sh));\n"
         "}\n"
         "void st32(uint64_t a, uint v) { Words(gpw(a & ~uint64_t(3))).w[0] = v; }\n";
    if (uses_fetch_format_)
      // gfx10 buffer formats: (bits per component, components, kind) - unorm,
      // snorm, uint, sint, float; out-of-range reads give (0, 0, 0, 1).
      g += fetch_format_glsl();
    if (lds_words_) {
      const uint32_t words = std::min<uint32_t>(std::max<uint32_t>(c.lds_bytes / 4, 1024), 8192);
      uint32_t pow2 = 1;
      while (pow2 < words) pow2 <<= 1;
      g += std::format("#define LDS_MASK {}u\nshared uint lds[{}];\n", pow2 - 1, pow2);
    }
    g += "uint lane, lane0, wh;\nuint exec_lo, exec_hi, vcc_lo, vcc_hi, m0, sink, wave_lanes, wave_lanes_hi, dppv, dsapp;\n"
         "bool scc, cmpv;\n// (two scalars: dzn fails to build pipelines that ballot elements of a local bool array)\nbool cmph0, cmph1;\n";
    for (uint32_t k = 0; k < max_sgpr_; ++k) g += std::format("uint s{};\n", k);
    if (out_.stage == ShaderStage::Vertex) {
      g += "vec4 pos;\n";
      for (uint32_t k = 0; k < out_.outputs; ++k) g += std::format("layout(location = {}) out vec4 o_{};\n", k, k);
    } else if (out_.stage == ShaderStage::Pixel) {
      for (uint32_t k = 0; k < out_.inputs; ++k)
        g += std::format("layout(location = {}) {}in vec4 a_{};\n", k, flat_inputs_.count(k) ? "flat " : "", k);
      for (uint32_t k = 0; k < 8; ++k)
        if (out_.color_targets & (1u << k)) g += std::format("layout(location = {}) out vec4 c_{};\n", k, k);
      g += "bool exported;\n";
    }
    const uint32_t vgprs = std::max<uint32_t>(max_vgpr_, graphics ? 4 : 3);
    for (uint32_t k = 0; k < vgprs; ++k) g += wave64_ ? std::format("uint v{}[2];\n", k) : std::format("uint v{};\n", k);
    // Lane masks: lanes 0-31 in the low word, 32-63 (wave64) in the high one.
    g += "bool lane_in(uint lo, uint hi) { return ((((lane < 32u) ? lo : hi) >> (lane & 31u)) & 1u) != 0u; }\n"
         "bool lane_active(uint l) { return l < 64u && ((((l < 32u) ? exec_lo : exec_hi) >> (l & 31u)) & 1u) != 0u; }\n"
         "bool lane_on() { return lane_active(lane); }\n";
    g += "void main() {\n"
         "  lane0 = gl_SubgroupInvocationID; lane = lane0; wh = 0u; dsapp = 0u;\n"
         "  vcc_lo = 0u; vcc_hi = 0u; m0 = 0u; scc = false; cmpv = false; cmph0 = false; cmph1 = false;\n";
    for (uint32_t k = 0; k < max_sgpr_; ++k) g += std::format("  s{} = 0u;\n", k);
    if (graphics) {
      // One lane per vertex / pixel; wave64 code runs its low half only.
      g += "  wave_lanes = subgroupBallot(true).x; wave_lanes_hi = 0u;\n"
           "  exec_lo = wave_lanes; exec_hi = 0u;\n";
      for (uint32_t k = 0; k < vgprs; ++k)
        g += wave64_ ? std::format("  v{0}[0] = 0u; v{0}[1] = 0u;\n", k) : std::format("  v{} = 0u;\n", k);
      const std::string v0 = wave64_ ? "v0[0]" : "v0", v2 = wave64_ ? "v2[0]" : "v2", v3 = wave64_ ? "v3[0]" : "v3";
      if (out_.stage == ShaderStage::Vertex) {
        g += "  pos = vec4(0.0, 0.0, 0.0, 1.0);\n";
        g += std::format("  {} = uint(gl_VertexIndex); {} = uint(gl_InstanceIndex);\n", v0, v3);
        for (uint32_t k = 0; k < out_.outputs; ++k) g += std::format("  o_{} = vec4(0.0);\n", k);
      } else {
        g += "  exported = false;\n";
        for (uint32_t k = 0; k < 8; ++k)
          if (out_.color_targets & (1u << k)) g += std::format("  c_{} = vec4(0.0);\n", k);
        // (as the per-lane translation: POS_FIXED_PT after the barycentrics)
        g += std::format("  {} = uint(gl_FragCoord.x) | (uint(gl_FragCoord.y) << 16);\n", v2);
      }
    } else if (wave64_) {
      // Wave w of the workgroup holds threads 64w..64w+63 (x fastest);
      // invocation lane0 of subgroup w runs lanes lane0 and lane0 + 32.
      for (uint32_t k = 0; k < vgprs; ++k) g += std::format("  v{0}[0] = 0u; v{0}[1] = 0u;\n", k);
      g += std::format("  for (wh = 0u; wh < 2u; ++wh) {{\n"
                       "    uint t = gl_SubgroupID * 64u + lane0 + 32u * wh;\n"
                       "    if (wh == 0u) cmph0 = t < {3}u; else cmph1 = t < {3}u;\n"
                       "    v0[wh] = t % {0}u;\n", c.local_size[0], c.local_size[1], c.local_size[2], threads);
      if (c.tidig_comps >= 1) g += std::format("    v1[wh] = (t / {0}u) % {1}u;\n", c.local_size[0], c.local_size[1]);
      if (c.tidig_comps >= 2) g += std::format("    v2[wh] = t / ({0}u * {1}u);\n", c.local_size[0], c.local_size[1]);
      g += "  }\n"
           "  wave_lanes = subgroupBallot(cmph0).x; wave_lanes_hi = subgroupBallot(cmph1).x;\n"
           "  exec_lo = wave_lanes; exec_hi = wave_lanes_hi; cmph0 = false; cmph1 = false; wh = 0u;\n";
    } else {
      g += "  wave_lanes = subgroupBallot(true).x; wave_lanes_hi = 0u;\n"
           "  exec_lo = wave_lanes; exec_hi = 0u;\n";
      for (uint32_t k = 0; k < vgprs; ++k) g += std::format("  v{} = 0u;\n", k);
      g += "  v0 = gl_LocalInvocationID.x;\n";
      if (c.tidig_comps >= 1) g += "  v1 = gl_LocalInvocationID.y;\n";
      if (c.tidig_comps >= 2) g += "  v2 = gl_LocalInvocationID.z;\n";
    }
    g += body_;
    if (out_.stage == ShaderStage::Vertex) g += "  gl_Position = vec4(pos.x, -pos.y, pos.z, pos.w);\n";
    // Pixels whose lane exported no colour were killed (v_cmpx / exec).
    if (out_.stage == ShaderStage::Pixel && out_.color_targets) g += "  if (!exported) discard;\n";
    g += "}\n";
    out_.glsl = std::move(g);
  }

 private:
  bool fail(std::string_view what) {
    const auto& d = out_.program.instructions[index_];
    out_.error = std::format("unsupported at +{:#x}: {}", d.pc, rdna2::disassemble(d.insn, d.pc));
    if (!what.empty()) out_.error += std::format(" ({})", what);
    return false;
  }

  uint32_t add_slot(SlotKind kind, uint32_t sgpr, uint32_t words) {
    if (!wave_ && kind != SlotKind::Blocks) {
      const uint32_t n = kind == SlotKind::Sgpr ? 1 : kind == SlotKind::Buffer || kind == SlotKind::Sampler ? 4 : 8;
      for (uint32_t g = sgpr; g < sgpr + n && g < 106; ++g)
        if (poison_[g] && !poison_read_) poison_read_ = true, poison_what_ = std::format("s{} at +{:#x}", g, out_.program.instructions[index_].pc);
    }
    Slot s{kind, index_, sgpr, out_.slot_words};
    out_.slots.push_back(s);
    out_.slot_words += words;
    return s.offset;
  }

  std::string vreg(uint32_t n) {
    max_vgpr_ = std::max(max_vgpr_, n + 1);
    if (wave64_) return std::format("v{}[{}]", n, half_);
    return std::format("v{}", n);
  }
  // Wave64 shaders run two lanes per invocation (lane0 and lane0 + 32, see
  // finish_wave): VGPRs are pairs indexed by the half `wh` the code for one
  // instruction loops over.
  bool wave64_ = false;
  std::string half_ = "wh";

  // The lane mask of a compare / carry result stored to SGPR(s) or VCC or
  // EXEC: wave32 one word, wave64 both halves (one ballot per half).
  // Where a compare writes its lane mask: VOPC writes VCC; in the VOP3
  // encoding (VOP3a) the SGPR pair is the vdst field (bits 0-7 - bits 8-14
  // are VOP3b's carry-out field, not used by compares); SDWA names it in
  // its second dword.
  static uint32_t compare_dst(const rdna2::Instruction& insn, const Vop& v) {
    if (insn.format == Format::Vop3) return v.dst;
    if (v.sdwa) return v.sdst;
    return kVccLo;
  }

  std::string ballot_store(uint32_t dst) {
    const std::string lo = wave64_ ? "subgroupBallot(cmph0).x" : "subgroupBallot(cmpv && lane_on()).x";
    const std::string hi = wave64_ ? "subgroupBallot(cmph1).x" : "0u";
    if (dst == kVccLo) return std::format("vcc_lo = {}; vcc_hi = {};", lo, hi);
    if (dst == kExecLo) return std::format("exec_lo = {}; exec_hi = {};", lo, hi);
    if (!wave64_) return std::format("{} = {};", sreg(dst), lo);  // wave32: one SGPR
    return std::format("{} = {}; {} = {};", sreg(dst), lo, sreg(dst + 1), hi);
  }
  // Is this lane's bit set in the lane mask of operand `s` (VCC, an SGPR
  // pair, ...)? `lo` is the operand's expression.
  std::string mask_bit(uint32_t s, const std::string& lo) {
    if (!wave64_) return lane_bit(lo);
    std::string hi = "0u";
    if (s == kVccLo) hi = "vcc_hi";
    else if (s == kExecLo) hi = "exec_hi";
    else if (s < 105) hi = sreg(s + 1);
    return std::format("lane_in({}, {})", lo, hi);
  }
  // Wave mode: SGPRs are shader variables (every lane computes the same value).
  // Per-lane mode: does [first, first + n) hold an SGPR only the shader
  // knows (a descriptor built from one is used on the GPU, like wave mode's
  // gpu_desc_)?
  bool gpu_words(uint32_t first, uint32_t n) {
    if (wave_) return false;
    for (uint32_t k = first; k < first + n && k < 106; ++k)
      if (poison_[k] && !poison_read_) poison_read_ = true, poison_what_ = std::format("s{} at +{:#x}", k, out_.program.instructions[index_].pc);
    for (uint32_t k = first; k < first + n && k < 106; ++k)
      if (dyn_[k]) return true;
    return false;
  }
  // An SGPR's value in GLSL: wave mode's variable; per-lane, the GPU-side
  // variable or the value the CPU captured at this instruction.
  std::string sval(uint32_t n) {
    if (wave_) return sreg(n);
    if (n < 106 && poison_[n] && !poison_read_) poison_read_ = true, poison_what_ = std::format("s{} at +{:#x}", n, out_.program.instructions[index_].pc);
    if (n < 106 && dyn_[n]) return std::format("sd{}", n);
    return std::format("D({}u)", add_slot(SlotKind::Sgpr, n, 1));
  }

  std::string sreg(uint32_t n) {
    if (n >= 106) {
      if (n == kVccLo) return "vcc_lo";
      if (n == kVccHi) return "vcc_hi";
      if (n == kExecLo) return "exec_lo";
      if (n == kExecHi) return "exec_hi";
      if (n == kM0) return "m0";
      return "sink";
    }
    max_sgpr_ = std::max(max_sgpr_, n + 1);
    return std::format("s{}", n);
  }
  // Wave mode: is this lane's bit set in a 32-bit lane mask?
  static std::string lane_bit(const std::string& mask) { return std::format("(((({}) >> lane) & 1u) != 0u)", mask); }

  // A source operand as a uint expression.
  bool src(uint32_t s, const rdna2::Instruction& insn, std::string& e) {
    uint32_t c;
    if (s == kSdwaSrc0 || s == kSdwaSrc1) return e = std::format("sdwa{}_{}", s - kSdwaSrc0, index_), true;
    if (s >= 256) return e = vreg(s - 256), true;
    if (s == kLiteral) return e = std::format("{:#x}u", insn.literal), true;
    if (inline_constant(s, c)) return e = std::format("{:#x}u", c), true;
    if (wave_) {
      if (s < 106) return e = sreg(s), true;
      switch (s) {
        case kVccLo: return e = "vcc_lo", true;
        case kVccHi: return e = "vcc_hi", true;
        case kExecLo: return e = "exec_lo", true;
        case kExecHi: return e = "exec_hi", true;
        case kM0: return e = "m0", true;
        case kNull: return e = "0u", true;
        case kScc: return e = "uint(scc)", true;
        case 251: return e = "uint(vcc_lo == 0u)", true;   // src_vccz
        case 252: return e = "uint(exec_lo == 0u && exec_hi == 0u)", true;  // src_execz
        case 250: case 233: case 234: return dpp_ ? (e = "dppv", true) : fail("DPP outside wave mode");
        default: return fail(std::format("operand {}", s));
      }
    }
    if (s == kVccLo) return e = "(vcc ? 1u : 0u)", true;
    if (s < 106 && poison_[s] && !poison_read_) poison_read_ = true, poison_what_ = std::format("s{} at +{:#x}", s, out_.program.instructions[index_].pc);
    if (s < 106 && dyn_[s]) return e = std::format("sd{}", s), true;
    if (is_sgpr_operand(s) && s != kNull) {
      // exec: this lane's bit as a mask (all ones until the program changes it).
      if (s == kExecLo || s == kExecHi) return uses_ex_ = true, e = "ex", true;
      e = std::format("D({})", add_slot(SlotKind::Sgpr, s, 1));
      return true;
    }
    if (s == kNull) return e = "0u", true;
    if (s == 250 && dpp_) return e = "dppv", true;  // per-lane DPP16 quad_perm
    return fail(std::format("operand {}", s));
  }

  // A float source with VOP3 abs/neg modifiers.
  bool fsrc(const Vop& v, int k, const rdna2::Instruction& insn, std::string& e) {
    std::string u;
    if (!src(v.src[k], insn, u)) return false;
    e = std::format("uintBitsToFloat({})", u);
    if (v.abs & (1u << k)) e = std::format("abs({})", e);
    if (v.neg & (1u << k)) e = std::format("(-{})", e);
    return true;
  }

  std::string fresult(const Vop& v, const std::string& expr) {
    std::string r = expr;
    if (v.omod == 1) r = std::format("({}) * 2.0", r);
    else if (v.omod == 2) r = std::format("({}) * 4.0", r);
    else if (v.omod == 3) r = std::format("({}) * 0.5", r);
    if (v.clamp) r = std::format("clamp({}, 0.0, 1.0)", r);
    return std::format("floatBitsToUint({})", r);
  }

  void line(const std::string& s) {
    body_ += "  ";
    body_ += s;
    body_ += '\n';
  }

  // SDWA: the selected bytes/words of the sources go into temporaries the
  // operation reads; a destination select merges the result into the
  // register afterwards.
  bool emit_valu(const rdna2::Instruction& insn) {
    Vop v = vop_fields(insn);
    if (!v.sdwa) return emit_valu_op(insn, v);
    const std::string_view n = name_of(insn);
    // Float sources (a conversion from an integer reads an integer).
    const bool is_float = (n.find("_f32") != std::string_view::npos || n.find("_f16") != std::string_view::npos) &&
                          !(starts(n, "v_cvt_f32_") && (n.ends_with("_u32") || n.ends_with("_i32") || n.find("ubyte") != std::string_view::npos)) &&
                          !(starts(n, "v_cvt_f16_") && (n.ends_with("_u16") || n.ends_with("_i16")));
    // A half-precision operation reads its operand from the selected word;
    // v_cmp(x)_class's second operand is an integer mask.
    const bool f16_source = n.ends_with("_f16");
    for (int k = 0; k < (insn.format == Format::Vop1 ? 1 : 2); ++k) {
      const bool float_operand = is_float && !(k == 1 && (starts(n, "v_cmp_class") || starts(n, "v_cmpx_class")));
      if (float_operand && !f16_source && v.sel[k] != 6) return fail("SDWA sub-dword float operand");
      std::string u;
      if (!src(v.src[k], insn, u)) return false;
      const uint32_t sel = v.sel[k];
      std::string e = u;
      if (sel < 4) e = v.sext[k] ? std::format("uint(bitfieldExtract(int({}), {}, 8))", u, sel * 8)
                                 : std::format("bitfieldExtract({}, {}, 8)", u, sel * 8);
      else if (sel < 6) e = v.sext[k] ? std::format("uint(bitfieldExtract(int({}), {}, 16))", u, (sel - 4) * 16)
                                      : std::format("bitfieldExtract({}, {}, 16)", u, (sel - 4) * 16);
      else if (sel != 6) return fail("SDWA select");
      line(std::format("uint sdwa{}_{} = {};", k, index_, e));
      v.src[k] = kSdwaSrc0 + k;
    }
    if (insn.format == Format::Vopc) {
      return emit_valu_op(insn, v);
    }
    if (v.dst_sel == 6) return emit_valu_op(insn, v);
    if (v.dst_sel > 6 || v.dst_unused == 1) return fail("SDWA destination select");
    const std::string d = vreg(v.dst);
    line(std::format("uint sdwa_old_{} = {};", index_, d));
    if (!emit_valu_op(insn, v)) return false;
    const uint32_t offset = v.dst_sel < 4 ? v.dst_sel * 8 : (v.dst_sel - 4) * 16, bits = v.dst_sel < 4 ? 8 : 16;
    line(std::format("{} = bitfieldInsert({}, {}, {}, {});", d, v.dst_unused == 2 ? std::format("sdwa_old_{}", index_) : "0u",
                     d, offset, bits));
    return true;
  }

  bool emit_valu_op(const rdna2::Instruction& insn, Vop v) {
    const std::string_view n = name_of(insn);
    if (n == "v_nop") return true;
    std::string a, b, c;
    const auto f2 = [&](const char* op) -> bool {
      if (!fsrc(v, 0, insn, a) || !fsrc(v, 1, insn, b)) return false;
      line(std::format("{} = {};", vreg(v.dst), fresult(v, std::format("{} {} {}", a, op, b))));
      return true;
    };
    const auto u2 = [&](const char* fmt) -> bool {
      if (!src(v.src[0], insn, a) || !src(v.src[1], insn, b)) return false;
      line(std::format("{} = {};", vreg(v.dst), std::vformat(fmt, std::make_format_args(a, b))));
      return true;
    };
    if (n == "v_mov_b32") {
      if (!src(v.src[0], insn, a)) return false;
      line(std::format("{} = {};", vreg(v.dst), a));
      return true;
    }
    if (n == "v_add_f32") return f2("+");
    if (n == "v_sub_f32") return f2("-");
    if (n == "v_subrev_f32") {
      std::swap(v.src[0], v.src[1]);
      return f2("-");
    }
    if (n == "v_mul_f32" || n == "v_mul_legacy_f32") return f2("*");
    if (n == "v_max_f32" || n == "v_min_f32") {
      if (!fsrc(v, 0, insn, a) || !fsrc(v, 1, insn, b)) return false;
      line(std::format("{} = {};", vreg(v.dst),
                       fresult(v, std::format("{}({}, {})", n == "v_max_f32" ? "max" : "min", a, b))));
      return true;
    }
    if (n == "v_fma_f32" || n == "v_mad_f32" || n == "v_fma_legacy_f32") {
      if (!fsrc(v, 0, insn, a) || !fsrc(v, 1, insn, b) || !fsrc(v, 2, insn, c)) return false;
      line(std::format("{} = {};", vreg(v.dst), fresult(v, std::format("fma({}, {}, {})", a, b, c))));
      return true;
    }
    if (n == "v_fmac_f32" || n == "v_mac_f32") {
      if (!fsrc(v, 0, insn, a) || !fsrc(v, 1, insn, b)) return false;
      line(std::format("{} = {};", vreg(v.dst),
                       fresult(v, std::format("fma({}, {}, uintBitsToFloat({}))", a, b, vreg(v.dst)))));
      return true;
    }
    if (n == "v_fmaak_f32" || n == "v_fmamk_f32" || n == "v_madak_f32" || n == "v_madmk_f32") {
      // fmaak: s0 * s1 + K; fmamk: s0 * K + s1 (K = the literal; mad = fma here)
      if (!fsrc(v, 0, insn, a) || !fsrc(v, 1, insn, b)) return false;
      const std::string k = std::format("uintBitsToFloat({:#x}u)", insn.literal);
      const std::string e = n.ends_with("ak_f32") ? std::format("fma({}, {}, {})", a, b, k) : std::format("fma({}, {}, {})", a, k, b);
      line(std::format("{} = {};", vreg(v.dst), fresult(v, e)));
      return true;
    }
    if (n == "v_add_nc_u32" || n == "v_add_u32") return u2("{} + {}");
    if (n == "v_sub_nc_u32") return u2("{} - {}");
    if (n == "v_subrev_nc_u32") return u2("{1} - {0}");
    if (n == "v_swap_b32") {
      if (!src(v.src[0], insn, a)) return false;
      line(std::format("{{ uint t = {}; {} = {}; {} = t; }}", vreg(v.dst), vreg(v.dst), a, a));
      return true;
    }
    if (n == "v_and_b32") return u2("{} & {}");
    if (n == "v_or_b32") return u2("{} | {}");
    if (n == "v_xor_b32") return u2("{} ^ {}");
    if (n == "v_lshlrev_b32") return u2("{1} << ({0} & 31u)");
    if (n == "v_lshrrev_b32") return u2("{1} >> ({0} & 31u)");
    if (n == "v_ashrrev_i32") return u2("uint(int({1}) >> int({0} & 31u))");
    if (n == "v_mul_u32_u24") return u2("({} & 0xffffffu) * ({} & 0xffffffu)");
    if (n == "v_max_u32") return u2("max({}, {})");
    if (n == "v_min_u32") return u2("min({}, {})");
    if (n == "v_and_or_b32" || n == "v_lshl_or_b32" || n == "v_lshl_add_u32" || n == "v_add3_u32" ||
        n == "v_or3_b32" || n == "v_bfe_u32" || n == "v_cndmask_b32" || n == "v_mad_u32_u24") {
      if (!src(v.src[0], insn, a) || !src(v.src[1], insn, b)) return false;
      if (n == "v_cndmask_b32") {
        std::string cond = "vcc";
        if (wave_) {
          std::string m = "vcc_lo";
          if (insn.format == Format::Vop3 && !src(v.src[2], insn, m)) return false;
          cond = mask_bit(insn.format == Format::Vop3 ? v.src[2] : kVccLo, m);
          if (insn.format == Format::Vop3) {  // VOP3 abs/neg on the float sources
            if (v.neg & 1) a = std::format("({} ^ 0x80000000u)", a);
            if (v.neg & 2) b = std::format("({} ^ 0x80000000u)", b);
            if (v.abs & 1) a = std::format("({} & 0x7fffffffu)", a);
            if (v.abs & 2) b = std::format("({} & 0x7fffffffu)", b);
          }
        } else if (insn.format == Format::Vop3) {
          if (v.src[2] < 106 && dyn_[v.src[2]]) cond = std::format("(sd{} != 0u)", v.src[2]);  // a lane mask (above)
          else if (is_sgpr_operand(v.src[2]) && v.src[2] < 106) {
            // A mask the scalar run knows (uniform: 0 or all ones, as a
            // rule): this lane's bit of it.
            std::string m;
            if (!src(v.src[2], insn, m)) return false;
            cond = std::format("((({} >> (gl_SubgroupInvocationID & 31u)) & 1u) != 0u)", m);
            uses_subgroup_id_ = true;
          } else if (v.src[2] != kVccLo) return fail("v_cndmask with a condition other than vcc");
          if (v.neg & 1) a = std::format("({} ^ 0x80000000u)", a);
          if (v.neg & 2) b = std::format("({} ^ 0x80000000u)", b);
          if (v.abs & 1) a = std::format("({} & 0x7fffffffu)", a);
          if (v.abs & 2) b = std::format("({} & 0x7fffffffu)", b);
        }
        line(std::format("{} = {} ? {} : {};", vreg(v.dst), cond, b, a));
        return true;
      }
      if (!src(v.src[2], insn, c)) return false;
      std::string e;
      if (n == "v_and_or_b32") e = std::format("({} & {}) | {}", a, b, c);
      else if (n == "v_lshl_or_b32") e = std::format("({} << ({} & 31u)) | {}", a, b, c);
      else if (n == "v_lshl_add_u32") e = std::format("({} << ({} & 31u)) + {}", a, b, c);
      else if (n == "v_add3_u32") e = std::format("{} + {} + {}", a, b, c);
      else if (n == "v_or3_b32") e = std::format("{} | {} | {}", a, b, c);
      else if (n == "v_mad_u32_u24") e = std::format("({} & 0xffffffu) * ({} & 0xffffffu) + {}", a, b, c);
      else e = std::format("bitfieldExtract({}, int({} & 31u), int({} & 31u))", a, b, c);
      line(std::format("{} = {};", vreg(v.dst), e));
      return true;
    }
    // conversions and unary float
    const auto f1 = [&](const char* fmt, bool float_result) -> bool {
      if (!fsrc(v, 0, insn, a)) return false;
      const std::string e = std::vformat(fmt, std::make_format_args(a));
      line(std::format("{} = {};", vreg(v.dst), float_result ? fresult(v, e) : e));
      return true;
    };
    if (n == "v_cvt_i32_f32") return f1("uint(int({}))", false);
    if (n == "v_cvt_u32_f32") return f1("uint(max({}, 0.0))", false);
    if (n == "v_cvt_flr_i32_f32") return f1("uint(int(floor({})))", false);
    if (n == "v_cvt_rpi_i32_f32") return f1("uint(int(floor({} + 0.5)))", false);
    if (n == "v_sqrt_f32") return f1("sqrt({})", true);
    if (n == "v_rsq_f32") return f1("inversesqrt({})", true);
    if (n == "v_rcp_f32" || n == "v_rcp_iflag_f32") return f1("1.0 / {}", true);
    if (n == "v_exp_f32") return f1("exp2({})", true);
    if (n == "v_log_f32") return f1("log2({})", true);
    if (n == "v_floor_f32") return f1("floor({})", true);
    if (n == "v_ceil_f32") return f1("ceil({})", true);
    if (n == "v_fract_f32") return f1("fract({})", true);
    if (n == "v_trunc_f32") return f1("trunc({})", true);
    if (n == "v_rndne_f32") return f1("roundEven({})", true);
    if (n == "v_sin_f32") return f1("sin({} * 6.283185307)", true);
    if (n == "v_cos_f32") return f1("cos({} * 6.283185307)", true);
    if (n == "v_cvt_f32_i32" || n == "v_cvt_f32_u32") {
      if (!src(v.src[0], insn, a)) return false;
      line(std::format("{} = {};", vreg(v.dst),
                       fresult(v, std::format("float({}({}))", n == "v_cvt_f32_i32" ? "int" : "uint", a))));
      return true;
    }
    // Half-precision arithmetic. Packed (VOP3P): each half with its own
    // op_sel (lo) / op_sel_hi (hi) source half and neg_lo / neg_hi. Scalar
    // f16 ops read the low half (VOP3: op_sel picks) and write the low half
    // (VOP3 op_sel bit 3: the high one), keeping the other.
    {
      static const std::pair<std::string_view, const char*> kF16[] = {
          {"add", "{0} + {1}"}, {"sub", "{0} - {1}"}, {"subrev", "{1} - {0}"}, {"mul", "{0} * {1}"},
          {"max", "max({0}, {1})"}, {"min", "min({0}, {1})"}, {"fma", "fma({0}, {1}, {2})"},
          {"rcp", "1.0 / {0}"}, {"sqrt", "sqrt({0})"}, {"rsq", "inversesqrt({0})"}, {"fract", "fract({0})"},
          {"floor", "floor({0})"}, {"ceil", "ceil({0})"}, {"trunc", "trunc({0})"}, {"rndne", "roundEven({0})"},
          {"fmac", "fma({0}, {1}, {3})"}, {"exp", "exp2({0})"}, {"log", "log2({0})"},
          {"sin", "sin({0} * 6.2831853)"}, {"cos", "cos({0} * 6.2831853)"}};
      const bool packed = starts(n, "v_pk_") && n.ends_with("_f16");
      const bool scalar = !packed && starts(n, "v_") && n.ends_with("_f16") && n.find("cvt") == std::string_view::npos &&
                          n.find("cmp") == std::string_view::npos && n.find("mix") == std::string_view::npos;
      if (packed || scalar) {
        const std::string_view op = n.substr(packed ? 5 : 2, n.size() - (packed ? 5 : 2) - 4);
        const char* pattern = nullptr;
        for (const auto& [k, p] : kF16)
          if (op == k) pattern = p;
        if (pattern) {
          const int operands = std::string_view(pattern).find("{2}") != std::string_view::npos ? 3
                               : std::string_view(pattern).find("{1}") != std::string_view::npos ? 2 : 1;
          const uint32_t neg_hi = (insn.words[0] >> 8) & 7;
          const auto half = [&](int k, bool hi, std::string& e) {
            uint32_t c;
            if (v.src[k] >= 240 && v.src[k] <= 248 && inline_constant(v.src[k], c)) {
              e = std::format("uintBitsToFloat({:#x}u)", c);
            } else {
              std::string u;
              if (!src(v.src[k], insn, u)) return false;
              const bool sel = insn.format == Format::Vop3 || insn.format == Format::Vop3p
                                   ? ((hi ? v.opsel_hi : v.opsel) >> k) & 1
                                   : false;
              e = std::format("unpackHalf2x16({}).{}", u, sel ? 'y' : 'x');
            }
            if (packed ? ((hi ? neg_hi : v.neg) >> k) & 1 : (v.neg >> k) & 1) e = std::format("(-{})", e);
            if (!packed && insn.format == Format::Vop3 && ((v.abs >> k) & 1)) e = std::format("abs({})", e);
            return true;
          };
          std::string lo[3], hi[3];
          for (int k = 0; k < operands; ++k) {
            if (!half(k, false, lo[k])) return false;
            if (packed && !half(k, true, hi[k])) return false;
          }
          const auto clamp = [&](std::string e) { return v.clamp ? std::format("clamp({}, 0.0, 1.0)", e) : e; };
          // fmac accumulates into the destination's half.
          std::string acc_lo = std::format("unpackHalf2x16({}).x", vreg(v.dst)),
                      acc_hi = std::format("unpackHalf2x16({}).y", vreg(v.dst));
          if (!packed && insn.format == Format::Vop3 && (v.opsel & 8)) acc_lo = acc_hi;
          const std::string rl = clamp(std::vformat(pattern, std::make_format_args(lo[0], lo[1], lo[2], acc_lo)));
          if (packed) {
            const std::string rh = clamp(std::vformat(pattern, std::make_format_args(hi[0], hi[1], hi[2], acc_hi)));
            line(std::format("{} = packHalf2x16(vec2({}, {}));", vreg(v.dst), rl, rh));
          } else if (insn.format == Format::Vop3 && (v.opsel & 8)) {
            line(std::format("{0} = ({0} & 0xffffu) | (packHalf2x16(vec2({1}, 0.0)) << 16);", vreg(v.dst), rl));
          } else {
            line(std::format("{0} = ({0} & 0xffff0000u) | (packHalf2x16(vec2({1}, 0.0)) & 0xffffu);", vreg(v.dst), rl));
          }
          return true;
        }
      }
    }
    if (n == "v_add_nc_u16" || n == "v_sub_nc_u16" || n == "v_mul_lo_u16" || n == "v_cvt_u16_f16" ||
        n == "v_cvt_i16_f16" || n == "v_cvt_f16_u16" || n == "v_cvt_f16_i16") {
      // 16-bit integer ops and conversions on the low halves; the high half
      // of the destination is kept.
      std::string s0, s1 = "0u";
      if (!src(v.src[0], insn, s0)) return false;
      if (n.find("_nc_") != std::string_view::npos || n == "v_mul_lo_u16")
        if (!src(v.src[1], insn, s1)) return false;
      std::string e;
      if (n == "v_add_nc_u16") e = std::format("{} + {}", s0, s1);
      else if (n == "v_sub_nc_u16") e = std::format("{} - {}", s0, s1);
      else if (n == "v_mul_lo_u16") e = std::format("({} & 0xffffu) * ({} & 0xffffu)", s0, s1);
      else if (n == "v_cvt_u16_f16") e = std::format("uint(clamp(unpackHalf2x16({}).x, 0.0, 65535.0))", s0);
      else if (n == "v_cvt_i16_f16") e = std::format("uint(int(clamp(unpackHalf2x16({}).x, -32768.0, 32767.0)))", s0);
      else if (n == "v_cvt_f16_u16") e = std::format("packHalf2x16(vec2(float({} & 0xffffu), 0.0))", s0);
      else e = std::format("packHalf2x16(vec2(float(bitfieldExtract(int({}), 0, 16)), 0.0))", s0);
      line(std::format("{0} = ({0} & 0xffff0000u) | (({1}) & 0xffffu);", vreg(v.dst), e));
      return true;
    }
    if (n == "v_pack_b32_f16") {
      // dst = half of src0 | half of src1 << 16 (op_sel picks the halves).
      std::string s0, s1;
      if (!src(v.src[0], insn, s0) || !src(v.src[1], insn, s1)) return false;
      const auto part = [&](const std::string& u, int k) {
        std::string h = std::format("(({} >> {}u) & 0xffffu)", u, ((v.opsel >> k) & 1) * 16);
        if ((v.neg >> k) & 1) h = std::format("({} ^ 0x8000u)", h);
        return h;
      };
      line(std::format("{} = {} | ({} << 16);", vreg(v.dst), part(s0, 0), part(s1, 1)));
      return true;
    }
    if (n == "v_pk_lshrrev_b16" || n == "v_pk_lshlrev_b16") {
      std::string s0, s1;
      if (!src(v.src[0], insn, s0) || !src(v.src[1], insn, s1)) return false;
      const char* sh = n == "v_pk_lshrrev_b16" ? ">>" : "<<";
      const auto part = [&](bool hi) {
        const uint32_t k0 = ((hi ? v.opsel_hi : v.opsel) & 1) * 16, k1 = (((hi ? v.opsel_hi : v.opsel) >> 1) & 1) * 16;
        return std::format("(((({} >> {}u) & 0xffffu) {} (({} >> {}u) & 15u)) & 0xffffu)", s1, k1, sh, s0, k0);
      };
      line(std::format("{} = {} | ({} << 16);", vreg(v.dst), part(false), part(true)));
      return true;
    }
    if (n == "v_cvt_f32_f16") {
      if (!src(v.src[0], insn, a)) return false;
      line(std::format("{} = {};", vreg(v.dst), fresult(v, std::format("unpackHalf2x16({}).x", a))));
      return true;
    }
    if (n == "v_cvt_f16_f32") {
      if (!fsrc(v, 0, insn, a)) return false;
      line(std::format("{} = ({} & 0xffff0000u) | (packHalf2x16(vec2({}, 0.0)) & 0xffffu);", vreg(v.dst),
                       vreg(v.dst), a));
      return true;
    }
    if (n == "v_cvt_pkrtz_f16_f32") {
      if (!fsrc(v, 0, insn, a) || !fsrc(v, 1, insn, b)) return false;
      line(std::format("{} = packHalf2x16(vec2({}, {}));", vreg(v.dst), a, b));
      return true;
    }
    if (n == "v_fma_mixlo_f16" || n == "v_fma_mixhi_f16" || n == "v_fma_mix_f32") {
      std::string s[3];
      for (int k = 0; k < 3; ++k) {
        std::string u;
        if (!src(v.src[k], insn, u)) return false;
        if (v.opsel_hi & (1u << k))  // f16 operand, half selected by op_sel
          s[k] = std::format("unpackHalf2x16({}).{}", u, (v.opsel & (1u << k)) ? 'y' : 'x');
        else
          s[k] = std::format("uintBitsToFloat({})", u);
        if (v.neg & (1u << k)) s[k] = std::format("(-{})", s[k]);
      }
      std::string r = std::format("fma({}, {}, {})", s[0], s[1], s[2]);
      if (v.clamp) r = std::format("clamp({}, 0.0, 1.0)", r);
      if (n == "v_fma_mix_f32") {
        line(std::format("{} = floatBitsToUint({});", vreg(v.dst), r));
      } else if (n == "v_fma_mixlo_f16") {
        line(std::format("{} = ({} & 0xffff0000u) | (packHalf2x16(vec2({}, 0.0)) & 0xffffu);", vreg(v.dst),
                         vreg(v.dst), r));
      } else {
        line(std::format("{} = ({} & 0xffffu) | (packHalf2x16(vec2({}, 0.0)) << 16);", vreg(v.dst), vreg(v.dst), r));
      }
      return true;
    }
    // Integer add/sub with carry: the carry is a lane mask (vcc, or an SGPR
    // pair in the VOP3 form); carry-in reads this lane's bit.
    if (wave_ && (n == "v_add_co_u32" || n == "v_sub_co_u32" || n == "v_subrev_co_u32" || n == "v_add_co_ci_u32" ||
                  n == "v_sub_co_ci_u32" || n == "v_subrev_co_ci_u32")) {
      if (!src(v.src[0], insn, a) || !src(v.src[1], insn, b)) return false;
      const bool ci = n.ends_with("_ci_u32");
      std::string cin = "0u";
      if (ci) {
        std::string m = "vcc_lo";
        if (insn.format == Format::Vop3 && !src(v.src[2], insn, m)) return false;
        cin = std::format("uint({})", mask_bit(insn.format == Format::Vop3 ? v.src[2] : kVccLo, m));
      }
      if (n.find("subrev") != std::string_view::npos) std::swap(a, b);
      const bool sub = n.find("sub") != std::string_view::npos;
      if (sub) line(std::format("{{ uint64_t w = uint64_t({}) - uint64_t({}) - uint64_t({}); {} = uint(w); cmpv = (w >> 32) != uint64_t(0); }}", a, b, cin, vreg(v.dst)));
      else line(std::format("{{ uint64_t w = uint64_t({}) + uint64_t({}) + uint64_t({}); {} = uint(w); cmpv = (w >> 32) != uint64_t(0); }}", a, b, cin, vreg(v.dst)));
      const uint32_t sdst = insn.format == Format::Vop3 ? v.sdst : kVccLo;
      post_.push_back(ballot_store(sdst));
      return true;
    }
    // Per-lane: the carry is this lane's bool (vcc) or a lane-mask SGPR
    // (all ones or zero); lanes exec has off keep the VGPR and carry false.
    if (!wave_ && (n == "v_add_co_u32" || n == "v_sub_co_u32" || n == "v_subrev_co_u32" || n == "v_add_co_ci_u32" ||
                   n == "v_sub_co_ci_u32" || n == "v_subrev_co_ci_u32")) {
      if (!src(v.src[0], insn, a) || !src(v.src[1], insn, b)) return false;
      std::string cin = "0u";
      if (n.ends_with("_ci_u32")) {
        const uint32_t c = insn.format == Format::Vop3 ? v.src[2] : kVccLo;
        if (c == kVccLo) cin = "uint(vcc)";
        else if (c < 106 && dyn_[c]) cin = std::format("uint(sd{} != 0u)", c);
        else if (c < 106) {
          std::string m;
          if (!src(c, insn, m)) return false;
          cin = std::format("(({} >> (gl_SubgroupInvocationID & 31u)) & 1u)", m);
          uses_subgroup_id_ = true;
        } else return fail("carry-in operand");
      }
      if (n.find("subrev") != std::string_view::npos) std::swap(a, b);
      const char* op = n.find("sub") != std::string_view::npos ? "-" : "+";
      const uint32_t sdst = insn.format == Format::Vop3 ? v.sdst : kVccLo;
      if (sdst != kVccLo && (sdst >= 105 || sdst == kNull)) {
        if (sdst != kNull) return fail("carry into an SGPR other than vcc");
      }
      unguarded_ = true;
      const std::string on = exec_written_ ? "ex != 0u" : "true";
      line(std::format("{{ uint64_t w = uint64_t({}) {} uint64_t({}) {} uint64_t({}); bool on = {};", a, op, b, op, cin, on));
      line(std::format("  if (on) {} = uint(w);", vreg(v.dst)));
      if (sdst == kVccLo) line("  vcc = on && (w >> 32) != uint64_t(0); }");
      else if (sdst == kNull) line("}");
      else {
        line(std::format("  sd{} = on && (w >> 32) != uint64_t(0) ? 0xffffffffu : 0u; }}", sdst));
        dyn_[sdst] = mask_[sdst] = true;
        if (pairs64_) line(std::format("sd{} = sd{};", sdst + 1, sdst)), dyn_[sdst + 1] = mask_[sdst + 1] = true;
      }
      if (exec_written_) uses_ex_ = true;
      return true;
    }
    // 64-bit shifts (result in a VGPR pair)
    if (n == "v_lshrrev_b64" || n == "v_lshlrev_b64" || n == "v_ashrrev_i64") {
      std::string lo, hi;
      if (!src(v.src[0], insn, a)) return false;
      if (v.src[1] >= 256) {
        lo = vreg(v.src[1] - 256), hi = vreg(v.src[1] - 255);
      } else if (wave_ && v.src[1] < 106) {
        lo = sreg(v.src[1]), hi = sreg(v.src[1] + 1);
      } else {
        uint32_t cst;
        if (v.src[1] == kLiteral) lo = std::format("{:#x}u", insn.literal), hi = "0u";
        else if (inline_constant(v.src[1], cst)) lo = std::format("{:#x}u", cst), hi = (cst >> 31) ? "0xffffffffu" : "0u";
        else return fail("64-bit shift operand");
      }
      const std::string x = std::format("packUint2x32(uvec2({}, {}))", lo, hi);
      const std::string e = n == "v_lshrrev_b64" ? std::format("{} >> ({} & 63u)", x, a)
                            : n == "v_lshlrev_b64" ? std::format("{} << ({} & 63u)", x, a)
                                                   : std::format("uint64_t(int64_t({}) >> ({} & 63u))", x, a);
      line(std::format("{{ uvec2 r = unpackUint2x32({}); {} = r.x; {} = r.y; }}", e, vreg(v.dst), vreg(v.dst + 1)));
      return true;
    }
    if (n == "v_mul_lo_u32" || n == "v_mul_lo_i32") return u2("{} * {}");
    if (n == "v_cvt_pk_u16_u32") return u2("min({}, 0xffffu) | (min({}, 0xffffu) << 16)");
    if (n == "v_cvt_pk_i16_i32")
      return u2("(uint(clamp(int({}), -32768, 32767)) & 0xffffu) | (uint(clamp(int({}), -32768, 32767)) << 16)");
    if (n == "v_mul_hi_u32") return u2("uint((uint64_t({}) * uint64_t({})) >> 32)");
    if (n == "v_mul_hi_i32") return u2("uint((int64_t(int({})) * int64_t(int({}))) >> 32)");
    if (n == "v_mul_i32_i24") return u2("uint(bitfieldExtract(int({}), 0, 24) * bitfieldExtract(int({}), 0, 24))");
    if (n == "v_max_i32") return u2("uint(max(int({}), int({})))");
    if (n == "v_min_i32") return u2("uint(min(int({}), int({})))");
    if (n == "v_not_b32") {
      if (!src(v.src[0], insn, a)) return false;
      line(std::format("{} = ~{};", vreg(v.dst), a));
      return true;
    }
    if (n == "v_bfrev_b32" || n == "v_ffbh_u32" || n == "v_ffbl_b32" || n == "v_ffbh_i32" || n == "v_cvt_f32_ubyte0" ||
        n == "v_cvt_f32_ubyte1" || n == "v_cvt_f32_ubyte2" || n == "v_cvt_f32_ubyte3") {
      if (!src(v.src[0], insn, a)) return false;
      std::string e;
      if (n == "v_bfrev_b32") e = std::format("bitfieldReverse({})", a);
      else if (n == "v_ffbh_u32") e = std::format("({0}) == 0u ? 0xffffffffu : uint(31 - findMSB({0}))", a);
      else if (n == "v_ffbl_b32") e = std::format("uint(findLSB({}))", a);
      else if (n == "v_ffbh_i32") e = std::format("(int({0}) == 0 || int({0}) == -1) ? 0xffffffffu : uint(31 - findMSB(int({0})))", a);
      else e = fresult(v, std::format("float(({} >> {}u) & 0xffu)", a, (n.back() - '0') * 8));
      line(std::format("{} = {};", vreg(v.dst), e));
      return true;
    }
    if (n == "v_bcnt_u32_b32") return u2("uint(bitCount({})) + {}");
    if (n == "v_bfm_b32") return u2("((1u << ({} & 31u)) - 1u) << ({} & 31u)");
    if (n == "v_ldexp_f32") {
      if (!fsrc(v, 0, insn, a) || !src(v.src[1], insn, b)) return false;
      line(std::format("{} = {};", vreg(v.dst), fresult(v, std::format("ldexp({}, clamp(int({}), -256, 256))", a, b))));
      return true;
    }
    if (n == "v_mbcnt_lo_u32_b32" && wave_)
      return u2(wave64_ ? "uint(bitCount(lane < 32u ? ({0} & ((1u << lane) - 1u)) : {0})) + {1}"
                        : "uint(bitCount({} & ((1u << lane) - 1u))) + {}");
    if (n == "v_mbcnt_hi_u32_b32" && wave_)
      return u2(wave64_ ? "uint(lane < 32u ? 0 : bitCount({0} & ((1u << (lane - 32u)) - 1u))) + {1}"
                        : "(0u * {}) + {}");  // wave32: no lanes 32-63
    if (n == "v_add_lshl_u32" || n == "v_lshl_add_u32" || n == "v_bfi_b32" || n == "v_alignbit_b32" ||
        n == "v_med3_u32" || n == "v_med3_i32" || n == "v_min3_u32" || n == "v_max3_u32" || n == "v_min3_i32" ||
        n == "v_max3_i32" || n == "v_alignbyte_b32" || n == "v_xad_u32" || n == "v_xor3_b32" || n == "v_bfe_i32" ||
        n == "v_mad_u32_u16" || n == "v_mad_i32_i24" || n == "v_perm_b32") {
      if (!src(v.src[0], insn, a) || !src(v.src[1], insn, b) || !src(v.src[2], insn, c)) return false;
      std::string e;
      if (n == "v_add_lshl_u32") e = std::format("({} + {}) << ({} & 31u)", a, b, c);
      else if (n == "v_lshl_add_u32") e = std::format("({} << ({} & 31u)) + {}", a, b, c);
      else if (n == "v_bfi_b32") e = std::format("({0} & {1}) | (~{0} & {2})", a, b, c);
      else if (n == "v_alignbit_b32") e = std::format("uint((packUint2x32(uvec2({1}, {0})) >> ({2} & 31u)) & uint64_t(0xffffffffu))", a, b, c);
      else if (n == "v_alignbyte_b32") e = std::format("uint((packUint2x32(uvec2({1}, {0})) >> (({2} & 3u) * 8u)) & uint64_t(0xffffffffu))", a, b, c);
      else if (n == "v_med3_u32") e = std::format("max(min({0}, {1}), min(max({0}, {1}), {2}))", a, b, c);
      else if (n == "v_med3_i32") e = std::format("uint(max(min(int({0}), int({1})), min(max(int({0}), int({1})), int({2}))))", a, b, c);
      else if (n == "v_min3_u32") e = std::format("min(min({}, {}), {})", a, b, c);
      else if (n == "v_max3_u32") e = std::format("max(max({}, {}), {})", a, b, c);
      else if (n == "v_min3_i32") e = std::format("uint(min(min(int({}), int({})), int({})))", a, b, c);
      else if (n == "v_max3_i32") e = std::format("uint(max(max(int({}), int({})), int({})))", a, b, c);
      else if (n == "v_xad_u32") e = std::format("({} ^ {}) + {}", a, b, c);
      else if (n == "v_xor3_b32") e = std::format("{} ^ {} ^ {}", a, b, c);
      else if (n == "v_bfe_i32") e = std::format("uint(bitfieldExtract(int({}), int({} & 31u), int({} & 31u)))", a, b, c);
      else if (n == "v_mad_u32_u16") e = std::format("({} & 0xffffu) * ({} & 0xffffu) + {}", a, b, c);
      else if (n == "v_mad_i32_i24") e = std::format("uint(bitfieldExtract(int({}), 0, 24) * bitfieldExtract(int({}), 0, 24) + int({}))", a, b, c);
      else {  // v_perm_b32: bytes of {a, b} selected by c
        line(std::format("{{ uint64_t pb = packUint2x32(uvec2({1}, {0})); uint sel = {2}, r = 0u;", a, b, c));
        line("  for (uint i = 0u; i < 4u; ++i) { uint q = (sel >> (i * 8u)) & 0xffu; uint byte;");
        line("    if (q < 8u) byte = uint((pb >> (q * 8u)) & uint64_t(0xffu));");
        line("    else if (q == 12u) byte = 0u; else if (q > 12u) byte = 0xffu;");
        line("    else { uint src = uint((pb >> (((q - 8u) * 2u + 1u) * 8u)) & uint64_t(0xffu)); byte = (src & 0x80u) != 0u ? 0xffu : 0u; }");
        line("    r |= byte << (i * 8u); }");
        line(std::format("  {} = r; }}", vreg(v.dst)));
        return true;
      }
      line(std::format("{} = {};", vreg(v.dst), e));
      return true;
    }
    if (n == "v_cubeid_f32" || n == "v_cubema_f32" || n == "v_cubesc_f32" || n == "v_cubetc_f32") {
      if (!fsrc(v, 0, insn, a) || !fsrc(v, 1, insn, b) || !fsrc(v, 2, insn, c)) return false;
      line(std::format("{} = {};", vreg(v.dst), fresult(v, std::format("{}(vec3({}, {}, {}))", n.substr(2, 6), a, b, c))));
      return true;
    }
    if (n == "v_cvt_pk_u8_f32") {
      // Byte (src1 & 3) of src2 = src0 rounded and clamped to [0, 255].
      if (!fsrc(v, 0, insn, a) || !src(v.src[1], insn, b) || !src(v.src[2], insn, c)) return false;
      line(std::format("{} = bitfieldInsert({}, uint(clamp(roundEven({}), 0.0, 255.0)), int(({} & 3u) * 8u), 8);",
                       vreg(v.dst), c, a, b));
      return true;
    }
    if (n == "v_med3_f32" || n == "v_min3_f32" || n == "v_max3_f32") {
      if (!fsrc(v, 0, insn, a) || !fsrc(v, 1, insn, b) || !fsrc(v, 2, insn, c)) return false;
      std::string e;
      if (n == "v_med3_f32") e = std::format("max(min({0}, {1}), min(max({0}, {1}), {2}))", a, b, c);
      else if (n == "v_min3_f32") e = std::format("min(min({}, {}), {})", a, b, c);
      else e = std::format("max(max({}, {}), {})", a, b, c);
      line(std::format("{} = {};", vreg(v.dst), fresult(v, e)));
      return true;
    }
    if (n == "v_cmp_class_f32" || n == "v_cmpx_class_f32" || n == "v_cmp_class_f16" || n == "v_cmpx_class_f16") {
      // class mask: 0 sNaN 1 qNaN 2 -inf 3 -normal 4 -denorm 5 -0 6 +0 7 +denorm 8 +normal 9 +inf
      if (n.ends_with("_f16")) {
        // From the half's bits (abs / neg act on the sign bit).
        if (!src(v.src[0], insn, a) || !src(v.src[1], insn, b)) return false;
        std::string h = std::format("({} & 0xffffu)", a);
        if (v.abs & 1) h = std::format("({} & 0x7fffu)", h);
        if (v.neg & 1) h = std::format("({} ^ 0x8000u)", h);
        line(std::format("{{ uint h = {}; uint m = {}; bool neg = (h >> 15) != 0u; uint e = (h >> 10) & 31u, f = h & 0x3ffu; uint cls;", h, b));
        line("  if (e == 31u) cls = f != 0u ? ((f & 0x200u) != 0u ? 1u : 0u) : (neg ? 2u : 9u);");
        line("  else if (e == 0u) cls = f == 0u ? (neg ? 5u : 6u) : (neg ? 4u : 7u); else cls = neg ? 3u : 8u;");
      } else {
        if (!fsrc(v, 0, insn, a) || !src(v.src[1], insn, b)) return false;
        line(std::format("{{ float x = {}; uint m = {}; uint u = floatBitsToUint(x); bool neg = (u >> 31) != 0u; uint cls;", a, b));
        line("  if (isnan(x)) cls = (u & 0x400000u) != 0u ? 1u : 0u; else if (isinf(x)) cls = neg ? 2u : 9u;");
        line("  else if (x == 0.0) cls = neg ? 5u : 6u; else if ((u & 0x7f800000u) == 0u) cls = neg ? 4u : 7u; else cls = neg ? 3u : 8u;");
      }
      if (wave_) {
        line("  cmpv = ((m >> cls) & 1u) != 0u; }");
        if (starts(n, "v_cmpx_")) post_.push_back(ballot_store(kExecLo));
        else if (const uint32_t d = compare_dst(insn, v); d != kVccLo) post_.push_back(ballot_store(d));
        else post_.push_back(ballot_store(kVccLo));
      } else {
        line("  vcc = ((m >> cls) & 1u) != 0u; }");
      }
      return true;
    }
    // compares into vcc (wave mode: also into an SGPR pair, and v_cmpx into exec)
    if (starts(n, "v_cmp_") || starts(n, "v_cmpx_")) {
      const bool to_exec = starts(n, "v_cmpx_");
      static const std::pair<std::string_view, const char*> kOps[] = {
          {"eq", "=="}, {"lg", "!="}, {"neq", "!="}, {"ne", "!="}, {"lt", "<"},
          {"le", "<="}, {"gt", ">"}, {"ge", ">="}, {"nlt", ">="}, {"nle", ">"},
          {"ngt", "<="}, {"nge", "<"}, {"o", "o"}, {"u", "u"}, {"nlg", "=="}};
      const std::string_view rest = n.substr(to_exec ? 7 : 6);
      const size_t us = rest.find('_');
      if (us == std::string_view::npos) return fail("");
      const std::string_view op = rest.substr(0, us), type = rest.substr(us + 1);
      const char* cmp = nullptr;
      for (const auto& [k, o] : kOps)
        if (op == k) cmp = o;
      if (!cmp && op != "f" && op != "t" && op != "tru") return fail("");
      // Per-lane mode, a compare into an SGPR (pair): a GPU-side SGPR that
      // holds all ones or zero in each lane - what this lane's bit of the
      // mask would be - for s_and/s_or of masks and v_cndmask.
      // A compare into exec (VOP3 v_cmp_* exec_lo, ...) is v_cmpx here.
      const bool into_exec = !wave_ && (to_exec || compare_dst(insn, v) == kExecLo);
      const uint32_t lane_mask_dst =
          !wave_ && !into_exec && compare_dst(insn, v) != kVccLo ? compare_dst(insn, v) : kNull;
      if (lane_mask_dst != kNull && lane_mask_dst >= 105) return fail("compare into an SGPR pair");
      if (op == "f" || op == "t" || op == "tru") {
        a = b = "0u";
        cmp = op == "f" ? "!=" : "==";
      } else if (type == "f32") {
        if (!fsrc(v, 0, insn, a) || !fsrc(v, 1, insn, b)) return false;
      } else if (type == "u32" || type == "i32") {
        if (!src(v.src[0], insn, a) || !src(v.src[1], insn, b)) return false;
        if (type == "i32") {
          a = std::format("int({})", a);
          b = std::format("int({})", b);
        }
      } else if ((type == "u64" || type == "i64") && wave_) {
        // VGPR pairs or 64-bit scalar operands.
        const auto wide = [&](uint32_t s, std::string& e) {
          if (s >= 256) return e = std::format("packUint2x32(uvec2({}, {}))", vreg(s - 256), vreg(s - 255)), true;
          return src64(s, insn, e);
        };
        if (!wide(v.src[0], a) || !wide(v.src[1], b)) return false;
        if (type == "i64") {
          a = std::format("int64_t({})", a);
          b = std::format("int64_t({})", b);
        }
      } else if (type == "u16" || type == "i16") {
        if (!src(v.src[0], insn, a) || !src(v.src[1], insn, b)) return false;
        a = type == "u16" ? std::format("({} & 0xffffu)", a) : std::format("bitfieldExtract(int({}), 0, 16)", a);
        b = type == "u16" ? std::format("({} & 0xffffu)", b) : std::format("bitfieldExtract(int({}), 0, 16)", b);
      } else if (type == "f16") {
        std::string ua, ub;
        if (!src(v.src[0], insn, ua) || !src(v.src[1], insn, ub)) return false;
        a = std::format("unpackHalf2x16({}).x", ua);
        b = std::format("unpackHalf2x16({}).x", ub);
        if (v.abs & 1) a = std::format("abs({})", a);
        if (v.abs & 2) b = std::format("abs({})", b);
        if (v.neg & 1) a = std::format("(-{})", a);
        if (v.neg & 2) b = std::format("(-{})", b);
      } else {
        return fail("");
      }
      // The n* forms (nlt, nge, ...) are true for unordered operands.
      const bool unordered = op.size() > 1 && op[0] == 'n' && op != "ne" && op != "neq";
      std::string e = std::format("{} {} {}", a, cmp, b);
      if (op == "o") e = std::format("!isnan({}) && !isnan({})", a, b);
      else if (op == "u") e = std::format("isnan({}) || isnan({})", a, b);
      else if (op == "nlg") e = std::format("!({0} < {1} || {0} > {1})", a, b);
      else if (op == "neq" && type == "f32") e = std::format("!({} == {})", a, b);
      else if (unordered) e = std::format("!({} {} {})", a, std::string_view(cmp) == ">=" ? "<" : std::string_view(cmp) == ">" ? "<=" : std::string_view(cmp) == "<=" ? ">" : ">=", b);
      if (!wave_) {
        // Lanes exec has off compare as false (their bits are cleared);
        // v_cmpx turns this lane off when false.
        unguarded_ = true;
        if (into_exec) {
          line(std::format("ex = ({}) ? ex : 0u;", e));
          exec_written_ = uses_ex_ = true;
          return true;
        }
        const std::string on = exec_written_ ? std::format("ex != 0u && ({})", e) : e;
        if (lane_mask_dst != kNull) {
          // (wave64: the SGPR pair, both halves alike)
          line(std::format("sd{} = ({}) ? 0xffffffffu : 0u;", lane_mask_dst, on));
          dyn_[lane_mask_dst] = mask_[lane_mask_dst] = true;
          if (pairs64_) {
            line(std::format("sd{} = sd{};", lane_mask_dst + 1, lane_mask_dst));
            dyn_[lane_mask_dst + 1] = mask_[lane_mask_dst + 1] = true;
          }
          return true;
        }
        line(std::format("vcc = {};", on));
        return true;
      }
      line(std::format("cmpv = {};", e));
      if (to_exec) post_.push_back(ballot_store(kExecLo));
      else if (const uint32_t d = compare_dst(insn, v); d != kVccLo) post_.push_back(ballot_store(d));
      else post_.push_back(ballot_store(kVccLo));
      return true;
    }
    return fail("");
  }

  bool emit_interp(const rdna2::Instruction& insn) {
    const uint32_t w0 = insn.words[0];
    const uint32_t attr = (w0 >> 10) & 0x3f, chan = (w0 >> 8) & 3, op = (w0 >> 16) & 3, dst = (w0 >> 18) & 0xff;
    out_.inputs = std::max(out_.inputs, attr + 1);
    if (op == 0) return true;  // v_interp_p1_f32: the p2 that follows writes the interpolated value
    if (op == 2) flat_inputs_.insert(attr);  // v_interp_mov_f32
    line(std::format("{} = floatBitsToUint(a_{}.{});", vreg(dst), attr, "xyzw"[chan]));
    return true;
  }

  // 16-bit attributes (VOP3): v_interp_p1ll_f16 / p1lv_f16 D, attr, i and
  // v_interp_p2_f16 D, attr, j, p1. src0 holds the attribute (bits 0-5) and
  // channel (bits 6-7); p2 writes the interpolated half into D's low half
  // (opsel bit 3: the high half), keeping the other.
  bool emit_interp_f16(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    const uint32_t w0 = insn.words[0], w1 = insn.words[1];
    const uint32_t dst = w0 & 0xff, raw = w1 & 0x1ff, attr = raw & 0x3f, chan = (raw >> 6) & 3;
    const uint32_t opsel = (w0 >> 11) & 0xf;
    out_.inputs = std::max(out_.inputs, attr + 1);
    if (n == "v_interp_p1ll_f16" || n == "v_interp_p1lv_f16") return true;  // the p2 writes the value
    if (n != "v_interp_p2_f16") return fail("");
    const std::string d = vreg(dst);
    const std::string h = std::format("(packHalf2x16(vec2(a_{}.{}, 0.0)) & 0xffffu)", attr, "xyzw"[chan]);
    if (opsel & 8) line(std::format("{0} = ({0} & 0xffffu) | ({1} << 16);", d, h));
    else line(std::format("{0} = ({0} & 0xffff0000u) | {1};", d, h));
    return true;
  }

  // Buffer address arithmetic common to MUBUF and MTBUF.
  // `dword3`: the descriptor's dword 3 (format, swizzles). The descriptor is
  // a CPU-resolved Buffer slot, or (gpu_desc_) the V# in the SGPRs.
  bool buffer_address(const rdna2::Instruction& insn, std::string& dword3, std::string& addr, std::string& bound) {
    const uint32_t w0 = insn.words[0], w1 = insn.words[1];
    const uint32_t offset = w0 & 0xfff, offen = (w0 >> 12) & 1, idxen = (w0 >> 13) & 1;
    const uint32_t vaddr = w1 & 0xff, srsrc = ((w1 >> 16) & 0x1f) * 4, soffset = (w1 >> 24) & 0xff;
    std::string lo, hi, stride, records;
    if (gpu_desc_.count(index_) || gpu_words(srsrc, 4)) {
      lo = sval(srsrc);
      const std::string w1v = sval(srsrc + 1);
      hi = std::format("({} & 0xffffu)", w1v);
      stride = std::format("(({} >> 16) & 0x3fffu)", w1v);
      records = sval(srsrc + 2);
      dword3 = sval(srsrc + 3);
    } else {
      const uint32_t base = add_slot(SlotKind::Buffer, srsrc, 5);
      const std::string_view n = name_of(insn);
      if (n.find("store") != std::string_view::npos || n.find("atomic") != std::string_view::npos)
        out_.slots.back().written = true;
      lo = std::format("D({}u)", base);
      hi = std::format("D({}u)", base + 1);
      stride = std::format("D({}u)", base + 2);
      records = std::format("D({}u)", base + 3);
      dword3 = std::format("D({}u)", base + 4);
    }
    std::string so;
    if (!src(soffset, insn, so)) return false;
    std::string index = idxen ? vreg(vaddr) : "0u";
    std::string voff = offen ? vreg(vaddr + idxen) : "0u";
    addr = std::format("(packUint2x32(uvec2({}, {})) + uint64_t({}) * uint64_t({}) + uint64_t({} + {} + {}u))", lo, hi,
                       index, stride, voff, so, offset);
    bound = idxen ? std::format("({} < {})", index, records) : std::format("({} + {} + {}u < {})", voff, so, offset, records);
    return true;
  }

  bool emit_mubuf(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    if (wave_ && (starts(n, "buffer_store") || starts(n, "buffer_atomic"))) return emit_mubuf_write(insn);
    if (starts(n, "buffer_load_format_") && !starts(n, "buffer_load_format_d16")) {
      // Typed load: the data format is the descriptor's (dword 3 bits 12-18).
      const int comps = n.ends_with("_xyzw") ? 4 : n.ends_with("_xyz") ? 3 : n.ends_with("_xy") ? 2 : 1;
      const uint32_t vdata = (insn.words[1] >> 8) & 0xff;
      std::string slot, addr, bound;
      if (!buffer_address(insn, slot, addr, bound)) return false;
      line("{");
      line(std::format("  uvec4 t = fetch_format({}, ({} >> 12) & 0x7fu, {});", addr, slot, bound));
      for (int k = 0; k < comps; ++k) line(std::format("  {} = t.{};", vreg(vdata + k), "xyzw"[k]));
      line("}");
      uses_fetch_format_ = true;
      return true;
    }
    int words = 0;
    if (n == "buffer_load_dword") words = 1;
    else if (n == "buffer_load_dwordx2") words = 2;
    else if (n == "buffer_load_dwordx3") words = 3;
    else if (n == "buffer_load_dwordx4") words = 4;
    else return fail("");
    const uint32_t vdata = (insn.words[1] >> 8) & 0xff;
    std::string slot, addr, bound;
    if (!buffer_address(insn, slot, addr, bound)) return false;
    line("{");
    line(std::format("  uint64_t a = {}; bool inb = {};", addr, bound));
    if (words == 1) {
      line(std::format("  {} = inb ? ld32(a) : 0u;", vreg(vdata)));
    } else {
      // One address translation when the dwords are in one 64 KiB page.
      line(std::format("  if (inb && (uint(a) & 3u) == 0u && (uint(a) & 0xffffu) + {}u <= 0x10000u) {{ Words pw = Words(gpa(a));",
                       words * 4));
      for (int k = 0; k < words; ++k) line(std::format("    {} = pw.w[{}];", vreg(vdata + k), k));
      line("  } else {");
      for (int k = 0; k < words; ++k)
        line(std::format("    {} = inb ? ld32(a + {}ul) : 0u;", vreg(vdata + k), k * 4));
      line("  }");
    }
    line("}");
    return true;
  }

  // Wave mode: buffer stores and atomics (32-bit words through the buffer's
  // device address; the bound check uses the descriptor's size).
  bool emit_mubuf_write(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    const uint32_t vdata = (insn.words[1] >> 8) & 0xff;
    const bool glc = (insn.words[0] >> 14) & 1;
    std::string slot, addr, bound;
    if (!buffer_address(insn, slot, addr, bound)) return false;
    line("{");
    line(std::format("  uint64_t a = {}; bool inb = {};", addr, bound));
    int words = 0;
    if (n == "buffer_store_dword" || n == "buffer_store_format_x") words = 1;
    else if (n == "buffer_store_dwordx2" || n == "buffer_store_format_xy") words = 2;
    else if (n == "buffer_store_dwordx3" || n == "buffer_store_format_xyz") words = 3;
    else if (n == "buffer_store_dwordx4" || n == "buffer_store_format_xyzw") words = 4;
    if (words) {
      for (int k = 0; k < words; ++k) line(std::format("  if (inb) st32(a + {}ul, {});", k * 4, vreg(vdata + k)));
      line("}");
      return true;
    }
    if (n == "buffer_store_byte" || n == "buffer_store_short" || n == "buffer_store_format_d16_x") {
      const bool byte = n == "buffer_store_byte";
      line(std::format("  if (inb) {{ uint s = uint(a & uint64_t({})) * 8u; uint m = {}u << s;", byte ? 3 : 2, byte ? "0xff" : "0xffff"));
      line(std::format("    Words p = Words(gpw(a & ~uint64_t(3))); atomicAnd(p.w[0], ~m); atomicOr(p.w[0], ({} << s) & m); }}", vreg(vdata)));
      line("}");
      return true;
    }
    if (n == "buffer_store_format_d16_xy") {
      line(std::format("  if (inb) st32(a, ({} & 0xffffu) | ({} << 16));", vreg(vdata), vreg(vdata + 1)));
      line("}");
      return true;
    }
    if (n == "buffer_store_format_d16_xyzw") {
      line(std::format("  if (inb) {{ st32(a, ({} & 0xffffu) | ({} << 16)); st32(a + 4ul, ({} & 0xffffu) | ({} << 16)); }}",
                       vreg(vdata), vreg(vdata + 1), vreg(vdata + 2), vreg(vdata + 3)));
      line("}");
      return true;
    }
    static const std::pair<std::string_view, const char*> kAtomics[] = {
        {"buffer_atomic_add", "atomicAdd"}, {"buffer_atomic_umin", "atomicMin"}, {"buffer_atomic_umax", "atomicMax"},
        {"buffer_atomic_and", "atomicAnd"}, {"buffer_atomic_or", "atomicOr"}, {"buffer_atomic_xor", "atomicXor"},
        {"buffer_atomic_swap", "atomicExchange"}, {"buffer_atomic_sub", ""}, {"buffer_atomic_inc", ""},
        {"buffer_atomic_cmpswap", ""}};
    for (const auto& [k, f] : kAtomics) {
      if (n != k) continue;
      const std::string place = "Words(gpw(a & ~uint64_t(3))).w[0]";
      std::string call;
      if (n == "buffer_atomic_sub") call = std::format("atomicAdd({}, uint(-int({})))", place, vreg(vdata));
      else if (n == "buffer_atomic_inc") return fail("buffer_atomic_inc");
      else if (n == "buffer_atomic_cmpswap") call = std::format("atomicCompSwap({}, {}, {})", place, vreg(vdata + 1), vreg(vdata));
      else call = std::format("{}({}, {})", f, place, vreg(vdata));
      line(std::format("  uint r = inb ? {} : 0u;", call));
      if (glc) line(std::format("  {} = r;", vreg(vdata)));
      line("}");
      return true;
    }
    return fail("");
  }

  // MTBUF: typed loads (gfx10 unified buffer formats).
  bool emit_mtbuf(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    int comps = 0;
    if (n == "tbuffer_load_format_x") comps = 1;
    else if (n == "tbuffer_load_format_xy") comps = 2;
    else if (n == "tbuffer_load_format_xyz") comps = 3;
    else if (n == "tbuffer_load_format_xyzw") comps = 4;
    else return fail("");
    const uint32_t format = (insn.words[0] >> 19) & 0x7f;
    const uint32_t vdata = (insn.words[1] >> 8) & 0xff;
    // (bytes per element, components, kind): 'u' unorm8, 'U' unorm16, 'h' half, 'f' float, 'i' uint32
    struct Fmt {
      uint32_t id;
      int comps;
      char kind;
    };
    static const Fmt kFormats[] = {{1, 1, 'u'}, {14, 2, 'u'}, {56, 4, 'u'}, {7, 1, 'U'}, {23, 2, 'U'},
                                   {65, 4, 'U'}, {13, 1, 'h'}, {29, 2, 'h'}, {71, 4, 'h'}, {22, 1, 'f'},
                                   {64, 2, 'f'}, {74, 3, 'f'}, {77, 4, 'f'}, {20, 1, 'i'}, {62, 2, 'i'},
                                   {72, 3, 'i'}, {75, 4, 'i'}, {5, 1, 'b'}, {18, 2, 'b'}, {60, 4, 'b'}};
    const Fmt* fmt = nullptr;
    for (const Fmt& f : kFormats)
      if (f.id == format) fmt = &f;
    static const std::set<uint32_t> kFetchFormats = {1,  2,  5,  6,  7,  8,  11, 12, 13, 14, 15, 18, 19,
                                                     20, 21, 22, 23, 24, 27, 28, 29, 56, 57, 60, 61, 62,
                                                     63, 64, 65, 66, 69, 70, 71, 72, 73, 74, 75, 76, 77,
                                                     36, 50, 51, 54, 55};
    if (wave_ && kFetchFormats.count(format)) {
      // Every gfx10 format through the typed-load helper.
      std::string d3, addr, bound;
      if (!buffer_address(insn, d3, addr, bound)) return false;
      line("{");
      line(std::format("  uvec4 t = fetch_format({}, {}u, {});", addr, format, bound));
      for (int k = 0; k < comps; ++k) line(std::format("  {} = t.{};", vreg(vdata + k), "xyzw"[k]));
      line("}");
      uses_fetch_format_ = true;
      return true;
    }
    if (!fmt) return fail(std::format("buffer format {}", format));
    std::string slot, addr, bound;
    if (!buffer_address(insn, slot, addr, bound)) return false;
    line("{");
    line(std::format("  uint64_t a = {}; bool inb = {};", addr, bound));
    std::string value[4];
    switch (fmt->kind) {
      case 'u':
        line("  uint w = inb ? ld32(a) : 0u;");
        for (int k = 0; k < 4; ++k) value[k] = std::format("floatBitsToUint(float((w >> {}u) & 0xffu) / 255.0)", k * 8);
        break;
      case 'b':
        line("  uint w = inb ? ld32(a) : 0u;");
        for (int k = 0; k < 4; ++k) value[k] = std::format("((w >> {}u) & 0xffu)", k * 8);
        break;
      case 'U':
        line("  uint w0 = inb ? ld32(a) : 0u; uint w1 = inb && " + std::to_string(fmt->comps) + " > 2 ? ld32(a + 4ul) : 0u;");
        value[0] = "floatBitsToUint(float(w0 & 0xffffu) / 65535.0)";
        value[1] = "floatBitsToUint(float(w0 >> 16) / 65535.0)";
        value[2] = "floatBitsToUint(float(w1 & 0xffffu) / 65535.0)";
        value[3] = "floatBitsToUint(float(w1 >> 16) / 65535.0)";
        break;
      case 'h':
        line("  uint w0 = inb ? ld32(a) : 0u; uint w1 = inb && " + std::to_string(fmt->comps) + " > 2 ? ld32(a + 4ul) : 0u;");
        value[0] = "floatBitsToUint(unpackHalf2x16(w0).x)";
        value[1] = "floatBitsToUint(unpackHalf2x16(w0).y)";
        value[2] = "floatBitsToUint(unpackHalf2x16(w1).x)";
        value[3] = "floatBitsToUint(unpackHalf2x16(w1).y)";
        break;
      default:  // 'f', 'i': 32-bit components
        for (int k = 0; k < 4; ++k) value[k] = std::format("(inb ? ld32(a + {}ul) : 0u)", k * 4);
        break;
    }
    const uint32_t one = fmt->kind == 'b' || fmt->kind == 'i' ? 1u : 0x3f800000u;
    for (int k = 0; k < comps; ++k) {
      const std::string v = k < fmt->comps ? value[k] : (k == 3 ? std::format("{:#x}u", one) : "0u");
      line(std::format("  {} = {};", vreg(vdata + k), v));
    }
    line("}");
    return true;
  }

  // An image's Texture / Image slot words as a uvec4 expression: the
  // CPU-resolved slot, or (gpu_desc_) a lookup of the descriptor in the SGPRs.
  std::string image_words(SlotKind kind, uint32_t srsrc) {
    if (gpu_desc_.count(index_) || gpu_words(srsrc, 8)) {
      const std::string v = std::format("dq{}", temp_++);
      std::string w[8];
      for (int k = 0; k < 8; ++k) w[k] = sval(srsrc + k);
      line(std::format("uvec4 {} = desc_lookup({}u, uvec4({}, {}, {}, {}), uvec4({}, {}, {}, {}));", v,
                       kind == SlotKind::Texture ? mem::kDescTexture : mem::kDescImage, w[0], w[1], w[2], w[3], w[4],
                       w[5], w[6], w[7]));
      return v;
    }
    const uint32_t slot = add_slot(kind, srsrc, 4);
    return std::format("uvec4(D({}u), D({}u), D({}u), D({}u))", slot, slot + 1, slot + 2, slot + 3);
  }

  bool emit_mimg(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    const uint32_t w0 = insn.words[0], w1 = insn.words[1];
    const uint32_t dmask = (w0 >> 8) & 0xf, nsa = (w0 >> 1) & 3;
    uint32_t dim = (w0 >> 3) & 7;
    // 1D images are 2D images of height 1 (y = 0 / the texel row's centre).
    const bool one_d = dim == 0;
    if (one_d) dim = 1;
    const uint32_t vaddr = w1 & 0xff, vdata = (w1 >> 8) & 0xff, srsrc = ((w1 >> 16) & 0x1f) * 4,
                   ssamp = ((w1 >> 21) & 0x1f) * 4;
    // Address VGPR i: consecutive from vaddr, or listed one per byte after
    // the two instruction dwords (NSA encoding).
    const auto addr_reg = [&](uint32_t i) {
      if (!nsa || i == 0) return vreg(vaddr + i);
      const uint32_t b = i - 1;
      return vreg((insn.words[2 + b / 4] >> ((b % 4) * 8)) & 0xff);
    };
    // Coordinate i (a 1D image's y is a constant: 0.5 for sampling, 0 for loads;
    // later operands such as the lod shift down by one).
    const bool sampling = starts(n, "image_sample") || starts(n, "image_gather") || n == "image_get_lod";
    const auto A = [&](uint32_t i) {
      if (!one_d) return addr_reg(i);
      if (i == 1) return std::string(sampling ? "0x3f000000u" : "0u");
      return addr_reg(i > 1 ? i - 1 : i);
    };
    if (starts(n, "image_bvh")) {
      // Ray / BVH node intersection (raytracing). The emulator builds no
      // acceleration structures: every node reports no children and no hit
      // (invalid node pointers), so traversal ends at once as a miss.
      for (uint32_t k = 0; k < 4; ++k) line(std::format("{} = 0xffffffffu;", vreg(vdata + k)));
      return true;
    }
    if (n == "image_store" || n == "image_store_mip") {
      // UAV writes: storage images by the same dimension.
      if (dim != 1 && dim != 2 && dim != 5) return fail(std::format("image_store dimension {}", dim));
      const std::string img = image_words(SlotKind::Image, srsrc);
      std::string target, coord;
      if (dim == 1) target = std::format("images[nonuniformEXT({}.y)]", img), coord = std::format("ivec2(int({}), int({}))", A(0), A(1));
      else if (dim == 2) target = std::format("images_3d[nonuniformEXT({}.w)]", img), coord = std::format("ivec3(int({}), int({}), int({}))", A(0), A(1), A(2));
      else if (dim == 5) target = std::format("images_a[nonuniformEXT({}.z)]", img), coord = std::format("ivec3(int({}), int({}), int({}))", A(0), A(1), A(2));
      else return fail(std::format("image_store dimension {}", dim));
      std::string comps[4] = {"0.0", "0.0", "0.0", "1.0"};
      uint32_t r = vdata;
      for (int k = 0; k < 4; ++k)
        if (dmask & (1u << k)) comps[k] = std::format("uintBitsToFloat({})", vreg(r++));
      line(std::format("imageStore({}, {}, vec4({}, {}, {}, {}));", target, coord, comps[0], comps[1], comps[2], comps[3]));
      return true;
    }
    // dim: 1 2D, 2 3D, 3 cube, 5 2D array (others not yet). The texture slot
    // holds the image's index in each bindless array: 2D, 2D array, 3D. A
    // cube is a 2D texture of 6 layers: its coordinates arrive already
    // projected (v_cubesc/tc / |ma| + 1.5, face id), so it is sampled as a
    // 2D array (no filtering across faces).
    const bool cube = dim == 3 && sampling;
    if (cube) dim = 5;
    if (dim != 1 && dim != 2 && dim != 5) return fail(std::format("image dimension {}", dim));
    const std::string tex = image_words(SlotKind::Texture, srsrc);
    const char* type = dim == 1 ? "sampler2D" : dim == 2 ? "sampler3D" : "sampler2DArray";
    const std::string array =
        dim == 1 ? std::format("textures[nonuniformEXT({}.x)]", tex)
        : dim == 2 ? std::format("textures_3d[nonuniformEXT({}.w)]", tex)
                   : std::format("textures_a[nonuniformEXT({}.z)]", tex);
    const auto sampler_index = [&]() {
      if (gpu_samp_.count(index_) || gpu_words(ssamp, 4)) return std::format("sampler_of({}, {})", sval(ssamp), sval(ssamp + 2));
      return std::format("D({}u)", add_slot(SlotKind::Sampler, ssamp, 1));
    };
    const int coords = dim == 1 ? 2 : 3;
    std::string value;
    if (starts(n, "image_sample") || starts(n, "image_gather4") || n == "image_get_lod") {
      // Name: image_sample|image_gather4 [_c] [_lz|_l|_b|_d] [_o]. Address
      // operands in order: offset (_o), bias (_b), depth reference (_c),
      // gradients (_d: d/dx then d/dy of each coordinate but the array
      // slice), coordinates, lod (_l). image_get_lod: the coordinates.
      const bool gather = starts(n, "image_gather4"), get_lod = n == "image_get_lod";
      std::string_view rest = get_lod ? std::string_view() : n.substr(gather ? 13 : 12);
      const bool has_offset = rest.ends_with("_o");
      if (has_offset) rest.remove_suffix(2);
      const bool compare = starts(rest, "_c") && !starts(rest, "_cl");
      if (compare) rest.remove_prefix(2);
      if (!rest.empty() && rest != "_lz" && rest != "_l" && rest != "_b" && rest != "_d") return fail("");
      if (dim == 2 && (gather || compare)) return fail("gather or compare on a 3D image");
      uint32_t a = 0;
      const std::string offset = has_offset ? addr_reg(a++) : "";
      const std::string bias = rest == "_b" ? addr_reg(a++) : "";
      const std::string ref = compare ? addr_reg(a++) : "";
      // Gradients: one per spatial coordinate (1D 1, 2D and 2D arrays 2, 3D and cubes 3).
      const uint32_t gdims = one_d ? 1 : (dim == 2 || cube) ? 3 : 2;
      std::string grad_x, grad_y;
      if (rest == "_d") {
        const auto grad = [&](uint32_t first) {
          std::string v = std::format("vec{}(", cube ? 2u : gdims == 1 ? 2u : gdims);
          for (uint32_t k = 0; k < (cube ? 2 : gdims); ++k) v += std::format("{}uintBitsToFloat({})", k ? ", " : "", addr_reg(first + k));
          if (gdims == 1) v += ", 0.0";
          return v + ")";
        };
        grad_x = grad(a);
        grad_y = grad(a + gdims);
        a += 2 * gdims;
      }
      // Coordinate j after the prefix operands (a 1D image's y is constant;
      // later operands such as the lod shift down by one).
      const uint32_t base = a;
      const auto C = [&](uint32_t j) {
        if (!one_d) return addr_reg(base + j);
        if (j == 1) return std::string("0x3f000000u");
        return addr_reg(base + (j > 1 ? j - 1 : j));
      };
      const std::string smp = sampler_index();
      const std::string sampler = std::format("{}({}, samplers[nonuniformEXT({})])", type, array, smp);
      const std::string tsize = std::format("vec{}(textureSize({}, 0))", coords, sampler);
      line("{");
      std::string coord = std::format("uintBitsToFloat({}), uintBitsToFloat({})", C(0), C(1));
      if (coords == 3)
        coord += dim == 5 ? std::format(", roundEven(uintBitsToFloat({}))", C(2)) : std::format(", uintBitsToFloat({})", C(2));
      line(std::format("  vec{} uv = vec{}({});", coords, coords, coord));
      if (cube) line("  uv.xy -= 1.0;");
      if (has_offset) {
        // Texel offsets: signed 6-bit x, y, z in bytes 0-2.
        line(std::format("  uint o = {};", offset));
        line("  ivec3 io = ivec3(int(o << 26) >> 26, int(o << 18) >> 26, int(o << 10) >> 26);");
        if (dim == 2) line(std::format("  uv += vec3(io) / {};", tsize));
        else line(std::format("  uv.xy += vec2(io.xy) / {}.xy;", tsize));
      }
      const std::string lod = rest == "_l" ? std::format("uintBitsToFloat({})", C(coords)) : "0.0";
      if (compare) {
        // Depth compare (shadow maps) done by hand: the four texels of the
        // bilinear footprint against the reference, filtered by the sampler's
        // filter (point = nearest of the four). Compare function: S# dword 0
        // bits 12-14, result = reference OP texel.
        std::string w0;
        if (gpu_samp_.count(index_) || gpu_words(ssamp, 4)) w0 = sval(ssamp);
        else if (!src(ssamp, insn, w0)) return false;
        line(std::format("  vec4 g = cmp_depth(uintBitsToFloat({}), textureGather({}, uv, 0), ({} >> 12) & 7u);", ref,
                         sampler, w0));
        if (gather) {
          value = "g";
        } else {
          line(std::format("  vec2 f = fract(uv.xy * {}.xy - 0.5);", tsize));
          line(std::format("  if (({} & 1u) == 0u) f = step(vec2(0.5), f);", smp));
          value = "vec4(mix(mix(g.w, g.z, f.x), mix(g.x, g.y, f.x), f.y), 0.0, 0.0, 1.0)";
        }
      } else if (gather) {
        const int comp = dmask & 1 ? 0 : dmask & 2 ? 1 : dmask & 4 ? 2 : 3;
        value = std::format("textureGather({}, uv, {})", sampler, comp);
      } else if (get_lod) {
        value = std::format("vec4(textureQueryLod({}, uv.xy), 0.0, 0.0)", sampler);
      } else if (rest == "_d") {
        value = std::format("textureGrad({}, uv, {}, {})", sampler, grad_x, grad_y);
      } else if (rest == "_lz" || rest == "_l") {
        value = std::format("textureLod({}, uv, {})", sampler, lod);
      } else if (rest == "_b") {
        value = std::format("texture({}, uv, uintBitsToFloat({}))", sampler, bias);
      } else {
        value = std::format("texture({}, uv)", sampler);
      }
      line(std::format("  vec4 t = {};", value));
      if (gather) {
        for (int k = 0; k < 4; ++k) line(std::format("  {} = floatBitsToUint(t.{});", vreg(vdata + k), "xyzw"[k]));
      } else {
        uint32_t r = vdata;
        for (int k = 0; k < 4; ++k)
          if (dmask & (1u << k)) line(std::format("  {} = floatBitsToUint(t.{});", vreg(r++), "xyzw"[k]));
      }
      line("}");
      return true;
    } else if (n == "image_load" || n == "image_load_mip") {
      // _mip: the level follows the coordinates.
      std::string coord = std::format("int({}), int({})", A(0), A(1));
      if (coords == 3) coord += std::format(", int({})", A(2));
      const std::string lod = n == "image_load_mip" ? std::format("int({})", A(coords)) : "0";
      value = std::format("texelFetch({}({}, samplers[0]), ivec{}({}), {})", type, array, coords, coord, lod);
    } else {
      return fail("");
    }
    line("{");
    line(std::format("  vec4 t = {};", value));
    uint32_t r = vdata;
    for (int k = 0; k < 4; ++k)
      if (dmask & (1u << k)) line(std::format("  {} = floatBitsToUint(t.{});", vreg(r++), "xyzw"[k]));
    line("}");
    return true;
  }

  bool emit_exp(const rdna2::Instruction& insn) {
    const uint32_t w0 = insn.words[0], w1 = insn.words[1];
    const uint32_t en = w0 & 0xf, target = (w0 >> 4) & 0x3f, compr = (w0 >> 10) & 1;
    uint32_t src[4];
    for (int k = 0; k < 4; ++k) src[k] = (w1 >> (k * 8)) & 0xff;
    std::string comp[4];
    if (compr) {
      // Two registers of packed halves: (src0 lo, src0 hi, src1 lo, src1 hi).
      comp[0] = std::format("unpackHalf2x16({}).x", vreg(src[0]));
      comp[1] = std::format("unpackHalf2x16({}).y", vreg(src[0]));
      comp[2] = std::format("unpackHalf2x16({}).x", vreg(src[1]));
      comp[3] = std::format("unpackHalf2x16({}).y", vreg(src[1]));
    } else {
      for (int k = 0; k < 4; ++k) comp[k] = std::format("uintBitsToFloat({})", vreg(src[k]));
    }
    const auto write = [&](const std::string& var) {
      for (int k = 0; k < 4; ++k) {
        const bool on = compr ? (en & (k < 2 ? 1u : 4u)) != 0 : (en & (1u << k)) != 0;
        if (on) line(std::format("{}.{} = {};", var, "xyzw"[k], comp[k]));
      }
    };
    if (out_.stage == ShaderStage::Vertex) {
      if (target == 12) {
        write("pos");
        wrote_position_ = true;
      } else if (target >= 32 && target < 64) {
        out_.outputs = std::max(out_.outputs, target - 31);
        write(std::format("o_{}", target - 32));
      } else if (target >= 13 && target <= 15) {
        // pos1-3: point size, clip distances - not used yet
      } else {
        return fail(std::format("export target {}", target));
      }
    } else {
      if (target < 8) {
        out_.color_targets |= 1u << target;
        write(std::format("c_{}", target));
        if (wave_ || exec_written_) line("exported = true;");
      } else if (target == 8 || target == 9) {
        // mrtz / null: depth is not exported yet
      } else {
        return fail(std::format("export target {}", target));
      }
    }
    return true;
  }

  bool emit(const rdna2::Instruction& insn) {
    if (!insn.name) return fail("unknown opcode");
    switch (insn.format) {
      case Format::Vop1: case Format::Vop2: case Format::Vop3: case Format::Vop3p: case Format::Vopc:
        if (insn.format == Format::Vop3 && starts(name_of(insn), "v_interp_")) return emit_interp_f16(insn);
        return emit_valu(insn);
      case Format::Vintrp: return emit_interp(insn);
      case Format::Mubuf: return emit_mubuf(insn);
      case Format::Mtbuf: return emit_mtbuf(insn);
      case Format::Mimg: return emit_mimg(insn);
      case Format::Exp: return emit_exp(insn);
      default: return fail("");
    }
  }

  // A scalar instruction that reads a GPU-side SGPR (see v_readfirstlane_b32)
  // is evaluated in the shader; its destination becomes GPU-side too. One
  // that overwrites a GPU-side SGPR from CPU-known values makes it a CPU
  // value again.
  bool scalar_on_gpu(const rdna2::Instruction& insn) {
    const std::string_view n = name_of(insn);
    const uint32_t w0 = insn.words[0];
    uint32_t dst = 0, srcs[2] = {kNull, kNull};
    int count = 0;
    switch (insn.format) {
      case Format::Sop1: dst = (w0 >> 16) & 0x7f, srcs[0] = w0 & 0xff, count = 1; break;
      case Format::Sop2: dst = (w0 >> 16) & 0x7f, srcs[0] = w0 & 0xff, srcs[1] = (w0 >> 8) & 0xff, count = 2; break;
      case Format::Sopk: dst = (w0 >> 16) & 0x7f; srcs[0] = dst; count = n == "s_movk_i32" ? 0 : 1; break;
      case Format::Smem: {
        const uint32_t base = (w0 & 0x3f) << 1;
        const uint32_t offset_sgpr = insn.words[1] >> 25;  // (kNull: none)
        dst = (w0 >> 6) & 0x7f;
        const uint32_t n_dwords = n.find("x16") != std::string_view::npos ? 16 : n.find("x8") != std::string_view::npos ? 8
                                  : n.find("x4") != std::string_view::npos ? 4 : n.find("x2") != std::string_view::npos ? 2 : 1;
        const bool buffer = starts(n, "s_buffer_load");
        const bool gpu = gpu_words(base, buffer ? 4 : 2) || (offset_sgpr < 106 && dyn_[offset_sgpr]);
        if (gpu && (starts(n, "s_load_dword") || buffer)) {
          // The address or offset is only known in the shader (a waterfall
          // loop's descriptor index): the load runs there.
          std::string so = "0u";
          if (offset_sgpr != kNull && !src(offset_sgpr, insn, so)) return false;
          const uint32_t imm = insn.words[1] & 0x1fffff;
          const std::string lo = sval(base), hi = buffer ? std::format("({} & 0xffffu)", sval(base + 1)) : sval(base + 1);
          line(std::format("{{ uint off = ({} + {:#x}u) & ~3u; uint64_t a = packUint2x32(uvec2({}, {})) + uint64_t(off);", so,
                           imm, lo, hi));
          const std::string records = buffer ? sval(base + 2) : std::string();
          // One translation when the dwords are in one 64 KiB page (and the
          // address is aligned); else each through ld32.
          line(std::format("  bool one = (uint(a) & 0xffffu) + {}u <= 0x10000u && (uint(a) & 3u) == 0u; Words pw = Words(gpa(a));",
                           n_dwords * 4));
          for (uint32_t k = 0; k < n_dwords && dst + k < 106; ++k) {
            const std::string v = std::format("(one ? pw.w[{0}] : ld32(a + {1}ul))", k, k * 4);
            line(buffer ? std::format("  sd{} = off + {}u < {} ? {} : 0u;", dst + k, k * 4 + 3, records, v)
                        : std::format("  sd{} = {};", dst + k, v));
          }
          line("}");
          for (uint32_t k = dst; k < dst + n_dwords && k < 106; ++k) dyn_[k] = true, mask_[k] = false;
          return true;
        }
        if (gpu) return fail("memory load from a GPU-side address");
        bool forced = false;
        for (uint32_t k = dst; k < dst + n_dwords && k < 106; ++k) forced |= forced_gpu(k);
        if (forced) {
          capture_after(dst, n_dwords);
          return true;
        }
        for (uint32_t k = dst; k < dst + n_dwords && k < 106; ++k) dyn_[k] = false;
        return true;
      }
      case Format::Sopc: {
        const uint32_t a = w0 & 0xff, b = (w0 >> 8) & 0xff;
        scc_dyn_ = (a < 106 && dyn_[a]) || (b < 106 && dyn_[b]);
        if (!scc_dyn_) return true;  // the compare stays on the CPU
        // A compare of GPU-side values: scc on the GPU too (sccg).
        std::string x, y;
        if (!src(a, insn, x) || !src(b, insn, y)) return false;
        std::string_view op = n.substr(6);  // after "s_cmp_" / "s_bitcmp"
        std::string e;
        if (starts(n, "s_bitcmp0_b32")) e = std::format("(({} >> ({} & 31u)) & 1u) == 0u", x, y);
        else if (starts(n, "s_bitcmp1_b32")) e = std::format("(({} >> ({} & 31u)) & 1u) != 0u", x, y);
        else if (starts(n, "s_cmp_")) {
          const bool sgn = op.ends_with("_i32");
          const std::string_view c = op.substr(0, op.find('_'));
          const char* o = c == "eq" ? "==" : c == "lg" ? "!=" : c == "gt" ? ">" : c == "ge" ? ">=" : c == "lt" ? "<" : c == "le" ? "<=" : nullptr;
          if (!o || !(op.ends_with("_i32") || op.ends_with("_u32"))) return fail("scalar compare of a GPU-side SGPR");
          e = sgn ? std::format("int({}) {} int({})", x, o, y) : std::format("{} {} {}", x, o, y);
        } else return fail("scalar compare of a GPU-side SGPR");
        close_guard();
        line(std::format("sccg = {};", e));
        uses_sccg_ = sccg_valid_ = true;
        return true;
      }
      default:  // SOPP: control flow stays on the CPU
        if (scc_dyn_ && starts(n, "s_cbranch_scc")) return fail("branch on a GPU-side scc");
        return true;
    }
    // Lane masks: exec (`ex`), vcc and the SGPRs that hold masks (saved
    // exec, compares into SGPRs) - evaluated in the shader.
    {
      const auto is_mask = [&](uint32_t r) {
        return r == kExecLo || r == kExecHi || r == kVccLo || r == kVccHi || (r < 106 && dyn_[r] && mask_[r]);
      };
      const bool exec_op = n.find("_saveexec_") != std::string_view::npos || n.find("_wrexec_") != std::string_view::npos;
      bool masks = exec_op || dst == kExecLo || dst == kExecHi;
      for (int k = 0; k < count; ++k)
        if (is_mask(srcs[k])) masks = true;
      if (masks && insn.format != Format::Sopk) return scalar_mask_op(insn, n, dst, srcs, count, exec_op);
    }
    bool reads_dyn = false;
    for (int k = 0; k < count; ++k)
      if (srcs[k] < 106 && dyn_[srcs[k]]) reads_dyn = true;
    // scc: most SOP2 write it - from GPU-side values, nowhere (unknown).
    if (insn.format == Format::Sop2 && !starts(n, "s_cselect") && !starts(n, "s_mul")) {
      if (reads_dyn) scc_dyn_ = true, sccg_valid_ = false;
      else scc_dyn_ = false;
    }
    if (scc_dyn_ && (n == "s_addc_u32" || n == "s_subb_u32" || starts(n, "s_cmov") ||
                     (starts(n, "s_cselect") && !sccg_valid_)))
      return fail("scalar operation on a GPU-side scc");
    if (dst < 106) mask_[dst] = false;
    if (dst + 1 < 106 && n.ends_with("_b64")) mask_[dst + 1] = false;
    if (dst >= 106) return reads_dyn ? fail("GPU-side value into a special register") : true;
    const bool wide = n.ends_with("_b64");
    if (!reads_dyn) {
      if (forced_gpu(dst) || (wide && forced_gpu(dst + 1))) {
        capture_after(dst, wide ? 2 : 1);
        return true;
      }
      dyn_[dst] = false;
      if (wide && dst + 1 < 106) dyn_[dst + 1] = false;
      return true;
    }
    if (wide) {
      // Lane masks (per-lane compares into SGPR pairs, all ones or zero):
      // bitwise operations half by half.
      if (dst + 1 >= 106) return fail("64-bit operation on a GPU-side SGPR");
      const auto half = [&](uint32_t r, uint32_t h, std::string& e) {
        if (r < 105 && dyn_[r + h]) return e = std::format("sd{}", r + h), true;
        if (r == kVccLo) return e = "(vcc ? 0xffffffffu : 0u)", true;
        if (r == 128) return e = "0u", true;
        if (r == 193) return e = "0xffffffffu", true;
        if (r < 105 && !dyn_[r] && !dyn_[r + 1]) return src(r + h, insn, e);
        return false;
      };
      std::string lines;
      for (uint32_t h = 0; h < 2; ++h) {
        std::string a, b;
        if (!half(srcs[0], h, a) || (count > 1 && !half(srcs[1], h, b)))
          return fail("64-bit operation on a GPU-side SGPR");
        std::string e;
        if (n == "s_mov_b64") e = a;
        else if (n == "s_not_b64") e = std::format("~{}", a);
        else if (n == "s_and_b64") e = std::format("{} & {}", a, b);
        else if (n == "s_or_b64") e = std::format("{} | {}", a, b);
        else if (n == "s_xor_b64") e = std::format("{} ^ {}", a, b);
        else if (n == "s_andn2_b64") e = std::format("{} & ~{}", a, b);
        else if (n == "s_orn2_b64") e = std::format("{} | ~{}", a, b);
        else if (n == "s_nand_b64") e = std::format("~({} & {})", a, b);
        else if (n == "s_nor_b64") e = std::format("~({} | {})", a, b);
        else if (n == "s_xnor_b64") e = std::format("~({} ^ {})", a, b);
        else return fail("64-bit operation on a GPU-side SGPR");
        lines += std::format("uint sdt{} = {}; ", h, e);
      }
      line("{ " + lines + std::format("sd{} = sdt0; sd{} = sdt1; }}", dst, dst + 1));
      dyn_[dst] = dyn_[dst + 1] = true;
      return true;
    }
    std::string a, b;
    if (!src(srcs[0], insn, a) || (count > 1 && !src(srcs[1], insn, b))) return false;
    std::string e;
    if (n == "s_mov_b32") e = a;
    else if (n == "s_and_b32") e = std::format("{} & {}", a, b);
    else if (n == "s_or_b32") e = std::format("{} | {}", a, b);
    else if (n == "s_xor_b32") e = std::format("{} ^ {}", a, b);
    else if (n == "s_andn2_b32") e = std::format("{} & ~{}", a, b);
    else if (n == "s_add_u32" || n == "s_add_i32") e = std::format("{} + {}", a, b);
    else if (n == "s_sub_u32" || n == "s_sub_i32") e = std::format("{} - {}", a, b);
    else if (n == "s_mul_i32") e = std::format("{} * {}", a, b);
    else if (n == "s_lshl_b32") e = std::format("{} << ({} & 31u)", a, b);
    else if (n == "s_lshr_b32") e = std::format("{} >> ({} & 31u)", a, b);
    else if (n == "s_min_u32") e = std::format("min({}, {})", a, b);
    else if (n == "s_max_u32") e = std::format("max({}, {})", a, b);
    else if (n == "s_min_i32") e = std::format("uint(min(int({}), int({})))", a, b);
    else if (n == "s_max_i32") e = std::format("uint(max(int({}), int({})))", a, b);
    else if (n == "s_ashr_i32") e = std::format("uint(int({}) >> ({} & 31u))", a, b);
    else if (n == "s_mul_hi_u32") e = std::format("uint((uint64_t({}) * uint64_t({})) >> 32)", a, b);
    else if (n == "s_mul_hi_i32") e = std::format("uint((int64_t(int({})) * int64_t(int({}))) >> 32)", a, b);
    else if (n == "s_not_b32") e = std::format("~{}", a);
    else if (n == "s_orn2_b32") e = std::format("{} | ~{}", a, b);
    else if (n == "s_bfm_b32") e = std::format("((1u << ({} & 31u)) - 1u) << ({} & 31u)", a, b);
    else if (n == "s_bfe_u32")
      e = std::format("(({0} >> 16) & 127u) == 0u ? 0u : bitfieldExtract({1}, int({0} & 31u), int(min(({0} >> 16) & 127u, 32u - ({0} & 31u))))", b, a);
    else if (n == "s_bfe_i32")
      e = std::format("(({0} >> 16) & 127u) == 0u ? 0u : uint(bitfieldExtract(int({1}), int({0} & 31u), int(min(({0} >> 16) & 127u, 32u - ({0} & 31u)))))", b, a);
    else if (n == "s_cselect_b32" && scc_dyn_) e = std::format("(sccg ? {} : {})", a, b);
    else if (n == "s_cselect_b32") e = std::format("(D({}u) != 0u ? {} : {})", add_slot(SlotKind::Sgpr, kScc, 1), a, b);
    else if (n == "s_addk_i32") e = std::format("{} + {:#x}u", a, static_cast<uint32_t>(static_cast<int16_t>(w0 & 0xffff)));
    else if (n == "s_mulk_i32") e = std::format("{} * {:#x}u", a, static_cast<uint32_t>(static_cast<int16_t>(w0 & 0xffff)));
    else return fail("scalar operation on a GPU-side SGPR");
    dyn_[dst] = true;
    line(std::format("sd{} = {};", dst, e));
    return true;
  }

  // A scalar operation on lane masks (per-lane mode): each source as this
  // lane's bit, all ones or zero (both halves of a 64-bit mask alike).
  // scc of a lane mask operation (result not zero in any lane of the wave):
  // computed on the GPU inside loops (where it can end them).
  void mask_scc(const std::string& result) {
    if (!loop_at(index_)) return;
    line(std::format("sccg = subgroupAny({} != 0u);", result));
    scc_dyn_ = sccg_valid_ = uses_sccg_ = uses_vote_ = true;
  }

  bool scalar_mask_op(const rdna2::Instruction& insn, std::string_view n, uint32_t dst, const uint32_t* srcs,
                      int count, bool exec_op) {
    const bool wide = n.ends_with("_b64");
    const auto mask = [&](uint32_t r, std::string& e) {
      if (r == kExecLo || r == kExecHi) return uses_ex_ = true, e = "ex", true;
      if (r == kVccLo || r == kVccHi) return e = "(vcc ? 0xffffffffu : 0u)", true;
      if (r == 128) return e = "0u", true;
      if (r == 193) return e = "0xffffffffu", true;
      if (r < 106 && dyn_[r]) return e = std::format("sd{}", r), true;
      std::string v;
      if (!src(r, insn, v)) return false;
      e = std::format("({} != 0u ? 0xffffffffu : 0u)", v);  // a CPU-known mask: all lanes or none
      return true;
    };
    std::string a, b;
    if (!mask(srcs[0], a) || (count > 1 && !mask(srcs[1], b))) return fail("lane mask operand");
    std::string e;
    if (exec_op) {
      const std::string_view op = n.substr(2, n.find('_', 2) - 2);
      if (op == "and") e = std::format("{} & ex", a);
      else if (op == "or") e = std::format("{} | ex", a);
      else if (op == "xor") e = std::format("{} ^ ex", a);
      else if (op == "andn1") e = std::format("~{} & ex", a);
      else if (op == "andn2") e = std::format("{} & ~ex", a);
      else if (op == "orn1") e = std::format("~{} | ex", a);
      else if (op == "orn2") e = std::format("{} | ~ex", a);
      else if (op == "nand") e = std::format("~({} & ex)", a);
      else if (op == "nor") e = std::format("~({} | ex)", a);
      else if (op == "xnor") e = std::format("~({} ^ ex)", a);
      else return fail("exec operation");
      const bool wr = n.find("_wrexec_") != std::string_view::npos;
      std::string save;
      if (dst < 106) {
        save = std::format(" sd{} = {};", dst, wr ? "ex" : "o");
        dyn_[dst] = mask_[dst] = true;
        if (wide && dst + 1 < 106) save += std::format(" sd{} = sd{};", dst + 1, dst), dyn_[dst + 1] = mask_[dst + 1] = true;
      }
      line(std::format("{{ uint o = ex; ex = {};{} }}", e, save));
      exec_written_ = uses_ex_ = true;
      mask_scc("ex");
      return true;
    }
    if (n == "s_mov_b32" || n == "s_mov_b64" || n == "s_wqm_b32" || n == "s_wqm_b64") e = a;
    else if (n == "s_not_b32" || n == "s_not_b64") e = std::format("~{}", a);
    else if (n == "s_and_b32" || n == "s_and_b64") e = std::format("{} & {}", a, b);
    else if (n == "s_or_b32" || n == "s_or_b64") e = std::format("{} | {}", a, b);
    else if (n == "s_xor_b32" || n == "s_xor_b64") e = std::format("{} ^ {}", a, b);
    else if (n == "s_andn2_b32" || n == "s_andn2_b64") e = std::format("{} & ~{}", a, b);
    else if (n == "s_orn2_b32" || n == "s_orn2_b64") e = std::format("{} | ~{}", a, b);
    else if (n == "s_nand_b32" || n == "s_nand_b64") e = std::format("~({} & {})", a, b);
    else if (n == "s_nor_b32" || n == "s_nor_b64") e = std::format("~({} | {})", a, b);
    else if (n == "s_xnor_b32" || n == "s_xnor_b64") e = std::format("~({} ^ {})", a, b);
    else if ((n == "s_cselect_b32" || n == "s_cselect_b64") && !scc_dyn_)
      e = std::format("(D({}) != 0u ? {} : {})", add_slot(SlotKind::Sgpr, kScc, 1), a, b);  // scc from the scalar run
    else if (n == "s_cselect_b32" || n == "s_cselect_b64") e = std::format("(sccg ? {} : {})", a, b);
    else return fail("scalar operation on a lane mask");
    if (dst == kExecLo) {
      line(std::format("ex = {};", e));
      exec_written_ = uses_ex_ = true;
      if (!starts(n, "s_mov") && !starts(n, "s_cselect")) mask_scc("ex");
      return true;
    }
    if (dst == kExecHi) return true;  // (the lane's bit is kept in exec_lo's copy)
    if (dst == kVccLo || dst == kVccHi) {
      if (dst == kVccLo) line(std::format("vcc = ({}) != 0u;", e));
      return true;
    }
    if (dst >= 106) return fail("lane mask into a special register");
    line(std::format("sd{} = {};", dst, e));
    dyn_[dst] = mask_[dst] = true;
    if (!starts(n, "s_mov") && !starts(n, "s_cselect")) mask_scc(std::format("sd{}", dst));
    if (wide && dst + 1 < 106) {
      line(std::format("sd{} = sd{};", dst + 1, dst));
      dyn_[dst + 1] = mask_[dst + 1] = true;
    }
    return true;
  }

  void finish() {
    std::string g = "#version 460\n"
                    "#extension GL_EXT_buffer_reference : require\n"
                    "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n"
                    "#extension GL_EXT_nonuniform_qualifier : require\n"
                    "#extension GL_EXT_shader_image_load_formatted : enable\n"
                    "layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer Words { uint w[]; };\n"
                    "%PUSH%"
                    "layout(set = 0, binding = 0) uniform texture2D textures[];\n"
                    "layout(set = 0, binding = 2) uniform texture2DArray textures_a[];\n"
                    "layout(set = 0, binding = 3) uniform texture3D textures_3d[];\n"
                    "layout(set = 0, binding = 1) uniform sampler samplers[];\n"
                    "layout(set = 0, binding = 4) uniform image2D images[];\n"
                    "layout(set = 0, binding = 5) uniform image2DArray images_a[];\n"
                    "layout(set = 0, binding = 6) uniform image3D images_3d[];\n"
                    "uint D(uint i) { return Words(pc.data).w[i]; }\n"
                    "%CMP%"
                    "%MEM%"
                    "uint ld32(uint64_t a) {\n"
                    "  uint64_t al = a & ~uint64_t(3); uint sh = uint(a & uint64_t(3)) * 8u;\n"
                    "  uint w0 = Words(gpa(al)).w[0];\n"
                    "  if (sh == 0u) return w0;\n"
                    "  return (w0 >> sh) | (Words(gpa(al + 4ul)).w[0] << (32u - sh));\n"
                    "}\n";
    g.replace(g.find("%CMP%"), 5, kCmpDepth);
    g.replace(g.find("%MEM%"), 5, mem::glsl_helpers(false));
    if (uses_quad_) g.insert(g.find('\n') + 1, "#extension GL_KHR_shader_subgroup_quad : require\n");
    if (uses_vote_) g.insert(g.find('\n') + 1, "#extension GL_KHR_shader_subgroup_vote : require\n");
    if (uses_subgroup_id_ || uses_quad_ || uses_vote_) g.insert(g.find('\n') + 1, "#extension GL_KHR_shader_subgroup_basic : require\n");
    if (uses_fetch_format_) g += fetch_format_glsl();
    // Push constants: the vertex stage's per-draw words at offset 0, the pixel stage's at 8, the
    // guest memory table at 16.
    const size_t push = g.find("%PUSH%");
    g.replace(push, 6,
              out_.stage == ShaderStage::Vertex
                  ? "layout(push_constant) uniform Push { uint64_t data; layout(offset = 16) uint64_t mem; } pc;\n"
                  : "layout(push_constant) uniform Push { layout(offset = 8) uint64_t data; uint64_t mem; } pc;\n");
    if (out_.stage == ShaderStage::Vertex) {
      for (uint32_t k = 0; k < out_.outputs; ++k) g += std::format("layout(location = {}) out vec4 o_{};\n", k, k);
    } else {
      for (uint32_t k = 0; k < out_.inputs; ++k)
        g += std::format("layout(location = {}) {}in vec4 a_{};\n", k, flat_inputs_.count(k) ? "flat " : "", k);
      for (uint32_t k = 0; k < 8; ++k)
        if (out_.color_targets & (1u << k)) g += std::format("layout(location = {}) out vec4 c_{};\n", k, k);
    }
    g += "void main() {\n  bool vcc = false;\n";
    if (uses_quad_) g += "  uint dppv = 0u;\n";
    for (size_t i = 0; i < skips_.size(); ++i) g += std::format("  bool skip{} = false;\n", i);
    if (uses_sccg_) g += "  bool sccg = false;\n";
    if (uses_ex_ || exec_written_) g += "  uint ex = 0xffffffffu;\n";
    const bool kills = exec_written_ && out_.stage == ShaderStage::Pixel && out_.color_targets != 0;
    if (kills) g += "  bool exported = false;\n";
    const uint32_t vgprs = std::max<uint32_t>(max_vgpr_, 4);
    for (uint32_t k = 0; k < vgprs; ++k) g += std::format("  uint v{} = 0u;\n", k);
    for (uint32_t k = 0; k < 106; ++k)
      if (body_.find(std::format("sd{} ", k)) != std::string::npos || body_.find(std::format("sd{};", k)) != std::string::npos ||
          body_.find(std::format("sd{})", k)) != std::string::npos || body_.find(std::format("sd{},", k)) != std::string::npos)
        g += std::format("  uint sd{} = 0u;\n", k);
    if (out_.stage == ShaderStage::Vertex) {
      g += "  vec4 pos = vec4(0.0, 0.0, 0.0, 1.0);\n";
      g += "  v0 = uint(gl_VertexIndex); v3 = uint(gl_InstanceIndex);\n";
      for (uint32_t k = 0; k < out_.outputs; ++k) g += std::format("  o_{} = vec4(0.0);\n", k);
    } else {
      for (uint32_t k = 0; k < 8; ++k)
        if (out_.color_targets & (1u << k)) g += std::format("  c_{} = vec4(0.0);\n", k);
      // Input VGPRs after the barycentrics (v0, v1): the titles' shaders seen
      // so far enable POS_FIXED_PT next (x in the low half, y in the high half).
      if (vgprs > 2) g += "  v2 = uint(gl_FragCoord.x) | (uint(gl_FragCoord.y) << 16);\n";
    }
    g += body_;
    // Pixels whose lane exported no colour were killed (v_cmpx / exec).
    if (kills) g += "  if (!exported) discard;\n";
    if (out_.stage == ShaderStage::Vertex) g += "  gl_Position = vec4(pos.x, -pos.y, pos.z, pos.w);\n";
    g += "}\n";
    out_.glsl = std::move(g);
  }

  TranslatedShader& out_;
  std::string body_;
  uint32_t index_ = 0;
  uint32_t max_vgpr_ = 0;
  bool wrote_position_ = false;
  std::set<uint32_t> flat_inputs_;
  std::array<bool, 106> dyn_{};
  std::array<bool, 106> mask_{};
  // Per-lane: SGPRs whose kind (GPU-side or the scalar run's, mask or not)
  // differs between the paths into a block - reading one fails the
  // translation (wave mode then).
  std::array<bool, 106> poison_{};
  bool poison_read_ = false;
  std::vector<std::pair<uint32_t, uint32_t>> materialize_;  // (SGPR, pred block) for the block being opened
  std::string poison_what_;
  struct SgprState {
    std::array<bool, 106> dyn, mask, poison;
  };
  // Blocks that reach block b (lower index: no back edges).
  mutable std::vector<uint32_t> succs_;  // per block: how many blocks it reaches
  std::vector<std::vector<uint32_t>> block_preds() const {
    const auto& insns = out_.program.instructions;
    std::vector<std::vector<uint32_t>> preds(blocks_);
    succs_.assign(blocks_, 0);
    std::vector<uint32_t> last(blocks_, 0);
    for (uint32_t k = 0; k < insns.size(); ++k) last[out_.program.block_of[k]] = k;
    const auto block_at = [&](uint32_t pc) -> int64_t {
      for (uint32_t k = 0; k < insns.size(); ++k)
        if (insns[k].pc == pc) return out_.program.block_of[k];
      return -1;
    };
    for (uint32_t b = 0; b < blocks_; ++b) {
      const uint32_t k = last[b];
      const rdna2::Instruction& insn = insns[k].insn;
      const std::string_view n = name_of(insn);
      bool falls = n != "s_endpgm" && n != "s_branch";
      for (const Skip& sk : skips_)
        if (sk.then_end == k) {  // the then part's end goes past the else part
          falls = false;
          if (const int64_t t = block_at(sk.else_to); t > static_cast<int64_t>(b)) preds[t].push_back(b), ++succs_[b];
        }
      // (the scalar run never takes s_cbranch_execz and always s_cbranch_execnz)
      if (n == "s_cbranch_execnz") falls = false;
      if (falls && b + 1 < blocks_) preds[b + 1].push_back(b), ++succs_[b];
      if (is_branch(insn) && n != "s_cbranch_execz") {
        if (const int64_t t = block_at(branch_target(insns[k])); t > static_cast<int64_t>(b)) preds[t].push_back(b);
        ++succs_[b];  // (a backward branch too)
      }
    }
    return preds;
  }  // per-lane mode: a GPU-side SGPR holding a lane mask (all ones / zero)
  bool exec_written_ = false;     // per-lane mode: the program has changed exec (vector code is guarded)
  bool pairs64_ = false;          // per-lane mode: a wave64 program (lane masks are SGPR pairs)
  bool uses_ex_ = false;
  bool unguarded_ = false;        // the instruction just emitted handles exec itself
  bool guard_open_ = false;       // an `if (ex != 0u) {` is open
  bool uses_subgroup_id_ = false;
  bool scc_dyn_ = false;
  bool uses_sccg_ = false;
  bool sccg_valid_ = false;  // sccg holds scc (while scc_dyn_)  // per-lane: sccg, scc from a GPU-side compare
  // Per-lane: code a vcc branch jumps over (pcs between), run unless skip<i>.
  struct Skip {
    uint32_t from, to, else_to, k;  // else part: [to, else_to)
    uint32_t then_end, merge;       // instructions: the then part's last (else parts), where the paths meet
    std::vector<uint32_t> writes;   // SGPRs the code writes
    std::set<uint32_t> else_writes;
    bool nz;
  };
  std::vector<Skip> skips_;
  bool uses_vote_ = false;  // per-lane: scc was last written from a GPU-side value  // per-lane: gl_SubgroupInvocationID
  bool uses_quad_ = false;        // per-lane: subgroup quad operations (DPP quad_perm)
  void close_guard() {
    if (guard_open_) line("}");
    guard_open_ = false;
  }
  const bool wave_;
  uint32_t max_sgpr_ = 0;
  std::vector<std::string> post_;  // wave mode: statements after the active-lane guard (ballots)
  std::set<uint32_t> gpu_smem_;     // wave mode: s_buffer_load instructions the GPU performs (Buffer slot)
  std::set<uint32_t> gpu_load_;     // wave mode: SMEM loads the GPU performs from the SGPR values
  std::set<uint32_t> gpu_desc_;     // wave mode: MUBUF/MTBUF/MIMG with a descriptor only the GPU knows
  std::set<uint32_t> gpu_samp_;     // wave mode: MIMG with a sampler only the GPU knows
  uint32_t temp_ = 0;               // names of GLSL temporaries
  bool uses_fetch_format_ = false;
  bool dpp_ = false;
  uint32_t lds_words_ = 0;
  uint32_t blocks_ = 1, last_leader_pc_ = 0;  // SGPRs whose value only the GPU knows (from v_readfirstlane_b32)
};

// ------------------------------------------------------------ scalar run

uint32_t sop_src(ScalarRun& run, uint32_t s, const rdna2::Instruction& insn, bool& ok) {
  uint32_t c;
  if (s < 128) return run.sgpr[s];
  if (s == kLiteral) return insn.literal;
  if (inline_constant(s, c)) return c;
  if (s == 253) return run.scc ? 1u : 0u;  // src_scc
  ok = false;
  run.error = std::format("scalar operand {}", s);
  return 0;
}

uint64_t sop_src64(ScalarRun& run, uint32_t s, const rdna2::Instruction& insn, bool& ok) {
  uint32_t c;
  if (s < 127) return run.sgpr[s] | (uint64_t{run.sgpr[s + 1]} << 32);
  if (s == kLiteral) return insn.literal;
  if (inline_constant(s, c)) return static_cast<uint64_t>(static_cast<int64_t>(static_cast<int32_t>(c)));
  ok = false;
  run.error = std::format("scalar operand {}", s);
  return 0;
}

bool scalar_step(const rdna2::Instruction& insn, ScalarRun& run, bool& scc, bool& stop) {
  const std::string_view n = name_of(insn);
  run.scc = scc;
  const uint32_t w0 = insn.words[0], w1 = insn.words[1];
  bool ok = true;
  auto& s = run.sgpr;
  switch (insn.format) {
    case Format::Sopp:
      if (n == "s_endpgm") stop = true;
      else if (n == "s_waitcnt" || n == "s_clause" || n == "s_setprio" || n == "s_inst_prefetch" || n == "s_nop" ||
               n == "s_waitcnt_depctr" || n == "s_sendmsg" || n == "s_barrier" || n == "s_ttracedata" ||
               n == "s_icache_inv" || n == "s_sleep" || n == "s_code_end" || n == "s_round_mode" ||
               n == "s_denorm_mode")
        ;
      else return run.error = std::format("{} (branches are not supported yet)", n), false;
      return true;
    case Format::Sop1: {
      const uint32_t dst = (w0 >> 16) & 0x7f, s0 = w0 & 0xff;
      if (n == "s_getpc_b64") {
        if (!run.code_address) return run.error = "s_getpc_b64 (no code address)", false;
        const uint64_t v = run.code_address + run.pc + 4;
        s[dst] = static_cast<uint32_t>(v);
        s[dst + 1] = static_cast<uint32_t>(v >> 32);
        return true;
      }
      if (n == "s_mov_b32") s[dst] = sop_src(run, s0, insn, ok);
      else if (n == "s_wqm_b32") {
        // Each quad with a lane on becomes all on.
        const uint32_t v = sop_src(run, s0, insn, ok);
        uint32_t r = 0;
        for (int q = 0; q < 32; q += 4)
          if ((v >> q) & 0xfu) r |= 0xfu << q;
        s[dst] = r;
        scc = r != 0;
      }
      else if (n == "s_mov_b64" || n == "s_wqm_b64") {
        const uint64_t v = sop_src64(run, s0, insn, ok);
        s[dst] = static_cast<uint32_t>(v);
        s[dst + 1] = static_cast<uint32_t>(v >> 32);
      } else if (n == "s_not_b32") s[dst] = ~sop_src(run, s0, insn, ok), scc = s[dst] != 0;
      else if (n == "s_brev_b32") {
        uint32_t v = sop_src(run, s0, insn, ok), r = 0;
        for (int k = 0; k < 32; ++k) r |= ((v >> k) & 1u) << (31 - k);
        s[dst] = r;
      } else if (n == "s_not_b64") {
        const uint64_t v = ~sop_src64(run, s0, insn, ok);
        s[dst] = static_cast<uint32_t>(v);
        s[dst + 1] = static_cast<uint32_t>(v >> 32);
        scc = v != 0;
      } else if (n == "s_flbit_i32_b32") {
        const uint32_t v = sop_src(run, s0, insn, ok);
        s[dst] = v ? static_cast<uint32_t>(std::countl_zero(v)) : 0xffffffffu;
      } else if (n.find("_saveexec_") != std::string_view::npos || n.find("_wrexec_") != std::string_view::npos) {
        // Lane masks are the shader's (per-lane exec); here exec stays all
        // lanes and the saved value is all lanes too.
        s[dst] = 0xffffffffu;
        if (n.ends_with("_b64")) s[dst + 1] = 0xffffffffu;
        scc = true;
      } else return run.error = std::string(n), false;
      return ok;
    }
    case Format::Sopk: {
      const uint32_t dst = (w0 >> 16) & 0x7f;
      const int32_t imm = static_cast<int16_t>(w0 & 0xffff);
      if (n == "s_movk_i32") s[dst] = static_cast<uint32_t>(imm);
      else if (n == "s_addk_i32") s[dst] += static_cast<uint32_t>(imm);
      else if (n == "s_mulk_i32") s[dst] *= static_cast<uint32_t>(imm);
      else if (starts(n, "s_cmpk_")) scc = false;
      else return run.error = std::string(n), false;
      return true;
    }
    case Format::Sop2: {
      const uint32_t dst = (w0 >> 16) & 0x7f, s0 = w0 & 0xff, s1 = (w0 >> 8) & 0xff;
      if (n.ends_with("_b64")) {
        const uint64_t a = sop_src64(run, s0, insn, ok), b = sop_src64(run, s1, insn, ok);
        uint64_t r;
        if (n == "s_and_b64") r = a & b;
        else if (n == "s_or_b64") r = a | b;
        else if (n == "s_xor_b64") r = a ^ b;
        else if (n == "s_andn2_b64") r = a & ~b;
        else if (n == "s_orn2_b64") r = a | ~b;
        else if (n == "s_nand_b64") r = ~(a & b);
        else if (n == "s_nor_b64") r = ~(a | b);
        else if (n == "s_xnor_b64") r = ~(a ^ b);
        else if (n == "s_cselect_b64" || n == "s_bfm_b64") {
          r = n == "s_cselect_b64" ? (scc ? a : b) : ((a & 63) ? (uint64_t{1} << (a & 63)) - 1 : 0) << (b & 63);
          s[dst] = static_cast<uint32_t>(r);
          s[dst + 1] = static_cast<uint32_t>(r >> 32);
          return ok;  // (scc unchanged)
        } else return run.error = std::string(n), false;
        s[dst] = static_cast<uint32_t>(r);
        s[dst + 1] = static_cast<uint32_t>(r >> 32);
        scc = r != 0;
        return ok;
      }
      const uint32_t a = sop_src(run, s0, insn, ok), b = sop_src(run, s1, insn, ok);
      uint32_t r;
      if (n == "s_add_u32" || n == "s_add_i32") r = a + b, scc = (uint64_t{a} + b) >> 32;
      else if (n == "s_addc_u32") r = a + b + scc, scc = (uint64_t{a} + b + scc) >> 32;
      else if (n == "s_sub_u32" || n == "s_sub_i32") r = a - b, scc = b > a;
      else if (n == "s_mul_i32") r = a * b;
      else if (n == "s_and_b32") r = a & b, scc = r != 0;
      else if (n == "s_or_b32") r = a | b, scc = r != 0;
      else if (n == "s_xor_b32") r = a ^ b, scc = r != 0;
      else if (n == "s_andn2_b32") r = a & ~b, scc = r != 0;
      else if (n == "s_lshl_b32") r = a << (b & 31), scc = r != 0;
      else if (n == "s_lshr_b32") r = a >> (b & 31), scc = r != 0;
      else if (n == "s_ashr_i32") r = static_cast<uint32_t>(static_cast<int32_t>(a) >> (b & 31)), scc = r != 0;
      else if (n == "s_max_u32") r = std::max(a, b), scc = a > b;
      else if (n == "s_min_u32") r = std::min(a, b), scc = a < b;
      else if (n == "s_max_i32") r = static_cast<uint32_t>(std::max(static_cast<int32_t>(a), static_cast<int32_t>(b)));
      else if (n == "s_min_i32") r = static_cast<uint32_t>(std::min(static_cast<int32_t>(a), static_cast<int32_t>(b)));
      else if (n == "s_cselect_b32") r = scc ? a : b;
      else if (n == "s_bfe_u32") {
        const uint32_t off = b & 31, width = (b >> 16) & 0x7f;
        r = width >= 32 ? a >> off : (a >> off) & ((1u << width) - 1);
        scc = r != 0;
      } else if (n == "s_lshl1_add_u32") r = (a << 1) + b;
      else if (n == "s_lshl2_add_u32") r = (a << 2) + b;
      else if (n == "s_lshl3_add_u32") r = (a << 3) + b;
      else if (n == "s_lshl4_add_u32") r = (a << 4) + b;
      else if (n == "s_pack_ll_b32_b16") r = (a & 0xffff) | (b << 16);
      else if (n == "s_pack_lh_b32_b16") r = (a & 0xffff) | (b & 0xffff0000u);
      else if (n == "s_pack_hh_b32_b16") r = (a >> 16) | (b & 0xffff0000u);
      else if (n == "s_bfm_b32") r = (((a & 31) ? (1u << (a & 31)) : 0u) - 1u) << (b & 31);
      else if (n == "s_bfe_i32") {
        const uint32_t off = b & 31, width = (b >> 16) & 0x7f;
        const int32_t v = static_cast<int32_t>(a);
        r = width == 0 ? 0 : width >= 32 ? static_cast<uint32_t>(v >> off)
                        : static_cast<uint32_t>((v << (32 - off - std::min(width, 32 - off))) >> (32 - std::min(width, 32 - off)));
        scc = r != 0;
      } else if (n == "s_mul_hi_u32") r = static_cast<uint32_t>((uint64_t{a} * b) >> 32);
      else if (n == "s_mul_hi_i32") r = static_cast<uint32_t>((int64_t{static_cast<int32_t>(a)} * static_cast<int32_t>(b)) >> 32);
      else if (n == "s_absdiff_i32") r = static_cast<uint32_t>(std::abs(static_cast<int32_t>(a) - static_cast<int32_t>(b))), scc = r != 0;
      else if (n == "s_nand_b32") r = ~(a & b), scc = r != 0;
      else if (n == "s_nor_b32") r = ~(a | b), scc = r != 0;
      else if (n == "s_xnor_b32") r = ~(a ^ b), scc = r != 0;
      else if (n == "s_orn2_b32") r = a | ~b, scc = r != 0;
      else return run.error = std::string(n), false;
      s[dst] = r;
      return ok;
    }
    case Format::Sopc: {
      const uint32_t a = sop_src(run, w0 & 0xff, insn, ok), b = sop_src(run, (w0 >> 8) & 0xff, insn, ok);
      if (n == "s_cmp_eq_u32" || n == "s_cmp_eq_i32") scc = a == b;
      else if (n == "s_cmp_lg_u32" || n == "s_cmp_lg_i32") scc = a != b;
      else if (n == "s_cmp_lt_u32") scc = a < b;
      else if (n == "s_cmp_gt_u32") scc = a > b;
      else if (n == "s_cmp_ge_u32") scc = a >= b;
      else if (n == "s_cmp_le_u32") scc = a <= b;
      else if (n == "s_cmp_lt_i32") scc = static_cast<int32_t>(a) < static_cast<int32_t>(b);
      else if (n == "s_cmp_gt_i32") scc = static_cast<int32_t>(a) > static_cast<int32_t>(b);
      else if (n == "s_cmp_ge_i32") scc = static_cast<int32_t>(a) >= static_cast<int32_t>(b);
      else if (n == "s_cmp_le_i32") scc = static_cast<int32_t>(a) <= static_cast<int32_t>(b);
      else if (n == "s_bitcmp0_b32") scc = ((a >> (b & 31)) & 1) == 0;
      else if (n == "s_bitcmp1_b32") scc = ((a >> (b & 31)) & 1) != 0;
      else return run.error = std::string(n), false;
      return ok;
    }
    case Format::Smem: {
      const uint32_t sdata = (w0 >> 6) & 0x7f, sbase = (w0 & 0x3f) * 2;
      int32_t offset = static_cast<int32_t>(w1 << 11) >> 11;
      const uint32_t soffset = (w1 >> 25) & 0x7f;
      if (soffset != kNull) offset += static_cast<int32_t>(s[soffset]);
      int words = 1;
      if (n.ends_with("x2")) words = 2;
      else if (n.ends_with("x4")) words = 4;
      else if (n.ends_with("x8")) words = 8;
      else if (n.ends_with("x16")) words = 16;
      uint32_t data[16] = {};
      if (starts(n, "s_load_dword")) {
        const uint64_t base = s[sbase] | (uint64_t{s[sbase + 1] & 0xffff} << 32);
        run.read(base + static_cast<int64_t>(offset), data, words * 4u);
      } else if (starts(n, "s_buffer_load_dword")) {
        // V# in s[sbase..sbase+3]: base, stride, num_records (bytes when stride is 0)
        const uint64_t base = s[sbase] | (uint64_t{s[sbase + 1] & 0xffff} << 32);
        const uint32_t stride = (s[sbase + 1] >> 16) & 0x3fff;
        const uint64_t limit = stride ? uint64_t{s[sbase + 2]} * stride : s[sbase + 2];
        for (int k = 0; k < words; ++k) {
          const uint64_t at = static_cast<uint64_t>(offset) + k * 4u;
          if (at + 4 <= limit) run.read(base + at, &data[k], 4);
        }
      } else if (n == "s_dcache_inv" || n == "s_gl1_inv" || n == "s_memtime" || n == "s_memrealtime") {
        return true;
      } else {
        return run.error = std::string(n), false;
      }
      for (int k = 0; k < words; ++k) s[sdata + k] = data[k];
      return true;
    }
    default: return true;
  }
}

}  // namespace

ComputeInfo ComputeInfo::from_state(const uint8_t* state, size_t size) {
  // 7 dwords: ?, ?, ?, (x | y << 16), z, COMPUTE_PGM_RSRC1, COMPUTE_PGM_RSRC2
  ComputeInfo c;
  if (size < 28) return c;
  uint32_t d[7];
  std::memcpy(d, state, sizeof d);
  c.local_size[0] = std::max<uint32_t>(d[3] & 0xffff, 1);
  c.local_size[1] = std::max<uint32_t>(d[3] >> 16, 1);
  c.local_size[2] = std::max<uint32_t>(d[4] & 0xffff, 1);
  const uint32_t rsrc2 = d[6];
  c.user_sgprs = (rsrc2 >> 1) & 0x1f;
  c.tgid[0] = (rsrc2 >> 7) & 1;
  c.tgid[1] = (rsrc2 >> 8) & 1;
  c.tgid[2] = (rsrc2 >> 9) & 1;
  c.tg_size = (rsrc2 >> 10) & 1;
  c.tidig_comps = (rsrc2 >> 11) & 3;
  c.lds_bytes = ((rsrc2 >> 15) & 0x1ff) * 512;
  return c;
}

namespace {
TranslatedShader translate_any(const uint8_t* code, size_t size, ShaderStage stage, const ComputeInfo* compute) {
  TranslatedShader out;
  out.stage = stage;
  if (compute) out.compute = *compute;
  out.tag = 0x811c9dc5u;
  for (size_t i = 0; i < size; ++i) out.tag = (out.tag ^ code[i]) * 0x01000193u;
  // Decoding ends at an s_endpgm no branch jumps past (data such as
  // constant tables may follow the code). Far jumps - s_getpc_b64 sX,
  // s_add_u32 sX, sX, K, s_addc_u32 sX+1, sX+1, 0, s_setpc_b64 sX - become
  // s_branch to pc(getpc) + 4 + K (s_sub_u32 / s_subb_u32: - K).
  auto& insns = out.program.instructions;
  uint32_t furthest = 0;
  const auto note_targets = [&](size_t from) {
    for (size_t k = from; k < insns.size(); ++k) {
      if (k >= 3 && insns[k].insn.name && std::string_view(insns[k].insn.name) == "s_setpc_b64") {
        const DecodedInstruction &g = insns[k - 3], &a = insns[k - 2], &c = insns[k - 1];
        const uint32_t x = (insns[k].insn.words[0] & 0xff);
        const auto named = [](const DecodedInstruction& d, const char* n) {
          return d.insn.name && std::string_view(d.insn.name) == n;
        };
        const bool add = named(a, "s_add_u32") && named(c, "s_addc_u32"),
                   sub = named(a, "s_sub_u32") && named(c, "s_subb_u32");
        if (named(g, "s_getpc_b64") && ((g.insn.words[0] >> 16) & 0x7f) == x && (add || sub) && a.insn.has_literal &&
            ((a.insn.words[0] >> 16) & 0x7f) == x && (a.insn.words[0] & 0xff) == x &&
            ((c.insn.words[0] >> 16) & 0x7f) == x + 1 && (c.insn.words[0] & 0xff) == x + 1 &&
            ((c.insn.words[0] >> 8) & 0xff) == 128) {
          insns[k].far_target = add ? g.pc + 4 + a.insn.literal : g.pc + 4 - a.insn.literal;
          insns[k].insn.name = "s_branch";
          insns[k].insn.format = rdna2::Format::Sopp;
        }
      }
      if (is_branch(insns[k].insn)) furthest = std::max(furthest, branch_target(insns[k]));
    }
  };
  for (size_t pc = 0; pc + 4 <= size;) {
    rdna2::Instruction insn = rdna2::decode(code + pc, size - pc);
    if (insn.format == rdna2::Format::Invalid) {
      out.error = std::format("undecodable instruction at +{:#x}", pc);
      return out;
    }
    insns.push_back({insn, static_cast<uint32_t>(pc)});
    pc += insn.size;
    if (insn.name && std::string_view(insn.name) == "s_endpgm") {
      note_targets(0);
      if (furthest < pc) break;
    }
  }
  note_targets(0);
  const bool compute_stage = stage == ShaderStage::Compute;
  // (the per-lane translation rewrites waterfall loops in its copy)
  const Program pristine = compute_stage ? Program{} : out.program;
  {
    Translator t(out, compute_stage);
    out.ok = t.run();
  }
  if (out.ok && !compute_stage && !out.wave) {
    // The scalar part must run on the CPU at each draw: a dry run (memory
    // reads as zeros) finds the instructions it cannot take.
    ScalarRun dry;
    dry.code_address = 0x10000;
    dry.read = [](uint64_t, void* o, size_t n) { return std::memset(o, 0, n), true; };
    dry.resolve = [](SlotKind, const uint32_t*, uint32_t*) {};
    std::vector<uint32_t> words(out.slot_words);
    if (!run_scalar(out, dry, words)) {
      out.ok = false;
      out.error = std::format("unsupported : scalar run: {}", dry.error);
    }
  }
  // A vertex/pixel shader the per-lane translation cannot take: wave
  // semantics as for compute (one invocation per lane, wave32 or wave64 with
  // the high half empty); its user SGPRs (s0-s31) come from the draw.
  static const bool gfx_wave = [] {
    const char* e = std::getenv("XBEM_GFX_WAVE");
    return !e || *e != '0';
  }();
  if (!out.ok && !compute_stage && gfx_wave) {
    TranslatedShader w;
    w.stage = stage;
    w.tag = out.tag;
    w.program = pristine;
    w.compute.user_sgprs = 32;
    w.compute.tgid[0] = w.compute.tgid[1] = w.compute.tgid[2] = false;
    w.compute.tidig_comps = 0;
    Translator t(w, true);
    w.ok = t.run();
    if (w.ok) return w;
    out.error += std::format("; wave mode: {}", w.error);
  }
  return out;
}
}  // namespace

TranslatedShader translate_shader(const uint8_t* code, size_t size, ShaderStage stage, const ComputeInfo* compute) {
  TranslatedShader out = translate_any(code, size, stage, compute);
  // The largest programs (GTA VI's e45616a4accd3409: 3.5 MB of GLSL, 8.7 MB
  // of SPIR-V) take dzn minutes to build and then crash it ("stack smashing
  // detected"), ending the process: refused (XBEM_MAX_GLSL_KB, default 960;
  // 1.0-1.1 MiB programs aborted dzn too, in run 247).
  static const size_t limit = [] {
    const char* e = std::getenv("XBEM_MAX_GLSL_KB");
    return (e ? std::strtoull(e, nullptr, 10) : 960ull) << 10;
  }();
  if (out.ok && limit && out.glsl.size() > limit) {
    out.ok = false;
    out.error = std::format("{} KiB of GLSL: too large for the Vulkan driver (XBEM_MAX_GLSL_KB)", out.glsl.size() >> 10);
    std::string().swap(out.glsl);
  }
  return out;
}

bool run_scalar(const TranslatedShader& shader, ScalarRun& run, std::vector<uint32_t>& words) {
  words.assign(shader.slot_words, 0);
  if (shader.wave) {
    // Wave-mode shaders: the scalar program runs once in program order
    // (branches ignored) for the values the CPU must provide - SMEM results
    // and descriptors, whose inputs the translator checked are known that
    // way. Instructions the interpreter cannot evaluate only touch values
    // the GPU computes itself.
    bool scc = false, stop = false;
    const auto& insns = shader.program.instructions;
    size_t next_slot = 0;
    std::vector<uint32_t> order(shader.slots.size());
    for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(),
                     [&](uint32_t x, uint32_t y) { return shader.slots[x].instruction < shader.slots[y].instruction; });
    for (uint32_t k = 0; k <= insns.size(); ++k) {
      while (next_slot < order.size() && shader.slots[order[next_slot]].instruction == k) {
        const Slot& slot = shader.slots[order[next_slot++]];
        if (slot.kind == SlotKind::Sgpr) words[slot.offset] = slot.sgpr == kScc ? uint32_t{scc} : run.sgpr[slot.sgpr];
        else if (slot.kind != SlotKind::Blocks) {
          run.resolving_written = slot.written;
          run.resolve(slot.kind, &run.sgpr[slot.sgpr], &words[slot.offset]);
        }
      }
      if (k == insns.size()) break;
      const rdna2::Instruction& insn = insns[k].insn;
      if (is_scalar(insn.format) && !is_branch(insn) && !(insn.format == Format::Sopp)) {
        stop = false;
        run.pc = insns[k].pc;
        std::string saved = run.error;
        if (!scalar_step(insn, run, scc, stop)) run.error = saved;  // a GPU-side value: not needed here
      }
    }
    return true;
  }
  run.sgpr[kExecLo] = run.sgpr[kExecHi] = 0xffffffffu;
  bool scc = false, stop = false;
  const auto& insns = shader.program.instructions;
  // Slots by instruction (captured when that instruction is reached).
  std::vector<uint32_t> order(shader.slots.size());
  for (uint32_t i = 0; i < order.size(); ++i) order[i] = i;
  std::stable_sort(order.begin(), order.end(),
                   [&](uint32_t x, uint32_t y) { return shader.slots[x].instruction < shader.slots[y].instruction; });
  std::vector<uint32_t> first(insns.size() + 1, static_cast<uint32_t>(order.size()));
  for (uint32_t i = static_cast<uint32_t>(order.size()); i-- > 0;) first[shader.slots[order[i]].instruction] = i;
  for (uint32_t k = static_cast<uint32_t>(insns.size()); k-- > 0;) first[k] = std::min(first[k], first[k + 1]);
  // Blocks reached, a bit each (words of 32 from the Blocks slot).
  std::vector<uint32_t> visited(shader.program.block_of.empty()
                                    ? 1
                                    : (*std::max_element(shader.program.block_of.begin(), shader.program.block_of.end()) + 32) / 32);
  std::map<uint32_t, std::vector<uint32_t>> saves;  // restores index -> saved values
  std::vector<bool> captured(shader.slots.size());
  int64_t mask_offset = -1;
  for (const Slot& slot : shader.slots)
    if (slot.kind == SlotKind::Blocks) mask_offset = slot.offset;
  for (uint32_t k = 0, steps = 0; k < insns.size() && !stop && steps < 100000; ++steps) {
    if (k < shader.program.block_of.size()) {
      const uint32_t b = shader.program.block_of[k];
      visited[b / 32] |= 1u << (b % 32);
    }
    for (auto& [at, saved] : saves)
      if (shader.restores[at].restore_at == k)
        for (size_t j = 0; j < shader.restores[at].sgprs.size(); ++j) {
          const uint32_t g = shader.restores[at].sgprs[j];
          if (g == kScc) scc = saved[j] != 0;
          else if (g < 128) run.sgpr[g] = saved[j];
        }
    for (uint32_t at = 0; at < shader.restores.size(); ++at)
      if (shader.restores[at].save_at == k) {
        std::vector<uint32_t> v;
        for (uint32_t g : shader.restores[at].sgprs) v.push_back(g == kScc ? uint32_t{scc} : g < 128 ? run.sgpr[g] : 0u);
        saves[at] = std::move(v);
      }
    // Values the vector instruction at k reads, as they are before it runs.
    for (uint32_t i = first[k]; i < order.size() && shader.slots[order[i]].instruction == k; ++i) {
      const Slot& slot = shader.slots[order[i]];
      if (slot.first_visit) {
        if (captured[order[i]]) continue;
        captured[order[i]] = true;
      }
      if (slot.kind == SlotKind::Blocks) continue;
      if (slot.kind == SlotKind::Sgpr) words[slot.offset] = slot.sgpr == kScc ? uint32_t{scc} : run.sgpr[slot.sgpr];
      else {
        run.resolving_written = slot.written;
        run.resolve(slot.kind, &run.sgpr[slot.sgpr], &words[slot.offset]);
      }
    }
    const rdna2::Instruction& insn = insns[k].insn;
    if (is_branch(insn)) {
      const std::string_view n = insn.name;
      bool taken;
      if (n == "s_branch") taken = true;
      else if (n == "s_cbranch_scc0") taken = !scc;
      else if (n == "s_cbranch_scc1") taken = scc;
      else if (n == "s_cbranch_execz") taken = false;  // all lanes are active
      else if (n == "s_cbranch_execnz") taken = true;
      else if (n == "s_cbranch_vccz" || n == "s_cbranch_vccnz") taken = false;  // (decided on the GPU, see split_blocks)
      else {
        run.error = std::format("+{:#x}: {} (branch on a per-lane condition)", insns[k].pc, n);
        return false;
      }
      if (std::find(shader.fall_through.begin(), shader.fall_through.end(), k) != shader.fall_through.end()) taken = false;
      if (taken) {
        const uint32_t target = branch_target(insns[k]);
        uint32_t t = k + 1;
        while (t < insns.size() && insns[t].pc < target) ++t;
        k = t;
        continue;
      }
      ++k;
      continue;
    }
    run.pc = insns[k].pc;
    if (is_scalar(insn.format) && !scalar_step(insn, run, scc, stop)) {
      run.error = std::format("+{:#x}: {}", insns[k].pc, run.error);
      return false;
    }
    // (exec is evaluated per lane in the shader: all lanes here)
    run.sgpr[kExecLo] = run.sgpr[kExecHi] = 0xffffffffu;
    ++k;
  }
  if (mask_offset >= 0)
    for (size_t i = 0; i < visited.size() && static_cast<size_t>(mask_offset) + i < words.size(); ++i)
      words[static_cast<size_t>(mask_offset) + i] = visited[i];
  return true;
}

}  // namespace xbem::gpu
