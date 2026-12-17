// Native `-co` (nz_optimum1, method_p0==5) LZ/CM engine constant tables.
// See include/nz_optimum_lz.h for the full RE provenance / architecture summary
// (work/reports/decomp_optimum/optimum_lz_core_ARCHITECTURE.md is the primary
// source doc). Two kinds of embedded data:
//
//  - kOptimumColdStateLz0: raw LZ0 bitstream (-9 --raw) of the EXACT
//    0x3f700-byte "compact" subengine object memory, dumped live via GDB at
//    the very first instruction of FUN_0809e600 and decoded once at runtime
//    via lz0dec_min_ex() (~683 bytes embedded instead of 346 KB base64).
//  - kDat08172380 / kDat081724d0: the two small `-co`-specific constant lookup
//    tables (NOT per-instance mutable state) the algorithm also reads; dumped once,
//    byte-exact, no closed form needed.

#include "nz_optimum_lz_tables.h"

#define LZ0DEC_IMPLEMENTATION
#include "lz0dec_min.h"
#include "nz_optimum_cold_lz0.h"

namespace nzr {
namespace optimum {
namespace {

// DAT_08172380 (256 bytes): -co-specific small lookup indexed by the running
// 8-bit literal/match decision history byte (local_81 in the decompile).
const std::uint8_t kDat08172380[256] = {
  16, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 9,
  8, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 11,
  10, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 9,
  8, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 13,
  12, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 9,
  8, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 11,
  10, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 9,
  8, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 15,
  14, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 9,
  8, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 11,
  10, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 9,
  8, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 13,
  12, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 9,
  8, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 11,
  10, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 9,
  8, 1, 2, 3, 4, 5, 6, 7, 0, 1, 2, 3, 4, 5, 6, 17,
};

// DAT_081724d0 (16 bytes): length-class -> distance-slot-context-bucket map.
const std::uint8_t kDat081724d0[16] = {
  0, 1, 2, 3, 4, 5, 6, 6, 7, 7, 7, 7, 7, 8, 8, 8
};

}  // namespace

const std::vector<std::uint8_t>& OptimumColdState() {
  static const std::vector<std::uint8_t> kState = [] {
    std::vector<std::uint8_t> out(KOPTIMUMCOLDSTATELZ0_UNCOMPRESSED_SIZE);
    const std::int64_t dec = lz0dec_min_ex(
        kOptimumColdStateLz0, KOPTIMUMCOLDSTATELZ0_COMPRESSED_SIZE,
        out.data(), out.size());
    if (dec != static_cast<std::int64_t>(out.size())) {
      out.clear();
    }
    return out;
  }();
  return kState;
}

const std::uint8_t* OptimumDat08172380() { return kDat08172380; }
const std::uint8_t* OptimumDat081724d0() { return kDat081724d0; }

}  // namespace optimum
}  // namespace nzr
