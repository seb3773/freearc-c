// nz_cls_co_decode.cpp -- optimum1/optimum2 decoder backend.
#include "nz_cls_co_decode_pipeline.h"

#include "nz_bwt.h"
#include "nz_optimum2_lz.h"
#include "nz_optimum_lz.h"

#include <algorithm>
#include <vector>

namespace nz_cls {

template <class Engine>
struct OptimumDecodeBackend {
    Engine& dec;
    u32 bwt_start_pos = 0;
    u8 p14flag = 0, p15flag = 0;
    std::vector<u8> p14data, p15data;

    explicit OptimumDecodeBackend(Engine& d) : dec(d) {}

    bool optimum_contract() const { return true; }

    bool parse_extra(const u8* in, std::size_t in_size, std::size_t& pos,
                     u8 decr, u8 param6) {
        bwt_start_pos = 0;
        p14flag = p15flag = 0;
        p14data.clear();
        p15data.clear();
        if (decr != 0u) return true;
        if (param6) {
            if (pos >= in_size) return false;
            ++pos;  // param7 (unused by the decoder)
        }
        if (!get32(in, in_size, pos, bwt_start_pos)) return false;
        if (pos >= in_size) return false;
        p14flag = in[pos++];
        if (p14flag && !read_vec32(in, in_size, pos, p14data)) return false;
        if (pos >= in_size) return false;
        p15flag = in[pos++];
        if (p15flag && !read_vec32(in, in_size, pos, p15data)) return false;
        return true;
    }

    bool validate(u8 decr, u8 param6, u32 out_size, u64 remaining) const {
        const bool stored_block = ((decr == 0u || decr == 1u) && param6 == 0u);
        if (!stored_block && (!param6 || out_size == 0u)) return false;
        if (out_size > remaining) return false;
        if (decr != 0u && decr != 1u) return false;
        if (!stored_block && out_size > kMaxChunkBytes) return false;
        return true;
    }

    bool decode(const u8* payload, u32 payload_size, u8 decr, u8 param6,
                u32 out_size, u32 remaining, std::vector<u8>& work, u32& cur_size) {
        const bool stored_block = ((decr == 0u || decr == 1u) && param6 == 0u);
        const bool bwt_raw = (decr == 0u && param6 == 0u);
        if (decr == 0u) {
            if (bwt_raw) {
                if (payload_size > remaining) return false;
                work.assign(payload, payload + payload_size);
                cur_size = payload_size;
            } else {
                work.resize(out_size);
                if (!NzBwtDecodeInput(payload, payload_size, out_size, work.data())) return false;
                cur_size = out_size;
            }
            if (!NzBwtUntransform(work.data(), cur_size, bwt_start_pos)) return false;
            if (p14flag) {
                const u32 limit = static_cast<u32>(std::min<u64>(remaining, 0xffffffffull));
                u32 cap = expand_start(cur_size, limit);
                std::vector<u8> t;
                u32 n14 = 0;
                bool ok = false;
                for (;;) {
                    t.assign(cap, 0u);
                    n14 = 0;
                    ok = NzBwtParam14(p14data.data(), static_cast<u32>(p14data.size()),
                                      work.data(), cur_size, t.data(), cap, &n14);
                    if (ok && n14 != 0u && n14 <= remaining) break;
                    ok = false;
                    if (cap == limit) break;
                    cap = expand_grow(cap, limit);
                }
                if (!ok) return false;
                t.resize(n14);
                work.swap(t);
                cur_size = n14;
            }
            if (p15flag) {
                const u32 limit = static_cast<u32>(std::min<u64>(remaining, 0xffffffffull));
                u32 cap = expand_start(cur_size, limit);
                std::vector<u8> t;
                u32 n15 = 0;
                bool ok = false;
                const u8* ring_base = dec.WindowBase();
                const std::size_t ring_len = static_cast<std::size_t>(dec.WindowCapacity()) + 256u;
                for (;;) {
                    t.assign(cap, 0u);
                    n15 = 0;
                    ok = NzBwtParam15(p15data.data(), static_cast<u32>(p15data.size()),
                                      work.data(), cur_size, ring_base, ring_len,
                                      t.data(), cap, &n15, 0u);
                    if (ok && n15 != 0u && n15 <= remaining) break;
                    ok = false;
                    if (cap == limit) break;
                    cap = expand_grow(cap, limit);
                }
                if (!ok) return false;
                t.resize(n15);
                work.swap(t);
                cur_size = n15;
            }
            dec.FeedWindow(work.data(), cur_size);
        } else {
            if (stored_block) {
                if (payload_size > remaining) return false;
                work.assign(payload, payload + payload_size);
                cur_size = payload_size;
                dec.StoreBlock(work.data(), cur_size);
                dec.ResetModel();
            } else {
                work.resize(out_size);
                if (!dec.DecodeBlock(payload, payload_size, work.data(), out_size)) return false;
                cur_size = out_size;
            }
        }
        return true;
    }
};

bool decode_optimum_chunk(bool is_opt2_mode, const u8* in, std::size_t in_size,
                          u32 expected_out, u32 window, std::vector<u8>& out) {
    nzr::audio::NzAudioPred audio;
    nzr::audio::NzImageModel image;
    const CoMediaProfile& prof =
        co_media_profile(is_opt2_mode ? CoFamily::Opt2 : CoFamily::Opt1);
    apply_co_audio_profile(audio, prof);
    apply_co_image_profile(image, prof);
    if (is_opt2_mode) {
        nzr::optimum2::NzOptimum2LzDecoder dec(window);
        OptimumDecodeBackend<nzr::optimum2::NzOptimum2LzDecoder> backend(dec);
        return decode_co_records(backend, audio, image, in, in_size, expected_out, out);
    }
    nzr::optimum::NzOptimumLzDecoder dec(window);
    OptimumDecodeBackend<nzr::optimum::NzOptimumLzDecoder> backend(dec);
    return decode_co_records(backend, audio, image, in, in_size, expected_out, out);
}

}  // namespace nz_cls
