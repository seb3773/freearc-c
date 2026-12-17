// nz_cls_codec.h -- in-memory per-chunk orchestration of the NanoZip engines
// for the cls-nanozip FreeArc CLS plugin.
//
// Each call compresses/decompresses one independent chunk. The chunk payload
// starts with a 15-byte codec header:
//   [0]      codec id (must equal the selected mode)
//   [1]      CM a_bits (0 for non-CM)
//   [2]      CM b_bits (0 for non-CM)
//   [3..6]   u32 window capacity (little endian)
//   [7..10]  u32 memory budget that tuned the chunk (little endian)
//   [11..14] u32 CRC-32 (IEEE) of bytes [0..10] (little endian)
// followed by the codec's own block stream. On decode the header CRC, the
// memory budget range and the mode/chunk-derived window and CM tuning are all
// validated before any large allocation. No external files, no stdio.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace nz_cls {

enum CodecId : std::uint8_t {
    kModeF    = 0,  // lzpf variant A   (-cf)
    kModeFBig = 1,  // lzpf variant B   (-cF)
    kModeD    = 2,  // lzhd             (-cd)
    kModeDBig = 3,  // lzhds            (-cD)
    kModeO    = 4,  // optimum1         (-co)
    kModeOBig = 5,  // optimum2         (-cO)
    kModeC    = 6,  // cm               (-cc)
};

constexpr std::uint32_t kMinMemBytes    = 16u << 20;   // 16 MiB
constexpr std::uint32_t kMaxMemBytes    = 1024u << 20; // 1024 MiB
constexpr std::uint32_t kMinChunkBytes  = 64u << 10;   // 64 KiB
constexpr std::uint32_t kMaxChunkBytes  = 256u << 20;  // 256 MiB
constexpr std::uint32_t kMaxWindow      = 512u << 20;  // 512 MiB
constexpr std::size_t   kCodecHeaderSize = 15;

// CRC-32 (IEEE 802.3, polynomial 0xEDB88320).
std::uint32_t crc32(const std::uint8_t* data, std::size_t size);

// One-time process initialization (CM/BWT tables).
void init();

// Compress one chunk of `n` bytes (0 < n <= kMaxChunkBytes) with `mode` and a
// per-chunk memory budget `mem` (kMinMemBytes..kMaxMemBytes). Appends the
// complete codec payload to `out`.
bool compress_chunk(std::uint8_t mode, const std::uint8_t* in, std::uint32_t n,
                    std::uint32_t mem, std::vector<std::uint8_t>& out);

// Decompress one codec payload (`in_size` bytes) that must produce exactly
// `expected_out` bytes. On any malformed input returns false and leaves `out`
// empty.
bool decompress_chunk(std::uint8_t mode, const std::uint8_t* in, std::size_t in_size,
                      std::uint32_t expected_out, std::vector<std::uint8_t>& out);

// Conservative working-set estimates for CLS_MEMORY / CLS_DECOMPRESSION_MEMORY.
std::uint64_t estimate_compress_memory(std::uint8_t mode, std::uint32_t mem, std::uint32_t chunk_len);
std::uint64_t estimate_decompress_memory(std::uint8_t mode, std::uint32_t mem, std::uint32_t chunk_len);

}  // namespace nz_cls
