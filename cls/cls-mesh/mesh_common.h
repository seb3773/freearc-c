/* Shared constants and small helpers for cls-mesh. */
#ifndef CLS_MESH_COMMON_H
#define CLS_MESH_COMMON_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <limits.h>
#include <vector>

namespace meshlp {

constexpr uint8_t kMagic[4] = {'M', 'S', 'H', '1'};
constexpr uint8_t kFormatVersion = 1u;
constexpr size_t kStreamHdrSize = 12u;
constexpr size_t kRecHdrSize = 20u;
constexpr size_t kPayloadHdrSize = 28u;
constexpr size_t kSpanRecSize = 16u;
constexpr size_t kViewRecSize = 48u;
constexpr size_t kB64HdrSize = 32u;

constexpr uint8_t kRecRaw = 0x00u;
constexpr uint8_t kRecMesh = 0x01u;
constexpr uint8_t kRecEnd = 0xFFu;

constexpr uint8_t kFileGltfJson = 0u;
constexpr uint8_t kFileGlb = 1u;
constexpr uint8_t kFileRawBuf = 2u;

constexpr uint8_t kViewUnfold = 1u;
constexpr uint8_t kViewEncode = 2u;

constexpr uint8_t kModeAttr = 0u;
constexpr uint8_t kModeTri = 1u;
constexpr uint8_t kModeIdx = 2u;

constexpr uint8_t kFilterNone = 0u;
constexpr uint8_t kFilterOct = 1u;
constexpr uint8_t kFilterQuat = 2u;
constexpr uint8_t kFilterExp = 3u;
constexpr uint8_t kFilterColor = 4u; /* KHR only, not supported */

/* Encoded meshopt streams we create from raw data use these pinned versions. */
constexpr int kPinnedVertexVersion = 1;
constexpr int kPinnedIndexVersion = 1;
constexpr int kVertexLevel = 2;

constexpr uint32_t kMinChunkSize = 64u * 1024u;
constexpr uint32_t kDefaultChunkSize = 128u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 512u * 1024u * 1024u;
constexpr uint64_t kMaxFileBytes = 512ull * 1024ull * 1024ull;
constexpr uint64_t kMaxViewRaw = 512ull * 1024ull * 1024ull;
/* A transformed payload holds the file spans/views plus metadata. Capping it
 * at the input size limit keeps the whole-stream memory model bounded. */
constexpr uint64_t kMaxPayloadBytes = 512ull * 1024ull * 1024ull;
constexpr uint32_t kMaxRecords = 1000000u;
constexpr size_t kIoQuantum = 16u * 1024u;
constexpr size_t kJsonLeadScan = 64u; /* glTF JSON may start with <= 63 ws */
constexpr int kMaxJsonDepth = 64;
constexpr size_t kMaxJsonNodes = 1000000u;

/* Unfolded meshopt views whose decoded size exceeds this multiple of the
 * compressed view are kept compressed: the codec stream is much denser than
 * the raw bytes, and unfolding it made downstream LZMA archives grow. */
constexpr uint64_t kUnfoldExpansionNumerator = 5u;
constexpr uint64_t kUnfoldExpansionDenominator = 2u; /* 2.5x */

enum class DecodeStatus { Ok = 0, BadData = 1, NoMemory = 2 };

struct Span {
  uint64_t off = 0;
  uint64_t len = 0;
};

inline void st16(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}

inline void st32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

inline void st64(uint8_t* p, uint64_t v) {
  st32(p, (uint32_t)v);
  st32(p + 4, (uint32_t)(v >> 32));
}

inline uint16_t ld16(const uint8_t* p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

inline uint32_t ld32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

inline uint64_t ld64(const uint8_t* p) {
  return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
}

inline void append_u8(std::vector<uint8_t>& v, uint8_t x) { v.push_back(x); }

inline void append_u32(std::vector<uint8_t>& v, uint32_t x) {
  uint8_t b[4];
  st32(b, x);
  v.insert(v.end(), b, b + 4);
}

inline void append_u64(std::vector<uint8_t>& v, uint64_t x) {
  uint8_t b[8];
  st64(b, x);
  v.insert(v.end(), b, b + 8);
}

/* CRC-32 IEEE (constexpr table, no mutable state). */
constexpr uint32_t crc32_bit(uint32_t c) {
  for (int b = 0; b < 8; b++)
    c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
  return c;
}

struct Crc32Table {
  uint32_t t[256];
  constexpr Crc32Table() : t() {
    for (uint32_t i = 0; i < 256u; i++) t[i] = crc32_bit(i);
  }
};

inline constexpr Crc32Table kCrcTable = Crc32Table();

inline uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
  uint32_t c = ~crc;
  for (size_t i = 0; i < len; i++)
    c = kCrcTable.t[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
  return ~c;
}

inline bool range_ok(uint64_t off, uint64_t len, uint64_t avail) {
  return off <= avail && len <= avail - off;
}

inline bool ranges_overlap(const std::vector<Span>& used, uint64_t off,
                           uint64_t len) {
  for (size_t i = 0; i < used.size(); i++) {
    if (off < used[i].off + used[i].len && used[i].off < off + len) return true;
  }
  return false;
}

/* GLB prefix check shared by probe, compression classification and
 * parse_glb. When at least 20 bytes are available, the first chunk header
 * must be JSON and fit inside the declared length. */
inline bool glb_prefix_ok(const uint8_t* p, size_t n, uint32_t* total_out) {
  if (n < 12u || memcmp(p, "glTF", 4) != 0) return false;
  uint32_t ver = ld32(p + 4);
  uint32_t total = ld32(p + 8);
  if (ver != 2u || total < 20u) return false;
  if (n >= 20u) {
    uint32_t clen = ld32(p + 12);
    uint32_t ctype = ld32(p + 16);
    if (ctype != 0x4E4F534Au || (uint64_t)clen > (uint64_t)total - 20u)
      return false;
  }
  if (total_out) *total_out = total;
  return true;
}

/* glTF JSON must start with '{' at or before the kJsonLeadScan prefix bound.
 * Shared by probe and compression classification. */
inline bool json_starts_object(const uint8_t* p, size_t n,
                               size_t* brace_off) {
  size_t lead = n < kJsonLeadScan ? n : kJsonLeadScan;
  size_t i = 0;
  while (i < lead && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' ||
                      p[i] == '\r'))
    i++;
  if (i < lead && p[i] == '{') {
    if (brace_off) *brace_off = i;
    return true;
  }
  return false;
}

inline int clamp_mem_i32(uint64_t bytes) {
  if (bytes > (uint64_t)INT_MAX) return INT_MAX;
  return (int)bytes;
}

inline bool bytes_contain(const uint8_t* p, size_t n, const char* needle) {
  size_t m = strlen(needle);
  if (m == 0 || n < m) return false;
  for (size_t i = 0; i + m <= n; i++)
    if (memcmp(p + i, needle, m) == 0) return true;
  return false;
}

}  // namespace meshlp

#endif /* CLS_MESH_COMMON_H */
