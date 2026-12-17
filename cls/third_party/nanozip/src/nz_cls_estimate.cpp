// nz_cls_estimate.cpp -- window selection, CM tuning and CLS memory estimates.
#include "nz_cls_internal.h"

#include "nz_lzhd_encoder.h"

#include <algorithm>

namespace nz_cls {

u32 floor_window(u64 w) {
    if (w > kMaxWindow) w = kMaxWindow;
    if (w < 0x10000u) w = 0x10000u;
    w &= ~static_cast<u64>(0xFFFFu);
    return static_cast<u32>(w);
}

// Window budget selection, following the original's per-codec reductions.
u32 pick_window(u8 mode, u32 mem, u32 chunk_len) {
    u64 budget = mem;
    u64 reduced = 0;
    switch (mode) {
        case kModeF:    reduced = budget; break;
        case kModeFBig: reduced = budget > (64ull << 20) ? budget - (64ull << 20) : 0; break;
        case kModeD:    reduced = budget - (budget >> 2) - (budget >> 4); break;
        case kModeDBig: reduced = budget - (budget >> 2) - (budget >> 3) - (budget >> 4) - (budget >> 5); break;
        case kModeO:
        case kModeOBig: reduced = budget > (16ull << 20) ? (budget - (16ull << 20)) >> 1 : 0; break;
        default:        reduced = budget; break;
    }
    u64 cap = std::min<u64>(chunk_len ? chunk_len : 1u, 0x80000000ull);
    u64 basis = std::min(reduced, cap);
    return floor_window(basis);
}

static unsigned bsr64(u64 v) {
    unsigned e = 0;
    while (v >>= 1) ++e;
    return e;
}

// The original -cc budget split (FUN_0804cec0): window first, then table widths.
CmTune pick_cm_tune(u32 mem, u32 chunk_len) {
    const u64 budget = mem;
    const u64 per = chunk_len ? chunk_len : 1u;
    u64 avail = budget > 0x1a00000ull ? budget - 0x1a00000ull : 0ull;
    if (avail < 0x500000ull) avail = 0x500000ull;
    u64 w = avail >> 2;
    const bool input_bound = (w > per);
    if (input_bound) w = per >= 0x100000ull ? per : 0x100000ull;
    if (w > 0x80000000ull) w = 0x80000000ull;
    if (avail < w) w = avail;
    const u64 rem = avail - w;
    unsigned a = bsr64(rem);
    if (a < 20u) a = 20u;
    if (a > 30u) a = 30u;
    u64 sa = u64{1} << a;
    if (sa > rem) sa = rem;
    const u64 rem2 = rem - sa;
    unsigned b = bsr64(rem2 >> 2);
    if (b < 18u) b = 18u;
    if (b > 26u) b = 26u;
    const u64 sb = u64{4} << b;
    const u64 chosen = input_bound ? w : (avail - sa - sb);
    CmTune t;
    t.a_bits = static_cast<u8>(a);
    t.b_bits = static_cast<u8>(b);
    t.window = floor_window(chosen);
    return t;
}

std::uint64_t estimate_compress_memory(u8 mode, u32 mem, u32 chunk_len) {
    const u64 c = chunk_len;
    const u32 window = mode == kModeC ? pick_cm_tune(mem, chunk_len).window
                                      : pick_window(mode, mem, chunk_len);
    const u64 w = window;
    u64 block = std::max<u64>(w, 1ull << 20);
    if (block > (32ull << 20)) block = 32ull << 20;
    if (block > c) block = c;
    switch (mode) {
        case kModeF:
            // lzpf encoder: window + 2 MiB hash A/state + input, body and
            // final output buffers.
            return w + (4ull << 20) + 3u * c;
        case kModeFBig:
            // lzpf variant B: 64 MiB hash + state + buffers.
            return w + (68ull << 20) + 3u * c;
        case kModeD:
            // lzhd encoder: window + match-finder table + state + buffers.
            return w + nzr::lzhd_enc::FinderTableBytes(window) + (8ull << 20) + 3u * c;
        case kModeDBig:
            // lzhds: Hds object (ring + finder + models) + lzhd window and
            // finder + buffers.
            return w + nzr::lzhd_enc::FinderTableBytes(window) +
                   nzr::lzhd_enc::HdsMemoryBytes(window, 1u) + (8ull << 20) + 3u * c;
        case kModeO:
            // optimum1: engine + paired BWT/text/param scratch + buffers.
            return w + (2ull << 20) + 5u * block + (8ull << 20) + 3u * c;
        case kModeOBig:
            // optimum2: 17 MiB engine + scratch + buffers.
            return w + (20ull << 20) + 5u * block + (8ull << 20) + 3u * c;
        case kModeC: {
            const CmTune t = pick_cm_tune(mem, chunk_len);
            const u64 tables = (u64{1} << t.a_bits) + (u64{4} << t.b_bits);
            return tables + (24ull << 20) + t.window + (4ull << 20) + 3u * c;
        }
        default:
            return mem;
    }
}

std::uint64_t estimate_decompress_memory(u8 mode, u32 mem, u32 chunk_len) {
    const u64 c = chunk_len;
    const u32 window = mode == kModeC ? pick_cm_tune(mem, chunk_len).window
                                      : pick_window(mode, mem, chunk_len);
    const u64 w = window;
    u64 block = std::max<u64>(w, 1ull << 20);
    if (block > (32ull << 20)) block = 32ull << 20;
    if (block > c) block = c;
    switch (mode) {
        case kModeF:
            // window + 32 KiB hash A + block scratch + payload/padded/out.
            return w + (2ull << 20) + 3u * c;
        case kModeFBig:
            // lzpf variant B decoder: 64 MiB hash + window + buffers.
            return w + (66ull << 20) + 3u * c;
        case kModeD:
        case kModeDBig:
            // lzhd/lzhds decoder: ring window + stream scratch + buffers.
            return w + (8ull << 20) + 3u * c;
        case kModeO:
            // optimum1 decoder: engine + window + BWT table/scratch
            // (<= 5 block sizes) + payload/padded/output buffers.
            return w + (2ull << 20) + 5u * block + (4ull << 20) + 3u * c;
        case kModeOBig:
            // optimum2 decoder: 17 MiB engine + same scratch + buffers.
            return w + (20ull << 20) + 5u * block + (4ull << 20) + 3u * c;
        case kModeC: {
            const CmTune t = pick_cm_tune(mem, chunk_len);
            const u64 tables = (u64{1} << t.a_bits) + (u64{4} << t.b_bits);
            return tables + (24ull << 20) + t.window + (8ull << 20) + 3u * c;
        }
        default:
            return mem;
    }
}

}  // namespace nz_cls
