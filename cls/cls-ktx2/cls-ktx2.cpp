/*
 * cls-ktx2.cpp - Native 64-bit CLS v0.11 lossless KTX2 supercompression unfolder
 * for FreeArc-c.
 *
 * KTX2 (Khronos / glTF) stores each mip level independently. Schemes 2
 * (Zstandard) and 3 (ZLIB) hide the inflated block or pixel bytes from the
 * downstream compressor. This plugin inflates those levels, keeps the original
 * header / DFD / KVD / SGD / padding, and records enough information to rebuild
 * the original supercompressed bytes bit-exactly.
 *
 * Reconstruction:
 *   - Zstd: re-encode with ZSTD_compressCCtx (same API as libktx) and keep the
 *     level only when the frame matches the original bytes.
 *   - ZLIB: re-encode with compress2 and keep the level only on an exact match.
 *   - Otherwise the original compressed level bytes are stored verbatim.
 * BasisLZ (scheme 1) and uncompressed KTX2 (scheme 0) are copied through.
 * Basis Universal payloads are never transcoded or re-encoded.
 *
 * Stream format (KT2P v1):
 *   "KT2P" | version=1 | flags=0 | reserved=0 | header_crc32
 *   records of 20-byte headers until END, same layout as cls-cso CSO1.
 *
 * Unfolded payload:
 *   orig_len, nlevels, scheme, nspans
 *   span table (off,len) * nspans, then concatenated non-level bytes
 *   per level: offset, byteLength, uncompressedByteLength, mode, param, data
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <cstddef>
#include <new>
#include <string>
#include <vector>

#include "cls.h"
#include "../cls_crc32.h"
#ifndef ZSTD_STATIC_LINKING_ONLY
#define ZSTD_STATIC_LINKING_ONLY
#endif
#include "zstd.h"
#include "zlib.h"
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#include "miniz.h"

#ifdef _WIN32
#define CLS_EXPORT extern "C" __declspec(dllexport)
#else
#define CLS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint8_t kMagic[4] = {'K', 'T', '2', 'P'};
constexpr uint8_t kFormatVersion = 1u;
constexpr size_t kStreamHdrSize = 12u;
constexpr size_t kRecHdrSize = 20u;

constexpr uint8_t kRecRaw = 0x00u;
constexpr uint8_t kRecKtx = 0x01u;
constexpr uint8_t kRecEnd = 0xFFu;

constexpr uint8_t kModeRaw = 0u;
constexpr uint8_t kModeZstd = 1u;
constexpr uint8_t kModeZlib = 2u;
constexpr uint8_t kModeMiniz = 3u;

constexpr uint32_t kSchemeNone = 0u;
constexpr uint32_t kSchemeBasis = 1u;
constexpr uint32_t kSchemeZstd = 2u;
constexpr uint32_t kSchemeZlib = 3u;

constexpr uint32_t kMinChunkSize = 64u * 1024u;
constexpr uint32_t kDefaultChunkSize = 128u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 512u * 1024u * 1024u;

constexpr uint32_t kMaxLevels = 32u;
constexpr uint64_t kMaxFileBytes = 512ull * 1024ull * 1024ull;
constexpr uint64_t kMaxLevelUncomp = 256ull * 1024ull * 1024ull;
constexpr uint64_t kMaxTotalUncomp = 512ull * 1024ull * 1024ull;
constexpr size_t kIoQuantum = 256u * 1024u;

static const uint8_t kKtx2Id[12] = {0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32,
                                    0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};

/* Common libktx / toktx levels first, then the rest of 1..22. */
static const int kZstdLevelOrder[] = {3,  5,  10, 15, 22, 1,  6,  9,  12, 19, 2,
                                      4,  7,  8,  11, 13, 14, 16, 17, 18, 20, 21};

struct KtxOpts {
  uint32_t chunk_size;
  int enable_zstd;
  int enable_zlib;
  int verify_roundtrip;
};

struct LevelInfo {
  uint64_t offset;
  uint64_t byte_length;
  uint64_t uncomp_length;
};

struct KtxFile {
  uint32_t scheme;
  uint32_t nlevels;
  uint64_t file_end;
  LevelInfo levels[kMaxLevels];
};

struct Span {
  uint32_t off;
  uint32_t len;
};

static void init_default_opts(KtxOpts* o) {
  o->chunk_size = kDefaultChunkSize;
  o->enable_zstd = 1;
  o->enable_zlib = 1;
  o->verify_roundtrip = 1;
}

static inline void st32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t ld32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint64_t ld64(const uint8_t* p) {
  return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
}

static void append_u32(std::vector<uint8_t>& v, uint32_t x) {
  uint8_t b[4];
  st32(b, x);
  v.insert(v.end(), b, b + 4);
}

static void append_u64(std::vector<uint8_t>& v, uint64_t x) {
  append_u32(v, (uint32_t)x);
  append_u32(v, (uint32_t)(x >> 32));
}

static uint32_t crc32_ieee_update(uint32_t crc, const uint8_t* data, size_t len) {
  return cls_crc32_ieee(crc, data, len);
}

static bool ascii_ieq(const char* a, const char* b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static bool parse_u64_size(const char* raw, uint64_t* out) {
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
    if (ascii_ieq(p, "b"))
      mult = 1u;
    else if (ascii_ieq(p, "k") || ascii_ieq(p, "kb") || ascii_ieq(p, "kib"))
      mult = 1024u;
    else if (ascii_ieq(p, "m") || ascii_ieq(p, "mb") || ascii_ieq(p, "mib"))
      mult = 1024u * 1024u;
    else if (ascii_ieq(p, "g") || ascii_ieq(p, "gb") || ascii_ieq(p, "gib"))
      mult = 1024u * 1024u * 1024u;
    else
      return false;
  }
  if (val > UINT64_MAX / mult) return false;
  *out = val * mult;
  return true;
}

static bool parse_bool01(const char* v, int* out) {
  if (strcmp(v, "0") == 0 || ascii_ieq(v, "false") || ascii_ieq(v, "no") ||
      ascii_ieq(v, "off")) {
    *out = 0;
    return true;
  }
  if (strcmp(v, "1") == 0 || ascii_ieq(v, "true") || ascii_ieq(v, "yes") ||
      ascii_ieq(v, "on")) {
    *out = 1;
    return true;
  }
  return false;
}

static int parse_params(const char* raw, KtxOpts* opts) {
  init_default_opts(opts);
  if (!raw || !*raw) return CLS_OK;

  std::string s(raw);
  size_t pos = 0;
  while (pos < s.size()) {
    size_t sep = s.find(':', pos);
    if (sep == std::string::npos) sep = s.size();
    std::string tok = s.substr(pos, sep - pos);
    pos = sep + 1;
    if (tok.empty()) continue;

    size_t eq = tok.find('=');
    if (eq == std::string::npos) return CLS_ERROR_INVALID_COMPRESSOR;
    std::string key = tok.substr(0, eq);
    std::string val = tok.substr(eq + 1);
    if (key.empty() || val.empty()) return CLS_ERROR_INVALID_COMPRESSOR;

    if (ascii_ieq(key.c_str(), "b") || ascii_ieq(key.c_str(), "block")) {
      uint64_t sz = 0;
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinChunkSize ||
          sz > kMaxChunkSize)
        return CLS_ERROR_INVALID_COMPRESSOR;
      opts->chunk_size = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "zstd")) {
      if (!parse_bool01(val.c_str(), &opts->enable_zstd))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "zlib")) {
      if (!parse_bool01(val.c_str(), &opts->enable_zlib))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "verify")) {
      if (!parse_bool01(val.c_str(), &opts->verify_roundtrip))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else {
      return CLS_ERROR_INVALID_COMPRESSOR;
    }
  }
  return CLS_OK;
}

static int cls_write_all(CLS_CALLBACK cb, void* inst, const uint8_t* data,
                         size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX) chunk = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_WRITE, (void*)(data + off), (int)chunk);
    if (rc < 0) return rc;
    if (rc != (int)chunk) return CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int cls_read_full(CLS_CALLBACK cb, void* inst, uint8_t* dst, size_t len) {
  size_t off = 0;
  int use_partial = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX) chunk = (size_t)INT_MAX;
    int rc = cb(inst, use_partial ? CLS_PARTIAL_READ : CLS_FULL_READ,
                dst + off, (int)chunk);
    if (rc == CLS_ERROR_NOT_IMPLEMENTED && !use_partial) {
      use_partial = 1;
      rc = cb(inst, CLS_PARTIAL_READ, dst + off, (int)chunk);
    }
    if (rc < 0) return rc;
    if (rc == 0) break;
    off += (size_t)rc;
    if (!use_partial && (size_t)rc < chunk) break;
  }
  if (off > (size_t)INT_MAX) return CLS_ERROR_READ;
  return (int)off;
}

static int emit_record(CLS_CALLBACK cb, void* inst, uint8_t kind,
                       uint32_t raw_len, const uint8_t* payload,
                       uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc) {
  uint8_t hdr[kRecHdrSize];
  hdr[0] = kind;
  hdr[1] = 0;
  hdr[2] = 0;
  hdr[3] = 0;
  st32(hdr + 4, raw_len);
  st32(hdr + 8, pay_len);
  st32(hdr + 12, raw_crc);
  st32(hdr + 16, pay_crc);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc != CLS_OK) return rc;
  if (pay_len > 0 && payload != NULL)
    return cls_write_all(cb, inst, payload, pay_len);
  return CLS_OK;
}

static bool range_ok(uint64_t off, uint64_t len, uint64_t avail) {
  return off <= avail && len <= avail - off;
}

enum { kParseInvalid = 0, kParseNeedMore = 1, kParseOk = 2 };

static bool span_in_file(uint64_t off, uint64_t len) {
  return len <= kMaxFileBytes && off <= kMaxFileBytes && off + len >= off &&
         off + len <= kMaxFileBytes;
}

static int parse_ktx2(const uint8_t* p, size_t avail, bool eof, const KtxOpts& opts,
                      KtxFile* out) {
  if (avail < 12u) return eof ? kParseInvalid : kParseNeedMore;
  if (memcmp(p, kKtx2Id, 12) != 0) return kParseInvalid;
  if (avail < 80u + 24u) return eof ? kParseInvalid : kParseNeedMore;

  uint32_t vk_format = ld32(p + 12);
  uint32_t type_size = ld32(p + 16);
  uint32_t width = ld32(p + 20);
  uint32_t height = ld32(p + 24);
  uint32_t depth = ld32(p + 28);
  uint32_t layers = ld32(p + 32);
  uint32_t faces = ld32(p + 36);
  uint32_t level_count = ld32(p + 40);
  uint32_t scheme = ld32(p + 44);
  (void)vk_format;
  (void)depth;

  if (width == 0 || type_size == 0 || type_size > 16u) return kParseInvalid;
  if (faces != 1u && faces != 6u) return kParseInvalid;
  if (faces == 6u && height == 0u) return kParseInvalid;
  if (level_count > kMaxLevels) return kParseInvalid;
  if (scheme != kSchemeZstd && scheme != kSchemeZlib) return kParseInvalid;
  if (scheme == kSchemeZstd && !opts.enable_zstd) return kParseInvalid;
  if (scheme == kSchemeZlib && !opts.enable_zlib) return kParseInvalid;

  uint32_t nlevels = level_count == 0u ? 1u : level_count;
  uint64_t index_end = 80ull + 24ull * (uint64_t)nlevels;
  if (index_end > avail) return eof ? kParseInvalid : kParseNeedMore;

  uint32_t dfd_off = ld32(p + 48);
  uint32_t dfd_len = ld32(p + 52);
  uint32_t kvd_off = ld32(p + 56);
  uint32_t kvd_len = ld32(p + 60);
  uint64_t sgd_off = ld64(p + 64);
  uint64_t sgd_len = ld64(p + 72);

  if (dfd_len < 4u || dfd_off < index_end) return kParseInvalid;
  if (!span_in_file(dfd_off, dfd_len)) return kParseInvalid;
  if (!range_ok(dfd_off, dfd_len, avail)) return eof ? kParseInvalid : kParseNeedMore;
  if (kvd_len == 0u) {
    if (kvd_off != 0u) return kParseInvalid;
  } else {
    if (kvd_off < dfd_off + dfd_len) return kParseInvalid;
    if (!span_in_file(kvd_off, kvd_len)) return kParseInvalid;
    if (!range_ok(kvd_off, kvd_len, avail)) return eof ? kParseInvalid : kParseNeedMore;
  }
  if (sgd_len == 0u) {
    if (sgd_off != 0u) return kParseInvalid;
  } else {
    if (sgd_off < index_end) return kParseInvalid;
    if (!span_in_file(sgd_off, sgd_len)) return kParseInvalid;
    if (!range_ok(sgd_off, sgd_len, avail)) return eof ? kParseInvalid : kParseNeedMore;
  }

  uint64_t file_end = index_end;
  if ((uint64_t)dfd_off + dfd_len > file_end) file_end = (uint64_t)dfd_off + dfd_len;
  if (kvd_len && (uint64_t)kvd_off + kvd_len > file_end)
    file_end = (uint64_t)kvd_off + kvd_len;
  if (sgd_len && sgd_off + sgd_len > file_end) file_end = sgd_off + sgd_len;

  uint64_t total_uncomp = 0;
  for (uint32_t i = 0; i < nlevels; i++) {
    const uint8_t* e = p + 80u + (size_t)i * 24u;
    LevelInfo lv;
    lv.offset = ld64(e);
    lv.byte_length = ld64(e + 8);
    lv.uncomp_length = ld64(e + 16);
    if (lv.byte_length == 0 || lv.uncomp_length == 0) return kParseInvalid;
    if (lv.uncomp_length > kMaxLevelUncomp) return kParseInvalid;
    if (lv.offset < index_end) return kParseInvalid;
    if (!span_in_file(lv.offset, lv.byte_length)) return kParseInvalid;
    if (!range_ok(lv.offset, lv.byte_length, avail))
      return eof ? kParseInvalid : kParseNeedMore;
    uint32_t faces_x_layers = faces * (layers == 0u ? 1u : layers);
    if (faces_x_layers == 0u || (lv.uncomp_length % faces_x_layers) != 0u)
      return kParseInvalid;
    total_uncomp += lv.uncomp_length;
    if (total_uncomp > kMaxTotalUncomp) return kParseInvalid;
    if (lv.offset + lv.byte_length > file_end)
      file_end = lv.offset + lv.byte_length;
    out->levels[i] = lv;
  }

  /* Levels must not overlap each other. */
  for (uint32_t i = 0; i < nlevels; i++) {
    uint64_t a0 = out->levels[i].offset;
    uint64_t a1 = a0 + out->levels[i].byte_length;
    for (uint32_t j = i + 1; j < nlevels; j++) {
      uint64_t b0 = out->levels[j].offset;
      uint64_t b1 = b0 + out->levels[j].byte_length;
      if (a0 < b1 && b0 < a1) return kParseInvalid;
    }
  }

  if (file_end == 0 || file_end > kMaxFileBytes) return kParseInvalid;
  if (file_end > avail) return eof ? kParseInvalid : kParseNeedMore;

  out->scheme = scheme;
  out->nlevels = nlevels;
  out->file_end = file_end;
  return kParseOk;
}

static bool inflate_zstd(const uint8_t* src, size_t src_len, uint8_t* dst,
                         size_t dst_len) {
  if (src_len < 8u) return false;
  size_t frame = ZSTD_findFrameCompressedSize(src, src_len);
  if (ZSTD_isError(frame) || frame != src_len) return false;
  size_t n = ZSTD_decompress(dst, dst_len, src, src_len);
  return !ZSTD_isError(n) && n == dst_len;
}

static bool inflate_zlib(const uint8_t* src, size_t src_len, uint8_t* dst,
                         size_t dst_len) {
  if (src_len < 6u || dst_len > (size_t)ULONG_MAX) return false;
  z_stream zs;
  memset(&zs, 0, sizeof(zs));
  if (inflateInit(&zs) != Z_OK) return false;
  zs.next_in = const_cast<Bytef*>(src);
  zs.avail_in = (uInt)src_len;
  zs.next_out = dst;
  zs.avail_out = (uInt)dst_len;
  int rc = inflate(&zs, Z_FINISH);
  bool ok = (rc == Z_STREAM_END) && zs.total_out == dst_len &&
            zs.total_in == src_len;
  inflateEnd(&zs);
  return ok;
}

static int parse_zstd_hint(const uint8_t* file, size_t file_len) {
  if (file_len < 64u) return 0;
  uint32_t kvd_off = ld32(file + 56);
  uint32_t kvd_len = ld32(file + 60);
  if (kvd_len < 8u || !range_ok(kvd_off, kvd_len, file_len)) return 0;
  const uint8_t* kvd = file + kvd_off;
  for (uint32_t i = 0; i + 7u < kvd_len; i++) {
    const char* p = (const char*)(kvd + i);
    int adv = 0;
    if (i + 7u < kvd_len && memcmp(p, "--zstd", 6) == 0)
      adv = 6;
    else if (i + 6u < kvd_len && memcmp(p, "--zcmp", 6) == 0)
      adv = 6;
    else
      continue;
    uint32_t j = i + (uint32_t)adv;
    while (j < kvd_len && (kvd[j] == ' ' || kvd[j] == '=' || kvd[j] == '\t')) j++;
    if (j >= kvd_len || kvd[j] < '0' || kvd[j] > '9') continue;
    int lv = 0;
    while (j < kvd_len && kvd[j] >= '0' && kvd[j] <= '9') {
      lv = lv * 10 + (kvd[j] - '0');
      j++;
    }
    if (lv >= 1 && lv <= 22) return lv;
  }
  return 0;
}

static void build_zstd_trials(int hint, int* out, int* nout) {
  int n = 0;
  if (hint >= 1 && hint <= 22) out[n++] = hint;
  for (size_t i = 0; i < sizeof(kZstdLevelOrder) / sizeof(kZstdLevelOrder[0]); i++) {
    int lv = kZstdLevelOrder[i];
    if (lv == hint) continue;
    out[n++] = lv;
  }
  *nout = n;
}

static bool zstd_match_level(ZSTD_CCtx* cctx, const uint8_t* plain, size_t ulen,
                             const uint8_t* orig, size_t blen, int level,
                             std::vector<uint8_t>& tmp) {
  size_t cap = ZSTD_compressBound(ulen);
  if (cap < 64u) cap = 64u;
  if (tmp.size() < cap) tmp.resize(cap);
  size_t n = ZSTD_compressCCtx(cctx, tmp.data(), tmp.size(), plain, ulen, level);
  return !ZSTD_isError(n) && n == blen && memcmp(tmp.data(), orig, blen) == 0;
}

static bool miniz_match_level(const uint8_t* plain, size_t ulen,
                              const uint8_t* orig, size_t blen, int level,
                              std::vector<uint8_t>& tmp) {
  mz_ulong cap = mz_compressBound((mz_ulong)ulen);
  if (tmp.size() < cap) tmp.resize(cap);
  mz_ulong dest_len = (mz_ulong)tmp.size();
  if (mz_compress2(tmp.data(), &dest_len, plain, (mz_ulong)ulen, level) != MZ_OK)
    return false;
  return dest_len == blen && memcmp(tmp.data(), orig, blen) == 0;
}

static bool zlib_match_level(const uint8_t* plain, size_t ulen,
                             const uint8_t* orig, size_t blen, int level,
                             std::vector<uint8_t>& tmp) {
  uLong cap = compressBound((uLong)ulen);
  if (tmp.size() < cap) tmp.resize(cap);
  uLongf dest_len = (uLongf)tmp.size();
  if (compress2(tmp.data(), &dest_len, plain, (uLong)ulen, level) != Z_OK)
    return false;
  return dest_len == blen && memcmp(tmp.data(), orig, blen) == 0;
}

static bool build_spans(const uint8_t* file, size_t file_len, const KtxFile& kf,
                        std::vector<Span>& spans, std::vector<uint8_t>& skel) {
  std::vector<uint8_t> covered(file_len, 0);
  for (uint32_t i = 0; i < kf.nlevels; i++) {
    uint64_t off = kf.levels[i].offset;
    uint64_t len = kf.levels[i].byte_length;
    if (off + len > file_len) return false;
    memset(covered.data() + off, 1, (size_t)len);
  }
  spans.clear();
  skel.clear();
  size_t i = 0;
  while (i < file_len) {
    if (covered[i]) {
      i++;
      continue;
    }
    size_t j = i + 1;
    while (j < file_len && !covered[j]) j++;
    Span sp;
    sp.off = (uint32_t)i;
    sp.len = (uint32_t)(j - i);
    spans.push_back(sp);
    skel.insert(skel.end(), file + i, file + j);
    i = j;
  }
  return !spans.empty();
}

static bool encode_ktx2(const uint8_t* file, const KtxFile& kf,
                        std::vector<uint8_t>& payload) {
  payload.clear();
  std::vector<std::vector<uint8_t> > inflated(kf.nlevels);
  std::vector<uint8_t> modes(kf.nlevels, kModeRaw);
  std::vector<uint8_t> params(kf.nlevels, 0);
  std::vector<uint8_t> tmp;
  uint32_t unfolded = 0;

  ZSTD_CCtx* cctx = NULL;
  if (kf.scheme == kSchemeZstd) {
    cctx = ZSTD_createCCtx();
    if (!cctx) return false;
  }

  for (uint32_t i = 0; i < kf.nlevels; i++) {
    const LevelInfo& lv = kf.levels[i];
    inflated[i].resize((size_t)lv.uncomp_length);
    const uint8_t* src = file + lv.offset;
    bool ok = false;
    if (kf.scheme == kSchemeZstd)
      ok = inflate_zstd(src, (size_t)lv.byte_length, inflated[i].data(),
                        inflated[i].size());
    else
      ok = inflate_zlib(src, (size_t)lv.byte_length, inflated[i].data(),
                        inflated[i].size());
    if (!ok) {
      if (cctx) ZSTD_freeCCtx(cctx);
      return false;
    }
  }

  int zhint = (kf.scheme == kSchemeZstd) ? parse_zstd_hint(file, (size_t)kf.file_end) : 0;
  int ztrials[24];
  int zn = 0;
  if (kf.scheme == kSchemeZstd) build_zstd_trials(zhint, ztrials, &zn);
  int cached_zstd_level = 0;
  uint8_t cached_zlib_mode = 0;
  int cached_zlib_level = 0;

  for (uint32_t i = 0; i < kf.nlevels; i++) {
    const LevelInfo& lv = kf.levels[i];
    const uint8_t* orig = file + lv.offset;
    bool matched = false;
    if (kf.scheme == kSchemeZstd) {
      ZSTD_frameHeader fh;
      bool have_fh = (ZSTD_getFrameHeader(&fh, orig, (size_t)lv.byte_length) == 0);
      bool single_seg = have_fh && (lv.byte_length >= 5) && (((orig[4] >> 5) & 1) != 0);
      if (cached_zstd_level > 0 &&
          zstd_match_level(cctx, inflated[i].data(), inflated[i].size(), orig,
                           (size_t)lv.byte_length, cached_zstd_level, tmp)) {
        modes[i] = kModeZstd;
        params[i] = (uint8_t)cached_zstd_level;
        matched = true;
      }
      for (int li = 0; li < zn && !matched; li++) {
        int level = ztrials[li];
        if (level == cached_zstd_level) continue;
        if (have_fh && !single_seg && fh.windowSize > 0) {
          ZSTD_compressionParameters cp = ZSTD_getCParams(level, inflated[i].size(), 0);
          if (cp.windowLog < 64 && (1ULL << cp.windowLog) < fh.windowSize)
            continue;
        }
        if (zstd_match_level(cctx, inflated[i].data(), inflated[i].size(), orig,
                             (size_t)lv.byte_length, level, tmp)) {
          modes[i] = kModeZstd;
          params[i] = (uint8_t)level;
          cached_zstd_level = level;
          matched = true;
          break;
        }
      }
    } else {
      if (cached_zlib_level > 0) {
        bool hit = (cached_zlib_mode == kModeZlib)
            ? zlib_match_level(inflated[i].data(), inflated[i].size(), orig,
                               (size_t)lv.byte_length, cached_zlib_level, tmp)
            : miniz_match_level(inflated[i].data(), inflated[i].size(), orig,
                                (size_t)lv.byte_length, cached_zlib_level, tmp);
        if (hit) {
          modes[i] = cached_zlib_mode;
          params[i] = (uint8_t)cached_zlib_level;
          matched = true;
        }
      }
      for (int level = 1; level <= 9 && !matched; level++) {
        if (cached_zlib_mode == kModeZlib && level == cached_zlib_level) continue;
        if (zlib_match_level(inflated[i].data(), inflated[i].size(), orig,
                             (size_t)lv.byte_length, level, tmp)) {
          modes[i] = kModeZlib;
          params[i] = (uint8_t)level;
          cached_zlib_mode = kModeZlib;
          cached_zlib_level = level;
          matched = true;
        }
      }
      for (int level = 1; level <= 9 && !matched; level++) {
        if (cached_zlib_mode == kModeMiniz && level == cached_zlib_level) continue;
        if (miniz_match_level(inflated[i].data(), inflated[i].size(), orig,
                              (size_t)lv.byte_length, level, tmp)) {
          modes[i] = kModeMiniz;
          params[i] = (uint8_t)level;
          cached_zlib_mode = kModeMiniz;
          cached_zlib_level = level;
          matched = true;
        }
      }
    }
    if (matched) unfolded++;
  }
  if (cctx) ZSTD_freeCCtx(cctx);
  if (unfolded == 0u) return false;

  std::vector<Span> spans;
  std::vector<uint8_t> skel;
  if (!build_spans(file, (size_t)kf.file_end, kf, spans, skel)) return false;

  append_u32(payload, (uint32_t)kf.file_end);
  append_u32(payload, kf.nlevels);
  append_u32(payload, kf.scheme);
  append_u32(payload, (uint32_t)spans.size());
  for (size_t s = 0; s < spans.size(); s++) {
    append_u32(payload, spans[s].off);
    append_u32(payload, spans[s].len);
  }
  payload.insert(payload.end(), skel.begin(), skel.end());

  for (uint32_t i = 0; i < kf.nlevels; i++) {
    const LevelInfo& lv = kf.levels[i];
    append_u64(payload, lv.offset);
    append_u64(payload, lv.byte_length);
    append_u64(payload, lv.uncomp_length);
    payload.push_back(modes[i]);
    payload.push_back(params[i]);
    if (modes[i] == kModeRaw) {
      append_u32(payload, (uint32_t)lv.byte_length);
      payload.insert(payload.end(), file + lv.offset,
                     file + lv.offset + lv.byte_length);
    } else {
      append_u32(payload, (uint32_t)inflated[i].size());
      payload.insert(payload.end(), inflated[i].begin(), inflated[i].end());
    }
  }
  return payload.size() <= (size_t)UINT32_MAX;
}

static bool decode_ktx2_payload(const uint8_t* pay, size_t pay_len,
                                uint32_t expect_raw, std::vector<uint8_t>& out) {
  if (pay_len < 16u) return false;
  size_t pos = 0;
  uint32_t orig_len = ld32(pay + pos);
  pos += 4;
  uint32_t nlevels = ld32(pay + pos);
  pos += 4;
  uint32_t scheme = ld32(pay + pos);
  pos += 4;
  uint32_t nspans = ld32(pay + pos);
  pos += 4;
  if (orig_len != expect_raw || orig_len == 0 || orig_len > kMaxFileBytes)
    return false;
  if (nlevels == 0 || nlevels > kMaxLevels) return false;
  if (scheme != kSchemeZstd && scheme != kSchemeZlib) return false;
  if (nspans == 0 || nspans > orig_len) return false;
  if (pos + (size_t)nspans * 8u > pay_len) return false;

  std::vector<Span> spans(nspans);
  uint64_t skel_bytes = 0;
  for (uint32_t i = 0; i < nspans; i++) {
    spans[i].off = ld32(pay + pos);
    spans[i].len = ld32(pay + pos + 4);
    pos += 8;
    if (spans[i].len == 0 || !range_ok(spans[i].off, spans[i].len, orig_len))
      return false;
    skel_bytes += spans[i].len;
  }
  if (pos + skel_bytes > pay_len) return false;
  const uint8_t* skel = pay + pos;
  pos += (size_t)skel_bytes;

  try {
    out.assign(orig_len, 0);
  } catch (const std::bad_alloc&) {
    return false;
  }
  size_t skel_pos = 0;
  std::vector<uint8_t> covered(orig_len, 0);
  for (uint32_t i = 0; i < nspans; i++) {
    memcpy(out.data() + spans[i].off, skel + skel_pos, spans[i].len);
    memset(covered.data() + spans[i].off, 1, spans[i].len);
    skel_pos += spans[i].len;
  }

  ZSTD_CCtx* cctx = NULL;
  if (scheme == kSchemeZstd) {
    cctx = ZSTD_createCCtx();
    if (!cctx) return false;
  }
  std::vector<uint8_t> rebuilt;

  for (uint32_t i = 0; i < nlevels; i++) {
    if (pos + 26u > pay_len) {
      if (cctx) ZSTD_freeCCtx(cctx);
      return false;
    }
    uint64_t offset = ld64(pay + pos);
    uint64_t blen = ld64(pay + pos + 8);
    uint64_t ulen = ld64(pay + pos + 16);
    uint8_t mode = pay[pos + 24];
    uint8_t param = pay[pos + 25];
    pos += 26;
    if (pos + 4u > pay_len) {
      if (cctx) ZSTD_freeCCtx(cctx);
      return false;
    }
    uint32_t data_len = ld32(pay + pos);
    pos += 4;
    if (pos + data_len > pay_len || blen == 0 || ulen == 0 ||
        !range_ok(offset, blen, orig_len)) {
      if (cctx) ZSTD_freeCCtx(cctx);
      return false;
    }
    for (uint64_t b = 0; b < blen; b++) {
      if (covered[(size_t)(offset + b)]) {
        if (cctx) ZSTD_freeCCtx(cctx);
        return false;
      }
      covered[(size_t)(offset + b)] = 1;
    }

    const uint8_t* data = pay + pos;
    pos += data_len;
    if (mode == kModeRaw) {
      if (data_len != blen) {
        if (cctx) ZSTD_freeCCtx(cctx);
        return false;
      }
      memcpy(out.data() + offset, data, data_len);
    } else if (mode == kModeZstd && scheme == kSchemeZstd) {
      if (data_len != ulen || param < 1u || param > 22u) {
        if (cctx) ZSTD_freeCCtx(cctx);
        return false;
      }
      size_t cap = ZSTD_compressBound((size_t)ulen);
      rebuilt.resize(cap < 64u ? 64u : cap);
      size_t n = ZSTD_compressCCtx(cctx, rebuilt.data(), rebuilt.size(), data,
                                   data_len, (int)param);
      if (ZSTD_isError(n) || n != blen) {
        ZSTD_freeCCtx(cctx);
        return false;
      }
      memcpy(out.data() + offset, rebuilt.data(), (size_t)n);
    } else if (mode == kModeMiniz && scheme == kSchemeZlib) {
      if (data_len != ulen || param < 1u || param > 9u) {
        if (cctx) ZSTD_freeCCtx(cctx);
        return false;
      }
      mz_ulong cap = mz_compressBound((mz_ulong)ulen);
      rebuilt.resize(cap);
      mz_ulong dest_len = (mz_ulong)rebuilt.size();
      if (mz_compress2(rebuilt.data(), &dest_len, data, (mz_ulong)ulen,
                       (int)param) != MZ_OK ||
          dest_len != blen) {
        if (cctx) ZSTD_freeCCtx(cctx);
        return false;
      }
      memcpy(out.data() + offset, rebuilt.data(), dest_len);
    } else if (mode == kModeZlib && scheme == kSchemeZlib) {
      if (data_len != ulen || param < 1u || param > 9u) {
        if (cctx) ZSTD_freeCCtx(cctx);
        return false;
      }
      uLong cap = compressBound((uLong)ulen);
      rebuilt.resize(cap);
      uLongf dest_len = (uLongf)rebuilt.size();
      if (compress2(rebuilt.data(), &dest_len, data, (uLong)ulen, (int)param) !=
              Z_OK ||
          dest_len != blen) {
        if (cctx) ZSTD_freeCCtx(cctx);
        return false;
      }
      memcpy(out.data() + offset, rebuilt.data(), dest_len);
    } else {
      if (cctx) ZSTD_freeCCtx(cctx);
      return false;
    }
  }
  if (cctx) ZSTD_freeCCtx(cctx);
  if (pos != pay_len) return false;
  for (uint32_t i = 0; i < orig_len; i++) {
    if (!covered[i]) return false;
  }
  return true;
}

static int emit_raw_span(CLS_CALLBACK cb, void* inst, const uint8_t* data,
                         size_t len, uint32_t chunk_size, uint64_t* total_raw,
                         uint32_t* stream_crc) {
  size_t off = 0;
  while (off < len) {
    size_t take = len - off;
    if (take > chunk_size) take = chunk_size;
    uint32_t crc = crc32_ieee_update(0u, data + off, take);
    int rc = emit_record(cb, inst, kRecRaw, (uint32_t)take, data + off,
                         (uint32_t)take, crc, crc);
    if (rc != CLS_OK) return rc;
    *total_raw += take;
    *stream_crc = crc32_ieee_update(*stream_crc, data + off, take);
    off += take;
  }
  return CLS_OK;
}

static int read_more(CLS_CALLBACK cb, void* inst, std::vector<uint8_t>& buf,
                     bool* eof) {
  if (*eof) return CLS_OK;
  size_t old = buf.size();
  try {
    buf.resize(old + kIoQuantum);
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }
  int got = cb(inst, CLS_PARTIAL_READ, buf.data() + old, (int)kIoQuantum);
  if (got < 0) return got;
  buf.resize(old + (size_t)got);
  if (got == 0) *eof = true;
  return CLS_OK;
}

static int do_compress(CLS_CALLBACK cb, void* inst, const KtxOpts& opts) {
  uint8_t shdr[kStreamHdrSize];
  memcpy(shdr, kMagic, 4);
  shdr[4] = kFormatVersion;
  shdr[5] = 0;
  shdr[6] = 0;
  shdr[7] = 0;
  st32(shdr + 8, crc32_ieee_update(0u, shdr, 8));
  int rc = cls_write_all(cb, inst, shdr, sizeof(shdr));
  if (rc != CLS_OK) return rc;

  std::vector<uint8_t> buf, pay, check;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;
  bool eof = false;

  for (;;) {
    while (!eof && buf.size() < opts.chunk_size) {
      rc = read_more(cb, inst, buf, &eof);
      if (rc != CLS_OK) return rc;
    }
    if (buf.empty()) break;

    size_t pos = 0;
    size_t raw_start = 0;
    bool need_more = false;
    while (pos < buf.size()) {
      if (buf[pos] != 0xAB) {
        pos++;
        continue;
      }
      KtxFile kf;
      memset(&kf, 0, sizeof(kf));
      int st = parse_ktx2(buf.data() + pos, buf.size() - pos, eof, opts, &kf);
      if (st == kParseNeedMore) {
        need_more = true;
        break;
      }
      if (st == kParseOk && encode_ktx2(buf.data() + pos, kf, pay)) {
        bool verified = true;
        if (opts.verify_roundtrip) {
          verified = decode_ktx2_payload(pay.data(), pay.size(),
                                         (uint32_t)kf.file_end, check) &&
                     check.size() == (size_t)kf.file_end &&
                     memcmp(check.data(), buf.data() + pos,
                            (size_t)kf.file_end) == 0;
        }
        if (verified) {
          if (pos > raw_start) {
            rc = emit_raw_span(cb, inst, buf.data() + raw_start, pos - raw_start,
                               opts.chunk_size, &total_raw, &stream_crc);
            if (rc != CLS_OK) return rc;
          }
          uint32_t rcrc =
              crc32_ieee_update(0u, buf.data() + pos, (size_t)kf.file_end);
          uint32_t pcrc = crc32_ieee_update(0u, pay.data(), pay.size());
          rc = emit_record(cb, inst, kRecKtx, (uint32_t)kf.file_end, pay.data(),
                           (uint32_t)pay.size(), rcrc, pcrc);
          if (rc != CLS_OK) return rc;
          total_raw += kf.file_end;
          stream_crc = crc32_ieee_update(stream_crc, buf.data() + pos,
                                         (size_t)kf.file_end);
          pos += (size_t)kf.file_end;
          raw_start = pos;
          continue;
        }
      }
      pos++;
    }

    if (need_more) {
      if (pos > raw_start) {
        rc = emit_raw_span(cb, inst, buf.data() + raw_start, pos - raw_start,
                           opts.chunk_size, &total_raw, &stream_crc);
        if (rc != CLS_OK) return rc;
      }
      if (pos > 0) buf.erase(buf.begin(), buf.begin() + (std::ptrdiff_t)pos);
      if (eof) continue;
      size_t before = buf.size();
      rc = read_more(cb, inst, buf, &eof);
      if (rc != CLS_OK) return rc;
      if (buf.size() == before) eof = true;
      if (buf.size() > kMaxFileBytes + kIoQuantum)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      continue;
    }

    if (eof) {
      if (buf.size() > raw_start) {
        rc = emit_raw_span(cb, inst, buf.data() + raw_start,
                           buf.size() - raw_start, opts.chunk_size, &total_raw,
                           &stream_crc);
        if (rc != CLS_OK) return rc;
      }
      break;
    }

    /* Keep a short tail so a KTX2 identifier split across reads is not lost. */
    size_t keep = buf.size() < 11u ? buf.size() : 11u;
    size_t emit_upto = buf.size() - keep;
    if (emit_upto > raw_start) {
      rc = emit_raw_span(cb, inst, buf.data() + raw_start, emit_upto - raw_start,
                         opts.chunk_size, &total_raw, &stream_crc);
      if (rc != CLS_OK) return rc;
      raw_start = emit_upto;
    }
    if (raw_start > 0) buf.erase(buf.begin(), buf.begin() + (std::ptrdiff_t)raw_start);
    size_t before = buf.size();
    rc = read_more(cb, inst, buf, &eof);
    if (rc != CLS_OK) return rc;
    if (buf.size() == before) eof = true;
  }

  return emit_record(cb, inst, kRecEnd, (uint32_t)(total_raw & 0xFFFFFFFFu), NULL,
                     (uint32_t)(total_raw >> 32), stream_crc, 0u);
}

static int do_decompress(CLS_CALLBACK cb, void* inst) {
  uint8_t shdr[kStreamHdrSize];
  int hr = cls_read_full(cb, inst, shdr, sizeof(shdr));
  if (hr < 0) return hr;
  if (hr != (int)sizeof(shdr)) return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (memcmp(shdr, kMagic, 4) != 0 || shdr[4] != kFormatVersion || shdr[5] != 0 ||
      shdr[6] != 0 || shdr[7] != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (ld32(shdr + 8) != crc32_ieee_update(0u, shdr, 8))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  std::vector<uint8_t> pay, out;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    uint8_t rhdr[kRecHdrSize];
    int rr = cls_read_full(cb, inst, rhdr, sizeof(rhdr));
    if (rr < 0) return rr;
    if (rr != (int)sizeof(rhdr)) return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (rhdr[1] != 0 || rhdr[2] != 0 || rhdr[3] != 0)
      return CLS_ERROR_BAD_COMPRESSED_DATA;

    uint8_t kind = rhdr[0];
    uint32_t raw_len = ld32(rhdr + 4);
    uint32_t pay_len = ld32(rhdr + 8);
    uint32_t want_raw_crc = ld32(rhdr + 12);
    uint32_t want_pay_crc = ld32(rhdr + 16);

    if (kind == kRecEnd) {
      uint64_t expected_total = (uint64_t)raw_len | ((uint64_t)pay_len << 32);
      if (expected_total != total_raw || want_raw_crc != stream_crc ||
          want_pay_crc != 0u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint8_t extra = 0;
      int er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (er < 0) return er;
      if (er != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }

    if (kind == kRecRaw) {
      if (pay_len != raw_len || want_pay_crc != want_raw_crc ||
          raw_len > kMaxChunkSize)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      try {
        pay.resize(raw_len < kIoQuantum ? raw_len : kIoQuantum);
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      uint32_t rec_crc = 0;
      size_t rem = raw_len;
      while (rem > 0) {
        size_t take = rem < pay.size() ? rem : pay.size();
        int gr = cls_read_full(cb, inst, pay.data(), take);
        if (gr < 0) return gr;
        if (gr != (int)take) return CLS_ERROR_BAD_COMPRESSED_DATA;
        rec_crc = crc32_ieee_update(rec_crc, pay.data(), take);
        stream_crc = crc32_ieee_update(stream_crc, pay.data(), take);
        int wr = cls_write_all(cb, inst, pay.data(), take);
        if (wr != CLS_OK) return wr;
        rem -= take;
      }
      if (rec_crc != want_raw_crc) return CLS_ERROR_BAD_COMPRESSED_DATA;
      total_raw += raw_len;
    } else if (kind == kRecKtx) {
      if (raw_len < 104u || raw_len > kMaxFileBytes || pay_len < 32u ||
          pay_len > kMaxTotalUncomp + kMaxFileBytes)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      /* Grow incrementally in bounded slices so tiny forged headers cannot force a 1 GiB allocation. */
      pay.clear();
      size_t rem = pay_len;
      uint8_t slice[65536];
      while (rem > 0) {
        size_t want = rem < sizeof(slice) ? rem : sizeof(slice);
        int gr = cls_read_full(cb, inst, slice, want);
        if (gr < 0) return gr;
        if (gr != (int)want) return CLS_ERROR_BAD_COMPRESSED_DATA;
        try {
          pay.insert(pay.end(), slice, slice + want);
        } catch (const std::bad_alloc&) {
          return CLS_ERROR_NOT_ENOUGH_MEMORY;
        }
        rem -= want;
      }
      if (crc32_ieee_update(0u, pay.data(), pay.size()) != want_pay_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (!decode_ktx2_payload(pay.data(), pay.size(), raw_len, out))
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (crc32_ieee_update(0u, out.data(), out.size()) != want_raw_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      stream_crc = crc32_ieee_update(stream_crc, out.data(), out.size());
      int wr = cls_write_all(cb, inst, out.data(), out.size());
      if (wr != CLS_OK) return wr;
      total_raw += out.size();
    } else {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
  }
}

static int do_probe(CLS_CALLBACK cb, void* inst) {
  uint8_t hdr[48];
  int got = cls_read_full(cb, inst, hdr, sizeof(hdr));
  if (got < 0) return got;
  if (got < 48) return 0;
  if (memcmp(hdr, kKtx2Id, 12) != 0) return 0;
  uint32_t scheme = ld32(hdr + 44);
  if (scheme == kSchemeZstd || scheme == kSchemeZlib) return 100;
  return 0;
}

static int clamp_mem_i32(uint64_t bytes) {
  if (bytes > (uint64_t)INT_MAX) return INT_MAX;
  return (int)bytes;
}

}  // namespace

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (!callback) return CLS_ERROR_GENERAL;

  try {
    switch (op) {
    case CLS_INIT:
      callback(instance, CLS_ID, (void*)"ktx2.freearc-c", 0);
      callback(instance, CLS_VERSION, (void*)"1.0.0", 0);
      (void)callback(instance, CLS_DESC, (void *)"Lossless KTX2 supercompressed texture expander", 0);
      (void)callback(instance, CLS_HELP, (void *)"Usage: -mktx2[:b=size][:verify=0|1]  (Zstd/BasisU KTX2)", 0);
      callback(instance, CLS_THREAD_SAFE, NULL, 1);
      callback(instance, CLS_STREAM_MODE, NULL,
               CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC);
      return CLS_OK;

    case CLS_DONE:
    case CLS_FLUSH:
      return CLS_OK;

    case CLS_PROBE:
      return do_probe(callback, instance);

    case CLS_PREPARE_METHOD: {
      char raw[CLS_MAX_PARAMSTR_SIZE];
      memset(raw, 0, sizeof(raw));
      int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      KtxOpts opts;
      rc = parse_params(raw, &opts);
      if (rc != CLS_OK) return rc;
      uint64_t blk = opts.chunk_size;
      callback(instance, CLS_BLOCK, NULL, clamp_mem_i32(blk));
      callback(instance, CLS_MEMORY, NULL,
               clamp_mem_i32(blk * 3ULL + (64ULL << 20)));
      callback(instance, CLS_DECOMPRESSION_MEMORY, NULL,
               clamp_mem_i32(blk * 4ULL + (128ULL << 20)));
      callback(instance, CLS_EXPAND_DATA, NULL, 1);
      return CLS_OK;
    }

    case CLS_COMPRESS: {
      char raw[CLS_MAX_PARAMSTR_SIZE];
      memset(raw, 0, sizeof(raw));
      int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      KtxOpts opts;
      rc = parse_params(raw, &opts);
      if (rc != CLS_OK) return rc;
      return do_compress(callback, instance, opts);
    }

    case CLS_DECOMPRESS:
      return do_decompress(callback, instance);

    default:
      return CLS_ERROR_NOT_IMPLEMENTED;
    }
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}
