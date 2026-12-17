// nz_cls_co_encode_pipeline.h -- shared optimum/CM block encoding pipeline.
//
// Private to the two CO encoder translation units: nz_cls_co_encode.cpp
// (optimum1/optimum2 backend) and nz_cls_co_cm_encode.cpp (CM backend).
#pragma once
#include "nz_cls_internal.h"

#include "nz_audio.h"
#include "nz_exefilter.h"
#include "nz_lzpf_encoder.h"
#include "nz_optimum_param1.h"
#include "nz_optimum_seg.h"
#include "nz_optimum_text.h"
#include "nz_postfilter.h"
#include "nz_texttransform_num.h"

#include <cstring>
#include <utility>
#include <vector>

namespace nz_cls {

struct CoAudioState {
    nzr::audio::NzAudioEncoder enc;
    nzr::lzpf_enc::ImageEncModel img;
    bool img_ready = false;
    u64 pos = 0, end = 0;
    bool ready = false;
};

struct CoBlockTail {
    bool p2_on = false;
    std::vector<u8> p2side;
    bool p1_on = false;
    std::vector<u8> p1side;
    bool tt_on = false;
    u8 applied = 0;
    std::vector<u8> tt2, tt16;
    bool exe_on = false;
    std::vector<u8> exe_side;
};

inline void begin_co_record(std::vector<u8>& rec, const u8* payload,
                            std::size_t payload_size, u8 decr, u8 param6,
                            u32 out_size) {
    put32(rec, static_cast<u32>(payload_size));
    rec.insert(rec.end(), payload, payload + payload_size);
    rec.push_back(decr);
    rec.push_back(param6);
    if (param6) put32(rec, out_size);
}

inline void emit_co_record_impl(std::vector<u8>& body, const std::vector<u8>& payload,
                                u8 decr, const u8* extra, std::size_t extra_len,
                                u32 out_size) {
    put32(body, static_cast<u32>(payload.size()));
    body.insert(body.end(), payload.begin(), payload.end());
    body.push_back(decr);
    if (extra_len) body.insert(body.end(), extra, extra + extra_len);
    put32(body, out_size);
}

inline void emit_co_record(std::vector<u8>& body, const std::vector<u8>& payload,
                           u8 decr, u32 out_size) {
    emit_co_record_impl(body, payload, decr, nullptr, 0u, out_size);
}

inline void emit_co_record(std::vector<u8>& body, const std::vector<u8>& payload,
                           u8 decr, u8 extra, u32 out_size) {
    emit_co_record_impl(body, payload, decr, &extra, 1u, out_size);
}

inline void append_co_tail(std::vector<u8>& seg, const CoBlockTail& t) {
    seg.push_back(t.p2_on ? 1u : 0u);
    if (t.p2_on) {
        put32(seg, static_cast<u32>(t.p2side.size()));
        seg.insert(seg.end(), t.p2side.begin(), t.p2side.end());
    }
    seg.push_back(t.p1_on ? 1u : 0u);
    if (t.p1_on) {
        put32(seg, static_cast<u32>(t.p1side.size()));
        seg.insert(seg.end(), t.p1side.begin(), t.p1side.end());
    }
    seg.push_back(0u);  // param16
    seg.push_back(t.tt_on ? 1u : 0u);
    if (t.tt_on) {
        seg.push_back(t.applied);
        std::vector<u8> side;
        nzr::opt_enc::CoSideStreamBytes(t.applied, t.tt2, t.tt16, &side);
        seg.insert(seg.end(), side.begin(), side.end());
    }
    seg.push_back(t.exe_on ? 1u : 0u);
    if (t.exe_on) {
        put32(seg, static_cast<u32>(t.exe_side.size()));
        seg.insert(seg.end(), t.exe_side.begin(), t.exe_side.end());
    }
}

struct CoPipeline {
    nzr::opt_enc::CoBlockFeeder feeder;
    NzExeFilterEnc exe_enc;
    CoAudioState audio;
    std::vector<u8> body;

    CoPipeline() {
        feeder.span_probe = [](const u8* p, u32 len) -> u32 {
            nzr::audio::NzAudioChunkParams probe;
            nzr::audio::NzAudioEncoder::SpanOf(p, len, &probe);
            return probe.span_len;
        };
    }
};

struct CoBlockConfig {
    CoFamily family = CoFamily::Opt1;
    bool is_cm() const { return family == CoFamily::Cm; }
};

template <class Backend>
static bool run_co_blocks(const CoBlockConfig& cfg, CoPipeline& pipe, Backend& backend,
                          const u8* in, u32 n, u32 block_size) {
    pipe.feeder.Feed(in, n);
    while (pipe.feeder.Next(block_size, true)) {
        const u8* src = pipe.feeder.Data();
        const u32 blk_n = pipe.feeder.Len();
        const u64 bpos = pipe.audio.pos;
        pipe.audio.pos += blk_n;

        CoBlockTail tail;
        std::vector<u8> exe_buf;
        const u8* input = src;
        u32 m = blk_n;
        if (nzr::lzpf_enc::ExeMetric(src, blk_n) / ((blk_n >> 12u) + 1u) != 0u) {
            const u32 r = pipe.exe_enc.Encode(src, blk_n, &exe_buf, &tail.exe_side);
            if (r != 0u) {
                tail.exe_on = true;
                input = exe_buf.data();
                m = r;
                pipe.exe_enc.Advance(blk_n);
            } else {
                pipe.exe_enc.Reset();
            }
        } else {
            pipe.exe_enc.Reset();
        }

        std::vector<u8> tbuf, tmp;
        if (!tail.exe_on) {
            bool route = false;
            u32 mask = 0;
            {
                std::vector<u8> scratch(static_cast<std::size_t>(blk_n) + 0x2000u, 0u);
                mask = nzr::opt_enc::CoTextFlags(src, blk_n, scratch.data(), cfg.is_cm(), &route);
            }
            if (mask != 0u && nzr::opt_enc::CoTrialGate(src, blk_n, mask, !cfg.is_cm(), cfg.is_cm())) {
                tbuf.assign(src, src + blk_n);
                tbuf.resize(static_cast<std::size_t>(blk_n) + 0x2000u, 0u);
                std::memcpy(tbuf.data() + blk_n, src + blk_n, 0x2000u);
                tmp.assign(static_cast<std::size_t>(blk_n) + 0x2000u, 0u);
                u8* pa = tbuf.data();
                u8* pb = tmp.data();
                const u32 r = nzr::opt_enc::CoTextPipeline(
                    mask, pa, blk_n, pb, block_size + 0x40u, &tail.applied, &tail.tt2, &tail.tt16,
                    !cfg.is_cm(), cfg.is_cm());
                if (r != 0u) {
                    tail.tt_on = true;
                    input = pa;
                    m = r;
                }
            }
        }

        const CoMediaProfile& prof = co_media_profile(cfg.family);
        if (!tail.exe_on && !tail.tt_on) {
            if (!pipe.audio.img_ready) {
                apply_co_image_profile(pipe.audio.img, prof);
                pipe.audio.img_ready = true;
            }
            std::vector<u8> ipay;
            const bool img_taken =
                nzr::lzpf_enc::ImageEncodeBlock(pipe.audio.img, src, blk_n, ipay) != 0u && !ipay.empty();
            if (!img_taken) pipe.audio.img.Reset();
            if (img_taken) {
                emit_co_record(pipe.body, ipay, 3u, blk_n);
                continue;
            }
            if (!pipe.audio.ready) {
                apply_co_audio_profile(pipe.audio.enc, prof);
                pipe.audio.enc.Reset();
                pipe.audio.ready = true;
            }
            {
                nzr::audio::NzAudioChunkParams ap;
                pipe.audio.enc.ChooseFormat(src, blk_n, &ap);
                if (ap.hdr_found && ap.hdr_end != 0u) pipe.audio.end = bpos + ap.hdr_end;
                const bool span = bpos < pipe.audio.end;
                const bool take = span || ap.is_audio;
                const bool fresh = !(span || ap.hdr_found);
                if (take) {
                    if (fresh) pipe.audio.enc.Reset();
                    std::vector<u8> apay;
                    if (pipe.audio.enc.Encode(src, blk_n, ap, &apay) && !apay.empty()) {
                        u64 est = blk_n;
                        if (!span) {
                            const u32 n0 = (blk_n < 0x10000u) ? blk_n : 0x10000u;
                            const u32 e0 = nzr::opt_enc::CoEntropyEstimate(src, n0);
                            est = static_cast<u64>(
                                (static_cast<long double>(blk_n) / static_cast<long double>(n0)) *
                                static_cast<long double>(e0) + 0.5L);
                            if (static_cast<u64>(apay.size()) < est && blk_n > n0)
                                est = static_cast<u64>(e0) +
                                      nzr::opt_enc::CoEntropyEstimate(src + n0, blk_n - n0);
                        }
                        if (static_cast<u64>(apay.size()) * 0x11ull < est * 0x10ull) {
                            emit_co_record(pipe.body, apay, 2u, fresh ? 1u : 0u, blk_n);
                            continue;
                        }
                    }
                }
            }
            pipe.audio.enc.Reset();
        } else {
            pipe.audio.img.Reset();
            pipe.audio.enc.Reset();
        }

        std::vector<u8> p1buf;
        if (!tail.tt_on) {
            const bool p1ok = cfg.is_cm()
                ? nzr::opt_enc::NzOptimumParam1Encode(input, m, &p1buf, &tail.p1side)
                : nzr::opt_enc::NzOptimumParam1Encode(input, m, &p1buf, &tail.p1side, 0x1000u,
                                                       pipe.feeder.front + 768);
            if (p1ok) {
                tail.p1_on = true;
                input = p1buf.data();
            } else {
                std::vector<u8>().swap(p1buf);
            }
        }

        std::vector<u8> p2buf;
        if (!tail.tt_on) {
            p2buf.assign(static_cast<std::size_t>(m) + 0x40u, 0u);
            std::vector<u8> side;
            const u32 r = NzPostfilterParam2Encode(input, m, p2buf.data(), m + 0x40u,
                                                    &side, nzr::opt_enc::kCoAuxStreamBytes);
            const u32 slack = ((m >> 7u) < 0x800u) ? (m >> 7u) : 0x800u;
            if (r != 0u && static_cast<u64>(side.size()) + r < m - slack) {
                tail.p2side = std::move(side);
                tail.p2_on = true;
                input = p2buf.data();
                m = r;
            }
            if (!tail.p2_on) std::vector<u8>().swap(p2buf);
        }

        if (!backend.encode(src, blk_n, input, m, tail, pipe)) return false;
    }
    return true;
}

}  // namespace nz_cls
