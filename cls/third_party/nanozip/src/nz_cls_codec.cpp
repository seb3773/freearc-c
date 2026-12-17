// nz_cls_codec.cpp -- per-chunk in-memory orchestration of the NanoZip codecs.
//
// The real NanoZip pipeline is kept:
//   f/F : lzpf block stream (literal / LZ77 side / raw / prefilter / image / exe)
//         -> nz_cls_lzpf.cpp
//   d/D : lzhd/lzhds piece stream (32 KiB chunks, text pipeline, audio/image,
//         exe filter, block RLE), decoded through NzCdDecodeStream
//         -> nz_cls_lzhd.cpp
//   o/O : optimum1/2 block records (dece, text pipeline, audio/image, param1,
//         param2, LZ/BWT decision, param14/15, BWT bucket coder)
//         -> nz_cls_co_encode.cpp / nz_cls_co_decode.cpp
//   c   : CM block records (dece, text pipeline, audio/image, param1, param2,
//         NzCmEncode/NzCmDecode) with the original's budget-derived CM tuning
//         -> nz_cls_co_cm_encode.cpp / nz_cls_co_cm_decode.cpp
// Shared record filters live in nz_cls_filters.cpp and memory estimates in
// nz_cls_estimate.cpp. The CLI/archive-container/staged-checksum/self-check
// layers are not copied: each chunk is self-contained and framed by its own
// block records, with all memory bounded by the chunk output size and the
// format's limits.
#include "nz_cls_internal.h"
#include "nz_bwt.h"
#include "nz_cm.h"

#include <algorithm>
#include <array>
#include <cstring>

namespace nz_cls {

std::uint32_t crc32(const std::uint8_t* data, std::size_t size) {
    static constexpr auto kTable = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256u; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k)
                c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t c = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i)
        c = kTable[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

namespace {

struct CodecHeader {
    u8 mode = 0;
    u8 a_bits = 0;
    u8 b_bits = 0;
    u32 window = 0;
    u32 mem = 0;
};

}  // namespace

void write_codec_header(std::vector<u8>& out, u8 mode, u8 a_bits, u8 b_bits,
                        u32 window, u32 mem) {
    const std::size_t start = out.size();
    out.push_back(mode);
    out.push_back(a_bits);
    out.push_back(b_bits);
    put32(out, window);
    put32(out, mem);
    const u32 hcrc = crc32(out.data() + start, kCodecHeaderSize - 4u);
    put32(out, hcrc);
}

// Validates the self-describing codec header against the mode and the exact
// output size of this chunk. The memory budget, window and CM tuning must all
// match what the encoder derives for (mode, mem, expected_out), so a corrupted
// header is rejected as bad data before any large allocation.
static bool read_codec_header(const u8* in, std::size_t in_size, u8 expect_mode,
                              u32 expected_out, CodecHeader& h) {
    if (in == nullptr || in_size < kCodecHeaderSize) return false;
    if (in[0] != expect_mode) return false;
    const u32 stored_crc = static_cast<u32>(in[11]) | (static_cast<u32>(in[12]) << 8) |
                           (static_cast<u32>(in[13]) << 16) | (static_cast<u32>(in[14]) << 24);
    if (crc32(in, kCodecHeaderSize - 4u) != stored_crc) return false;
    h.mode = in[0];
    h.a_bits = in[1];
    h.b_bits = in[2];
    h.window = static_cast<u32>(in[3]) | (static_cast<u32>(in[4]) << 8) |
               (static_cast<u32>(in[5]) << 16) | (static_cast<u32>(in[6]) << 24);
    h.mem = static_cast<u32>(in[7]) | (static_cast<u32>(in[8]) << 8) |
            (static_cast<u32>(in[9]) << 16) | (static_cast<u32>(in[10]) << 24);
    if (h.mem < kMinMemBytes || h.mem > kMaxMemBytes) return false;
    if (expect_mode == kModeC) {
        const CmTune t = pick_cm_tune(h.mem, expected_out);
        if (h.a_bits != t.a_bits || h.b_bits != t.b_bits || h.window != t.window) return false;
    } else {
        if (h.a_bits != 0u || h.b_bits != 0u) return false;
        if (h.window != pick_window(expect_mode, h.mem, expected_out)) return false;
    }
    return true;
}

void init() {
    NzCmInitAll();
    NzBwtSetThreadCount(1u);
}

bool compress_chunk(u8 mode, const u8* in, u32 n, u32 mem, std::vector<u8>& out) {
    if (in == nullptr || n == 0u || n > kMaxChunkBytes) return false;
    if (mem < kMinMemBytes || mem > kMaxMemBytes) return false;
    if (mode > kModeC) return false;
    out.clear();
    switch (mode) {
        case kModeF:
        case kModeFBig: {
            const u32 window = pick_window(mode, mem, n);
            return encode_lzpf_chunk(mode == kModeFBig, in, n, window, mem, out);
        }
        case kModeD:
        case kModeDBig: {
            const u32 window = pick_window(mode, mem, n);
            return encode_lzhd_chunk(mode == kModeDBig, in, n, window, mem, out);
        }
        case kModeO:
        case kModeOBig: {
            const u32 window = pick_window(mode, mem, n);
            u32 block_size = std::max<u32>(window, 1u << 20);
            block_size = std::min<u32>(block_size, 32u << 20);
            return encode_optimum_chunk(mode == kModeOBig, in, n, window, block_size, mem, out);
        }
        case kModeC:
            return encode_cm_chunk(in, n, mem, out);
        default:
            return false;
    }
}

bool decompress_chunk(u8 mode, const u8* in, std::size_t in_size, u32 expected_out,
                      std::vector<u8>& out) {
    out.clear();
    if (in == nullptr || expected_out == 0u || expected_out > kMaxChunkBytes) return false;
    if (mode > kModeC) return false;
    CodecHeader h;
    if (!read_codec_header(in, in_size, mode, expected_out, h)) return false;
    const std::size_t body_size = in_size - kCodecHeaderSize;
    // Several NanoZip decoders read whole 32-bit words and may overrun the
    // logical end of a bitstream by up to 3 bytes. Decode from a copy with 4
    // zero bytes of trailing slack so exact-sized caller buffers stay in bounds.
    std::vector<u8> padded(body_size + 4u, 0u);
    if (body_size != 0u) std::memcpy(padded.data(), in + kCodecHeaderSize, body_size);
    const u8* const body = padded.data();

    bool ok = false;
    switch (mode) {
        case kModeF:
        case kModeFBig:
            ok = decode_lzpf_chunk(body, body_size, expected_out, mode == kModeFBig, h.window, out);
            break;
        case kModeD:
        case kModeDBig:
            ok = decode_lzhd_chunk(mode == kModeDBig, body, body_size, expected_out, h.window, out);
            break;
        case kModeO:
        case kModeOBig:
            ok = decode_optimum_chunk(mode == kModeOBig, body, body_size, expected_out,
                                      h.window, out);
            break;
        case kModeC: {
            const CmTune tune{h.a_bits, h.b_bits, h.window};
            ok = decode_cm_chunk(body, body_size, tune, expected_out, out);
            break;
        }
        default:
            break;
    }
    if (!ok) out.clear();
    return ok;
}

}  // namespace nz_cls
