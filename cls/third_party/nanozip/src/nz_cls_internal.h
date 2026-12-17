// nz_cls_internal.h -- shared declarations for the cls-nanozip codec modules.
//
// The public API is nz_cls_codec.h; this header only carries the helpers shared
// between the per-family codecs (nz_cls_lzpf.cpp, nz_cls_lzhd.cpp,
// nz_cls_co_encode.cpp, nz_cls_co_cm_encode.cpp, nz_cls_co_decode.cpp,
// nz_cls_co_cm_decode.cpp), the shared record filters
// (nz_cls_filters.cpp) and the memory estimates (nz_cls_estimate.cpp). It does
// not include any engine header.
#pragma once
#include "nz_cls_codec.h"

#include <cstddef>
#include <cstdint>
#include <vector>

class NzExeFilter;
struct NzCmDecoder;
void NzCmDestroy(NzCmDecoder*);

namespace nz_cls {

using u8  = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;

inline void put32(std::vector<u8>& v, u32 x) {
    v.push_back(static_cast<u8>(x));
    v.push_back(static_cast<u8>(x >> 8));
    v.push_back(static_cast<u8>(x >> 16));
    v.push_back(static_cast<u8>(x >> 24));
}

inline bool get32(const u8* p, std::size_t n, std::size_t& pos, u32& v) {
    if (pos + 4u > n) return false;
    v = static_cast<u32>(p[pos]) | (static_cast<u32>(p[pos + 1]) << 8) |
        (static_cast<u32>(p[pos + 2]) << 16) | (static_cast<u32>(p[pos + 3]) << 24);
    pos += 4u;
    return true;
}

inline bool read_vec32(const u8* p, std::size_t n, std::size_t& pos, std::vector<u8>& dst) {
    u32 len = 0;
    if (!get32(p, n, pos, len)) return false;
    if (len > n - pos) return false;
    dst.assign(p + pos, p + pos + len);
    pos += len;
    return true;
}

inline u32 expand_start(u32 in_size, u32 limit) {
    u64 want = static_cast<u64>(in_size) * 2u + 0x10000u;
    if (want < 0x100000u) want = 0x100000u;
    return want >= limit ? limit : static_cast<u32>(want);
}

inline u32 expand_grow(u32 cap, u32 limit) {
    u64 n = static_cast<u64>(cap) * 4u;
    return n >= limit ? limit : static_cast<u32>(n);
}

struct CmTune {
    u8 a_bits;
    u8 b_bits;
    u32 window;
};

// Single source of truth for the optimum1/optimum2/CM audio/image profiles,
// shared by the encoders (nz_cls_co_encode.cpp, nz_cls_co_cm_encode.cpp) and
// the decoders (nz_cls_co_decode.cpp, nz_cls_co_cm_decode.cpp).
struct CoMediaProfile {
    u8 audio_ctx;
    u32 audio_pair0, audio_pair1, audio_pair2;
    u32 audio_stereo;
    bool audio_bitcount_variant_b;
    u8 image_flags;
    u32 image_order01, image_order4;
    bool image_variant_b;
};

constexpr CoMediaProfile kProfileOpt1{0x13u, 64u, 8u, 8u, 4u, true,
                                      0x07u, 32u, 48u, true};
constexpr CoMediaProfile kProfileOpt2{0x03u, 96u, 8u, 8u, 8u, false,
                                      0x0fu, 32u, 48u, false};
constexpr CoMediaProfile kProfileCm{0x0fu, 384u, 16u, 8u, 16u, false,
                                    0x0fu, 32u, 48u, false};

enum class CoFamily { Opt1, Opt2, Cm };

inline const CoMediaProfile& co_media_profile(CoFamily family) {
    switch (family) {
        case CoFamily::Opt1: return kProfileOpt1;
        case CoFamily::Opt2: return kProfileOpt2;
        case CoFamily::Cm: return kProfileCm;
    }
    return kProfileOpt1;
}

template <class AudioX>
inline void apply_co_audio_profile(AudioX& audio, const CoMediaProfile& p) {
    audio.SetContextFlags(p.audio_ctx);
    audio.SetPlaneOrders(p.audio_pair0, p.audio_pair1, p.audio_pair2);
    audio.SetStereoParam(p.audio_stereo);
    if (p.audio_bitcount_variant_b) audio.SetBitcountVariantB(true);
}

template <class ImageX>
inline void apply_co_image_profile(ImageX& image, const CoMediaProfile& p) {
    image.Configure(p.image_flags, p.image_order01, p.image_order4, p.image_variant_b);
}

struct CmDeleter {
    void operator()(NzCmDecoder* p) const { if (p) NzCmDestroy(p); }
};

// Shared trailing fields of optimum/CM records: param2 side, param1 side,
// param16, text-transform metadata (flags, tt2, tt16) and dece side stream.
struct CoPostData {
    bool p2_flag = false;
    std::vector<u8> p2data;
    bool p1_flag = false;
    std::vector<u8> p1data;
    bool tt_enabled = false;
    u8 tt_flags = 0;
    std::vector<u8> tt2, tt16;
    bool dece_flag = false;
    std::vector<u8> decedata;
};

// nz_cls_estimate.cpp
u32 floor_window(u64 w);
u32 pick_window(u8 mode, u32 mem, u32 chunk_len);
CmTune pick_cm_tune(u32 mem, u32 chunk_len);

// nz_cls_filters.cpp
bool read_co_post(const u8* in, std::size_t in_size, std::size_t& pos, CoPostData& pf);
bool apply_post_filters(std::vector<u8>& work, u32& cur_size,
                        std::size_t produced_before, u32 expected_total,
                        bool p2_flag, const std::vector<u8>& p2data,
                        bool p1_flag, const std::vector<u8>& p1data,
                        bool tt_enabled, u8 tt_flags,
                        const std::vector<u8>& tt2, const std::vector<u8>& tt16,
                        bool dece_flag, const std::vector<u8>& decedata,
                        bool optimum_contract, NzExeFilter& exe);

// nz_cls_codec.cpp
void write_codec_header(std::vector<u8>& out, u8 mode, u8 a_bits, u8 b_bits,
                        u32 window, u32 mem);

// nz_cls_lzpf.cpp / nz_cls_lzhd.cpp
bool encode_lzpf_chunk(bool variant_b, const u8* in, u32 n, u32 window, u32 mem,
                       std::vector<u8>& out);
bool decode_lzpf_chunk(const u8* in, std::size_t in_size, u32 total, bool variant_b,
                       u32 window, std::vector<u8>& out);
bool encode_lzhd_chunk(bool lzhds, const u8* in, u32 n, u32 window, u32 mem,
                       std::vector<u8>& out);
bool decode_lzhd_chunk(bool lzhds, const u8* in, std::size_t in_size, u32 total,
                       u32 window, std::vector<u8>& out);

// nz_cls_co_encode.cpp / nz_cls_co_cm_encode.cpp /
// nz_cls_co_decode.cpp / nz_cls_co_cm_decode.cpp
bool encode_optimum_chunk(bool is_opt2_mode, const u8* in, u32 n, u32 window,
                          u32 block_size, u32 mem, std::vector<u8>& out);
bool decode_optimum_chunk(bool is_opt2_mode, const u8* in, std::size_t in_size,
                          u32 expected_out, u32 window, std::vector<u8>& out);
bool encode_cm_chunk(const u8* in, u32 n, u32 mem, std::vector<u8>& out);
bool decode_cm_chunk(const u8* in, std::size_t in_size, const CmTune& tune,
                     u32 expected_out, std::vector<u8>& out);

}  // namespace nz_cls
