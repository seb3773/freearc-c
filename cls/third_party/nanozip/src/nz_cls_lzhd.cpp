// nz_cls_lzhd.cpp -- lzhd/lzhds (-cd / -cD) chunk codec.
#include "nz_cls_internal.h"

#include "lzpf_arith.h"
#include "nz_audio.h"
#include "nz_cd_tokens.h"
#include "nz_lzhd_encoder.h"
#include "nz_lzhds.h"
#include "nz_zeroed.h"

#include <algorithm>

namespace nz_cls {

static bool encode_lzhd(bool lzhds, const u8* in, u32 n, u32 window, u32 mem,
                        std::vector<u8>& out) {
    nzr::lzhd_enc::State st;
    st.Init(window, lzhds);
    std::vector<u8> body;
    for (std::size_t off = 0; off < n;) {
        const std::size_t len = std::min<std::size_t>(0x100000u, n - off);
        nzr::lzhd_enc::CompressPiece(st, in + off, static_cast<u32>(len), body);
        off += len;
    }
    write_codec_header(out, lzhds ? kModeDBig : kModeD, 0, 0, window, mem);
    out.insert(out.end(), body.begin(), body.end());
    return true;
}

static bool decode_lzhd(bool lzhds, const u8* in, std::size_t in_size, u32 total,
                        u32 window, std::vector<u8>& out) {
    std::size_t pos = 0;
    nzr::ZeroedBytes ring(window);
    u32 ring_pos = 0;
    nzr::lzpf::PrefilterContext pf_ctx;
    pf_ctx.Configure(lzhds ? 32u : 8u, 3u);
    nzr::lzpf::LmsObject lms1{}, lms2{};
    lms1.Init();
    lms2.Init();
    nzr::audio::NzImageModel img;
    img.Configure(0x02u, 16u, 16u, true);
    std::vector<u8> lzhds_ctx;
    u32 lzhds_ctx_index = 0;
    u8* lzhds_ctx_ptr = nullptr;
    if (lzhds) {
        lzhds_ctx.assign(nzr::cd::kLzhdsCtxTableSize, 0u);
        nzr::cd::NzLzhdsInitCtxTable(lzhds_ctx.data());
        lzhds_ctx_ptr = lzhds_ctx.data();
    }
    nzr::cd::NzCdExeFilterReset();
    out.assign(total, 0u);
    std::size_t consumed = 0;
    const u32 produced = nzr::cd::NzCdDecodeStream(
        in + pos, in_size - pos, out.data(), total, ring.data(), window, &ring_pos, 0u,
        lzhds, lzhds_ctx_ptr, &lzhds_ctx_index, &pf_ctx, &lms1, &lms2, &img, 0u, &consumed);
    if (produced != total) return false;
    if (!nzr::cd::NzCdLastStreamClean()) return false;
    if (consumed != in_size - pos) return false;
    return true;
}

bool encode_lzhd_chunk(bool lzhds, const u8* in, u32 n, u32 window, u32 mem,
                       std::vector<u8>& out) {
    return encode_lzhd(lzhds, in, n, window, mem, out);
}

bool decode_lzhd_chunk(bool lzhds, const u8* in, std::size_t in_size, u32 total,
                       u32 window, std::vector<u8>& out) {
    return decode_lzhd(lzhds, in, in_size, total, window, out);
}

}  // namespace nz_cls
