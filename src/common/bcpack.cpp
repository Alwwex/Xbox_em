// BCPack decoder - see bcpack.h. Ported from VIctory / Neptune VI
// (crates/victory-formats/src/bcpack.rs, GPL-3.0-or-later).
//
// A packed stream has no header. It is 12 or 16 interleaved rANS lanes; each
// lane is a run of fragments (header byte, length, payload) coded with one of
// 128 static models, and a fixed schedule decides which lane takes the next
// input byte. The lanes' symbols form one record per block: two back
// references (to one of the last 256 blocks, or to a per-format dictionary
// that stands in for blocks -1 to -255) and the residuals of the endpoints
// and indices against them.

#include "common/bcpack.h"

#include <array>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <mutex>
#include <vector>

namespace xbem::bcpack {
namespace {

constexpr int kModels = 128;
constexpr int kBuckets = 9;
constexpr size_t kHistory = 256;
constexpr size_t kDictionary = 255;
constexpr uint32_t kLow = 1u << 24;
constexpr int kRoundBytes = 8;

constexpr size_t kTablesSize = kModels * kBuckets * 2 + 256 + 64 + 256 + 64 + 64 + 512 * 2 +
                               kDictionary * (6 + 16 + 8 + 32 + 2 + 16 + 4 + 32 + 25 + 33 + 50 + 66);

struct Plain {
  uint8_t ep[8] = {};
  uint8_t ix[32] = {};
};
struct Bc6Ep {
  uint16_t e[4][3] = {};
};
struct Bc6Ix {
  uint8_t mode = 0;
  int16_t ix[16] = {};
};
struct Bc7Ep {
  uint16_t ctrl = 0;
  uint16_t rows[3][8] = {};
};
struct Bc7Ix {
  uint8_t bits[2] = {};
  int16_t ix[2][16] = {};
};

}  // namespace

struct Tables {
  uint32_t freq[kModels][kBuckets] = {};
  uint32_t start[kModels][kBuckets + 1] = {};
  uint8_t bucket[kModels][256] = {};
  uint64_t recip[kModels][kBuckets] = {};
  uint8_t rank1[256] = {}, rank3a[64] = {}, rank3c[256] = {}, rank4[64] = {}, rank5[64] = {};
  uint16_t ctrl7[512] = {};
  std::vector<Plain> bc1, bc3, bc4, bc5;
  std::vector<std::pair<Bc6Ep, Bc6Ix>> bc6;
  std::vector<std::pair<Bc7Ep, Bc7Ix>> bc7;
};

namespace {

struct Reader {
  const uint8_t* p;
  uint8_t u8() { return *p++; }
  uint16_t u16() {
    const uint16_t v = static_cast<uint16_t>(p[0] | p[1] << 8);
    p += 2;
    return v;
  }
  template <size_t N>
  void bytes(uint8_t (&out)[N]) {
    std::memcpy(out, p, N);
    p += N;
  }
};

void set_error(std::string* error, const char* what) {
  if (error) *error = std::string("BCPack: ") + what;
}

// rANS lane state.
struct Lane {
  uint8_t width = 0;  // symbol bits - 1 at the full alphabet
  uint8_t phase = 0;  // 0 header, 1 length (low byte), 2 length high byte, 3 payload
  bool is_long = false, reset = false;
  uint8_t model = 0;
  bool need = false;
  int latch = -1, out = -1;
  bool stalled = false;
  uint32_t x = 0, left = 0;

  int bucket_of(const Tables& t, uint32_t slot) const {
    const uint32_t* start = t.start[model];
    int b = t.bucket[model][slot >> 8];
    while (start[b + 1] <= slot) ++b;
    return b;
  }

  void step(const Tables& t) {
    if (phase != 3) {
      if (latch < 0) return;
      const uint8_t b = static_cast<uint8_t>(latch);
      latch = -1;
      need = true;
      if (phase == 0) {
        const uint8_t group = static_cast<uint8_t>(width - (b >> 6));
        model = static_cast<uint8_t>(group * 16 + (b & 15));
        reset = (b & 0x10) != 0;
        is_long = (b & 0x20) != 0;
        left = 0;
        phase = 1;
      } else if (phase == 1 && is_long) {
        left = b;
        phase = 2;
      } else if (phase == 1) {
        left = uint32_t{b} + 1;
        phase = 3;
      } else {
        left = ((uint32_t{b} << 8) | left) + 257;
        phase = 3;
      }
      return;
    }
    uint32_t v = x;
    if (v < kLow && latch >= 0) {
      --left;
      v = (v << 8) | static_cast<uint32_t>(latch);
      latch = -1;
    }
    need = left != 0 && latch < 0;
    if (v > kLow) {
      const uint32_t* freq = t.freq[model];
      const uint32_t* start = t.start[model];
      const uint32_t slot = v & 0xffff;
      const int b = bucket_of(t, slot);
      uint32_t sym, f, rem;
      if (b == 0) {
        sym = 0;
        f = freq[0] - 1;
        rem = slot - 1;
      } else {
        const uint32_t offset = slot - start[b];
        const uint32_t q = static_cast<uint32_t>((uint64_t{offset} * t.recip[model][b]) >> 32);
        sym = (1u << (b - 1)) + q;
        f = freq[b];
        rem = offset - q * freq[b];
      }
      x = (v >> 16) * f + rem;
      out = static_cast<uint8_t>(sym);
    } else if (left != 0) {
      x = v;
    } else {
      // The fragment ends; a byte read in this step does not reach the carried state.
      phase = 0;
      need = latch < 0;
      if (reset) x = 0;
    }
  }
};

bool run_lanes(const Tables& t, const uint8_t* widths, size_t nwidths, size_t per, size_t blocks, const uint8_t* src,
               size_t src_size, uint8_t* records, std::string* error) {
  Lane lanes[16];
  for (size_t j = 0; j < nwidths; ++j) {
    lanes[j].width = widths[j];
    lanes[j].need = true;
  }
  const size_t stride = nwidths * per;
  const uint32_t full = (1u << nwidths) - 1;
  size_t pos = 0, at = 0, next = 0;
  uint32_t done = 0;
  int idle = 0;
  while (pos < blocks * per) {
    int taken = 0;
    bool moved = false;
    for (size_t j = 0; j < nwidths; ++j) {
      Lane& lane = lanes[j];
      const uint32_t bit = 1u << j;
      const int before = taken;
      if (!lane.stalled) lane.step(t);
      const bool waiting = lane.out >= 0 && (done & bit) != 0;
      if (lane.need && !waiting && taken < kRoundBytes && next < src_size) {
        lane.latch = src[next++];
        ++taken;
      }
      lane.stalled = (lane.need && before >= kRoundBytes) || waiting;
      if (!lane.stalled && lane.out >= 0) {
        records[at + j * per] = static_cast<uint8_t>(lane.out);
        lane.out = -1;
        done |= bit;
        moved = true;
      }
    }
    if (done == full) {
      ++pos;
      at += (pos % per == 0) ? stride - per + 1 : 1;
      done = 0;
      moved = true;
    }
    idle = (taken > 0 || moved) ? 0 : idle + 1;
    if (idle > 3) {
      set_error(error, "the stream ends early or is corrupt");
      return false;
    }
  }
  return true;
}

uint8_t interleave(uint8_t a, uint8_t b) {
  const auto spread = [](uint8_t v) {
    uint8_t r = 0;
    for (int k = 0; k < 4; ++k) r |= static_cast<uint8_t>(((v >> k) & 1) << (2 * k));
    return r;
  };
  return static_cast<uint8_t>(spread(a) | spread(b) << 1);
}

// The record's endpoint and index references.
std::pair<size_t, size_t> references(const uint8_t* s, bool paired) {
  uint8_t d, ix;
  if (paired) {
    d = interleave(s[0], s[1]);
    ix = interleave(s[2], s[3]);
  } else {
    d = s[0];
    ix = s[1];
  }
  const uint8_t delta = static_cast<uint8_t>((d >> 1) ^ static_cast<uint8_t>(-(d & 1)));
  return {static_cast<uint8_t>(ix + delta), ix};
}

template <class T>
const T& pick(size_t i, size_t r, const std::vector<T>& history, const std::vector<T>& dictionary, const T& zero) {
  if (r == 0) return zero;
  if (r <= i) return history[(i - r) % kHistory];
  return dictionary[r - i - 1];
}

uint8_t zz(uint8_t v, uint32_t bits) {
  const uint8_t mask = static_cast<uint8_t>((1u << bits) - 1);
  return static_cast<uint8_t>(((v >> 1) ^ ((v & 1) ? mask : 0)) & mask);
}

struct Widths {
  uint8_t ep[8];
  uint8_t ix[32];
  bool paired;
};

Widths make_widths(std::array<uint8_t, 8> ep, int ix3, int ix2, bool paired) {
  Widths w{};
  std::memcpy(w.ep, ep.data(), 8);
  for (int k = 0; k < ix3 + ix2; ++k) w.ix[k] = k < ix3 ? 3 : 2;
  w.paired = paired;
  return w;
}

void quads(const uint8_t* rank, const uint8_t* s, uint8_t* ix) {
  static const int pos[4] = {0, 1, 4, 5};
  for (int q = 0; q < 4; ++q) {
    const uint8_t v = rank[s[q]];
    const int base = (q >> 1) * 8 + (q & 1) * 2;
    for (int k = 0; k < 4; ++k) ix[base + pos[k]] = (v >> (2 * k)) & 3;
  }
}

void pairs(const uint8_t* rank, const uint8_t* s, size_t n, uint8_t* ix) {
  for (size_t k = 0; k < n; ++k) {
    const uint8_t v = rank[s[k] & 63];
    ix[2 * k] = v & 7;
    ix[2 * k + 1] = (v >> 4) & 7;
  }
}

Plain bc1_residual(const Tables& t, const uint8_t* s) {
  Plain v;
  static const uint8_t bits[6] = {5, 6, 5, 5, 6, 5};
  for (int k = 0; k < 6; ++k) v.ep[k] = zz(s[2 + k], bits[k]);
  quads(t.rank1, s + 8, v.ix);
  return v;
}
Plain bc3_residual(const Tables& t, const uint8_t* s) {
  Plain v;
  const uint8_t ep[8] = {zz(s[14], 5), zz(s[16], 6), zz(s[18], 5), zz(s[15], 5),
                         zz(s[17], 6), zz(s[19], 5), zz(s[4], 8),  zz(s[5], 8)};
  std::memcpy(v.ep, ep, 8);
  pairs(t.rank3a, s + 6, 8, v.ix);
  quads(t.rank3c, s + 20, v.ix + 16);
  return v;
}
Plain bc4_residual(const Tables& t, const uint8_t* s) {
  Plain v;
  v.ep[0] = zz(s[2], 8);
  v.ep[1] = zz(s[3], 8);
  pairs(t.rank4, s + 4, 8, v.ix);
  return v;
}
Plain bc5_residual(const Tables& t, const uint8_t* s) {
  Plain v;
  for (int k = 0; k < 4; ++k) v.ep[k] = zz(s[4 + k], 8);
  pairs(t.rank5, s + 8, 16, v.ix);
  return v;
}

constexpr uint32_t kBc1Code[4] = {0, 2, 3, 1};
constexpr uint64_t kBc4Code[8] = {0, 2, 3, 4, 5, 6, 7, 1};

void put_le(uint8_t* out, uint64_t v, int n) {
  for (int i = 0; i < n; ++i) out[i] = static_cast<uint8_t>(v >> (8 * i));
}

void bc1_color(const uint8_t* ep, const uint8_t* ix, uint8_t* out) {
  const uint16_t c0 = static_cast<uint16_t>(ep[0] << 11 | ep[1] << 5 | ep[2]);
  const uint16_t c1 = static_cast<uint16_t>(ep[3] << 11 | ep[4] << 5 | ep[5]);
  uint32_t bits = 0;
  for (int p = 0; p < 16; ++p) bits |= kBc1Code[ix[p] & 3] << (2 * p);
  put_le(out, c0, 2);
  put_le(out + 2, c1, 2);
  put_le(out + 4, bits, 4);
}

// BC4 half: endpoints are kept 128 below their stored value.
void bc4_alpha(uint8_t e0, uint8_t e1, const uint8_t* ix, uint8_t* out) {
  uint64_t bits = 0;
  for (int p = 0; p < 16; ++p) bits |= kBc4Code[ix[p] & 7] << (16 + 3 * p);
  put_le(out, uint64_t{static_cast<uint8_t>(e0 ^ 0x80)} | uint64_t{static_cast<uint8_t>(e1 ^ 0x80)} << 8 | bits, 8);
}

using ResidualFn = Plain (*)(const Tables&, const uint8_t*);
using PackFn = void (*)(const Plain&, uint8_t*);

void decode_plain(const uint8_t* records, size_t stride, size_t blocks, uint8_t* dst, size_t block,
                  const std::vector<Plain>& dictionary, const Widths& w, const Tables& t, ResidualFn residual,
                  PackFn pack) {
  std::vector<Plain> history(kHistory);
  const Plain zero;
  for (size_t i = 0; i < blocks; ++i) {
    const uint8_t* s = records + i * stride;
    const auto [ep_r, ix_r] = references(s, w.paired);
    const Plain& er = pick(i, ep_r, history, dictionary, zero);
    const Plain& xr = pick(i, ix_r, history, dictionary, zero);
    Plain v = residual(t, s);
    for (int k = 0; k < 8; ++k) v.ep[k] = static_cast<uint8_t>((v.ep[k] + er.ep[k]) & ((1u << w.ep[k]) - 1));
    for (int k = 0; k < 32; ++k) v.ix[k] = static_cast<uint8_t>((v.ix[k] + xr.ix[k]) & ((1u << w.ix[k]) - 1));
    history[i % kHistory] = v;
    pack(v, dst + i * block);
  }
}

// A byte's even and odd bits as two zigzag-coded 4-bit residuals.
std::array<int16_t, 2> nibbles(uint8_t b, bool odd_first) {
  const auto half = [](uint8_t v) {
    uint8_t r = 0;
    for (int k = 0; k < 4; ++k) r |= static_cast<uint8_t>(((v >> (2 * k)) & 1) << k);
    return r;
  };
  const auto z = [](uint8_t u) { return static_cast<int16_t>(static_cast<int16_t>(u >> 1) ^ -static_cast<int16_t>(u & 1)); };
  const int16_t even = z(half(b)), odd = z(half(static_cast<uint8_t>(b >> 1)));
  return odd_first ? std::array<int16_t, 2>{odd, even} : std::array<int16_t, 2>{even, odd};
}

int16_t add_index(int16_t cur, uint8_t bits, int16_t refv, uint8_t ref_bits) {
  const auto up = [](int16_t v, uint8_t b) -> uint16_t {
    if (b == 0 || b > 16) return 0;
    return static_cast<uint16_t>(static_cast<uint16_t>(v) << (16 - b));
  };
  const int16_t sum = static_cast<int16_t>(static_cast<uint16_t>(up(cur, bits) + up(refv, ref_bits)));
  return bits == 0 ? 0 : static_cast<int16_t>(sum >> (16 - bits));
}

// Little-endian bit writer for one 128-bit block.
struct Bits {
  unsigned __int128 v = 0;
  uint32_t at = 0;
  void put(uint64_t value, uint32_t n) {
    if (n > 0 && at < 128) {
      const unsigned __int128 mask = n >= 128 ? ~static_cast<unsigned __int128>(0)
                                              : ((static_cast<unsigned __int128>(1) << n) - 1);
      v |= (static_cast<unsigned __int128>(value) & mask) << at;
    }
    at += n;
  }
  void store(uint8_t* out) const {
    for (int i = 0; i < 16; ++i) out[i] = static_cast<uint8_t>(v >> (8 * i));
  }
};

// Public BC7 anchor indices: second subset of two; second and third of three.
constexpr uint8_t kAnchor2[64] = {15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15,
                                  15, 2,  8,  2,  2,  8,  8,  15, 2,  8,  2,  2,  8,  8,  2,  2,
                                  15, 15, 6,  8,  2,  8,  15, 15, 2,  8,  2,  2,  2,  15, 15, 6,
                                  6,  2,  6,  8,  15, 15, 2,  2,  15, 15, 15, 15, 15, 2,  2,  15};
constexpr uint8_t kAnchor3a[64] = {3,  3,  15, 15, 8,  3,  15, 15, 8,  8,  6,  6,  6,  5,  3,  3,
                                   3,  3,  8,  15, 3,  3,  6,  10, 5,  8,  8,  6,  8,  5,  15, 15,
                                   8,  15, 3,  5,  6,  10, 8,  15, 15, 3,  15, 5,  15, 15, 15, 15,
                                   3,  15, 5,  5,  5,  8,  5,  10, 5,  10, 8,  13, 15, 12, 3,  3};
constexpr uint8_t kAnchor3b[64] = {15, 8,  8,  3,  15, 15, 3,  8,  15, 15, 15, 15, 15, 15, 15, 8,
                                   15, 8,  15, 3,  15, 8,  15, 8,  3,  15, 6,  10, 15, 15, 10, 8,
                                   15, 3,  15, 10, 10, 8,  9,  10, 6,  15, 8,  15, 3,  6,  6,  8,
                                   15, 3,  15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 3,  15, 15, 8};

constexpr uint8_t kBc7Bits[8][4] = {{4, 4, 4, 0}, {6, 6, 6, 0}, {5, 5, 5, 0}, {7, 7, 7, 0},
                                    {5, 5, 5, 6}, {7, 7, 7, 8}, {7, 7, 7, 7}, {5, 5, 5, 5}};
constexpr uint8_t kBc7Index[8][2] = {{3, 0}, {3, 0}, {2, 0}, {2, 0}, {3, 2}, {2, 2}, {4, 0}, {2, 0}};

bool pbits(uint16_t mode) { return mode == 0 || mode == 1 || mode == 3 || mode == 6 || mode == 7; }

std::array<uint8_t, 4> bc7_precision(uint16_t ctrl) {
  const uint16_t mode = ctrl & 7;
  const int rot = (ctrl >> 3) & 3;
  std::array<uint8_t, 4> p = {kBc7Bits[mode][0], kBc7Bits[mode][1], kBc7Bits[mode][2], kBc7Bits[mode][3]};
  if (rot != 0) std::swap(p[3], p[rot - 1]);
  else if (pbits(mode)) p[0] += 1;
  return p;
}

void bc7_pack(const Bc7Ep& ep, const Bc7Ix& ix, const std::array<uint8_t, 4>& prec, uint8_t* out) {
  const uint16_t ctrl = ep.ctrl;
  const uint16_t mode = ctrl & 7;
  const int subsets = (ctrl & 0xff) >> 6;
  const int part = (ctrl >> 8) & 63;
  const int rot = (ctrl >> 3) & 3;
  Bits w;
  w.put(1u << mode, mode + 1u);
  switch (mode) {
    case 0: w.put(part, 4); break;
    case 1: case 2: case 3: case 7: w.put(part, 6); break;
    case 4:
      w.put(rot, 2);
      w.put((ctrl >> 5) & 1, 1);
      break;
    case 5: w.put(rot, 2); break;
    default: break;
  }
  const int ends = 2 * subsets;
  const auto field = [&](int row, int col, uint8_t p) -> uint64_t { return ep.rows[row][col] >> (16 - p); };
  int order[4] = {0, 1, 2, 3};
  if (rot != 0) std::swap(order[3], order[rot - 1]);
  for (int ch : order) {
    const uint8_t p = prec[ch];
    if (p == 0) continue;
    const uint32_t drop = (ch == 0 && pbits(mode)) ? 1 : 0;
    for (int e = 0; e < ends; ++e) w.put(field(e / 2, 2 * ch + e % 2, p) >> drop, p - drop);
  }
  if (mode == 1) {
    for (int row = 0; row < subsets; ++row) w.put(field(row, 0, prec[0]) & 1, 1);
  } else if (pbits(mode)) {
    for (int e = 0; e < ends; ++e) w.put(field(e / 2, e % 2, prec[0]) & 1, 1);
  }
  uint8_t anchors[3] = {0, 0, 0};
  int nanchors = 1;
  if (subsets == 2) {
    anchors[1] = kAnchor2[part];
    nanchors = 2;
  } else if (subsets == 3) {
    anchors[1] = kAnchor3a[part];
    anchors[2] = kAnchor3b[part];
    nanchors = 3;
  }
  const auto indices = [&](int set) {
    const uint8_t bits = ix.bits[set];
    for (int p = 0; p < 16; ++p) {
      bool anchor = false;
      for (int a = 0; a < nanchors; ++a) anchor |= anchors[a] == p;
      w.put(static_cast<uint16_t>(ix.ix[set][p]), bits - (anchor ? 1u : 0u));
    }
  };
  if (mode == 4) {
    indices(1);
    indices(0);
  } else if (mode == 5) {
    indices(0);
    indices(1);
  } else {
    indices(0);
  }
  w.store(out);
}

bool decode_bc7(const uint8_t* records, size_t stride, size_t blocks, uint8_t* dst, const Tables& t,
                std::string* error) {
  using Entry = std::pair<Bc7Ep, Bc7Ix>;
  std::vector<Entry> history(kHistory);
  const Entry zero;
  for (size_t i = 0; i < blocks; ++i) {
    const uint8_t* s = records + i * stride;
    const auto [ep_r, ix_r] = references(s, true);
    const uint16_t ctrl = t.ctrl7[(size_t{s[31] & 15u} << 5) | (s[30] & 31u)];
    if (ctrl == 0) {
      set_error(error, "unused BC7 control code");
      return false;
    }
    const int mode = ctrl & 7;
    const int subsets = (ctrl & 0xff) >> 6;
    const auto prec = bc7_precision(ctrl);
    const bool three = subsets == 3;
    const auto or0 = [&](uint8_t v) -> uint8_t { return three ? 0 : v; };
    const auto if3 = [&](uint8_t v) -> uint8_t { return three ? v : 0; };
    const uint8_t stored[3][8] = {
        {s[4], s[5], s[6], s[7], s[8], s[9], or0(s[10]), or0(s[11])},
        {s[12], s[13], s[14], s[15], s[16], s[17], or0(s[18]), or0(s[19])},
        {s[20], s[21], if3(s[10]), if3(s[11]), if3(s[18]), if3(s[19]), 0, 0},
    };
    const Bc7Ep& r = pick(i, ep_r, history, t.bc7, zero).first;
    Bc7Ep ep;
    ep.ctrl = ctrl;
    const int common = std::min(subsets, (r.ctrl & 0xff) >> 6);
    const int columns = prec[3] > 0 ? 8 : 6;
    for (int c = 0; c < columns; ++c) {
      const uint8_t p = prec[c / 2];
      if (p == 0) continue;
      const uint16_t mask = static_cast<uint16_t>(0xffffu << (16 - p));
      for (int row = 0; row < subsets && row < 3; ++row) {
        const uint8_t v = stored[row][c];
        const uint16_t residual =
            static_cast<uint16_t>(static_cast<uint16_t>((v >> 1) ^ ((v & 1) ? 0xffffu : 0u)) << (16 - p));
        const uint16_t base = r.rows[row < common ? row : 0][c] & mask;
        ep.rows[row][c] = static_cast<uint16_t>(base + residual);
      }
    }
    const Bc7Ix& rx = pick(i, ix_r, history, t.bc7, zero).second;
    Bc7Ix ix;
    ix.bits[0] = kBc7Index[mode][0];
    ix.bits[1] = kBc7Index[mode][1];
    static const int offsets[2][4] = {{22, 24, 26, 28}, {12, 14, 16, 20}};
    for (int set = 0; set < 2; ++set) {
      if (ix.bits[set] == 0) continue;
      for (int k = 0; k < 4; ++k)
        for (int b = 0; b < 2; ++b) {
          const auto pair = nibbles(s[offsets[set][k] + b], k < 3);
          for (int h = 0; h < 2; ++h) {
            const int p = 4 * k + 2 * b + h;
            ix.ix[set][p] = add_index(pair[h], ix.bits[set], rx.ix[set][p], rx.bits[set]);
          }
        }
    }
    history[i % kHistory] = {ep, ix};
    bc7_pack(ep, ix, prec, dst + i * 16);
  }
  return true;
}

// BC6H.
constexpr uint8_t kBc6Bits[15][4] = {{0, 0, 0, 0},     {10, 5, 5, 5}, {7, 6, 6, 6},   {11, 5, 4, 4}, {11, 4, 5, 4},
                                     {11, 4, 4, 5},    {9, 5, 5, 5},  {8, 6, 5, 5},   {8, 5, 6, 5},  {8, 5, 5, 6},
                                     {6, 6, 6, 6},     {10, 10, 10, 10}, {11, 9, 9, 9}, {12, 8, 8, 8}, {16, 4, 4, 4}};
constexpr std::pair<uint64_t, uint32_t> kBc6Code[15] = {{0, 0},  {0, 2},  {1, 2},  {2, 5},  {6, 5},
                                                        {10, 5}, {14, 5}, {18, 5}, {22, 5}, {26, 5},
                                                        {30, 5}, {3, 5},  {7, 5},  {11, 5}, {15, 5}};
struct Run {
  uint8_t ch, ep, first, len;
};
constexpr uint8_t R = 0, G = 1, B = 2;
constexpr Run D = {3, 0, 0, 5};
constexpr Run r_(uint8_t ch, uint8_t ep, uint8_t first, uint8_t len) { return {ch, ep, first, len}; }

const std::vector<Run> kBc6Layout[15] = {
    {},
    {r_(G, 2, 4, 1), r_(B, 2, 4, 1), r_(B, 3, 4, 1), r_(R, 0, 0, 10), r_(G, 0, 0, 10), r_(B, 0, 0, 10),
     r_(R, 1, 0, 5), r_(G, 3, 4, 1), r_(G, 2, 0, 4), r_(G, 1, 0, 5), r_(B, 3, 0, 1), r_(G, 3, 0, 4),
     r_(B, 1, 0, 5), r_(B, 3, 1, 1), r_(B, 2, 0, 4), r_(R, 2, 0, 5), r_(B, 3, 2, 1), r_(R, 3, 0, 5),
     r_(B, 3, 3, 1), D},
    {r_(G, 2, 5, 1), r_(G, 3, 4, 1), r_(G, 3, 5, 1), r_(R, 0, 0, 7), r_(B, 3, 0, 1), r_(B, 3, 1, 1),
     r_(B, 2, 4, 1), r_(G, 0, 0, 7), r_(B, 2, 5, 1), r_(B, 3, 2, 1), r_(G, 2, 4, 1), r_(B, 0, 0, 7),
     r_(B, 3, 3, 1), r_(B, 3, 5, 1), r_(B, 3, 4, 1), r_(R, 1, 0, 6), r_(G, 2, 0, 4), r_(G, 1, 0, 6),
     r_(G, 3, 0, 4), r_(B, 1, 0, 6), r_(B, 2, 0, 4), r_(R, 2, 0, 6), r_(R, 3, 0, 6), D},
    {r_(R, 0, 0, 10), r_(G, 0, 0, 10), r_(B, 0, 0, 10), r_(R, 1, 0, 5), r_(R, 0, 10, 1), r_(G, 2, 0, 4),
     r_(G, 1, 0, 4), r_(G, 0, 10, 1), r_(B, 3, 0, 1), r_(G, 3, 0, 4), r_(B, 1, 0, 4), r_(B, 0, 10, 1),
     r_(B, 3, 1, 1), r_(B, 2, 0, 4), r_(R, 2, 0, 5), r_(B, 3, 2, 1), r_(R, 3, 0, 5), r_(B, 3, 3, 1), D},
    {r_(R, 0, 0, 10), r_(G, 0, 0, 10), r_(B, 0, 0, 10), r_(R, 1, 0, 4), r_(R, 0, 10, 1), r_(G, 3, 4, 1),
     r_(G, 2, 0, 4), r_(G, 1, 0, 5), r_(G, 0, 10, 1), r_(G, 3, 0, 4), r_(B, 1, 0, 4), r_(B, 0, 10, 1),
     r_(B, 3, 1, 1), r_(B, 2, 0, 4), r_(R, 2, 0, 4), r_(B, 3, 0, 1), r_(B, 3, 2, 1), r_(R, 3, 0, 4),
     r_(G, 2, 4, 1), r_(B, 3, 3, 1), D},
    {r_(R, 0, 0, 10), r_(G, 0, 0, 10), r_(B, 0, 0, 10), r_(R, 1, 0, 4), r_(R, 0, 10, 1), r_(B, 2, 4, 1),
     r_(G, 2, 0, 4), r_(G, 1, 0, 4), r_(G, 0, 10, 1), r_(B, 3, 0, 1), r_(G, 3, 0, 4), r_(B, 1, 0, 5),
     r_(B, 0, 10, 1), r_(B, 2, 0, 4), r_(R, 2, 0, 4), r_(B, 3, 1, 1), r_(B, 3, 2, 1), r_(R, 3, 0, 4),
     r_(B, 3, 4, 1), r_(B, 3, 3, 1), D},
    {r_(R, 0, 0, 9), r_(B, 2, 4, 1), r_(G, 0, 0, 9), r_(G, 2, 4, 1), r_(B, 0, 0, 9), r_(B, 3, 4, 1),
     r_(R, 1, 0, 5), r_(G, 3, 4, 1), r_(G, 2, 0, 4), r_(G, 1, 0, 5), r_(B, 3, 0, 1), r_(G, 3, 0, 4),
     r_(B, 1, 0, 5), r_(B, 3, 1, 1), r_(B, 2, 0, 4), r_(R, 2, 0, 5), r_(B, 3, 2, 1), r_(R, 3, 0, 5),
     r_(B, 3, 3, 1), D},
    {r_(R, 0, 0, 8), r_(G, 3, 4, 1), r_(B, 2, 4, 1), r_(G, 0, 0, 8), r_(B, 3, 2, 1), r_(G, 2, 4, 1),
     r_(B, 0, 0, 8), r_(B, 3, 3, 1), r_(B, 3, 4, 1), r_(R, 1, 0, 6), r_(G, 2, 0, 4), r_(G, 1, 0, 5),
     r_(B, 3, 0, 1), r_(G, 3, 0, 4), r_(B, 1, 0, 5), r_(B, 3, 1, 1), r_(B, 2, 0, 4), r_(R, 2, 0, 6),
     r_(R, 3, 0, 6), D},
    {r_(R, 0, 0, 8), r_(B, 3, 0, 1), r_(B, 2, 4, 1), r_(G, 0, 0, 8), r_(G, 2, 5, 1), r_(G, 2, 4, 1),
     r_(B, 0, 0, 8), r_(G, 3, 5, 1), r_(B, 3, 4, 1), r_(R, 1, 0, 5), r_(G, 3, 4, 1), r_(G, 2, 0, 4),
     r_(G, 1, 0, 6), r_(G, 3, 0, 4), r_(B, 1, 0, 5), r_(B, 3, 1, 1), r_(B, 2, 0, 4), r_(R, 2, 0, 5),
     r_(B, 3, 2, 1), r_(R, 3, 0, 5), r_(B, 3, 3, 1), D},
    {r_(R, 0, 0, 8), r_(B, 3, 1, 1), r_(B, 2, 4, 1), r_(G, 0, 0, 8), r_(B, 2, 5, 1), r_(G, 2, 4, 1),
     r_(B, 0, 0, 8), r_(B, 3, 5, 1), r_(B, 3, 4, 1), r_(R, 1, 0, 5), r_(G, 3, 4, 1), r_(G, 2, 0, 4),
     r_(G, 1, 0, 5), r_(B, 3, 0, 1), r_(G, 3, 0, 4), r_(B, 1, 0, 6), r_(B, 2, 0, 4), r_(R, 2, 0, 5),
     r_(B, 3, 2, 1), r_(R, 3, 0, 5), r_(B, 3, 3, 1), D},
    {r_(R, 0, 0, 6), r_(G, 3, 4, 1), r_(B, 3, 0, 1), r_(B, 3, 1, 1), r_(B, 2, 4, 1), r_(G, 0, 0, 6),
     r_(G, 2, 5, 1), r_(B, 2, 5, 1), r_(B, 3, 2, 1), r_(G, 2, 4, 1), r_(B, 0, 0, 6), r_(G, 3, 5, 1),
     r_(B, 3, 3, 1), r_(B, 3, 5, 1), r_(B, 3, 4, 1), r_(R, 1, 0, 6), r_(G, 2, 0, 4), r_(G, 1, 0, 6),
     r_(G, 3, 0, 4), r_(B, 1, 0, 6), r_(B, 2, 0, 4), r_(R, 2, 0, 6), r_(R, 3, 0, 6), D},
    {r_(R, 0, 0, 10), r_(G, 0, 0, 10), r_(B, 0, 0, 10), r_(R, 1, 0, 10), r_(G, 1, 0, 10), r_(B, 1, 0, 10)},
    {r_(R, 0, 0, 10), r_(G, 0, 0, 10), r_(B, 0, 0, 10), r_(R, 1, 0, 9), r_(R, 0, 10, 1), r_(G, 1, 0, 9),
     r_(G, 0, 10, 1), r_(B, 1, 0, 9), r_(B, 0, 10, 1)},
    {r_(R, 0, 0, 10), r_(G, 0, 0, 10), r_(B, 0, 0, 10), r_(R, 1, 0, 8), r_(R, 0, 10, 2), r_(G, 1, 0, 8),
     r_(G, 0, 10, 2), r_(B, 1, 0, 8), r_(B, 0, 10, 2)},
    {r_(R, 0, 0, 10), r_(G, 0, 0, 10), r_(B, 0, 0, 10), r_(R, 1, 0, 4), r_(R, 0, 10, 6), r_(G, 1, 0, 4),
     r_(G, 0, 10, 6), r_(B, 1, 0, 4), r_(B, 0, 10, 6)},
};

uint8_t bc6_index_bits(uint8_t mode) { return mode >= 1 && mode <= 10 ? 3 : (mode >= 11 && mode <= 14 ? 4 : 0); }

bool decode_bc6(const uint8_t* records, size_t stride, size_t blocks, uint8_t* dst, const Tables& t,
                std::string* error) {
  using Entry = std::pair<Bc6Ep, Bc6Ix>;
  std::vector<Entry> history(kHistory);
  Entry zero;
  zero.second.mode = 11;
  const auto z = [](uint16_t v) { return static_cast<uint16_t>((v >> 1) ^ static_cast<uint16_t>(-(v & 1))); };
  const auto wide = [](uint8_t a, uint8_t b) {
    uint16_t r = 0;
    for (int k = 0; k < 8; ++k) r |= static_cast<uint16_t>(((a >> k) & 1) << (2 * k) | ((b >> k) & 1) << (2 * k + 1));
    return r;
  };
  for (size_t i = 0; i < blocks; ++i) {
    const uint8_t* s = records + i * stride;
    const auto [ep_r, ix_r] = references(s, true);
    const uint8_t mode = static_cast<uint8_t>(s[30] + 1);
    if (mode < 1 || mode > 14) {
      set_error(error, "BC6H mode out of range");
      return false;
    }
    const bool two = mode < 11;
    uint32_t shift[4];
    for (int c = 0; c < 4; ++c) shift[c] = 16 - kBc6Bits[mode][c];
    const uint16_t e0[3] = {z(wide(s[4], s[5])), z(wide(s[6], s[7])), z(wide(s[8], s[9]))};
    const uint16_t e1[3] = {z(wide(s[10], s[11])), z(wide(s[12], s[13])), z(wide(s[14], s[15]))};
    uint16_t e2[3], e3[3];
    if (two) {
      e2[0] = z(s[16]), e2[1] = z(s[18]), e2[2] = z(s[20]);
      e3[0] = z(s[17]), e3[1] = z(s[19]), e3[2] = z(s[21]);
    } else {
      std::memcpy(e2, e0, sizeof e2);
      std::memcpy(e3, e1, sizeof e3);
    }
    const Bc6Ep& r = pick(i, ep_r, history, t.bc6, zero).first;
    Bc6Ep ep;
    const auto mask = [](uint32_t sh) { return static_cast<uint16_t>(0xffffu << sh); };
    for (int c = 0; c < 3; ++c)
      ep.e[0][c] = static_cast<uint16_t>((r.e[0][c] + static_cast<uint16_t>(e0[c] << shift[0])) & mask(shift[0]));
    const uint16_t* res[3] = {e1, e2, e3};
    for (int k = 0; k < (two ? 3 : 1); ++k)
      for (int c = 0; c < 3; ++c)
        ep.e[k + 1][c] = static_cast<uint16_t>((r.e[k + 1][c] + static_cast<uint16_t>(res[k][c] << shift[1 + c])) &
                                               mask(shift[1 + c]));
    if (!two) {
      for (int c = 0; c < 3; ++c) ep.e[2][c] = static_cast<uint16_t>((ep.e[0][c] >> shift[0]) << shift[1]);
      std::memcpy(ep.e[3], ep.e[1], sizeof ep.e[3]);
    }
    const Bc6Ix& rx = pick(i, ix_r, history, t.bc6, zero).second;
    const uint8_t bits = bc6_index_bits(mode);
    Bc6Ix ix;
    ix.mode = mode;
    for (int k = 0; k < 8; ++k) {
      const auto pair = nibbles(s[22 + k], k < 6);
      for (int h = 0; h < 2; ++h) {
        const int p = 2 * k + h;
        ix.ix[p] = add_index(pair[h], bits, rx.ix[p], bc6_index_bits(rx.mode));
      }
    }
    history[i % kHistory] = {ep, ix};
    const auto field = [&](int k, int c) -> uint64_t {
      const uint32_t sh = k == 0 ? shift[0] : shift[1 + c];
      return static_cast<uint16_t>(ep.e[k][c] ^ 0x8000) >> sh;
    };
    Bits w;
    w.put(kBc6Code[mode].first, kBc6Code[mode].second);
    const uint8_t part = s[31] & 31;
    for (const Run& run : kBc6Layout[mode]) {
      if (run.ch == 3) w.put(part, 5);
      else w.put(field(run.ep, run.ch) >> run.first, run.len);
    }
    const uint8_t anchor = two ? kAnchor2[part] : 0;
    for (int p = 0; p < 16; ++p) {
      const bool is_short = p == 0 || p == anchor;
      const uint16_t v = static_cast<uint16_t>(static_cast<uint16_t>(ix.ix[p]) + (1u << (bits - 1)));
      w.put(v, bits - (is_short ? 1u : 0u));
    }
    w.store(dst + i * 16);
  }
  return true;
}

}  // namespace

size_t tables_size() { return kTablesSize; }

size_t block_bytes(int bc) {
  switch (bc) {
    case 1: case 4: return 8;
    case 3: case 5: case 6: case 7: return 16;
    default: return 0;
  }
}

std::shared_ptr<const Tables> parse_tables(const uint8_t* bytes, size_t size, std::string* error) {
  if (size != kTablesSize) {
    set_error(error, "table file has the wrong size");
    return nullptr;
  }
  auto t = std::make_shared<Tables>();
  Reader r{bytes};
  for (int m = 0; m < kModels; ++m) {
    for (int b = 0; b < kBuckets; ++b) t->freq[m][b] = r.u16();
    // Model 16 g + shape has g + 2 buckets; bucket b > 0 holds 2^(b-1) symbols.
    const int used = m / 16 + 2;
    uint32_t at = 0;
    for (int b = 0; b < used; ++b) {
      if (t->freq[m][b] == 0) {
        set_error(error, "a model has an empty bucket");
        return nullptr;
      }
      t->start[m][b] = at;
      t->recip[m][b] = ((uint64_t{1} << 32) + t->freq[m][b] - 1) / t->freq[m][b];
      at += t->freq[m][b] << (b > 0 ? b - 1 : 0);
    }
    if (at != (1u << 16)) {
      set_error(error, "a model does not tile 65536");
      return nullptr;
    }
    for (int b = used; b <= kBuckets; ++b) t->start[m][b] = 1u << 16;
    for (int window = 0; window < 256; ++window) {
      const uint32_t first = static_cast<uint32_t>(window) << 8;
      int n = 0;
      for (int b = 1; b <= kBuckets; ++b) n += t->start[m][b] <= first;
      t->bucket[m][window] = static_cast<uint8_t>(n);
    }
  }
  r.bytes(t->rank1);
  r.bytes(t->rank3a);
  r.bytes(t->rank3c);
  r.bytes(t->rank4);
  r.bytes(t->rank5);
  for (auto& c : t->ctrl7) c = r.u16();
  const auto plain = [&](int ep, int ix) {
    std::vector<Plain> v(kDictionary);
    for (auto& p : v) {
      for (int k = 0; k < ep; ++k) p.ep[k] = r.u8();
      for (int k = 0; k < ix; ++k) p.ix[k] = r.u8();
    }
    return v;
  };
  t->bc1 = plain(6, 16);
  t->bc3 = plain(8, 32);
  t->bc4 = plain(2, 16);
  t->bc5 = plain(4, 32);
  t->bc6.resize(kDictionary);
  for (auto& [ep, ix] : t->bc6) {
    r.u8();  // the endpoint entry's mode byte plays no part in decoding
    for (auto& row : ep.e)
      for (auto& v : row) v = r.u16();
    ix.mode = r.u8();
    for (auto& v : ix.ix) v = static_cast<int16_t>(r.u16());
  }
  t->bc7.resize(kDictionary);
  for (auto& [ep, ix] : t->bc7) {
    ep.ctrl = r.u16();
    for (auto& row : ep.rows)
      for (auto& v : row) v = r.u16();
    ix.bits[0] = r.u8();
    ix.bits[1] = r.u8();
    r.u16();  // unused: the widths again
    int16_t* flat = &ix.ix[0][0];
    for (int k = 0; k < 31; ++k) flat[k] = static_cast<int16_t>(r.u16());
  }
  return t;
}

std::shared_ptr<const Tables> default_tables(std::string* error) {
  static std::mutex lock;
  static bool tried = false;
  static std::shared_ptr<const Tables> tables;
  static std::string why;
  std::lock_guard guard(lock);
  if (!tried) {
    tried = true;
    std::string path;
    if (const char* p = std::getenv("XBEM_BCPACK_TABLES"); p && *p) {
      path = p;
    } else {
      const char* home = std::getenv("HOME");
      path = std::string(home ? home : ".") + "/.local/share/xbem/bcpack-tables.bin";
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
      why = "no BCPack tables at " + path + " (XBEM_BCPACK_TABLES)";
    } else {
      const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
      tables = parse_tables(bytes.data(), bytes.size(), &why);
      if (!tables) why += " (" + path + ")";
    }
  }
  if (!tables && error) *error = why;
  return tables;
}

bool decode(int bc, const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_size, const Tables& t,
            std::string* error) {
  const size_t block = block_bytes(bc);
  if (!block) {
    set_error(error, "unsupported BC format");
    return false;
  }
  if (dst_size == 0 || dst_size % block) {
    set_error(error, "destination is not a whole number of blocks");
    return false;
  }
  const size_t blocks = dst_size / block;
  static const uint8_t w1[] = {7, 7, 4, 5, 4, 4, 5, 4, 7, 7, 7, 7};
  static const uint8_t w3[] = {3, 3, 7, 5, 5, 5, 5, 4, 5, 4, 7, 7};
  static const uint8_t w4[] = {7, 7, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5};
  static const uint8_t w5[] = {3, 3, 7, 7, 5, 5, 5, 5, 5, 5, 5, 5};
  static const uint8_t w6[] = {3, 3, 7, 7, 7, 4, 4, 4, 5, 5, 5, 7, 7, 7, 7, 4};
  static const uint8_t w7[] = {3, 3, 7, 7, 7, 7, 7, 6, 6, 4, 5, 7, 7, 7, 7, 4};
  const uint8_t* widths;
  size_t nwidths, per;
  switch (bc) {
    case 1: widths = w1, nwidths = 12, per = 1; break;
    case 3: widths = w3, nwidths = 12, per = 2; break;
    case 4: widths = w4, nwidths = 12, per = 1; break;
    case 5: widths = w5, nwidths = 12, per = 2; break;
    case 6: widths = w6, nwidths = 16, per = 2; break;
    default: widths = w7, nwidths = 16, per = 2; break;
  }
  const size_t stride = nwidths * per;
  std::vector<uint8_t> records(blocks * stride);
  if (!run_lanes(t, widths, nwidths, per, blocks, src, src_size, records.data(), error)) return false;
  static const Widths kW1 = make_widths({5, 6, 5, 5, 6, 5, 0, 0}, 0, 16, false);
  static const Widths kW3 = make_widths({5, 6, 5, 5, 6, 5, 8, 8}, 16, 16, true);
  static const Widths kW4 = make_widths({8, 8, 0, 0, 0, 0, 0, 0}, 16, 0, false);
  static const Widths kW5 = make_widths({8, 8, 8, 8, 0, 0, 0, 0}, 32, 0, true);
  switch (bc) {
    case 1:
      decode_plain(records.data(), stride, blocks, dst, block, t.bc1, kW1, t, bc1_residual,
                   [](const Plain& v, uint8_t* out) { bc1_color(v.ep, v.ix, out); });
      return true;
    case 3:
      decode_plain(records.data(), stride, blocks, dst, block, t.bc3, kW3, t, bc3_residual,
                   [](const Plain& v, uint8_t* out) {
                     bc4_alpha(v.ep[6], v.ep[7], v.ix, out);
                     bc1_color(v.ep, v.ix + 16, out + 8);
                   });
      return true;
    case 4:
      decode_plain(records.data(), stride, blocks, dst, block, t.bc4, kW4, t, bc4_residual,
                   [](const Plain& v, uint8_t* out) { bc4_alpha(v.ep[0], v.ep[1], v.ix, out); });
      return true;
    case 5:
      decode_plain(records.data(), stride, blocks, dst, block, t.bc5, kW5, t, bc5_residual,
                   [](const Plain& v, uint8_t* out) {
                     bc4_alpha(v.ep[0], v.ep[1], v.ix, out);
                     bc4_alpha(v.ep[2], v.ep[3], v.ix + 16, out + 8);
                   });
      return true;
    case 6: return decode_bc6(records.data(), stride, blocks, dst, t, error);
    default: return decode_bc7(records.data(), stride, blocks, dst, t, error);
  }
}

}  // namespace xbem::bcpack
