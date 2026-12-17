// nz_cls_co_decode_pipeline.h -- shared optimum/CM record decoding pipeline.
//
// Private to the two CO decoder translation units: nz_cls_co_decode.cpp
// (optimum1/optimum2 backend) and nz_cls_co_cm_decode.cpp (CM backend).
#pragma once
#include "nz_cls_internal.h"

#include "nz_audio.h"
#include "nz_exefilter.h"

#include <vector>

namespace nz_cls {

template <class Backend>
static bool decode_co_records(Backend& backend, nzr::audio::NzAudioPred& audio,
                              nzr::audio::NzImageModel& image,
                              const u8* in, std::size_t in_size, u32 expected_out,
                              std::vector<u8>& out) {
    NzExeFilter exe;
    out.clear();
    out.reserve(expected_out);
    auto remaining = [&]() -> u64 {
        return out.size() < expected_out ? static_cast<u64>(expected_out - out.size()) : 0u;
    };
    std::size_t pos = 0;
    while (pos < in_size) {
        if (out.size() >= expected_out) return false;
        u32 payload_size = 0;
        if (!get32(in, in_size, pos, payload_size)) return false;
        if (payload_size > in_size - pos) return false;
        const u8* payload = in + pos;
        pos += payload_size;
        if (pos >= in_size) return false;
        const u8 decr = in[pos++];
        if (decr > 3u) return false;

        if (decr == 2u || decr == 3u) {
            u8 mode2 = 0;
            if (decr == 2u) {
                if (pos >= in_size) return false;
                mode2 = in[pos++];
            }
            u32 osize = 0;
            if (!get32(in, in_size, pos, osize)) return false;
            if (osize == 0u) continue;
            if (osize > remaining()) return false;
            if (decr == 3u) {
                audio.Reset();
                std::vector<u8> ibuf(osize);
                const std::size_t used = image.Decode(payload, payload_size, ibuf.data(), osize);
                if (used == 0u) return false;
                out.insert(out.end(), ibuf.begin(), ibuf.end());
            } else {
                if (mode2) audio.Reset();
                image.Reset();
                std::vector<u8> abuf(osize);
                if (!audio.Decode(payload, payload_size, abuf.data(), osize)) return false;
                out.insert(out.end(), abuf.begin(), abuf.end());
            }
            continue;
        }
        audio.Reset();
        image.Reset();
        if (pos >= in_size) return false;
        const u8 param6 = in[pos++];
        u32 out_size = 0;
        if (param6) {
            if (!get32(in, in_size, pos, out_size)) return false;
        }
        if (!backend.parse_extra(in, in_size, pos, decr, param6)) return false;
        CoPostData pf;
        if (!read_co_post(in, in_size, pos, pf)) return false;
        if (!backend.validate(decr, param6, out_size, remaining())) return false;

        std::vector<u8> work;
        u32 cur_size = 0;
        if (!backend.decode(payload, payload_size, decr, param6, out_size,
                            static_cast<u32>(remaining()), work, cur_size))
            return false;
        if (!apply_post_filters(work, cur_size, out.size(), expected_out,
                                pf.p2_flag, pf.p2data, pf.p1_flag, pf.p1data,
                                pf.tt_enabled, pf.tt_flags, pf.tt2, pf.tt16,
                                pf.dece_flag, pf.decedata, backend.optimum_contract(), exe))
            return false;
        if (out.size() + cur_size > expected_out) return false;
        out.insert(out.end(), work.begin(), work.begin() + cur_size);
    }
    return out.size() == expected_out;
}

}  // namespace nz_cls
