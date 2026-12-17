// nz_cls_filters.cpp -- shared post-filter chain and optimum/CM record tails.
#include "nz_cls_internal.h"

#include "nz_audio.h"
#include "nz_bwt.h"
#include "nz_cd_tokens.h"
#include "nz_exefilter.h"
#include "nz_optimum_param1.h"
#include "nz_optimum_seg.h"
#include "nz_optimum_text.h"
#include "nz_postfilter.h"
#include "nz_text_transform.h"
#include "nz_texttransform_num.h"
#include "nz_zeroed.h"

#include <algorithm>
#include <cstring>

namespace nz_cls {

// Shared post-filter chain (optimum family and CM): param2 -> param1 -> text
// transforms -> dece. Mirrors DecodeOptimumBlockSequence / DecodeLegacyCmChunk.
bool apply_post_filters(std::vector<u8>& work, u32& cur_size,
                        std::size_t produced_before, u32 expected_total,
                        bool p2_flag, const std::vector<u8>& p2data,
                        bool p1_flag, const std::vector<u8>& p1data,
                        bool tt_enabled, u8 tt_flags,
                        const std::vector<u8>& tt2, const std::vector<u8>& tt16,
                        bool dece_flag, const std::vector<u8>& decedata,
                        bool optimum_contract, NzExeFilter& exe) {
    if (produced_before > expected_total) return false;
    const u32 remaining = expected_total - static_cast<u32>(produced_before);
    if (cur_size > remaining) return false;

    if (p2_flag) {
        if (cur_size == 0u || remaining == 0u) return false;
        u32 cap = expand_start(cur_size, remaining);
        std::vector<u8> exp;
        bool ok = false;
        u32 esz = 0;
        for (;;) {
            exp.assign(cap, 0);
            esz = cap;
            ok = NzBwtRleDecodeU32(p2data.data(), static_cast<u32>(p2data.size()),
                                   work.data(), cur_size, exp.data(), &esz) && esz != 0u;
            if (ok) {
                if (esz > remaining) return false;
                exp.resize(esz);
                work.swap(exp);
                cur_size = esz;
                break;
            }
            if (cap == remaining) return false;
            cap = expand_grow(cap, remaining);
        }
        (void)ok;
    }

    if (p1_flag) {
        std::vector<u8> t(cur_size);
        if (!NzAddBytesFilter(p1data.data(), static_cast<u32>(p1data.size()),
                              work.data(), cur_size, t.data()))
            return false;
        work.swap(t);
    }

    auto expand_stage = [&](u32 slack, auto&& call) -> bool {
        u64 want = static_cast<u64>(cur_size) * 2u + 0x10000u;
        if (want > remaining) want = remaining;
        u32 cap = static_cast<u32>(want);
        if (cap == 0u) return false;
        std::vector<u8> buf(static_cast<std::size_t>(cap) + slack, 0u);
        u32 n = call(buf.data(), cap);
        if (n == 0u && cap < remaining) {
            cap = remaining;
            buf.assign(static_cast<std::size_t>(cap) + slack, 0u);
            n = call(buf.data(), cap);
        }
        if (n == 0u || n > remaining) return false;
        buf.resize(n);
        work.swap(buf);
        cur_size = n;
        return true;
    };

    if (tt_enabled) {
        if (tt_flags & ~(0x10u | 0x08u | 0x04u | 0x02u | 0x20u | 0x40u | 0x01u)) return false;
        if (tt_flags & 0x10u) {
            // The optimum decoder passes a +64 KiB cap/slack to the number
            // transform; the CM decoder passes the exact cap with no slack.
            const u32 num_slack = optimum_contract ? (1u << 16) : 0u;
            if (!expand_stage(num_slack, [&](u8* o, u32 cap) -> u32 {
                    return NzTextTransformNumber(tt16.data(), static_cast<u32>(tt16.size()),
                                                 work.data(), cur_size, o, cap + num_slack);
                }))
                return false;
        }
        if (tt_flags & 0x08u) {
            if (optimum_contract) {
                static const u8 kReorderAscii[256] = {
                    0,1,2,3,4,5,6,7,8,9,34,11,12,13,14,15, 16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,
                    39,38,10,35,36,37,32,44,40,41,42,43,46,58,47,45, 48,49,50,51,52,53,54,55,56,57,33,59,60,61,62,63,
                    64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79, 80,81,82,83,84,85,86,87,88,89,90,91,92,93,94,95,
                    96,115,107,122,110,109,112,118,100,120,99,106,108,114,103,104, 102,116,98,119,105,121,113,101,97,117,111,123,124,125,126,127,
                    128,129,130,131,132,133,134,135,136,137,138,139,140,141,142,143, 144,145,146,147,148,149,150,151,152,153,154,155,156,157,158,159,
                    160,161,162,163,164,165,166,167,168,169,170,171,172,173,174,175, 176,177,178,179,180,181,182,183,184,185,186,187,188,189,190,191,
                    192,193,194,195,196,197,198,199,200,201,202,203,204,205,206,207, 208,209,210,211,212,213,214,215,216,217,218,219,220,221,222,223,
                    224,225,226,227,228,229,230,231,232,233,234,235,236,237,238,239, 240,241,242,243,244,245,246,247,248,249,250,251,252,253,254,255
                };
                for (u32 i = 0; i < cur_size; ++i) work[i] = kReorderAscii[work[i]];
            }
            if (!expand_stage(16u, [&](u8* o, u32 cap) -> u32 {
                    return NzTextTransformDict(work.data(), cur_size, o, cap + 16u);
                }))
                return false;
        }
        if (tt_flags & 0x04u) {
            if (!expand_stage(0u, [&](u8* o, u32 cap) -> u32 {
                    return NzTextTransformHtml(work.data(), cur_size, o, cap);
                }))
                return false;
        }
        if (tt_flags & 0x02u) {
            if (cur_size > remaining) return false;
            std::vector<u8> t(cur_size);
            const u32 n = NzTextTransformInsertLf(tt2.data(), static_cast<u32>(tt2.size()),
                                                  work.data(), cur_size, t.data(), cur_size);
            if (n == 0u || n > remaining) return false;
            t.resize(n);
            work.swap(t);
            cur_size = n;
        }
        if (tt_flags & 0x20u) {
            if (!expand_stage(0u, [&](u8* o, u32 cap) -> u32 {
                    return NzTextTransformRle(work.data(), cur_size, o, cap);
                }))
                return false;
        }
        if (tt_flags & 0x40u) {
            if (!expand_stage(0u, [&](u8* o, u32 cap) -> u32 {
                    return NzTextTransform6(work.data(), cur_size, o, cap);
                }))
                return false;
        }
        if (tt_flags & 0x01u) {
            if (!expand_stage(1u, [&](u8* o, u32 cap) -> u32 {
                    return NzTextTransformCrToCrLf(work.data(), cur_size, o, cap);
                }))
                return false;
        }
    }

    if (dece_flag) {
        const u64 bound = NzExeFilter::DecodedSizeBound(decedata.data(),
                                                        static_cast<u32>(decedata.size()),
                                                        cur_size);
        const u64 cap64 = bound >= remaining ? remaining : bound;
        if (cap64 == 0u) return false;
        const u32 cap = static_cast<u32>(cap64);
        std::vector<u8> t(cap);
        u32 n = 0;
        if (!exe.Decode(decedata.data(), static_cast<u32>(decedata.size()),
                        work.data(), cur_size, t.data(), cap, &n))
            return false;
        if (n == 0u || n > remaining) return false;
        t.resize(n);
        work.swap(t);
        cur_size = n;
    } else {
        exe.Reset();
    }
    return true;
}

static bool read_varint_vec(const u8* in, std::size_t in_size, std::size_t& pos,
                            std::vector<u8>& dst) {
    u32 n = 0;
    unsigned sh = 0;
    u8 c = 0;
    do {
        if (pos >= in_size || sh >= 32u) return false;
        c = in[pos++];
        n |= static_cast<u32>(c & 0x7fu) << sh;
        sh += 7u;
    } while (c & 0x80u);
    if (n > in_size - pos) return false;
    dst.assign(in + pos, in + pos + n);
    pos += n;
    return true;
}

bool read_co_post(const u8* in, std::size_t in_size, std::size_t& pos,
                  CoPostData& pf) {
    if (pos >= in_size) return false;
    pf.p2_flag = in[pos++] != 0u;
    if (pf.p2_flag && !read_vec32(in, in_size, pos, pf.p2data)) return false;
    if (pos >= in_size) return false;
    pf.p1_flag = in[pos++] != 0u;
    if (pf.p1_flag && !read_vec32(in, in_size, pos, pf.p1data)) return false;
    if (pos >= in_size) return false;
    ++pos;  // param16
    if (pos >= in_size) return false;
    pf.tt_enabled = in[pos++] != 0u;
    if (pf.tt_enabled) {
        if (pos >= in_size) return false;
        pf.tt_flags = in[pos++];
        if ((pf.tt_flags & 2u) && !read_varint_vec(in, in_size, pos, pf.tt2)) return false;
        if ((pf.tt_flags & 16u) && !read_varint_vec(in, in_size, pos, pf.tt16)) return false;
    }
    if (pos >= in_size) return false;
    pf.dece_flag = in[pos++] != 0u;
    if (pf.dece_flag && !read_vec32(in, in_size, pos, pf.decedata)) return false;
    return true;
}

}  // namespace nz_cls
