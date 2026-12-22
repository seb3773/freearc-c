// nest_common.hpp - shared constants, helpers, options and recipe node tags
// for cls-nest (CLS v0.10 recursive bit-exact precompressor).
#ifndef NEST_COMMON_HPP
#define NEST_COMMON_HPP

#include <ctype.h>
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "cls.h"

#ifdef _WIN32
#define NEST_EXPORT extern "C" __declspec(dllexport)
#else
#define NEST_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace nest {

using Bytes = std::vector<uint8_t>;

/* ---- limits ------------------------------------------------------------ */
constexpr uint32_t kMinChunkSize = 64u * 1024u;
constexpr uint32_t kDefaultChunkSize = 64u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 256u * 1024u * 1024u;

constexpr int kMinDepth = 1;
constexpr int kDefaultDepth = 4;
constexpr int kMaxDepth = 8;

constexpr uint64_t kMinMaxExp = 1ULL << 20;
constexpr uint64_t kDefaultMaxExp = 256ULL << 20;
constexpr uint64_t kMaxMaxExp = 512ULL << 20;
constexpr uint64_t kHardBudgetCap = 512ULL << 20;
constexpr uint64_t kMinDecodeBudget = 64ULL << 20;

constexpr uint32_t kMaxPayload = 512u * 1024u * 1024u;
constexpr uint32_t kMaxRecipe = 128u * 1024u * 1024u;
constexpr size_t kIoQuantum = 256u * 1024u;

constexpr int kMaxRecipeDepth = 128;
constexpr uint32_t kMaxRecipeNodes = 4000000u;
constexpr uint32_t kMaxConcatChildren = 1000000u;

/* ---- recipe node tags -------------------------------------------------- */
enum : uint8_t {
  kTagRef = 0x00,     /* REF(stream_id, offset, length) */
  kTagConcat = 0x01,  /* CONCAT(n, children...) */
  kTagDeflate = 0x02, /* DEFLATE(plain_child, diff_child) */
  kTagPngIdat = 0x03, /* PNG_IDAT(n, sizes[n], hdr[2], adler[4], deflate_child) */
  kTagBrunsli = 0x04, /* BRUNSLI(flags, coded_child) */
  kTagZstd = 0x05,    /* ZSTD_FRAME(flags, level, plain_child) */
  kTagEmpty = 0x06,   /* EMPTY */
  kTagBase85 = 0x07,  /* BASE85(flags, wrap_col_u16, plain_child) */
  kTagLzw = 0x08,     /* LZW_Z(hdr_flags, plain_child) */
  kTagPcxRle = 0x09,  /* PCX_RLE(row_bytes_u32, hdr_child, plain_child, tail_child) */
  kTagEol = 0x0A,     /* EOL_CRLF(meta_child, lf_child) */
  kTagSwap16 = 0x0B   /* SWAP16(child) */
};

struct RefInfo {
  uint8_t sid;
  uint32_t off;
  uint32_t len;
};

/* ---- little/big endian helpers ----------------------------------------- */
static inline void st32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static inline uint16_t ld16(const uint8_t* p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t ld32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint32_t ld32be(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void st32be(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static inline void append_u32(Bytes& v, uint32_t x) {
  uint8_t b[4];
  st32(b, x);
  v.insert(v.end(), b, b + 4);
}

/* ---- thread-safe CRC-32 (IEEE 802.3, reflected) ------------------------ */
struct Crc32Table {
  uint32_t t[256];
  constexpr Crc32Table() : t{} {
    for (uint32_t i = 0; i < 256u; i++) {
      uint32_t c = i;
      for (int b = 0; b < 8; b++)
        c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
      t[i] = c;
    }
  }
};

static constexpr Crc32Table kCrcTable{};

static inline uint32_t crc32_update(uint32_t crc, const uint8_t* data,
                                    size_t len) {
  uint32_t c = ~crc;
  for (size_t i = 0; i < len; i++)
    c = kCrcTable.t[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
  return ~c;
}

/* ---- Adler-32 ---------------------------------------------------------- */
static inline uint32_t adler32_calc(const uint8_t* data, size_t len) {
  uint32_t a = 1, b = 0;
  size_t i = 0;
  while (i < len) {
    size_t n = std::min<size_t>(len - i, 5552u);
    for (size_t k = 0; k < n; k++) {
      a += data[i + k];
      b += a;
    }
    a %= 65521u;
    b %= 65521u;
    i += n;
  }
  return (b << 16) | a;
}

/* ---- recipe node builders (prefix serialization) ----------------------- */
static inline Bytes mk_empty_node() { return Bytes{kTagEmpty}; }

static inline Bytes mk_ref_node(uint8_t sid, uint32_t off, uint32_t len) {
  Bytes b;
  b.reserve(10);
  b.push_back(kTagRef);
  b.push_back(sid);
  append_u32(b, off);
  append_u32(b, len);
  return b;
}

static inline Bytes mk_concat(std::vector<Bytes> parts) {
  if (parts.empty()) return mk_empty_node();
  if (parts.size() == 1) return std::move(parts[0]);
  size_t total = 1 + 4;
  for (const Bytes& p : parts) total += p.size();
  Bytes out;
  out.reserve(total);
  out.push_back(kTagConcat);
  append_u32(out, (uint32_t)parts.size());
  for (const Bytes& p : parts) out.insert(out.end(), p.begin(), p.end());
  return out;
}

/* ---- options ----------------------------------------------------------- */
struct NestOpts {
  uint32_t chunk_size = kDefaultChunkSize;
  int depth = kDefaultDepth;
  uint64_t max_exp = kDefaultMaxExp;
  int zip = 1;
  int gz = 1;
  int tar = 1;
  int png = 1;
  int zstd = 1;
  int jpeg = 1;
  int verify = 1;
  int flat = 0;
  int brotli = 0;
  int base85 = 1;
  int lzw = 1;
  int rle = 1;
  int eol = 0;
  int swap16 = 0;
};

static inline bool ascii_ieq(const char* a, const char* b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static inline bool parse_u64_size(const char* raw, uint64_t* out) {
  if (!raw || !isdigit((unsigned char)*raw)) return false;
  uint64_t val = 0;
  const char* p = raw;
  while (isdigit((unsigned char)*p)) {
    uint64_t d = (uint64_t)(*p - '0');
    if (val > (UINT64_MAX - d) / 10u) return false;
    val = val * 10u + d;
    p++;
  }
  uint64_t mult = 1u;
  if (*p != '\0') {
    if (ascii_ieq(p, "k"))
      mult = 1024u;
    else if (ascii_ieq(p, "m"))
      mult = 1024u * 1024u;
    else
      return false;
  }
  if (val > UINT64_MAX / mult) return false;
  *out = val * mult;
  return true;
}

static inline bool parse_bool01(const char* v, int* out) {
  if (strcmp(v, "0") == 0) {
    *out = 0;
    return true;
  }
  if (strcmp(v, "1") == 0) {
    *out = 1;
    return true;
  }
  return false;
}

static inline bool parse_int_range(const char* v, int lo, int hi, int* out) {
  if (!v || !isdigit((unsigned char)*v)) return false;
  long x = 0;
  for (const char* p = v; *p; p++) {
    if (!isdigit((unsigned char)*p)) return false;
    if (x > 1000000) return false;
    x = x * 10 + (*p - '0');
  }
  if (x < lo || x > hi) return false;
  *out = (int)x;
  return true;
}

static inline int parse_params(const char* raw, NestOpts* opts) {
  NestOpts o;
  if (raw && *raw) {
    std::string s(raw);
    size_t pos = 0;
    for (;;) {
      size_t sep = s.find(':', pos);
      if (sep == std::string::npos) sep = s.size();
      // Reject empty segments: leading ':', double '::', trailing ':'.
      if (sep == pos) return CLS_ERROR_INVALID_COMPRESSOR;
      std::string tok = s.substr(pos, sep - pos);
      size_t eq = tok.find('=');
      if (eq == std::string::npos) return CLS_ERROR_INVALID_COMPRESSOR;
      std::string key = tok.substr(0, eq);
      std::string val = tok.substr(eq + 1);
      if (key.empty() || val.empty()) return CLS_ERROR_INVALID_COMPRESSOR;
      if (ascii_ieq(key.c_str(), "b")) {
        uint64_t sz = 0;
        if (!parse_u64_size(val.c_str(), &sz) || sz < kMinChunkSize ||
            sz > kMaxChunkSize)
          return CLS_ERROR_INVALID_COMPRESSOR;
        o.chunk_size = (uint32_t)sz;
      } else if (ascii_ieq(key.c_str(), "depth")) {
        if (!parse_int_range(val.c_str(), kMinDepth, kMaxDepth, &o.depth))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "maxexp")) {
        uint64_t sz = 0;
        if (!parse_u64_size(val.c_str(), &sz) || sz < kMinMaxExp ||
            sz > kMaxMaxExp)
          return CLS_ERROR_INVALID_COMPRESSOR;
        o.max_exp = sz;
      } else if (ascii_ieq(key.c_str(), "zip")) {
        if (!parse_bool01(val.c_str(), &o.zip))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "gz")) {
        if (!parse_bool01(val.c_str(), &o.gz))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "tar")) {
        if (!parse_bool01(val.c_str(), &o.tar))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "png")) {
        if (!parse_bool01(val.c_str(), &o.png))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "zstd")) {
        if (!parse_bool01(val.c_str(), &o.zstd))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "jpeg")) {
        if (!parse_bool01(val.c_str(), &o.jpeg))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "verify")) {
        if (!parse_bool01(val.c_str(), &o.verify))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "flat")) {
        if (!parse_bool01(val.c_str(), &o.flat))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "brotli")) {
        if (!parse_bool01(val.c_str(), &o.brotli))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "base85")) {
        if (!parse_bool01(val.c_str(), &o.base85))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "lzw")) {
        if (!parse_bool01(val.c_str(), &o.lzw))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "rle")) {
        if (!parse_bool01(val.c_str(), &o.rle))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "eol")) {
        if (!parse_bool01(val.c_str(), &o.eol))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else if (ascii_ieq(key.c_str(), "swap16")) {
        if (!parse_bool01(val.c_str(), &o.swap16))
          return CLS_ERROR_INVALID_COMPRESSOR;
      } else {
        return CLS_ERROR_INVALID_COMPRESSOR;
      }
      if (sep == s.size()) break;
      pos = sep + 1;
    }
  }
  *opts = o;
  return CLS_OK;
}

static inline uint64_t decode_budget(uint64_t raw_len) {
  uint64_t b = 32ULL * raw_len;
  if (b < kMinDecodeBudget) b = kMinDecodeBudget;
  if (b > kHardBudgetCap) b = kHardBudgetCap;
  return b;
}

}  // namespace nest

#endif  // NEST_COMMON_HPP
