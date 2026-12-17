// nz_cls_co_encode.cpp -- optimum1/optimum2 (-co / -cO) encoder backend.
#include "nz_cls_co_encode_pipeline.h"

#include "nz_bwt.h"
#include "nz_optimum2_lz.h"
#include "nz_optimum_lz.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace nz_cls {

static bool optimum_block_is_lz(const u8* data, u32 n) {
    const u32 sample = (n >> 3) < 0x80000u ? (n >> 3) : 0x80000u;
    if (sample == 0u) return false;
    std::vector<u8> lzpay;
    {
        nzr::optimum::NzOptimumLzDecoder sampler(0x100000u);
        if (!sampler.EncodeBlockParsed(data, sample, lzpay, nullptr)) lzpay.clear();
    }
    u32 lz = static_cast<u32>(lzpay.size());
    if (lz == 0u) lz = sample;
    std::vector<u8> bwt(sample + 4u), bpay;
    NzBwtTransform(data, sample, bwt.data());
    const u32 b = NzBwtEncodeInput(bwt.data(), sample, 0x600487u, bpay, 1u);
    if (b == 0u) return lz < sample;
    return lz < b;
}

template <class Engine>
struct OptimumBackend {
    Engine& co;
    u32 block_size;

    OptimumBackend(Engine& c, u32 bs) : co(c), block_size(bs) {}

    bool encode(const u8* src, u32 blk_n, const u8* lz_in0, u32 m0,
                const CoBlockTail& tail, CoPipeline& pipe) {
        (void)blk_n;
        const u8* lz_in = lz_in0;
        u32 m = m0;
        std::vector<u8> payload;
        const bool lz_kind = tail.exe_on ? true : optimum_block_is_lz(lz_in, m);
        std::vector<u8> rec;
        if (lz_kind) {
            if (!co.EncodeBlockParsed(lz_in, m, payload, nullptr)) return false;
            if (payload.empty() || payload.size() >= m) {
                co.ResetModel();
                begin_co_record(rec, lz_in, m, 1u, 0u, 0u);
            } else {
                begin_co_record(rec, payload.data(), payload.size(), 1u, 1u, m);
            }
            append_co_tail(rec, tail);
        } else {
            std::vector<u8> p14buf, p14side, p15buf, p15side;
            bool p14_on = false, p15_on = false;
            const u8* const blk = lz_in;
            const u32 blk_len = m;
            if (!tail.tt_on) {
                std::vector<u16> stats;
                NzBwtParam14Stats(blk, blk_len, &stats);
                if (!co.WindowResetPending() && co.LongRangeTable() != nullptr) {
                    std::vector<u8> padded(static_cast<std::size_t>(blk_len) + 0x200u, 0u);
                    std::memcpy(padded.data(), blk, blk_len);
                    if (blk == src) std::memcpy(padded.data() + blk_len, src + blk_len, 0x200u);
                    const u32 r15 = NzBwtParam15Encode(padded.data(), blk_len, stats,
                                                       co.LongRangeTable(), co.LongRangeMask(),
                                                       co.WindowBase(), co.WindowCapacity(),
                                                       co.WindowFill(), co.WindowScrolled(),
                                                       &p15buf, &p15side, 0x1000u);
                    if (r15 != 0u) {
                        p15_on = true;
                        lz_in = p15buf.data();
                        m = r15;
                    }
                }
                co.FeedWindow(blk, blk_len);
                std::vector<u8> p14in;
                const u8* p14src = lz_in;
                if (lz_in != src) {
                    p14in.assign(static_cast<std::size_t>(m) + 0x10u, 0u);
                    std::memcpy(p14in.data(), lz_in, m);
                    p14src = p14in.data();
                }
                const u32 r14 = NzBwtParam14Encode(p14src, m, stats, &p14buf, &p14side, 0x80000u);
                if (r14 != 0u) {
                    p14_on = true;
                    lz_in = p14buf.data();
                    m = r14;
                }
            } else {
                co.FeedWindow(blk, blk_len);
            }
            std::vector<u8> bwt(static_cast<std::size_t>(m) + 4u);
            const u32 primary = NzBwtTransform(lz_in, m, bwt.data(), nullptr, 1u);
            nzr::opt_enc::CoNoteBwtWrap(pipe.feeder.front, lz_in, m);
            const u32 cap = block_size * 5u + 0x100487u;
            const u32 psz = NzBwtEncodeInput(bwt.data(), m, cap, payload, 1u, nullptr);
            if (psz == 0u) {
                begin_co_record(rec, bwt.data(), m, 0u, 0u, 0u);
                put32(rec, primary);
            } else {
                begin_co_record(rec, payload.data(), psz, 0u, 1u, m);
                rec.push_back(0u);  // param7
                put32(rec, primary);
            }
            rec.push_back(p14_on ? 1u : 0u);
            if (p14_on) {
                put32(rec, static_cast<u32>(p14side.size()));
                rec.insert(rec.end(), p14side.begin(), p14side.end());
            }
            rec.push_back(p15_on ? 1u : 0u);
            if (p15_on) {
                put32(rec, static_cast<u32>(p15side.size()));
                rec.insert(rec.end(), p15side.begin(), p15side.end());
            }
            append_co_tail(rec, tail);
        }
        pipe.body.insert(pipe.body.end(), rec.begin(), rec.end());
        return true;
    }
};

template <class Engine>
static bool encode_optimum_impl(bool is_opt2_mode, const u8* in, u32 n, u32 window,
                                u32 block_size, u32 mem, std::vector<u8>& out) {
    Engine co(window);
    co.SetBlockSize(block_size);
    co.EnableParser();
    CoPipeline pipe;
    OptimumBackend<Engine> backend(co, block_size);
    CoBlockConfig cfg;
    cfg.family = is_opt2_mode ? CoFamily::Opt2 : CoFamily::Opt1;
    if (!run_co_blocks(cfg, pipe, backend, in, n, block_size)) return false;
    write_codec_header(out, is_opt2_mode ? kModeOBig : kModeO, 0, 0, window, mem);
    out.insert(out.end(), pipe.body.begin(), pipe.body.end());
    return true;
}

bool encode_optimum_chunk(bool is_opt2_mode, const u8* in, u32 n, u32 window,
                          u32 block_size, u32 mem, std::vector<u8>& out) {
    if (is_opt2_mode)
        return encode_optimum_impl<nzr::optimum2::NzOptimum2LzDecoder>(
            true, in, n, window, block_size, mem, out);
    return encode_optimum_impl<nzr::optimum::NzOptimumLzDecoder>(
        false, in, n, window, block_size, mem, out);
}

}  // namespace nz_cls
