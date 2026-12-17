// nz_cls_lzpf.cpp -- lzpf (-cf / -cF) chunk codec.
#include "nz_cls_internal.h"

#include "lzpf_arith.h"
#include "nz_audio.h"
#include "nz_cd_tokens.h"
#include "nz_lzpf_encoder.h"

#include <algorithm>
#include <cstring>

namespace nz_cls {

static bool encode_lzpf(bool variant_b, const u8* in, u32 n, u32 window, u32 mem,
                        std::vector<u8>& out) {
    nzr::lzpf_enc::State st;
    st.Init(variant_b, window);
    std::vector<u8> body;
    for (std::size_t off = 0; off < n;) {
        const std::size_t len = std::min<std::size_t>(0x8000u, n - off);
        nzr::lzpf_enc::EncodeBlock(st, in + off, len, n - off, body, body.size() & 3u, off == 0u);
        off += len;
    }
    write_codec_header(out, variant_b ? kModeFBig : kModeF, 0, 0, window, mem);
    out.insert(out.end(), body.begin(), body.end());
    return true;
}

static bool decode_lzpf(const u8* in, std::size_t in_size, u32 total, bool variant_b,
                        u32 window, std::vector<u8>& out) {
    std::size_t pos = 0;
    std::vector<u8> window_alloc(4u + static_cast<std::size_t>(window) + 0x8000u, 0u);
    u8* const win = window_alloc.data() + 4u;
    std::vector<std::int32_t> hash_table(variant_b ? std::size_t{0x1000000u} : std::size_t{8192u},
                                         std::int32_t{3});
    std::vector<u8> byte_buffer_b(variant_b ? std::size_t{0x2000u} : std::size_t{0u}, 0u);
    std::size_t cursor = 4u;
    bool dirty = true;

    nzr::lzpf::PrefilterContext pf_ctx;
    pf_ctx.Configure(variant_b ? 8u : 4u, 1u);
    nzr::lzpf::LmsObject lms1{}, lms2{};
    lms1.Init();
    lms2.Init();
    nzr::audio::NzImageModel img;
    img.Configure(0x00u, 16u, 16u, true);

    out.assign(total, 0u);
    u64 written = 0;
    const std::size_t in_end = in_size;

    auto read_header = [&](u32& v) -> bool {
        if (pos >= in_end) return false;
        u8 b0 = in[pos++];
        v = static_cast<u32>(b0) ^ (b0 & 0x80u);
        if (b0 & 0x80u) {
            if (pos >= in_end) return false;
            u8 b1 = in[pos++];
            v = (static_cast<u32>(b1) ^ (b1 & 0x80u)) * 0x80u + 0x80u + v;
            if (b1 & 0x80u) {
                if (pos >= in_end) return false;
                u8 b2 = in[pos++];
                v = static_cast<u32>(b2) * 0x4000u + 0x4000u + v;
            }
        }
        return true;
    };
    auto backfill = [&](std::size_t bstart, std::size_t bos, bool dense) {
        const std::size_t bend = bstart + bos;
        const std::size_t step = dense ? 1u : 101u;
        const std::size_t hstop = dense ? bend : (bend > 100u ? bend - 100u : bstart);
        for (std::size_t hp = bstart; hp < hstop; hp += step) {
            u32 hw;
            std::memcpy(&hw, win + hp - (variant_b ? 3u : 2u), 4u);
            const u32 h = variant_b ? (hw & 0xffffffu) : (hw & 0x1fffu);
            hash_table[h] = static_cast<std::int32_t>(hp);
        }
        if (variant_b) std::memset(byte_buffer_b.data(), 0, byte_buffer_b.size());
    };
    auto apply_exe = [&](u32 uvar9, u64 off, std::size_t len) {
        if ((uvar9 & 4u) == 0u) return;
        nzr::cd::NzCdExeUnfilter(out.data() + off, static_cast<u32>(len),
                                 static_cast<u32>(off + 4u));
    };

    while (written < total) {
        u32 uvar9 = 0;
        if (!read_header(uvar9)) return false;
        const bool mode_prefilter = ((uvar9 & 7u) == 4u);
        const bool mode_literal = !mode_prefilter && ((uvar9 & 2u) == 0u);
        const bool mode_lz77_side = !mode_prefilter && (uvar9 & 2u) && (uvar9 & 1u);
        const bool mode_lz77_raw = !mode_prefilter && (uvar9 & 2u) && !(uvar9 & 1u);
        if (static_cast<std::size_t>(window) < cursor + 0x8000u) {
            if (dirty) {
                dirty = false;
                std::memset(win + cursor, 0, static_cast<std::size_t>(window) + 0x8000u - cursor);
            }
            cursor = 0;
        }
        if (mode_prefilter) {
            const u32 image_flag = (uvar9 >> 3u) & 1u;
            u64 bos = uvar9 >> 4u;
            if (bos == 0u) bos = 0x8000u;
            if (bos > 0x8001u) return false;
            if (written + bos > total) return false;
            const std::size_t bstart = cursor;
            const u8* src = in + pos;
            const std::size_t avail = in_end - pos;
            if (avail == 0u) return false;
            const u8 pf_hdr = src[0];
            const u32 pch = (pf_hdr >> 1u) % 3u;
            const bool stereo = pch != 0u;
            const std::size_t consumed = image_flag
                ? img.Decode(src, avail, win + bstart, static_cast<std::size_t>(bos))
                : nzr::lzpf::DecodePrefilterStream(
                      src, avail, win + bstart, static_cast<std::size_t>(bos), stereo,
                      &pf_ctx, stereo ? &lms1 : nullptr, stereo ? &lms2 : nullptr);
            if (consumed == 0u || consumed > avail) return false;
            pos += consumed;
            cursor += static_cast<std::size_t>(bos);
            backfill(bstart, static_cast<std::size_t>(bos), false);
            std::memcpy(out.data() + written, win + bstart, static_cast<std::size_t>(bos));
            written += bos;
            continue;
        }
        if (!mode_literal && !mode_lz77_side && !mode_lz77_raw) return false;
        pf_ctx.ResetAll();
        lms1.Init();
        lms2.Init();
        img.Reset();
        u64 bos = uvar9 >> 3u;
        if (bos == 0u) bos = 0x8000u;
        if (bos > 0x8001u) return false;
        if (written + bos > total) return false;
        if (mode_literal) {
            if (pos + bos > in_end) return false;
            const std::size_t bstart = cursor;
            std::memcpy(win + bstart, in + pos, static_cast<std::size_t>(bos));
            std::memcpy(out.data() + written, in + pos, static_cast<std::size_t>(bos));
            cursor += static_cast<std::size_t>(bos);
            backfill(bstart, static_cast<std::size_t>(bos), (uvar9 & 1u) != 0u);
            apply_exe(uvar9, written, static_cast<std::size_t>(bos));
            pos += static_cast<std::size_t>(bos);
            written += bos;
            continue;
        }
        const u8* bc_ptr = nullptr;
        std::size_t bc_len = 0;
        std::vector<u8> bytecode;
        std::size_t raw_consumed = 0;
        std::size_t* raw_ptr = nullptr;
        if (mode_lz77_side) {
            if (pos + 2u > in_end) return false;
            const std::size_t side_count = static_cast<std::size_t>(in[pos]) |
                                           (static_cast<std::size_t>(in[pos + 1]) << 8);
            pos += 2u;
            const std::size_t arith_size = in_end - pos;
            bytecode.assign(side_count + 16u, 0u);
            const std::size_t consumed = nzr::lzpf::DecodeArithBuffer(
                in + pos, arith_size, bytecode.data(), side_count, 12u);
            if (consumed == 0u || consumed > arith_size) return false;
            pos += consumed;
            bc_ptr = bytecode.data();
            bc_len = side_count;
        } else {
            bc_len = in_end - pos;
            bc_ptr = in + pos;
            raw_ptr = &raw_consumed;
        }
        const std::size_t bstart = cursor;
        std::int32_t last_lz_dest = -1;
        const bool dispatch_ok = variant_b
            ? nzr::lzpf::DecodeLz77VariantB(
                  bc_ptr, bc_len, win, window, &cursor, static_cast<std::size_t>(bos),
                  hash_table.data(), byte_buffer_b.data(), &last_lz_dest, raw_ptr)
            : nzr::lzpf::DecodeLz77VariantA(
                  bc_ptr, bc_len, win, window, &cursor, static_cast<std::size_t>(bos),
                  hash_table.data(), &last_lz_dest, raw_ptr);
        if (!dispatch_ok) return false;
        if (mode_lz77_raw) {
            if (raw_consumed > in_end - pos) return false;
            pos += raw_consumed;
        }
        cursor = bstart + static_cast<std::size_t>(bos);
        std::memcpy(out.data() + written, win + bstart, static_cast<std::size_t>(bos));
        apply_exe(uvar9, written, static_cast<std::size_t>(bos));
        written += bos;
    }
    return written == total && pos == in_end;
}

bool encode_lzpf_chunk(bool variant_b, const u8* in, u32 n, u32 window, u32 mem,
                       std::vector<u8>& out) {
    return encode_lzpf(variant_b, in, n, window, mem, out);
}

bool decode_lzpf_chunk(const u8* in, std::size_t in_size, u32 total, bool variant_b,
                       u32 window, std::vector<u8>& out) {
    return decode_lzpf(in, in_size, total, variant_b, window, out);
}

}  // namespace nz_cls
