// Native `-cO` (nz_optimum2, method_p0==6) LZ/CM engine constant tables.
// See include/nz_optimum2_lz.h for the full RE provenance / architecture
// summary (work/reports/decomp_optimum/optimum_lz_core_ARCHITECTURE.md is the
// primary source doc; this port's own additional findings on top of that
// doc's "session 5" section are in nz_optimum2_lz.cpp's header comment).
//
// kOptimum2ColdStateRleLz0: raw LZ0 bitstream (-9 --raw) of the trivial RLE
// compression ((byte value, varint run-length) pairs) of the EXACT
// 0x1083000-byte "large" subengine object memory, dumped live via GDB at the
// very first instruction of FUN_080a5d90 (~755 bytes embedded instead of
// 130 KB base64).

#include "nz_optimum2_lz_tables.h"

#include <algorithm>
#include <cstring>

#include "lz0dec_min.h"
#include "nz_optimum2_cold_lz0.h"

namespace nzr {
namespace optimum2 {
namespace {

constexpr std::size_t kColdStateFullSize = 0x1083000u;

// DAT_081732c0 (256 x uint16, captured via GDB from the live process -- see
// nz_optimum2_lz.cpp's header comment for provenance).
const std::uint16_t kDat081732c0[256] = {
0, 0, 1, 1, 1, 1, 1, 1, 2, 2, 2, 2, 2, 2, 3, 3,
3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 6, 6, 7, 7, 8,
8, 9, 9, 10, 11, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 22,
23, 25, 26, 28, 30, 32, 34, 36, 39, 41, 44, 47, 50, 54, 57, 61,
64, 69, 73, 78, 84, 89, 95, 101, 108, 114, 122, 130, 139, 147, 157, 167,
178, 189, 201, 215, 228, 242, 257, 274, 291, 309, 328, 348, 370, 392, 416, 441,
467, 495, 524, 554, 586, 619, 654, 691, 730, 769, 811, 854, 899, 945, 994, 1044,
1095, 1148, 1203, 1259, 1317, 1376, 1436, 1497, 1559, 1623, 1687, 1752, 1818, 1884, 1951, 2018,
2082, 2148, 2215, 2281, 2347, 2412, 2476, 2539, 2602, 2663, 2723, 2782, 2840, 2896, 2950, 3003,
3054, 3104, 3153, 3199, 3244, 3287, 3328, 3368, 3406, 3443, 3478, 3511, 3543, 3573, 3603, 3630,
3656, 3681, 3705, 3727, 3748, 3768, 3787, 3805, 3822, 3839, 3854, 3868, 3881, 3895, 3907, 3918,
3929, 3939, 3948, 3957, 3966, 3973, 3981, 3988, 3994, 4001, 4006, 4012, 4017, 4022, 4027, 4031,
4034, 4038, 4042, 4045, 4048, 4051, 4054, 4056, 4059, 4061, 4063, 4065, 4067, 4069, 4071, 4072,
4074, 4075, 4076, 4077, 4078, 4080, 4080, 4081, 4082, 4083, 4084, 4085, 4085, 4086, 4086, 4087,
4087, 4088, 4088, 4089, 4089, 4090, 4090, 4090, 4090, 4091, 4091, 4091, 4092, 4092, 4092, 4092,
4092, 4092, 4093, 4093, 4093, 4093, 4093, 4093, 4094, 4094, 4094, 4094, 4094, 4094, 4095, 4095,
};

const std::vector<std::uint8_t>& Optimum2RleEncoded() {
  static const std::vector<std::uint8_t> kEnc = [] {
    std::vector<std::uint8_t> enc(KOPTIMUM2COLDSTATERLELZ0_UNCOMPRESSED_SIZE);
    const std::int64_t dec = lz0dec_min_ex(
        kOptimum2ColdStateRleLz0, KOPTIMUM2COLDSTATERLELZ0_COMPRESSED_SIZE,
        enc.data(), enc.size());
    if (dec != static_cast<std::int64_t>(enc.size())) {
      enc.clear();
    }
    return enc;
  }();
  return kEnc;
}

// Decode the trivial (byte value, varint run-length) RLE stream produced by
// this port's own capture script (see the header comment above) back into
// the full kColdStateFullSize-byte cold state.
std::vector<std::uint8_t> RleDecode(const std::vector<std::uint8_t>& enc,
                                     std::size_t expected_len) {
  std::vector<std::uint8_t> out;
  out.reserve(expected_len);
  std::size_t i = 0;
  const std::size_t n = enc.size();
  while (i < n) {
    std::uint8_t value = enc[i++];
    std::uint32_t run = 0;
    unsigned shift = 0;
    for (;;) {
      std::uint8_t b = enc[i++];
      run |= static_cast<std::uint32_t>(b & 0x7fu) << shift;
      shift += 7u;
      if ((b & 0x80u) == 0u) break;
    }
    out.insert(out.end(), run, value);
  }
  return out;
}

}  // namespace

const std::vector<std::uint8_t>& Optimum2ColdState() {
  static const std::vector<std::uint8_t> kState = [] {
    std::vector<std::uint8_t> full = RleDecode(Optimum2RleEncoded(), kColdStateFullSize);
    full.resize(kColdStateFullSize, 0);  // safety net; should already match exactly
    return full;
  }();
  return kState;
}

void Optimum2ColdStateInto(std::uint8_t* dst, std::size_t n) {
  const std::vector<std::uint8_t>& enc = Optimum2RleEncoded();
  std::size_t i = 0, at = 0;
  while (i < enc.size() && at < n) {
    const std::uint8_t value = enc[i++];
    std::uint32_t run = 0;
    unsigned shift = 0;
    for (;;) {
      const std::uint8_t b = enc[i++];
      run |= static_cast<std::uint32_t>(b & 0x7fu) << shift;
      shift += 7u;
      if ((b & 0x80u) == 0u) break;
    }
    const std::size_t m = std::min<std::size_t>(run, n - at);
    if (value != 0u) std::memset(dst + at, value, m);
    at += m;
  }
}

const std::uint16_t* Optimum2Dat081732c0() { return kDat081732c0; }

}  // namespace optimum2
}  // namespace nzr
