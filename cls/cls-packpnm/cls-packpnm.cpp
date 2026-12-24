/*
 * cls-packpnm.cpp - Native 64-bit CLS v0.10 packPNM image filter for FreeArc-c.
 *
 * Dedicated lossless compressor/recompressor for uncompressed BMP, PPM (P6),
 * PGM (P5), and PBM (P4) images, built over packjpg/packPNM (LGPL-3.0).
 * Radiance HDR is intentionally disabled because upstream notes RLE HDR is
 * not guaranteed bit-exact.
 *
 * Note: packPNM uses global mutable state, so CLS_THREAD_SAFE = 0 is reported
 * and FreeArc-c serializes calls safely.
 *
 * Stream format (PPN1):
 *   Stream Header (12 bytes):
 *     "PPN1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | header_crc32 (4 LE)
 *   Sequence of 16-byte-headed records until kRecEnd:
 *     kind (1): 0x00 = RAW literal, 0x01 = packPNM payload, 0xFF = END
 *     flags (1): 0
 *     reserved (2): 0
 *     raw_len (4 LE): restored byte size (for END: low32 of total_raw)
 *     payload_len (4 LE): stored payload byte size (for END: high32 of total_raw)
 *     crc32 (4 LE): IEEE CRC-32 of raw bytes (for END: full-stream raw CRC-32)
 *     payload[payload_len] (none for END)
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
#include "packpnmlib.h"

#ifdef _WIN32
#define CLS_EXPORT extern "C" __declspec(dllexport)
#else
#define CLS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint8_t kMagic[4] = {'P', 'P', 'N', '1'};
constexpr uint8_t kFormatVersion = 1u;
constexpr size_t kStreamHdrSize = 12u;
constexpr size_t kRecHdrSize = 16u;

constexpr uint8_t kRecRaw = 0x00u;
constexpr uint8_t kRecPpn = 0x01u;
constexpr uint8_t kRecEnd = 0xFFu;

constexpr uint32_t kMinChunkSize = 64u * 1024u;
constexpr uint32_t kDefaultChunkSize = 16u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 256u * 1024u * 1024u;

constexpr uint32_t kMinImageSize = 64u;
constexpr uint32_t kDefaultMinImage = 256u;
constexpr uint32_t kMaxMinImage = 16u * 1024u * 1024u;

constexpr uint32_t kMaxSingleImage = 128u * 1024u * 1024u;
constexpr size_t kIoReadQuantum = 256u * 1024u;

struct PpnOpts {
  uint32_t chunk_size;
  uint32_t min_img;
  int enable_bmp;
  int enable_pnm;
  int verify_roundtrip;
};

static void init_default_opts(PpnOpts* o) {
  o->chunk_size = kDefaultChunkSize;
  o->min_img = kDefaultMinImage;
  o->enable_bmp = 1;
  o->enable_pnm = 1;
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

static inline uint16_t ld16(const uint8_t* p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t crc32_ieee_update(uint32_t crc, const uint8_t* data, size_t len) {
  static uint32_t table[256];
  static bool initialized = false;
  if (!initialized) {
    for (uint32_t i = 0; i < 256; i++) {
      uint32_t c = i;
      for (int b = 0; b < 8; b++)
        c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
      table[i] = c;
    }
    initialized = true;
  }
  uint32_t c = ~crc;
  for (size_t i = 0; i < len; i++)
    c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
  return ~c;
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

static int parse_params(const char* raw, PpnOpts* opts) {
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

    if (ascii_ieq(key.c_str(), "b") || ascii_ieq(key.c_str(), "block") ||
        ascii_ieq(key.c_str(), "chunk")) {
      uint64_t sz = 0;
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinChunkSize ||
          sz > kMaxChunkSize)
        return CLS_ERROR_INVALID_COMPRESSOR;
      opts->chunk_size = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "min")) {
      uint64_t sz = 0;
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinImageSize ||
          sz > kMaxMinImage)
        return CLS_ERROR_INVALID_COMPRESSOR;
      opts->min_img = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "bmp")) {
      if (!parse_bool01(val.c_str(), &opts->enable_bmp))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "pnm")) {
      if (!parse_bool01(val.c_str(), &opts->enable_pnm))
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

static int cls_read_full(CLS_CALLBACK cb, void* inst, uint8_t* dst,
                         size_t len) {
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

static int emit_record(CLS_CALLBACK cb, void* inst, uint8_t kind, uint8_t flags,
                       uint32_t raw_len, const uint8_t* payload,
                       uint32_t payload_len, uint32_t crc) {
  uint8_t hdr[kRecHdrSize];
  hdr[0] = kind;
  hdr[1] = flags;
  hdr[2] = 0;
  hdr[3] = 0;
  st32(hdr + 4, raw_len);
  st32(hdr + 8, payload_len);
  st32(hdr + 12, crc);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc != CLS_OK) return rc;
  if (payload_len > 0 && payload != NULL) {
    rc = cls_write_all(cb, inst, payload, payload_len);
    if (rc != CLS_OK) return rc;
  }
  return CLS_OK;
}

// Detects exact BMP byte length at buf[pos..buf_len). Returns 0 if not a candidate.
static size_t probe_bmp_span(const uint8_t* buf, size_t buf_len, size_t pos,
                             uint32_t min_img) {
  size_t avail = buf_len - pos;
  if (avail < 30 || avail < min_img) return 0;
  const uint8_t* p = buf + pos;
  if (p[0] != 'B' || p[1] != 'M') return 0;

  uint32_t bf_size = ld32(p + 2);
  uint16_t rsv1 = ld16(p + 6);
  uint16_t rsv2 = ld16(p + 8);
  uint32_t offs = ld32(p + 10);
  uint32_t hdrs = ld32(p + 14);
  if (rsv1 != 0 || rsv2 != 0) return 0;
  if (hdrs != 12 && hdrs != 40 && hdrs != 56 && hdrs != 108 && hdrs != 124)
    return 0;
  if (offs < 18 || offs < hdrs + 14 || offs > 2048) return 0;
  if (bf_size < min_img || bf_size <= offs || bf_size > avail ||
      bf_size > kMaxSingleImage)
    return 0;

  int32_t w = 0, h = 0;
  uint16_t bpp = 0, planes = 0;
  uint32_t cmode = 0;
  if (hdrs == 12) {
    w = (int32_t)ld16(p + 18);
    h = (int32_t)ld16(p + 20);
    planes = ld16(p + 22);
    bpp = ld16(p + 24);
  } else {
    w = (int32_t)ld32(p + 18);
    h = (int32_t)ld32(p + 22);
    planes = ld16(p + 26);
    bpp = ld16(p + 28);
    cmode = ld32(p + 30);
    if (h == INT32_MIN) return 0;
    if (h < 0) h = -h;
  }
  if (planes != 1) return 0;
  if (w <= 0 || h <= 0 || w > 32768 || h > 32768) return 0;
  if (bpp != 1 && bpp != 4 && bpp != 8 && bpp != 16 && bpp != 24 && bpp != 32)
    return 0;
  if (cmode != 0 && cmode != 3) return 0;
  if (cmode == 0 && bpp == 16) return 0;
  if (cmode == 3 && bpp <= 8) return 0;

  uint64_t row_bits = (uint64_t)w * (uint64_t)bpp;
  uint64_t row_bytes = ((row_bits + 31u) / 32u) * 4u;
  uint64_t pixel_bytes = row_bytes * (uint64_t)h;
  if ((uint64_t)offs + pixel_bytes > (uint64_t)bf_size) return 0;
  if (pixel_bytes > (128ULL << 20)) return 0;
  return (size_t)bf_size;
}

// Parses a binary PNM (P4/P5/P6) header and computes exact total image size.
// Matches packPNM's scan_header_pnm whitespace/comment rules so headers round-trip.
static size_t probe_pnm_span(const uint8_t* buf, size_t buf_len, size_t pos,
                             uint32_t min_img) {
  size_t avail = buf_len - pos;
  if (avail < 12 || avail < min_img) return 0;
  const uint8_t* p = buf + pos;
  if (p[0] != 'P') return 0;
  char kind = (char)p[1];
  if (kind != '4' && kind != '5' && kind != '6') return 0;
  if (p[2] != ' ' && p[2] != '\n' && p[2] != '\r') return 0;

  size_t max_hdr = std::min<size_t>(avail, 1023u);
  int tokens = (kind == '4') ? 2 : 3;
  uint64_t vals[3] = {0, 0, 0};
  int got = 0;
  size_t i = 2;
  bool in_comment = false;
  while (i < max_hdr && got < tokens) {
    uint8_t c = p[i];
    if (in_comment) {
      if (c == '\n' || c == '\r') in_comment = false;
      i++;
      continue;
    }
    if (c == '#') {
      in_comment = true;
      i++;
      continue;
    }
    if (c == ' ' || c == '\n' || c == '\r') {
      i++;
      continue;
    }
    if (c < '0' || c > '9') return 0;
    uint64_t v = 0;
    while (i < max_hdr && p[i] >= '0' && p[i] <= '9') {
      v = v * 10u + (uint64_t)(p[i] - '0');
      if (v > 65536u) return 0;
      i++;
    }
    if (i >= max_hdr) return 0;
    uint8_t sep = p[i];
    if (sep != ' ' && sep != '\n' && sep != '\r') return 0;
    vals[got++] = v;
    i++; // consume the single separator byte immediately after the token
  }
  if (got != tokens) return 0;

  uint64_t w = vals[0];
  uint64_t h = vals[1];
  uint64_t maxval = (kind == '4') ? 1u : vals[2];
  if (w == 0 || h == 0 || w > 32768u || h > 32768u) return 0;
  if (kind != '4' && (maxval == 0 || maxval >= 65536u)) return 0;

  uint64_t pixel_bytes = 0;
  if (kind == '4') {
    pixel_bytes = ((w + 7u) / 8u) * h;
  } else {
    uint64_t cmpc = (kind == '6') ? 3u : 1u;
    uint64_t bps = (maxval >= 256u) ? 2u : 1u;
    pixel_bytes = w * h * cmpc * bps;
  }
  if (pixel_bytes > (128ULL << 20)) return 0;
  uint64_t total = (uint64_t)i + pixel_bytes;
  if (total < min_img || total > avail || total > kMaxSingleImage) return 0;
  return (size_t)total;
}

static bool ppn_convert_mem(const uint8_t* in, size_t in_size,
                            std::vector<uint8_t>& out) {
  out.clear();
  if (in_size < 4 || in_size > (size_t)INT_MAX) return false;
  ppnlib_init_streams((void*)in, 1, (int)in_size, NULL, 1);
  unsigned char* out_ptr = NULL;
  unsigned int out_sz = 0;
  char msg[256];
  msg[0] = '\0';
  bool ok = ppnlib_convert_stream2mem(&out_ptr, &out_sz, msg);
  if (!ok || !out_ptr || out_sz == 0) {
    if (out_ptr) free(out_ptr);
    return false;
  }
  try {
    out.assign(out_ptr, out_ptr + out_sz);
  } catch (...) {
    free(out_ptr);
    return false;
  }
  free(out_ptr);
  return true;
}

static int compress_chunk(CLS_CALLBACK cb, void* inst, const uint8_t* buf,
                          size_t buf_len, const PpnOpts& opts,
                          std::vector<uint8_t>& comp_buf,
                          std::vector<uint8_t>& verify_buf) {
  size_t raw_start = 0;
  size_t pos = 0;
  while (pos < buf_len) {
    size_t span = 0;
    uint8_t b = buf[pos];
    if (b == 'B' && opts.enable_bmp) {
      span = probe_bmp_span(buf, buf_len, pos, opts.min_img);
    } else if (b == 'P' && opts.enable_pnm) {
      span = probe_pnm_span(buf, buf_len, pos, opts.min_img);
    }

    if (span >= opts.min_img && span <= buf_len - pos) {
      bool use_ppn = false;
      if (ppn_convert_mem(buf + pos, span, comp_buf) &&
          comp_buf.size() < span && comp_buf.size() <= (size_t)UINT32_MAX) {
        if (!opts.verify_roundtrip) {
          use_ppn = true;
        } else if (ppn_convert_mem(comp_buf.data(), comp_buf.size(),
                                   verify_buf) &&
                   verify_buf.size() == span &&
                   memcmp(verify_buf.data(), buf + pos, span) == 0) {
          use_ppn = true;
        }
      }

      if (use_ppn) {
        if (pos > raw_start) {
          size_t rlen = pos - raw_start;
          uint32_t rcrc = crc32_ieee_update(0u, buf + raw_start, rlen);
          int rc = emit_record(cb, inst, kRecRaw, 0, (uint32_t)rlen,
                               buf + raw_start, (uint32_t)rlen, rcrc);
          if (rc != CLS_OK) return rc;
        }
        uint32_t icrc = crc32_ieee_update(0u, buf + pos, span);
        int rc = emit_record(cb, inst, kRecPpn, 0, (uint32_t)span,
                             comp_buf.data(), (uint32_t)comp_buf.size(), icrc);
        if (rc != CLS_OK) return rc;
        pos += span;
        raw_start = pos;
        continue;
      }
    }
    pos++;
  }

  if (buf_len > raw_start) {
    size_t rlen = buf_len - raw_start;
    uint32_t rcrc = crc32_ieee_update(0u, buf + raw_start, rlen);
    int rc = emit_record(cb, inst, kRecRaw, 0, (uint32_t)rlen, buf + raw_start,
                         (uint32_t)rlen, rcrc);
    if (rc != CLS_OK) return rc;
  }
  return CLS_OK;
}

static int do_compress(CLS_CALLBACK cb, void* inst, const PpnOpts& opts) {
  uint8_t shdr[kStreamHdrSize];
  memcpy(shdr, kMagic, 4);
  shdr[4] = kFormatVersion;
  shdr[5] = 0;
  shdr[6] = 0;
  shdr[7] = 0;
  st32(shdr + 8, crc32_ieee_update(0u, shdr, 8));
  int rc = cls_write_all(cb, inst, shdr, sizeof(shdr));
  if (rc != CLS_OK) return rc;

  std::vector<uint8_t> chunk;
  std::vector<uint8_t> comp_buf;
  std::vector<uint8_t> verify_buf;
  try {
    chunk.reserve(std::min<size_t>(opts.chunk_size, 1u << 20));
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    chunk.clear();
    while (chunk.size() < opts.chunk_size) {
      size_t want = std::min<size_t>(kIoReadQuantum,
                                     opts.chunk_size - chunk.size());
      size_t old_sz = chunk.size();
      try {
        chunk.resize(old_sz + want);
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      int got = cb(inst, CLS_PARTIAL_READ, chunk.data() + old_sz, (int)want);
      if (got < 0) return got;
      chunk.resize(old_sz + (size_t)got);
      if (got == 0) break;
    }

    if (chunk.empty()) break;

    total_raw += (uint64_t)chunk.size();
    stream_crc = crc32_ieee_update(stream_crc, chunk.data(), chunk.size());

    rc = compress_chunk(cb, inst, chunk.data(), chunk.size(), opts, comp_buf,
                        verify_buf);
    if (rc != CLS_OK) return rc;
  }

  return emit_record(cb, inst, kRecEnd, 0, (uint32_t)(total_raw & 0xFFFFFFFFu),
                     NULL, (uint32_t)(total_raw >> 32), stream_crc);
}

static int do_decompress(CLS_CALLBACK cb, void* inst) {
  uint8_t shdr[kStreamHdrSize];
  int hr = cls_read_full(cb, inst, shdr, sizeof(shdr));
  if (hr < 0) return hr;
  if (hr != (int)sizeof(shdr)) return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (memcmp(shdr, kMagic, 4) != 0 || shdr[4] != kFormatVersion ||
      shdr[5] != 0 || shdr[6] != 0 || shdr[7] != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (ld32(shdr + 8) != crc32_ieee_update(0u, shdr, 8))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  std::vector<uint8_t> payload;
  std::vector<uint8_t> decoded;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    uint8_t rhdr[kRecHdrSize];
    int rr = cls_read_full(cb, inst, rhdr, sizeof(rhdr));
    if (rr < 0) return rr;
    if (rr != (int)sizeof(rhdr)) return CLS_ERROR_BAD_COMPRESSED_DATA;

    uint8_t kind = rhdr[0];
    uint8_t flags = rhdr[1];
    if (flags != 0 || rhdr[2] != 0 || rhdr[3] != 0)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    uint32_t raw_len = ld32(rhdr + 4);
    uint32_t pay_len = ld32(rhdr + 8);
    uint32_t want_crc = ld32(rhdr + 12);

    if (kind == kRecEnd) {
      uint64_t expected_total =
          (uint64_t)raw_len | ((uint64_t)pay_len << 32);
      if (expected_total != total_raw || want_crc != stream_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      // Reject unexpected trailing bytes
      uint8_t extra = 0;
      int er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (er < 0) return er;
      if (er != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }

    if (kind == kRecRaw) {
      if (pay_len != raw_len || raw_len > kMaxChunkSize)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint32_t rec_crc = 0;
      size_t rem = raw_len;
      try {
        payload.resize(std::min<size_t>(rem, kIoReadQuantum));
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      while (rem > 0) {
        size_t take = std::min<size_t>(rem, payload.size());
        int gr = cls_read_full(cb, inst, payload.data(), take);
        if (gr < 0) return gr;
        if (gr != (int)take) return CLS_ERROR_BAD_COMPRESSED_DATA;
        rec_crc = crc32_ieee_update(rec_crc, payload.data(), take);
        stream_crc = crc32_ieee_update(stream_crc, payload.data(), take);
        int wr = cls_write_all(cb, inst, payload.data(), take);
        if (wr != CLS_OK) return wr;
        rem -= take;
      }
      if (rec_crc != want_crc) return CLS_ERROR_BAD_COMPRESSED_DATA;
      total_raw += raw_len;
    } else if (kind == kRecPpn) {
      if (raw_len == 0 || raw_len > kMaxSingleImage || pay_len == 0 ||
          pay_len > kMaxSingleImage)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      try {
        payload.resize(pay_len);
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      int gr = cls_read_full(cb, inst, payload.data(), pay_len);
      if (gr < 0) return gr;
      if (gr != (int)pay_len) return CLS_ERROR_BAD_COMPRESSED_DATA;

      if (!ppn_convert_mem(payload.data(), payload.size(), decoded) ||
          decoded.size() != raw_len)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint32_t rec_crc =
          crc32_ieee_update(0u, decoded.data(), decoded.size());
      if (rec_crc != want_crc) return CLS_ERROR_BAD_COMPRESSED_DATA;

      stream_crc = crc32_ieee_update(stream_crc, decoded.data(), decoded.size());
      int wr = cls_write_all(cb, inst, decoded.data(), decoded.size());
      if (wr != CLS_OK) return wr;
      total_raw += raw_len;
    } else {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
  }
}

static int do_probe(CLS_CALLBACK cb, void* inst) {
  uint8_t buf[32];
  int got = cls_read_full(cb, inst, buf, sizeof(buf));
  if (got < 0) return got;
  if (got >= 18 && buf[0] == 'B' && buf[1] == 'M') {
    uint32_t fsz = ld32(buf + 2);
    uint32_t off = ld32(buf + 10);
    uint32_t dib = ld32(buf + 14);
    if (fsz >= 54u && off >= 54u && off < fsz &&
        (dib == 40u || dib == 108u || dib == 124u))
      return 90;
  }
  if (got >= 7 && buf[0] == 'P' &&
      (buf[1] == '4' || buf[1] == '5' || buf[1] == '6') &&
      (buf[2] == '\n' || buf[2] == ' ' || buf[2] == '\t' || buf[2] == '\r')) {
    int need = (buf[1] == '4') ? 2 : 3;
    uint64_t vals[3] = {0, 0, 0};
    int parsed = 0;
    int i = 2;
    bool in_comment = false;
    while (i < got && parsed < need) {
      uint8_t c = buf[i];
      if (in_comment) {
        if (c == '\n' || c == '\r') in_comment = false;
        i++;
        continue;
      }
      if (c == '#') {
        in_comment = true;
        i++;
        continue;
      }
      if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
        i++;
        continue;
      }
      if (c < '0' || c > '9') return 0;
      uint64_t v = 0;
      while (i < got && buf[i] >= '0' && buf[i] <= '9') {
        v = v * 10u + (uint64_t)(buf[i] - '0');
        if (v > 65536u) return 0;
        i++;
      }
      if (i >= got) return 0;
      uint8_t sep = buf[i];
      if (sep != ' ' && sep != '\n' && sep != '\r' && sep != '\t') return 0;
      vals[parsed++] = v;
      i++;
    }
    if (parsed == need && vals[0] > 0u && vals[1] > 0u &&
        (need == 2 || (vals[2] >= 1u && vals[2] <= 65535u)))
      return 85;
  }
  return 0;
}

static int clamp_mem_i32(uint64_t bytes) {
  if (bytes > (uint64_t)INT_MAX) return INT_MAX;
  return (int)bytes;
}

} // namespace

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (!callback) return CLS_ERROR_GENERAL;

  try {
    switch (op) {
    case CLS_INIT:
      callback(instance, CLS_ID, (void*)"packpnm.freearc-c", 0);
      callback(instance, CLS_VERSION, (void*)"1.6.0", 0);
      callback(instance, CLS_THREAD_SAFE, NULL, 0);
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
      PpnOpts opts;
      rc = parse_params(raw, &opts);
      if (rc != CLS_OK) return rc;
      uint64_t blk = opts.chunk_size;
      callback(instance, CLS_BLOCK, NULL, clamp_mem_i32(blk));
      callback(instance, CLS_MEMORY, NULL, clamp_mem_i32(blk * 3ULL + (8ULL << 20)));
      callback(instance, CLS_DECOMPRESSION_MEMORY, NULL,
               clamp_mem_i32(blk * 2ULL + (8ULL << 20)));
      callback(instance, CLS_EXPAND_DATA, NULL, 1);
      return CLS_OK;
    }

    case CLS_COMPRESS: {
      char raw[CLS_MAX_PARAMSTR_SIZE];
      memset(raw, 0, sizeof(raw));
      int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      PpnOpts opts;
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
