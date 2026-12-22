/*
 * cls-minecraftw.cpp - Native 64-bit CLS v0.11 lossless Minecraft world region
 * (.mca / .mcr) precompressor for FreeArc-c.
 *
 * Unfolds Minecraft Java Edition Anvil/McRegion files into a single contiguous,
 * Hilbert-curve-ordered (32x32) uncompressed NBT stream plus compact bit-exact
 * reconstruction metadata for downstream compressors (lzma, srep+lzma, zstd).
 *
 * Inspired by ChaoticTrials/sbk (https://github.com/ChaoticTrials/sbk, MIT),
 * reengineered for 100% bit-exact preservation using vendored preflate
 * (Apache-2.0) and LZ4 (BSD-2-Clause) from cls/third_party/.
 *
 * Supported MCA chunk compression types:
 *   1 = gzip (RFC 1952 -> preflate)
 *   2 = zlib (RFC 1950 -> preflate)
 *   3 = uncompressed raw NBT (ordered along Hilbert curve)
 *   4 = Java LZ4BlockOutputStream (MC 24w04a+ -> LZ4_decompress_safe + exact re-encode verify)
 *   * = unknown / external (stored verbatim as raw slot)
 *
 * Stream format (MCW1 v1):
 *   Stream Header (12 bytes):
 *     "MCW1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | header_crc32 (4 LE)
 *   Sequence of 20-byte-headed records until kRecEnd:
 *     kind (1): 0x00 = RAW, 0x01 = unfolded MCA, 0xFF = END
 *     flags (1): 0
 *     reserved (2): 0
 *     raw_len (4 LE): exact restored size (END: low32 total_raw)
 *     pay_len (4 LE): payload size (END: high32 total_raw)
 *     raw_crc (4 LE): IEEE CRC-32 of original bytes (END: full-stream raw CRC-32)
 *     pay_crc (4 LE): IEEE CRC-32 of payload bytes (verified BEFORE decode; END: 0)
 *
 *   kRecMca payload layout:
 *     flags (1: bit0 = hilbert) | n_chunks (2 LE, 1..1024) |
 *     data_bytes (4 LE) | meta_bytes (4 LE) |
 *     raw_hdr (8192 bytes: location table + timestamp table) |
 *     data_stream[data_bytes] | meta_stream[meta_bytes]
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <new>
#include <string>
#include <vector>

#include "cls.h"
#include "lz4.h"
#include "preflate.h"

#ifdef _WIN32
#define CLS_EXPORT extern "C" __declspec(dllexport)
#else
#define CLS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint8_t kMagic[4] = {'M', 'C', 'W', '1'};
constexpr uint8_t kFormatVersion = 1u;
constexpr size_t kStreamHdrSize = 12u;
constexpr size_t kRecHdrSize = 20u;
constexpr size_t kMcaHdrSize = 8192u;
constexpr size_t kSectorSize = 4096u;
constexpr size_t kMaxChunks = 1024u;

constexpr uint8_t kRecRaw = 0x00u;
constexpr uint8_t kRecMca = 0x01u;
constexpr uint8_t kRecEnd = 0xFFu;

constexpr uint8_t kMcaFlagHilbert = 0x01u;

/* Per-chunk meta tags (low 4 bits = kind, high bits = flags) */
constexpr uint8_t kChunkRawSlot = 0x00u;  /* exact chunk bytes (after 4B len + 1B type) */
constexpr uint8_t kChunkUncomp = 0x01u;   /* type 3: payload in data_stream */
constexpr uint8_t kChunkZlib = 0x02u;     /* type 2: zlib hdr + preflate diff + adler32 */
constexpr uint8_t kChunkGzip = 0x03u;     /* type 1: gzip hdr + preflate diff + trailer(8) */
constexpr uint8_t kChunkLz4Raw = 0x04u;   /* type 4: Java LZ4BlockOutputStream raw blocks */
constexpr uint8_t kChunkLz4Comp = 0x05u;  /* type 4: Java LZ4BlockOutputStream lz4 blocks */
constexpr uint8_t kChunkPadNonZero = 0x80u;

constexpr uint32_t kMinChunkSize = 64u * 1024u;
constexpr uint32_t kDefaultChunkSize = 64u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 512u * 1024u * 1024u;
constexpr uint32_t kMinMaxOut = 1u * 1024u * 1024u;
constexpr uint32_t kMaxMaxOut = 512u * 1024u * 1024u;
constexpr size_t kIoQuantum = 256u * 1024u;
constexpr size_t kMaxUncompChunkBytes = 32u * 1024u * 1024u;

constexpr uint8_t kLz4BlockMagic[8] = {'L', 'Z', '4', 'B', 'l', 'o', 'c', 'k'};
constexpr size_t kLz4BlockHdrLen = 21u;
constexpr uint32_t kLz4ChecksumSeed = 0x9747b28cu;
constexpr uint32_t kLz4ChecksumMask = 0x0FFFFFFFu;

struct McwOpts {
  uint32_t chunk_size;
  uint32_t maxout;
  int hilbert;
  int enable_deflate;
  int enable_lz4;
  int verify;
};

static void init_default_opts(McwOpts* o) {
  o->chunk_size = kDefaultChunkSize;
  o->maxout = 256u * 1024u * 1024u;
  o->hilbert = 1;
  o->enable_deflate = 1;
  o->enable_lz4 = 1;
  o->verify = 1;
}

static inline uint16_t ld16le(const uint8_t* p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t ld32le(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint32_t ld32be(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void st16le(uint8_t* p, uint16_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
}

static inline void st32le(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static inline void st32be(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static inline void append_u16le(std::vector<uint8_t>& v, uint16_t x) {
  uint8_t b[2];
  st16le(b, x);
  v.insert(v.end(), b, b + 2);
}

static inline void append_u32le(std::vector<uint8_t>& v, uint32_t x) {
  uint8_t b[4];
  st32le(b, x);
  v.insert(v.end(), b, b + 4);
}

/* IEEE CRC-32 (stateless table init via constant computation? Use thread-safe lazy init) */
static uint32_t crc32_byte(uint32_t idx) {
  uint32_t c = idx;
  for (int b = 0; b < 8; b++)
    c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
  return c;
}

static uint32_t crc32_ieee_update(uint32_t crc, const uint8_t* data, size_t len) {
  uint32_t table[256];
  for (uint32_t i = 0; i < 256u; i++) table[i] = crc32_byte(i);
  uint32_t c = ~crc;
  for (size_t i = 0; i < len; i++)
    c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
  return ~c;
}

/* Pure stateless XXH32 (for lz4-java LZ4BlockOutputStream checksum verification) */
static inline uint32_t rotl32(uint32_t x, int r) {
  return (x << r) | (x >> (32 - r));
}

static uint32_t xxh32_pure(const uint8_t* p, size_t len, uint32_t seed) {
  constexpr uint32_t P1 = 0x9E3779B1u;
  constexpr uint32_t P2 = 0x85EBCA77u;
  constexpr uint32_t P3 = 0xC2B2AE3Du;
  constexpr uint32_t P4 = 0x27D4EB2Fu;
  constexpr uint32_t P5 = 0x165667B1u;
  uint32_t h;
  size_t i = 0;
  if (len >= 16u) {
    uint32_t v1 = seed + P1 + P2;
    uint32_t v2 = seed + P2;
    uint32_t v3 = seed;
    uint32_t v4 = seed - P1;
    while (i + 16u <= len) {
      v1 = rotl32(v1 + ld32le(p + i) * P2, 13) * P1;
      v2 = rotl32(v2 + ld32le(p + i + 4) * P2, 13) * P1;
      v3 = rotl32(v3 + ld32le(p + i + 8) * P2, 13) * P1;
      v4 = rotl32(v4 + ld32le(p + i + 12) * P2, 13) * P1;
      i += 16u;
    }
    h = rotl32(v1, 1) + rotl32(v2, 7) + rotl32(v3, 12) + rotl32(v4, 18);
  } else {
    h = seed + P5;
  }
  h += (uint32_t)len;
  while (i + 4u <= len) {
    h = rotl32(h + ld32le(p + i) * P3, 17) * P4;
    i += 4u;
  }
  while (i < len) {
    h = rotl32(h + (uint32_t)p[i] * P5, 11) * P1;
    i++;
  }
  h ^= h >> 15;
  h *= P2;
  h ^= h >> 13;
  h *= P3;
  h ^= h >> 16;
  return h;
}

/* Order-5 Hilbert curve index for 32x32 Minecraft region chunk grid (inspired by sbk/hilbert.rs) */
static uint32_t xy_to_hilbert(uint32_t x, uint32_t z) {
  uint32_t d = 0u;
  for (uint32_t s = 16u; s > 0u; s >>= 1) {
    uint32_t rx = (x & s) ? 1u : 0u;
    uint32_t rz = (z & s) ? 1u : 0u;
    d += s * s * ((3u * rx) ^ rz);
    if (rz == 0u) {
      if (rx == 1u) {
        x = (s - 1u) - x;
        z = (s - 1u) - z;
      }
      uint32_t t = x;
      x = z;
      z = t;
    }
  }
  return d;
}

static bool ascii_ieq(const char* a, const char* b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static bool parse_bool01(const char* s, int* out) {
  if (strcmp(s, "0") == 0 || ascii_ieq(s, "false") || ascii_ieq(s, "no")) {
    *out = 0;
    return true;
  }
  if (strcmp(s, "1") == 0 || ascii_ieq(s, "true") || ascii_ieq(s, "yes")) {
    *out = 1;
    return true;
  }
  return false;
}

static bool parse_u64_size(const char* s, uint64_t* out) {
  if (!s || !*s) return false;
  uint64_t v = 0;
  size_t i = 0;
  while (s[i] >= '0' && s[i] <= '9') {
    uint64_t d = (uint64_t)(s[i] - '0');
    if (v > (UINT64_MAX - d) / 10u) return false;
    v = v * 10u + d;
    i++;
  }
  if (i == 0) return false;
  uint64_t mult = 1u;
  const char* suf = s + i;
  if (*suf == '\0') {
    mult = 1u;
  } else if (ascii_ieq(suf, "k") || ascii_ieq(suf, "kb")) {
    mult = 1024u;
  } else if (ascii_ieq(suf, "m") || ascii_ieq(suf, "mb")) {
    mult = 1024u * 1024u;
  } else if (ascii_ieq(suf, "g") || ascii_ieq(suf, "gb")) {
    mult = 1024u * 1024u * 1024u;
  } else {
    return false;
  }
  if (v > UINT64_MAX / mult) return false;
  *out = v * mult;
  return true;
}

static int parse_opts(const char* param, McwOpts* opts) {
  init_default_opts(opts);
  if (!param || !*param) return CLS_OK;
  const char* p = param;
  while (*p) {
    if (*p == ':') return CLS_ERROR_INVALID_COMPRESSOR;
    const char* start = p;
    while (*p && *p != ':') p++;
    std::string tok(start, (size_t)(p - start));
    if (*p == ':') {
      p++;
      if (!*p) return CLS_ERROR_INVALID_COMPRESSOR;
    }
    size_t eq = tok.find('=');
    if (eq == std::string::npos || eq == 0 || eq + 1 >= tok.size())
      return CLS_ERROR_INVALID_COMPRESSOR;
    std::string key = tok.substr(0, eq);
    std::string val = tok.substr(eq + 1);
    uint64_t sz = 0;
    if (ascii_ieq(key.c_str(), "b") || ascii_ieq(key.c_str(), "block")) {
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinChunkSize ||
          sz > kMaxChunkSize)
        return CLS_ERROR_INVALID_COMPRESSOR;
      opts->chunk_size = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "maxout")) {
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinMaxOut ||
          sz > kMaxMaxOut)
        return CLS_ERROR_INVALID_COMPRESSOR;
      opts->maxout = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "hilbert")) {
      if (!parse_bool01(val.c_str(), &opts->hilbert))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "deflate")) {
      if (!parse_bool01(val.c_str(), &opts->enable_deflate))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "lz4")) {
      if (!parse_bool01(val.c_str(), &opts->enable_lz4))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "verify")) {
      if (!parse_bool01(val.c_str(), &opts->verify))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else {
      return CLS_ERROR_INVALID_COMPRESSOR;
    }
  }
  return CLS_OK;
}

static std::string format_size(uint32_t v) {
  if (v != 0 && (v % (1024u * 1024u)) == 0)
    return std::to_string(v / (1024u * 1024u)) + "m";
  if (v != 0 && (v % 1024u) == 0) return std::to_string(v / 1024u) + "k";
  return std::to_string(v);
}

static std::string format_canon_opts(const McwOpts& o) {
  return "b=" + format_size(o.chunk_size) + ":maxout=" + format_size(o.maxout) +
         ":hilbert=" + std::to_string(o.hilbert) +
         ":deflate=" + std::to_string(o.enable_deflate) +
         ":lz4=" + std::to_string(o.enable_lz4) +
         ":verify=" + std::to_string(o.verify);
}

static int cls_write_all(CLS_CALLBACK cb, void* inst, const uint8_t* data,
                         size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = std::min<size_t>(len - off, (size_t)INT_MAX);
    int rc = cb(inst, CLS_FULL_WRITE, (void*)(data + off), (int)chunk);
    if (rc < 0) return rc;
    if (rc != (int)chunk) return CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int cls_read_up_to(CLS_CALLBACK cb, void* inst, std::vector<uint8_t>& out,
                          size_t max_len) {
  out.clear();
  std::vector<uint8_t> scratch(std::min<size_t>(max_len, kIoQuantum));
  while (out.size() < max_len) {
    size_t want = std::min<size_t>(max_len - out.size(), scratch.size());
    int rc = cb(inst, CLS_PARTIAL_READ, scratch.data(), (int)want);
    if (rc == CLS_ERROR_NOT_IMPLEMENTED) {
      rc = cb(inst, CLS_FULL_READ, scratch.data(), (int)want);
    }
    if (rc < 0) return rc;
    if (rc == 0) break;
    out.insert(out.end(), scratch.data(), scratch.data() + (size_t)rc);
  }
  return CLS_OK;
}

static int cls_read_exact(CLS_CALLBACK cb, void* inst, uint8_t* dst,
                          size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t want = std::min<size_t>(len - off, (size_t)INT_MAX);
    int rc = cb(inst, CLS_PARTIAL_READ, dst + off, (int)want);
    if (rc == CLS_ERROR_NOT_IMPLEMENTED) {
      rc = cb(inst, CLS_FULL_READ, dst + off, (int)want);
    }
    if (rc < 0) return rc;
    if (rc == 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
    off += (size_t)rc;
  }
  return CLS_OK;
}

static int cls_read_exact_vec(CLS_CALLBACK cb, void* inst,
                              std::vector<uint8_t>& out, size_t len) {
  out.clear();
  std::vector<uint8_t> scratch(std::min<size_t>(std::max<size_t>(len, 1u), kIoQuantum));
  while (out.size() < len) {
    size_t want = std::min<size_t>(len - out.size(), scratch.size());
    int rc = cb(inst, CLS_PARTIAL_READ, scratch.data(), (int)want);
    if (rc == CLS_ERROR_NOT_IMPLEMENTED) {
      rc = cb(inst, CLS_FULL_READ, scratch.data(), (int)want);
    }
    if (rc < 0) return rc;
    if (rc == 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
    out.insert(out.end(), scratch.data(), scratch.data() + (size_t)rc);
  }
  return CLS_OK;
}

static int emit_record(CLS_CALLBACK cb, void* inst, uint8_t kind,
                       uint32_t raw_len, const uint8_t* payload,
                       uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc) {
  uint8_t hdr[kRecHdrSize];
  memset(hdr, 0, sizeof(hdr));
  hdr[0] = kind;
  st32le(hdr + 4, raw_len);
  st32le(hdr + 8, pay_len);
  st32le(hdr + 12, raw_crc);
  st32le(hdr + 16, pay_crc);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc != CLS_OK) return rc;
  if (pay_len > 0 && payload) return cls_write_all(cb, inst, payload, pay_len);
  return CLS_OK;
}

struct ChunkEntry {
  uint32_t slot_idx;
  uint32_t hilbert;
  size_t off;
  size_t alloc;
};

static bool parse_mca_map(const uint8_t* hdr, size_t total_size,
                          std::vector<ChunkEntry>& chunks, bool strict_size) {
  chunks.clear();
  if (strict_size && total_size < kMcaHdrSize) return false;
  size_t total_sectors = total_size / kSectorSize;
  uint32_t valid_count = 0;
  uint32_t invalid_count = 0;
  bool has_sector2 = false;

  struct Span { size_t start; size_t end; };
  std::vector<Span> spans;
  spans.reserve(kMaxChunks);

  for (size_t i = 0; i < kMaxChunks; i++) {
    uint32_t entry = ld32be(hdr + i * 4u);
    if (entry == 0u) continue;
    uint32_t sec_off = entry >> 8;
    uint32_t sec_cnt = entry & 0xFFu;
    if (sec_off < 2u || sec_cnt == 0u) {
      if (strict_size) return false;
      invalid_count++;
      continue;
    }
    if (strict_size) {
      if ((uint64_t)sec_off + (uint64_t)sec_cnt > (uint64_t)total_sectors)
        return false;
      size_t s0 = (size_t)sec_off * kSectorSize;
      size_t s1 = s0 + (size_t)sec_cnt * kSectorSize;
      spans.push_back({s0, s1});
      ChunkEntry ce;
      ce.slot_idx = (uint32_t)i;
      ce.hilbert = xy_to_hilbert((uint32_t)(i & 31u), (uint32_t)(i >> 5));
      ce.off = s0;
      ce.alloc = (size_t)sec_cnt * kSectorSize;
      chunks.push_back(ce);
    } else {
      if (sec_off > 65536u) {
        invalid_count++;
      } else {
        valid_count++;
        if (sec_off == 2u) has_sector2 = true;
      }
    }
  }

  if (!strict_size) {
    return invalid_count == 0u && valid_count >= 2u && has_sector2;
  }
  if (chunks.empty()) return false;

  std::sort(spans.begin(), spans.end(),
            [](const Span& a, const Span& b) { return a.start < b.start; });
  for (size_t i = 1; i < spans.size(); i++) {
    if (spans[i].start < spans[i - 1].end) return false; /* overlapping chunks */
  }
  return true;
}

static bool parse_zlib_bounds(const uint8_t* p, size_t len, size_t* hdr_len) {
  if (len < 6u) return false;
  uint8_t cmf = p[0];
  uint8_t flg = p[1];
  if ((cmf & 0x0Fu) != 8u || (cmf >> 4) > 7u) return false;
  if ((((uint32_t)cmf << 8) + flg) % 31u != 0u) return false;
  size_t off = (flg & 0x20u) ? 6u : 2u;
  if (off + 4u > len) return false;
  *hdr_len = off;
  return true;
}

static bool parse_gzip_bounds(const uint8_t* p, size_t len, size_t* hdr_len) {
  if (len < 18u || p[0] != 0x1Fu || p[1] != 0x8Bu || p[2] != 8u) return false;
  uint8_t flg = p[3];
  if ((flg & 0xE0u) != 0u) return false;
  size_t off = 10u;
  if (flg & 0x04u) {
    if (off + 2u > len) return false;
    uint16_t xlen = ld16le(p + off);
    off += 2u;
    if (off + xlen > len) return false;
    off += xlen;
  }
  if (flg & 0x08u) {
    while (off < len && p[off] != 0u) off++;
    if (off >= len) return false;
    off++;
  }
  if (flg & 0x10u) {
    while (off < len && p[off] != 0u) off++;
    if (off >= len) return false;
    off++;
  }
  if (flg & 0x02u) {
    if (off + 2u > len) return false;
    off += 2u;
  }
  if (off + 8u > len) return false;
  *hdr_len = off;
  return true;
}

static bool is_all_zero(const uint8_t* p, size_t len) {
  for (size_t i = 0; i < len; i++) {
    if (p[i] != 0u) return false;
  }
  return true;
}

static bool try_encode_lz4_java(const uint8_t* p, size_t len,
                                std::vector<uint8_t>& unpacked_out,
                                std::vector<uint8_t>& meta_out,
                                bool& has_comp_block) {
  unpacked_out.clear();
  meta_out.clear();
  has_comp_block = false;
  size_t off = 0;
  uint32_t nblocks = 0;
  std::vector<uint8_t> tmp;

  while (off < len) {
    if (len - off < kLz4BlockHdrLen) return false;
    if (memcmp(p + off, kLz4BlockMagic, 8u) != 0) return false;
    uint8_t token = p[off + 8];
    uint8_t method = token & 0xF0u;
    uint8_t level = token & 0x0Fu;
    uint32_t comp_len = ld32le(p + off + 9);
    uint32_t decomp_len = ld32le(p + off + 13);
    uint32_t cksum = ld32le(p + off + 17);
    off += kLz4BlockHdrLen;
    if (len - off < comp_len) return false;
    uint32_t max_blk = 1u << (10u + level);
    if (decomp_len > max_blk || decomp_len > kMaxUncompChunkBytes ||
        unpacked_out.size() + decomp_len > kMaxUncompChunkBytes)
      return false;

    const uint8_t* blk = p + off;
    off += comp_len;
    if (method == 0x10u) {
      if (comp_len != decomp_len) return false;
      if ((xxh32_pure(blk, comp_len, kLz4ChecksumSeed) & kLz4ChecksumMask) !=
          cksum)
        return false;
      meta_out.push_back(token);
      append_u32le(meta_out, decomp_len);
      append_u32le(meta_out, cksum);
      unpacked_out.insert(unpacked_out.end(), blk, blk + comp_len);
    } else if (method == 0x20u) {
      if (decomp_len == 0u || comp_len == 0u) return false;
      tmp.resize(decomp_len);
      int dec = LZ4_decompress_safe((const char*)blk, (char*)tmp.data(),
                                    (int)comp_len, (int)decomp_len);
      if (dec != (int)decomp_len) return false;
      if ((xxh32_pure(tmp.data(), decomp_len, kLz4ChecksumSeed) &
           kLz4ChecksumMask) != cksum)
        return false;
      /* Verify exact re-encode with LZ4_compress_default (bit-exact guarantee) */
      int bound = LZ4_compressBound((int)decomp_len);
      std::vector<uint8_t> re((size_t)bound);
      int rec = LZ4_compress_default((const char*)tmp.data(), (char*)re.data(),
                                     (int)decomp_len, bound);
      if (rec != (int)comp_len || memcmp(re.data(), blk, comp_len) != 0)
        return false;
      has_comp_block = true;
      meta_out.push_back(token);
      append_u32le(meta_out, decomp_len);
      append_u32le(meta_out, cksum);
      unpacked_out.insert(unpacked_out.end(), tmp.begin(), tmp.end());
    } else {
      return false;
    }
    nblocks++;
    if (nblocks > 4096u) return false;
  }
  if (nblocks == 0u) return false;
  /* Prepend block count */
  std::vector<uint8_t> pref;
  append_u32le(pref, nblocks);
  pref.insert(pref.end(), meta_out.begin(), meta_out.end());
  meta_out.swap(pref);
  return true;
}

static bool decode_lz4_java(const uint8_t* meta, size_t meta_len,
                            size_t& meta_pos, const uint8_t* data,
                            size_t data_len, size_t& data_pos,
                            std::vector<uint8_t>& out) {
  out.clear();
  if (meta_len - meta_pos < 4u) return false;
  uint32_t nblocks = ld32le(meta + meta_pos);
  meta_pos += 4u;
  if (nblocks == 0u || nblocks > 4096u) return false;
  std::vector<uint8_t> re;
  for (uint32_t b = 0; b < nblocks; b++) {
    if (meta_len - meta_pos < 9u) return false;
    uint8_t token = meta[meta_pos];
    uint32_t decomp_len = ld32le(meta + meta_pos + 1);
    uint32_t cksum = ld32le(meta + meta_pos + 5);
    meta_pos += 9u;
    if (decomp_len > kMaxUncompChunkBytes || data_len - data_pos < decomp_len)
      return false;
    const uint8_t* src = data + data_pos;
    data_pos += decomp_len;
    uint8_t method = token & 0xF0u;
    uint8_t hdr[kLz4BlockHdrLen];
    memcpy(hdr, kLz4BlockMagic, 8u);
    hdr[8] = token;
    if (method == 0x10u) {
      st32le(hdr + 9, decomp_len);
      st32le(hdr + 13, decomp_len);
      st32le(hdr + 17, cksum);
      out.insert(out.end(), hdr, hdr + kLz4BlockHdrLen);
      out.insert(out.end(), src, src + decomp_len);
    } else if (method == 0x20u) {
      int bound = LZ4_compressBound((int)decomp_len);
      re.resize((size_t)bound);
      int rec = LZ4_compress_default((const char*)src, (char*)re.data(),
                                     (int)decomp_len, bound);
      if (rec <= 0) return false;
      st32le(hdr + 9, (uint32_t)rec);
      st32le(hdr + 13, decomp_len);
      st32le(hdr + 17, cksum);
      out.insert(out.end(), hdr, hdr + kLz4BlockHdrLen);
      out.insert(out.end(), re.data(), re.data() + (size_t)rec);
    } else {
      return false;
    }
  }
  return true;
}

static bool encode_mca(const uint8_t* raw, size_t raw_len, const McwOpts& opts,
                       std::vector<uint8_t>& payload) {
  payload.clear();
  if (raw_len < kMcaHdrSize || raw_len > opts.maxout) return false;
  std::vector<ChunkEntry> chunks;
  if (!parse_mca_map(raw, raw_len, chunks, true)) return false;

  if (opts.hilbert) {
    std::sort(chunks.begin(), chunks.end(),
              [](const ChunkEntry& a, const ChunkEntry& b) {
                return a.hilbert < b.hilbert;
              });
  } else {
    std::sort(chunks.begin(), chunks.end(),
              [](const ChunkEntry& a, const ChunkEntry& b) {
                return a.slot_idx < b.slot_idx;
              });
  }

  std::vector<uint8_t> data_stream;
  std::vector<uint8_t> meta_stream;
  std::vector<uint8_t> def_vec, unpacked, diff, reenc, lz4_meta;
  data_stream.reserve(std::min<size_t>(raw_len * 2u, 32u << 20));
  meta_stream.reserve(chunks.size() * 16u);

  uint32_t unfolded_count = 0;

  for (const auto& ce : chunks) {
    const uint8_t* slot = raw + ce.off;
    uint32_t clen = ld32be(slot);
    if (clen < 1u || 4u + (size_t)clen > ce.alloc) return false;
    uint8_t ctype = slot[4];
    const uint8_t* body = slot + 5;
    size_t body_len = (size_t)clen - 1u;
    size_t pad_off = 4u + (size_t)clen;
    size_t pad_len = ce.alloc - pad_off;
    bool non_zero_pad = (pad_len > 0u) && !is_all_zero(slot + pad_off, pad_len);
    uint8_t pad_flag = non_zero_pad ? kChunkPadNonZero : 0u;

    /* Record exact order index (2 bytes) + chunk len (4 bytes) + compression type (1 byte) */
    append_u16le(meta_stream, (uint16_t)ce.slot_idx);
    bool handled = false;

    if (ctype == 3u && body_len > 0u) {
      data_stream.insert(data_stream.end(), body, body + body_len);
      meta_stream.push_back(kChunkUncomp | pad_flag);
      append_u32le(meta_stream, (uint32_t)body_len);
      handled = true;
      unfolded_count++;
    } else if (ctype == 2u && opts.enable_deflate) {
      size_t hdr_len = 0;
      if (parse_zlib_bounds(body, body_len, &hdr_len)) {
        size_t def_len = body_len - hdr_len - 4u;
        def_vec.assign(body + hdr_len, body + hdr_len + def_len);
        unpacked.clear();
        diff.clear();
        if (preflate_decode(unpacked, diff, def_vec) &&
            unpacked.size() <= kMaxUncompChunkBytes &&
            diff.size() <= 65535u && hdr_len <= 16u) {
          reenc.clear();
          if (preflate_reencode(reenc, diff, unpacked) &&
              reenc.size() == def_len &&
              memcmp(reenc.data(), def_vec.data(), def_len) == 0) {
            data_stream.insert(data_stream.end(), unpacked.begin(),
                               unpacked.end());
            meta_stream.push_back(kChunkZlib | pad_flag);
            meta_stream.push_back((uint8_t)hdr_len);
            meta_stream.insert(meta_stream.end(), body, body + hdr_len);
            meta_stream.insert(meta_stream.end(), body + hdr_len + def_len,
                               body + body_len); /* 4B adler32 */
            append_u32le(meta_stream, (uint32_t)unpacked.size());
            append_u16le(meta_stream, (uint16_t)diff.size());
            meta_stream.insert(meta_stream.end(), diff.begin(), diff.end());
            handled = true;
            unfolded_count++;
          }
        }
      }
    } else if (ctype == 1u && opts.enable_deflate) {
      size_t hdr_len = 0;
      if (parse_gzip_bounds(body, body_len, &hdr_len)) {
        size_t def_len = body_len - hdr_len - 8u;
        def_vec.assign(body + hdr_len, body + hdr_len + def_len);
        unpacked.clear();
        diff.clear();
        if (preflate_decode(unpacked, diff, def_vec) &&
            unpacked.size() <= kMaxUncompChunkBytes &&
            diff.size() <= 65535u && hdr_len <= 65535u) {
          reenc.clear();
          if (preflate_reencode(reenc, diff, unpacked) &&
              reenc.size() == def_len &&
              memcmp(reenc.data(), def_vec.data(), def_len) == 0) {
            data_stream.insert(data_stream.end(), unpacked.begin(),
                               unpacked.end());
            meta_stream.push_back(kChunkGzip | pad_flag);
            append_u16le(meta_stream, (uint16_t)hdr_len);
            meta_stream.insert(meta_stream.end(), body, body + hdr_len);
            meta_stream.insert(meta_stream.end(), body + hdr_len + def_len,
                               body + body_len); /* 8B crc32+isize */
            append_u32le(meta_stream, (uint32_t)unpacked.size());
            append_u16le(meta_stream, (uint16_t)diff.size());
            meta_stream.insert(meta_stream.end(), diff.begin(), diff.end());
            handled = true;
            unfolded_count++;
          }
        }
      }
    } else if (ctype == 4u && opts.enable_lz4 && body_len > 0u) {
      bool has_comp = false;
      if (try_encode_lz4_java(body, body_len, unpacked, lz4_meta, has_comp)) {
        data_stream.insert(data_stream.end(), unpacked.begin(), unpacked.end());
        meta_stream.push_back((has_comp ? kChunkLz4Comp : kChunkLz4Raw) |
                              pad_flag);
        append_u32le(meta_stream, (uint32_t)lz4_meta.size());
        meta_stream.insert(meta_stream.end(), lz4_meta.begin(), lz4_meta.end());
        handled = true;
        unfolded_count++;
      }
    }

    if (!handled) {
      meta_stream.push_back(kChunkRawSlot | pad_flag);
      append_u32le(meta_stream, clen);
      meta_stream.push_back(ctype);
      meta_stream.insert(meta_stream.end(), body, body + body_len);
    }
    if (non_zero_pad) {
      append_u32le(meta_stream, (uint32_t)pad_len);
      meta_stream.insert(meta_stream.end(), slot + pad_off, slot + ce.alloc);
    }
  }

  if (unfolded_count == 0u) return false;

  /* Preserve any unreferenced sector gaps and non-sector-aligned trailing bytes */
  std::vector<uint8_t> occupied(raw_len / kSectorSize, 0u);
  occupied[0] = 1u;
  occupied[1] = 1u;
  for (const auto& ce : chunks) {
    size_t s0 = ce.off / kSectorSize;
    size_t sc = ce.alloc / kSectorSize;
    for (size_t s = s0; s < s0 + sc; s++) occupied[s] = 1u;
  }
  std::vector<uint8_t> gap_blob;
  uint32_t gap_count = 0;
  size_t s = 0;
  size_t nsec = occupied.size();
  while (s < nsec) {
    if (occupied[s]) { s++; continue; }
    size_t s0 = s;
    while (s < nsec && !occupied[s]) s++;
    size_t off = s0 * kSectorSize;
    size_t len = (s - s0) * kSectorSize;
    bool az = is_all_zero(raw + off, len);
    append_u32le(gap_blob, (uint32_t)off);
    append_u32le(gap_blob, (uint32_t)len);
    gap_blob.push_back(az ? 0u : 1u);
    if (!az) gap_blob.insert(gap_blob.end(), raw + off, raw + off + len);
    gap_count++;
  }
  size_t tail_off = nsec * kSectorSize;
  size_t tail_len = raw_len - tail_off;
  append_u32le(meta_stream, gap_count);
  meta_stream.insert(meta_stream.end(), gap_blob.begin(), gap_blob.end());
  append_u32le(meta_stream, (uint32_t)tail_len);
  if (tail_len > 0u) meta_stream.insert(meta_stream.end(), raw + tail_off, raw + raw_len);

  if (data_stream.size() > opts.maxout || meta_stream.size() > opts.maxout)
    return false;
  uint64_t total_pay = 11u + kMcaHdrSize + data_stream.size() + meta_stream.size();
  if (total_pay > UINT32_MAX || total_pay > (uint64_t)opts.maxout * 2u)
    return false;

  payload.reserve((size_t)total_pay);
  payload.push_back(opts.hilbert ? kMcaFlagHilbert : 0u);
  append_u16le(payload, (uint16_t)chunks.size());
  append_u32le(payload, (uint32_t)data_stream.size());
  append_u32le(payload, (uint32_t)meta_stream.size());
  payload.insert(payload.end(), raw, raw + kMcaHdrSize);
  payload.insert(payload.end(), data_stream.begin(), data_stream.end());
  payload.insert(payload.end(), meta_stream.begin(), meta_stream.end());
  return true;
}

static bool decode_mca(const uint8_t* payload, size_t pay_len,
                       size_t expected_raw_len, const McwOpts& opts,
                       std::vector<uint8_t>& out) {
  out.clear();
  if (expected_raw_len < kMcaHdrSize || expected_raw_len > opts.maxout)
    return false;
  if (pay_len < 11u + kMcaHdrSize) return false;
  uint8_t flags = payload[0];
  if ((flags & ~kMcaFlagHilbert) != 0u) return false;
  uint16_t n_chunks = ld16le(payload + 1);
  uint32_t data_bytes = ld32le(payload + 3);
  uint32_t meta_bytes = ld32le(payload + 7);
  if (n_chunks == 0u || n_chunks > kMaxChunks) return false;
  if (11u + kMcaHdrSize + (uint64_t)data_bytes + (uint64_t)meta_bytes !=
      (uint64_t)pay_len)
    return false;

  const uint8_t* raw_hdr = payload + 11;
  const uint8_t* data = raw_hdr + kMcaHdrSize;
  const uint8_t* meta = data + data_bytes;

  std::vector<ChunkEntry> map_chunks;
  if (!parse_mca_map(raw_hdr, expected_raw_len, map_chunks, true)) return false;
  if (map_chunks.size() != n_chunks) return false;

  ChunkEntry by_slot[kMaxChunks];
  bool slot_present[kMaxChunks];
  memset(slot_present, 0, sizeof(slot_present));
  for (const auto& ce : map_chunks) {
    by_slot[ce.slot_idx] = ce;
    slot_present[ce.slot_idx] = true;
  }

  out.assign(expected_raw_len, 0u);
  memcpy(out.data(), raw_hdr, kMcaHdrSize);

  size_t dp = 0, mp = 0;
  std::vector<uint8_t> unpacked_vec, diff_vec, reenc, lz4_out;

  for (uint16_t i = 0; i < n_chunks; i++) {
    if (meta_bytes - mp < 3u) return false;
    uint16_t slot_idx = ld16le(meta + mp);
    uint8_t tag = meta[mp + 2];
    mp += 3u;
    if (slot_idx >= kMaxChunks || !slot_present[slot_idx]) return false;
    slot_present[slot_idx] = false;
    const ChunkEntry& ce = by_slot[slot_idx];
    uint8_t kind = tag & 0x0Fu;
    bool non_zero_pad = (tag & kChunkPadNonZero) != 0u;
    if ((tag & ~0x8Fu) != 0u) return false;

    uint8_t* dst = out.data() + ce.off;
    size_t clen = 0;

    if (kind == kChunkRawSlot) {
      if (meta_bytes - mp < 5u) return false;
      clen = ld32le(meta + mp);
      uint8_t ctype = meta[mp + 4];
      mp += 5u;
      if (clen < 1u || 4u + clen > ce.alloc || meta_bytes - mp < clen - 1u)
        return false;
      st32be(dst, (uint32_t)clen);
      dst[4] = ctype;
      memcpy(dst + 5, meta + mp, clen - 1u);
      mp += clen - 1u;
    } else if (kind == kChunkUncomp) {
      if (meta_bytes - mp < 4u) return false;
      uint32_t ulen = ld32le(meta + mp);
      mp += 4u;
      if (data_bytes - dp < ulen || 5u + (size_t)ulen > ce.alloc) return false;
      clen = 1u + (size_t)ulen;
      st32be(dst, (uint32_t)clen);
      dst[4] = 3u;
      memcpy(dst + 5, data + dp, ulen);
      dp += ulen;
    } else if (kind == kChunkZlib) {
      if (meta_bytes - mp < 1u) return false;
      size_t hdr_len = meta[mp++];
      if (hdr_len > 16u || meta_bytes - mp < hdr_len + 4u + 4u + 2u) return false;
      const uint8_t* zhdr = meta + mp; mp += hdr_len;
      const uint8_t* adler = meta + mp; mp += 4u;
      uint32_t ulen = ld32le(meta + mp); mp += 4u;
      uint16_t dlen = ld16le(meta + mp); mp += 2u;
      if (ulen > kMaxUncompChunkBytes || data_bytes - dp < ulen ||
          meta_bytes - mp < dlen)
        return false;
      unpacked_vec.assign(data + dp, data + dp + ulen); dp += ulen;
      diff_vec.assign(meta + mp, meta + mp + dlen); mp += dlen;
      reenc.clear();
      if (!preflate_reencode(reenc, diff_vec, unpacked_vec)) return false;
      clen = 1u + hdr_len + reenc.size() + 4u;
      if (4u + clen > ce.alloc) return false;
      st32be(dst, (uint32_t)clen);
      dst[4] = 2u;
      memcpy(dst + 5, zhdr, hdr_len);
      memcpy(dst + 5 + hdr_len, reenc.data(), reenc.size());
      memcpy(dst + 5 + hdr_len + reenc.size(), adler, 4u);
    } else if (kind == kChunkGzip) {
      if (meta_bytes - mp < 2u) return false;
      size_t hdr_len = ld16le(meta + mp); mp += 2u;
      if (meta_bytes - mp < hdr_len + 8u + 4u + 2u) return false;
      const uint8_t* ghdr = meta + mp; mp += hdr_len;
      const uint8_t* gtrl = meta + mp; mp += 8u;
      uint32_t ulen = ld32le(meta + mp); mp += 4u;
      uint16_t dlen = ld16le(meta + mp); mp += 2u;
      if (ulen > kMaxUncompChunkBytes || data_bytes - dp < ulen ||
          meta_bytes - mp < dlen)
        return false;
      unpacked_vec.assign(data + dp, data + dp + ulen); dp += ulen;
      diff_vec.assign(meta + mp, meta + mp + dlen); mp += dlen;
      reenc.clear();
      if (!preflate_reencode(reenc, diff_vec, unpacked_vec)) return false;
      clen = 1u + hdr_len + reenc.size() + 8u;
      if (4u + clen > ce.alloc) return false;
      st32be(dst, (uint32_t)clen);
      dst[4] = 1u;
      memcpy(dst + 5, ghdr, hdr_len);
      memcpy(dst + 5 + hdr_len, reenc.data(), reenc.size());
      memcpy(dst + 5 + hdr_len + reenc.size(), gtrl, 8u);
    } else if (kind == kChunkLz4Raw || kind == kChunkLz4Comp) {
      if (meta_bytes - mp < 4u) return false;
      uint32_t lmlen = ld32le(meta + mp); mp += 4u;
      if (meta_bytes - mp < lmlen) return false;
      size_t sub_pos = 0;
      if (!decode_lz4_java(meta + mp, lmlen, sub_pos, data, data_bytes, dp,
                           lz4_out) ||
          sub_pos != lmlen)
        return false;
      mp += lmlen;
      clen = 1u + lz4_out.size();
      if (4u + clen > ce.alloc) return false;
      st32be(dst, (uint32_t)clen);
      dst[4] = 4u;
      memcpy(dst + 5, lz4_out.data(), lz4_out.size());
    } else {
      return false;
    }

    size_t pad_off = 4u + clen;
    size_t pad_len = ce.alloc - pad_off;
    if (non_zero_pad) {
      if (meta_bytes - mp < 4u) return false;
      uint32_t plen = ld32le(meta + mp); mp += 4u;
      if (plen != pad_len || meta_bytes - mp < plen) return false;
      memcpy(dst + pad_off, meta + mp, plen);
      mp += plen;
    }
  }

  /* Restore gaps and tail */
  if (meta_bytes - mp < 4u) return false;
  uint32_t gap_count = ld32le(meta + mp); mp += 4u;
  for (uint32_t g = 0; g < gap_count; g++) {
    if (meta_bytes - mp < 9u) return false;
    uint32_t goff = ld32le(meta + mp);
    uint32_t glen = ld32le(meta + mp + 4);
    uint8_t gflag = meta[mp + 8];
    mp += 9u;
    if ((uint64_t)goff + (uint64_t)glen > expected_raw_len) return false;
    if (gflag == 1u) {
      if (meta_bytes - mp < glen) return false;
      memcpy(out.data() + goff, meta + mp, glen);
      mp += glen;
    } else if (gflag != 0u) {
      return false;
    }
  }
  if (meta_bytes - mp < 4u) return false;
  uint32_t tail_len = ld32le(meta + mp); mp += 4u;
  if (tail_len > expected_raw_len || meta_bytes - mp != tail_len) return false;
  if (tail_len > 0u) {
    memcpy(out.data() + (expected_raw_len - tail_len), meta + mp, tail_len);
  }
  return dp == data_bytes;
}

static int do_compress(CLS_CALLBACK cb, void* inst, const McwOpts& opts) {
  uint8_t shdr[kStreamHdrSize];
  memset(shdr, 0, sizeof(shdr));
  memcpy(shdr, kMagic, 4u);
  shdr[4] = kFormatVersion;
  st32le(shdr + 8, crc32_ieee_update(0u, shdr, 8u));
  int rc = cls_write_all(cb, inst, shdr, sizeof(shdr));
  if (rc != CLS_OK) return rc;

  std::vector<uint8_t> chunk, payload, check;
  uint64_t total_raw = 0;
  uint32_t total_crc = 0;

  for (;;) {
    rc = cls_read_up_to(cb, inst, chunk, opts.chunk_size);
    if (rc != CLS_OK) return rc;
    if (chunk.empty()) break;

    uint32_t rlen = (uint32_t)chunk.size();
    uint32_t rcrc = crc32_ieee_update(0u, chunk.data(), chunk.size());
    total_raw += rlen;
    total_crc = crc32_ieee_update(total_crc, chunk.data(), chunk.size());

    bool ok = encode_mca(chunk.data(), chunk.size(), opts, payload);
    if (ok && opts.verify) {
      ok = decode_mca(payload.data(), payload.size(), chunk.size(), opts, check) &&
           check.size() == chunk.size() &&
           memcmp(check.data(), chunk.data(), chunk.size()) == 0;
    }
    if (ok) {
      uint32_t pcrc = crc32_ieee_update(0u, payload.data(), payload.size());
      rc = emit_record(cb, inst, kRecMca, rlen, payload.data(),
                       (uint32_t)payload.size(), rcrc, pcrc);
    } else {
      rc = emit_record(cb, inst, kRecRaw, rlen, chunk.data(), rlen, rcrc, rcrc);
    }
    if (rc != CLS_OK) return rc;
  }
  return emit_record(cb, inst, kRecEnd, (uint32_t)(total_raw & 0xFFFFFFFFu),
                     NULL, (uint32_t)(total_raw >> 32), total_crc, 0u);
}

static int do_decompress(CLS_CALLBACK cb, void* inst, const McwOpts& opts) {
  uint8_t shdr[kStreamHdrSize];
  int rc = cls_read_exact(cb, inst, shdr, sizeof(shdr));
  if (rc != CLS_OK) return rc;
  if (memcmp(shdr, kMagic, 4u) != 0 || shdr[4] != kFormatVersion ||
      shdr[5] != 0u || shdr[6] != 0u || shdr[7] != 0u ||
      ld32le(shdr + 8) != crc32_ieee_update(0u, shdr, 8u)) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }

  std::vector<uint8_t> payload, decoded;
  uint64_t total_raw = 0;
  uint32_t total_crc = 0;

  for (;;) {
    uint8_t rhdr[kRecHdrSize];
    rc = cls_read_exact(cb, inst, rhdr, sizeof(rhdr));
    if (rc != CLS_OK) return rc;
    uint8_t kind = rhdr[0];
    if (rhdr[1] != 0u || rhdr[2] != 0u || rhdr[3] != 0u)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    uint32_t rlen = ld32le(rhdr + 4);
    uint32_t plen = ld32le(rhdr + 8);
    uint32_t rcrc = ld32le(rhdr + 12);
    uint32_t pcrc = ld32le(rhdr + 16);

    if (kind == kRecEnd) {
      uint64_t exp_total = (uint64_t)rlen | ((uint64_t)plen << 32);
      if (exp_total != total_raw || pcrc != 0u || (opts.verify && rcrc != total_crc))
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint8_t extra = 0;
      int tr = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (tr == CLS_ERROR_NOT_IMPLEMENTED) tr = cb(inst, CLS_FULL_READ, &extra, 1);
      if (tr < 0) return tr;
      if (tr != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    } else if (kind == kRecRaw) {
      if (rlen != plen || rcrc != pcrc || rlen > opts.maxout)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      rc = cls_read_exact_vec(cb, inst, decoded, rlen);
      if (rc != CLS_OK) return rc;
      if (opts.verify && crc32_ieee_update(0u, decoded.data(), rlen) != rcrc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (rlen > 0u) {
        rc = cls_write_all(cb, inst, decoded.data(), rlen);
        if (rc != CLS_OK) return rc;
      }
      total_raw += rlen;
      total_crc = crc32_ieee_update(total_crc, decoded.data(), rlen);
    } else if (kind == kRecMca) {
      if (rlen > opts.maxout || (uint64_t)plen > (uint64_t)opts.maxout * 2u ||
          plen < 11u + kMcaHdrSize)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      rc = cls_read_exact_vec(cb, inst, payload, plen);
      if (rc != CLS_OK) return rc;
      if (crc32_ieee_update(0u, payload.data(), plen) != pcrc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (!decode_mca(payload.data(), plen, rlen, opts, decoded))
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (opts.verify && crc32_ieee_update(0u, decoded.data(), rlen) != rcrc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      rc = cls_write_all(cb, inst, decoded.data(), rlen);
      if (rc != CLS_OK) return rc;
      total_raw += rlen;
      total_crc = crc32_ieee_update(total_crc, decoded.data(), rlen);
    } else {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
  }
}

static int do_probe(CLS_CALLBACK cb, void* inst) {
  std::vector<uint8_t> buf;
  int rc = cls_read_up_to(cb, inst, buf, kMcaHdrSize);
  if (rc < 0) return rc;
  if (buf.size() < 4096u) return 0;
  std::vector<ChunkEntry> dummy;
  return parse_mca_map(buf.data(), buf.size(), dummy, false) ? 90 : 0;
}

static int load_opts(CLS_CALLBACK cb, void* inst, McwOpts* opts) {
  char param[CLS_MAX_PARAMSTR_SIZE];
  memset(param, 0, sizeof(param));
  int rc = cb(inst, CLS_GET_PARAMSTR, param, sizeof(param));
  if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
  return parse_opts(param, opts);
}

static int clamped_i32(uint64_t v) {
  return (v > (uint64_t)INT_MAX) ? INT_MAX : (int)v;
}

}  // namespace

CLS_EXPORT int __cdecl ClsMain(int operation, CLS_CALLBACK callback,
                               void* instance) {
  if (!callback) return CLS_ERROR_GENERAL;
  try {
    switch (operation) {
      case CLS_INIT: {
        callback(instance, CLS_ID, (void*)"minecraftw", 0);
        callback(instance, CLS_VERSION, (void*)"1.0.0", 0);
        callback(instance, CLS_THREAD_SAFE, NULL, 1);
        int sm = callback(
            instance, CLS_STREAM_MODE, NULL,
            CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC);
        if (sm < 0 && sm != CLS_ERROR_NOT_IMPLEMENTED) return sm;
        return CLS_OK;
      }
      case CLS_DONE:
      case CLS_FLUSH:
        return CLS_OK;
      case CLS_PROBE:
        return do_probe(callback, instance);
      case CLS_PREPARE_METHOD: {
        McwOpts opts;
        int rc = load_opts(callback, instance, &opts);
        if (rc != CLS_OK) return rc;
        std::string canon = format_canon_opts(opts);
        int sp = callback(instance, CLS_SET_PARAMSTR, (void*)canon.c_str(), 0);
        if (sp < 0 && sp != CLS_ERROR_NOT_IMPLEMENTED) return sp;
        uint64_t mem = (uint64_t)opts.chunk_size * 4u + (32u << 20);
        uint64_t dmem = (uint64_t)opts.chunk_size * 3u + (32u << 20);
        callback(instance, CLS_BLOCK, NULL, clamped_i32(opts.chunk_size));
        callback(instance, CLS_MEMORY, NULL, clamped_i32(mem));
        callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, clamped_i32(dmem));
        callback(instance, CLS_EXPAND_DATA, NULL, 1);
        return CLS_OK;
      }
      case CLS_COMPRESS: {
        McwOpts opts;
        int rc = load_opts(callback, instance, &opts);
        if (rc != CLS_OK) return rc;
        return do_compress(callback, instance, opts);
      }
      case CLS_DECOMPRESS: {
        McwOpts opts;
        int rc = load_opts(callback, instance, &opts);
        if (rc != CLS_OK) return rc;
        return do_decompress(callback, instance, opts);
      }
      default:
        return CLS_ERROR_NOT_IMPLEMENTED;
    }
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}

