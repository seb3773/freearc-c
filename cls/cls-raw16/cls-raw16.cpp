/*
 * cls-raw16.cpp - Native 64-bit CLS v0.10 lossless 8/16-bit image & scientific
 * raster filter (TIFF, FITS, PGM/PPM-16, and raw heightmaps/DEMs) for FreeArc-c.
 *
 * Uses Team CharLS (JPEG-LS ISO/IEC 14495-1, BSD-3-Clause) with NEAR=0 strictly
 * lossless coding. Headers, metadata, and any trailing bytes are preserved
 * verbatim so every file round-trips 100% bit-exact.
 *
 * Thread safety: CharLS is completely stateless -> CLS_THREAD_SAFE = 1.
 *
 * Stream format (R161 v1):
 *   Stream Header (12 bytes):
 *     "R161" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | header_crc32 (4 LE)
 *   Sequence of 20-byte-headed records until kRecEnd:
 *     kind (1): 0x00 = RAW literal, 0x01 = JPEG-LS payload, 0xFF = END
 *     xform (1): bit 0 = swap16 (BE<->LE), bit 1 = xor0x8000 (signed int16 bias)
 *     reserved (2): 0
 *     raw_len (4 LE): restored byte size (for END: low32 of total_raw)
 *     pay_len (4 LE): stored payload byte size (for END: high32 of total_raw)
 *     raw_crc (4 LE): IEEE CRC-32 of raw bytes (for END: full-stream raw CRC-32)
 *     pay_crc (4 LE): IEEE CRC-32 of payload bytes (for END: 0)
 *     payload[pay_len] (none for END)
 */

#define CHARLS_STATIC 1

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <algorithm>
#include <new>
#include <string>
#include <vector>

#include "charls/charls.h"
#include "cls.h"

#ifdef _WIN32
#define CLS_EXPORT extern "C" __declspec(dllexport)
#else
#define CLS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint8_t kMagic[4] = {'R', '1', '6', '1'};
constexpr uint8_t kFormatVersion = 1u;
constexpr size_t kStreamHdrSize = 12u;
constexpr size_t kRecHdrSize = 20u;

constexpr uint8_t kRecRaw = 0x00u;
constexpr uint8_t kRecJls = 0x01u;
constexpr uint8_t kRecEnd = 0xFFu;

constexpr uint8_t kXformSwap16 = 0x01u;
constexpr uint8_t kXformXor8000 = 0x02u;

constexpr uint32_t kMinChunkSize = 64u * 1024u;
constexpr uint32_t kDefaultChunkSize = 32u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 256u * 1024u * 1024u;

constexpr uint32_t kMinImageBytes = 256u;
constexpr uint32_t kMaxSingleImage = 128u * 1024u * 1024u;
constexpr uint32_t kMaxDim = 32768u;
constexpr size_t kIoQuantum = 256u * 1024u;

struct Raw16Opts {
  uint32_t chunk_size;
  int enable_tiff;
  int enable_fits;
  int enable_pnm;
  int verify_roundtrip;
  /* Optional headerless raw image mode */
  uint32_t raw_w;
  uint32_t raw_h;
  uint32_t raw_bpp;    /* 8 or 16 */
  uint32_t raw_ch;     /* 1 or 3 */
  int raw_be;
  int raw_signed;
};

static void init_default_opts(Raw16Opts* o) {
  o->chunk_size = kDefaultChunkSize;
  o->enable_tiff = 1;
  o->enable_fits = 1;
  o->enable_pnm = 1;
  o->verify_roundtrip = 1;
  o->raw_w = 0;
  o->raw_h = 0;
  o->raw_bpp = 16;
  o->raw_ch = 1;
  o->raw_be = 0;
  o->raw_signed = 0;
}

static inline void st32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t ld32_le(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline uint32_t ld32_be(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline uint16_t ld16_le(const uint8_t* p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint16_t ld16_be(const uint8_t* p) {
  return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}

static inline uint32_t ld32_e(const uint8_t* p, bool be) {
  return be ? ld32_be(p) : ld32_le(p);
}

static inline uint16_t ld16_e(const uint8_t* p, bool be) {
  return be ? ld16_be(p) : ld16_le(p);
}

struct Crc32IeeeTable {
  uint32_t t[256];
  Crc32IeeeTable() {
    for (uint32_t i = 0; i < 256u; i++) {
      uint32_t c = i;
      for (int b = 0; b < 8; b++)
        c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
      t[i] = c;
    }
  }
};
static const Crc32IeeeTable kCrc32IeeeTable;

static uint32_t crc32_ieee_update(uint32_t crc, const uint8_t* data, size_t len) {
  uint32_t c = ~crc;
  for (size_t i = 0; i < len; i++)
    c = kCrc32IeeeTable.t[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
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

static bool parse_u32_range(const char* raw, uint32_t min_v, uint32_t max_v,
                            uint32_t* out) {
  if (!raw || !isdigit((unsigned char)*raw)) return false;
  uint64_t v = 0;
  const char* p = raw;
  while (isdigit((unsigned char)*p)) {
    v = v * 10u + (uint64_t)(*p - '0');
    if (v > max_v) return false;
    p++;
  }
  if (*p != '\0' || v < min_v) return false;
  *out = (uint32_t)v;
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

static int parse_params(const char* raw, Raw16Opts* opts) {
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
    } else if (ascii_ieq(key.c_str(), "tiff")) {
      if (!parse_bool01(val.c_str(), &opts->enable_tiff))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "fits")) {
      if (!parse_bool01(val.c_str(), &opts->enable_fits))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "pnm")) {
      if (!parse_bool01(val.c_str(), &opts->enable_pnm))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "verify")) {
      if (!parse_bool01(val.c_str(), &opts->verify_roundtrip))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "w")) {
      if (!parse_u32_range(val.c_str(), 1u, kMaxDim, &opts->raw_w))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "h")) {
      if (!parse_u32_range(val.c_str(), 1u, kMaxDim, &opts->raw_h))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "bpp")) {
      uint32_t bpp = 0;
      if (!parse_u32_range(val.c_str(), 8u, 16u, &bpp) ||
          (bpp != 8u && bpp != 16u))
        return CLS_ERROR_INVALID_COMPRESSOR;
      opts->raw_bpp = bpp;
    } else if (ascii_ieq(key.c_str(), "ch")) {
      uint32_t ch = 0;
      if (!parse_u32_range(val.c_str(), 1u, 3u, &ch) || (ch != 1u && ch != 3u))
        return CLS_ERROR_INVALID_COMPRESSOR;
      opts->raw_ch = ch;
    } else if (ascii_ieq(key.c_str(), "be")) {
      if (!parse_bool01(val.c_str(), &opts->raw_be))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "signed")) {
      if (!parse_bool01(val.c_str(), &opts->raw_signed))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else if (ascii_ieq(key.c_str(), "raw")) {
      size_t x = val.find('x');
      if (x == std::string::npos) x = val.find('X');
      if (x == std::string::npos) return CLS_ERROR_INVALID_COMPRESSOR;
      std::string ws = val.substr(0, x);
      std::string hs = val.substr(x + 1);
      if (!parse_u32_range(ws.c_str(), 1u, kMaxDim, &opts->raw_w) ||
          !parse_u32_range(hs.c_str(), 1u, kMaxDim, &opts->raw_h))
        return CLS_ERROR_INVALID_COMPRESSOR;
    } else {
      return CLS_ERROR_INVALID_COMPRESSOR;
    }
  }

  if ((opts->raw_w == 0) != (opts->raw_h == 0))
    return CLS_ERROR_INVALID_COMPRESSOR;
  if (opts->raw_w > 0) {
    uint64_t fsz = (uint64_t)opts->raw_w * (uint64_t)opts->raw_h *
                   (uint64_t)opts->raw_ch * (uint64_t)(opts->raw_bpp / 8u);
    if (fsz == 0 || fsz > kMaxSingleImage)
      return CLS_ERROR_INVALID_COMPRESSOR;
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
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX) chunk = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_READ, dst + off, (int)chunk);
    if (rc < 0) return rc;
    if (rc == 0) break;
    off += (size_t)rc;
    if ((size_t)rc < chunk) break;
  }
  if (off > (size_t)INT_MAX) return CLS_ERROR_READ;
  return (int)off;
}

static int emit_record(CLS_CALLBACK cb, void* inst, uint8_t kind, uint8_t xform,
                       uint32_t raw_len, const uint8_t* payload,
                       uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc) {
  uint8_t hdr[kRecHdrSize];
  hdr[0] = kind;
  hdr[1] = xform;
  hdr[2] = 0;
  hdr[3] = 0;
  st32(hdr + 4, raw_len);
  st32(hdr + 8, pay_len);
  st32(hdr + 12, raw_crc);
  st32(hdr + 16, pay_crc);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc != CLS_OK) return rc;
  if (pay_len > 0 && payload != NULL) {
    rc = cls_write_all(cb, inst, payload, pay_len);
    if (rc != CLS_OK) return rc;
  }
  return CLS_OK;
}

struct ImageDesc {
  size_t pixel_off;  /* offset from candidate start */
  size_t pixel_len;  /* exact byte length of uncompressed pixel plane */
  uint32_t width;
  uint32_t height;
  uint32_t bpp;      /* 8 or 16 */
  uint32_t channels; /* 1 or 3 */
  uint8_t xform;     /* kXformSwap16 | kXformXor8000 */
};

static bool check_image_bounds(uint32_t w, uint32_t h, uint32_t ch,
                               uint32_t bpp, uint64_t* out_len) {
  if (w == 0 || h == 0 || w > kMaxDim || h > kMaxDim) return false;
  if (ch != 1u && ch != 3u) return false;
  if (bpp != 8u && bpp != 16u) return false;
  uint64_t sz = (uint64_t)w * (uint64_t)h * (uint64_t)ch * (uint64_t)(bpp / 8u);
  if (sz < kMinImageBytes || sz > kMaxSingleImage) return false;
  *out_len = sz;
  return true;
}

/* Reads TIFF tag scalar value (SHORT or LONG) from a 12-byte IFD entry. */
static bool tiff_read_u32_tag(const uint8_t* p, size_t avail, const uint8_t* e,
                              bool be, uint32_t* out) {
  uint16_t type = ld16_e(e + 2, be);
  uint32_t count = ld32_e(e + 4, be);
  if (count == 0) return false;
  if (type == 3u) { /* SHORT */
    if (count == 1u) {
      *out = (uint32_t)ld16_e(e + 8, be);
      return true;
    }
    uint32_t off = ld32_e(e + 8, be);
    if ((uint64_t)off + (uint64_t)count * 2u > avail) return false;
    uint16_t v0 = ld16_e(p + off, be);
    for (uint32_t i = 1; i < count; i++) {
      if (ld16_e(p + off + i * 2u, be) != v0) return false; /* mixed bps */
    }
    *out = (uint32_t)v0;
    return true;
  }
  if (type == 4u && count == 1u) { /* LONG */
    *out = ld32_e(e + 8, be);
    return true;
  }
  return false;
}

/* Detects classic uncompressed TIFF (LE "II" or BE "MM") with contiguous strips. */
static bool probe_tiff(const uint8_t* buf, size_t buf_len, size_t pos,
                       ImageDesc* desc) {
  size_t avail = buf_len - pos;
  if (avail < 64u) return false;
  const uint8_t* p = buf + pos;
  bool be = false;
  if (p[0] == 'I' && p[1] == 'I')
    be = false;
  else if (p[0] == 'M' && p[1] == 'M')
    be = true;
  else
    return false;
  if (ld16_e(p + 2, be) != 42u) return false;
  uint32_t ifd_off = ld32_e(p + 4, be);
  if (ifd_off < 8u || (uint64_t)ifd_off + 2u > avail) return false;
  uint16_t nent = ld16_e(p + ifd_off, be);
  if (nent == 0 || nent > 256u) return false;
  if ((uint64_t)ifd_off + 2u + (uint64_t)nent * 12u > avail) return false;

  uint32_t width = 0, height = 0, bps = 0, comp = 1, spp = 1, planar = 1;
  uint32_t strip_off = 0, strip_bytes = 0;
  bool has_strip_off = false, has_strip_bytes = false;
  bool single_contiguous = true;

  for (uint16_t i = 0; i < nent; i++) {
    const uint8_t* e = p + ifd_off + 2u + (size_t)i * 12u;
    uint16_t tag = ld16_e(e, be);
    uint16_t type = ld16_e(e + 2, be);
    uint32_t count = ld32_e(e + 4, be);

    switch (tag) {
    case 256u: if (!tiff_read_u32_tag(p, avail, e, be, &width)) return false; break;
    case 257u: if (!tiff_read_u32_tag(p, avail, e, be, &height)) return false; break;
    case 258u: if (!tiff_read_u32_tag(p, avail, e, be, &bps)) return false; break;
    case 259u: if (!tiff_read_u32_tag(p, avail, e, be, &comp)) return false; break;
    case 277u: if (!tiff_read_u32_tag(p, avail, e, be, &spp)) return false; break;
    case 284u: if (!tiff_read_u32_tag(p, avail, e, be, &planar)) return false; break;
    case 273u: { /* StripOffsets */
      if (count == 1u) {
        if (!tiff_read_u32_tag(p, avail, e, be, &strip_off)) return false;
        has_strip_off = true;
      } else {
        single_contiguous = false;
      }
      break;
    }
    case 279u: { /* StripByteCounts */
      if (count == 1u) {
        if (!tiff_read_u32_tag(p, avail, e, be, &strip_bytes)) return false;
        has_strip_bytes = true;
      } else {
        single_contiguous = false;
      }
      break;
    }
    default:
      (void)type;
      break;
    }
  }

  if (!single_contiguous || !has_strip_off || !has_strip_bytes) return false;
  if (comp != 1u || planar != 1u) return false;
  uint64_t expected = 0;
  if (!check_image_bounds(width, height, spp, bps, &expected)) return false;
  if ((uint64_t)strip_bytes != expected) return false;
  if (strip_off < 8u || (uint64_t)strip_off + expected > avail) return false;

  desc->pixel_off = strip_off;
  desc->pixel_len = (size_t)expected;
  desc->width = width;
  desc->height = height;
  desc->bpp = bps;
  desc->channels = spp;
  desc->xform = (be && bps == 16u) ? kXformSwap16 : 0u;
  return true;
}

static bool fits_parse_card_int(const uint8_t* card, const char* key,
                                int64_t* out) {
  size_t klen = strlen(key);
  if (memcmp(card, key, klen) != 0) return false;
  for (size_t i = klen; i < 8u; i++) {
    if (card[i] != ' ') return false;
  }
  if (card[8] != '=' || card[9] != ' ') return false;
  size_t i = 10u;
  while (i < 80u && card[i] == ' ') i++;
  bool neg = false;
  if (i < 80u && (card[i] == '-' || card[i] == '+')) {
    neg = (card[i] == '-');
    i++;
  }
  if (i >= 80u || !isdigit(card[i])) return false;
  int64_t v = 0;
  while (i < 80u && isdigit(card[i])) {
    if (v > (INT64_MAX - 9) / 10) return false;
    v = v * 10 + (card[i] - '0');
    i++;
  }
  *out = neg ? -v : v;
  return true;
}

/* Detects standard 2D FITS image (BITPIX=8 or signed 16, big-endian). */
static bool probe_fits(const uint8_t* buf, size_t buf_len, size_t pos,
                       ImageDesc* desc) {
  size_t avail = buf_len - pos;
  if (avail < 2880u + kMinImageBytes) return false;
  const uint8_t* p = buf + pos;
  static const char kFitsSig[] = "SIMPLE  =                    T";
  if (memcmp(p, kFitsSig, sizeof(kFitsSig) - 1u) != 0) return false;

  int64_t bitpix = 0, naxis = 0, naxis1 = 0, naxis2 = 0;
  bool found_end = false;
  size_t hdr_bytes = 0;
  size_t max_hdr = std::min<size_t>(avail, 2880u * 32u);

  for (size_t off = 0; off + 80u <= max_hdr; off += 80u) {
    const uint8_t* card = p + off;
    int64_t val = 0;
    if (fits_parse_card_int(card, "BITPIX", &val))
      bitpix = val;
    else if (fits_parse_card_int(card, "NAXIS", &val))
      naxis = val;
    else if (fits_parse_card_int(card, "NAXIS1", &val))
      naxis1 = val;
    else if (fits_parse_card_int(card, "NAXIS2", &val))
      naxis2 = val;
    else if (memcmp(card, "END     ", 8u) == 0) {
      found_end = true;
      hdr_bytes = ((off + 80u) + 2879u) / 2880u * 2880u;
      break;
    }
  }
  if (!found_end || hdr_bytes == 0 || naxis != 2) return false;
  if (bitpix != 8 && bitpix != 16) return false;
  if (naxis1 <= 0 || naxis2 <= 0 ||
      naxis1 > (int64_t)UINT32_MAX || naxis2 > (int64_t)UINT32_MAX) return false;

  uint64_t expected = 0;
  if (!check_image_bounds((uint32_t)naxis1, (uint32_t)naxis2, 1u,
                          (uint32_t)bitpix, &expected))
    return false;
  if ((uint64_t)hdr_bytes + expected > avail) return false;

  desc->pixel_off = hdr_bytes;
  desc->pixel_len = (size_t)expected;
  desc->width = (uint32_t)naxis1;
  desc->height = (uint32_t)naxis2;
  desc->bpp = (uint32_t)bitpix;
  desc->channels = 1u;
  desc->xform = (bitpix == 16) ? (uint8_t)(kXformSwap16 | kXformXor8000) : 0u;
  return true;
}

/* Detects binary PGM (P5) / PPM (P6) focusing on 16-bit (and 8-bit if enabled). */
static bool probe_pnm16(const uint8_t* buf, size_t buf_len, size_t pos,
                        ImageDesc* desc) {
  size_t avail = buf_len - pos;
  if (avail < 16u + kMinImageBytes) return false;
  const uint8_t* p = buf + pos;
  if (p[0] != 'P' || (p[1] != '5' && p[1] != '6')) return false;
  if (p[2] != ' ' && p[2] != '\n' && p[2] != '\r' && p[2] != '\t') return false;

  uint32_t ch = (p[1] == '6') ? 3u : 1u;
  size_t max_hdr = std::min<size_t>(avail, 1024u);
  uint64_t vals[3] = {0, 0, 0};
  int got = 0;
  size_t i = 2;
  bool in_comment = false;
  while (i < max_hdr && got < 3) {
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
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
      i++;
      continue;
    }
    if (c < '0' || c > '9') return false;
    uint64_t v = 0;
    while (i < max_hdr && p[i] >= '0' && p[i] <= '9') {
      v = v * 10u + (uint64_t)(p[i] - '0');
      if (v > 65536u) return false;
      i++;
    }
    if (i >= max_hdr) return false;
    uint8_t sep = p[i];
    if (sep != ' ' && sep != '\n' && sep != '\r' && sep != '\t') return false;
    vals[got++] = v;
    i++;
  }
  if (got != 3) return false;
  uint64_t maxval = vals[2];
  if (maxval < 256u || maxval > 65535u) return false; /* 16-bit focus */

  uint64_t expected = 0;
  if (!check_image_bounds((uint32_t)vals[0], (uint32_t)vals[1], ch, 16u,
                          &expected))
    return false;
  if ((uint64_t)i + expected > avail) return false;

  desc->pixel_off = i;
  desc->pixel_len = (size_t)expected;
  desc->width = (uint32_t)vals[0];
  desc->height = (uint32_t)vals[1];
  desc->bpp = 16u;
  desc->channels = ch;
  desc->xform = kXformSwap16; /* PNM 16-bit is big-endian */
  return true;
}

static void apply_xform_forward(const uint8_t* src, uint8_t* dst, size_t len,
                                uint8_t xform) {
  if (xform == 0u) {
    memcpy(dst, src, len);
    return;
  }
  bool swap16 = (xform & kXformSwap16) != 0;
  uint16_t bias = (xform & kXformXor8000) ? 0x8000u : 0u;
  for (size_t i = 0; i + 1u < len; i += 2u) {
    uint16_t v = swap16 ? ld16_be(src + i) : ld16_le(src + i);
    v ^= bias;
    dst[i] = (uint8_t)(v & 0xFFu);
    dst[i + 1u] = (uint8_t)(v >> 8);
  }
}

static void apply_xform_inverse(const uint8_t* src, uint8_t* dst, size_t len,
                                uint8_t xform) {
  if (xform == 0u) {
    memcpy(dst, src, len);
    return;
  }
  bool swap16 = (xform & kXformSwap16) != 0;
  uint16_t bias = (xform & kXformXor8000) ? 0x8000u : 0u;
  for (size_t i = 0; i + 1u < len; i += 2u) {
    uint16_t v = ld16_le(src + i);
    v ^= bias;
    if (swap16) {
      dst[i] = (uint8_t)(v >> 8);
      dst[i + 1u] = (uint8_t)(v & 0xFFu);
    } else {
      dst[i] = (uint8_t)(v & 0xFFu);
      dst[i + 1u] = (uint8_t)(v >> 8);
    }
  }
}

static bool jls_encode_pixels(const uint8_t* pixels, size_t pixel_len,
                              uint32_t w, uint32_t h, uint32_t ch,
                              uint32_t bpp, std::vector<uint8_t>& out) {
  out.clear();
  charls_jpegls_encoder* enc = charls_jpegls_encoder_create();
  if (!enc) return false;

  charls_frame_info fi;
  memset(&fi, 0, sizeof(fi));
  fi.width = w;
  fi.height = h;
  fi.bits_per_sample = (int32_t)bpp;
  fi.component_count = (int32_t)ch;

  bool ok =
      (charls_jpegls_encoder_set_frame_info(enc, &fi) ==
       charls::jpegls_errc::success) &&
      (charls_jpegls_encoder_set_near_lossless(enc, 0) ==
       charls::jpegls_errc::success) &&
      (charls_jpegls_encoder_set_interleave_mode(
           enc, (ch == 3u) ? charls::interleave_mode::sample
                           : charls::interleave_mode::none) ==
       charls::jpegls_errc::success);
  if (ok && ch == 3u && bpp == 8u) {
    /* HP1 reversible color transform helps RGB8 slightly */
    (void)charls_jpegls_encoder_set_color_transformation(
        enc, charls::color_transformation::hp1);
  }

  size_t est = 0;
  if (ok) {
    ok = (charls_jpegls_encoder_get_estimated_destination_size(enc, &est) ==
          charls::jpegls_errc::success);
  }
  if (ok) {
    try {
      out.resize(est);
    } catch (const std::bad_alloc&) {
      charls_jpegls_encoder_destroy(enc);
      return false;
    }
    ok = (charls_jpegls_encoder_set_destination_buffer(enc, out.data(),
                                                       out.size()) ==
          charls::jpegls_errc::success);
  }
  if (ok) {
    ok = (charls_jpegls_encoder_encode_from_buffer(enc, pixels, pixel_len,
                                                   0u) ==
          charls::jpegls_errc::success);
  }
  size_t written = 0;
  if (ok) {
    ok = (charls_jpegls_encoder_get_bytes_written(enc, &written) ==
          charls::jpegls_errc::success);
  }
  charls_jpegls_encoder_destroy(enc);
  if (!ok || written == 0) {
    out.clear();
    return false;
  }
  out.resize(written);
  return true;
}

static bool jls_decode_pixels(const uint8_t* comp, size_t comp_len,
                              uint32_t expect_len, std::vector<uint8_t>& out) {
  out.clear();
  charls_jpegls_decoder* dec = charls_jpegls_decoder_create();
  if (!dec) return false;

  bool ok =
      (charls_jpegls_decoder_set_source_buffer(dec, comp, comp_len) ==
       charls::jpegls_errc::success) &&
      (charls_jpegls_decoder_read_header(dec) ==
       charls::jpegls_errc::success);

  size_t dest_sz = 0;
  if (ok) {
    ok = (charls_jpegls_decoder_get_destination_size(dec, 0u, &dest_sz) ==
          charls::jpegls_errc::success);
    if (ok && dest_sz != (size_t)expect_len) ok = false;
  }
  if (ok) {
    try {
      out.resize(dest_sz);
    } catch (const std::bad_alloc&) {
      charls_jpegls_decoder_destroy(dec);
      return false;
    }
    ok = (charls_jpegls_decoder_decode_to_buffer(dec, out.data(), out.size(),
                                                 0u) ==
          charls::jpegls_errc::success);
  }
  charls_jpegls_decoder_destroy(dec);
  if (!ok) {
    out.clear();
    return false;
  }
  return true;
}

static int emit_maybe_jls(CLS_CALLBACK cb, void* inst, const uint8_t* pixels,
                          const ImageDesc& desc, int verify,
                          std::vector<uint8_t>& work,
                          std::vector<uint8_t>& comp,
                          std::vector<uint8_t>& check, bool* emitted_jls) {
  *emitted_jls = false;
  uint32_t raw_crc = crc32_ieee_update(0u, pixels, desc.pixel_len);

  const uint8_t* enc_in = pixels;
  if (desc.xform != 0u) {
    try {
      work.resize(desc.pixel_len);
    } catch (const std::bad_alloc&) {
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }
    apply_xform_forward(pixels, work.data(), desc.pixel_len, desc.xform);
    enc_in = work.data();
  }

  if (jls_encode_pixels(enc_in, desc.pixel_len, desc.width, desc.height,
                        desc.channels, desc.bpp, comp) &&
      comp.size() < desc.pixel_len && comp.size() <= (size_t)UINT32_MAX) {
    bool ok = true;
    if (verify) {
      ok = jls_decode_pixels(comp.data(), comp.size(),
                             (uint32_t)desc.pixel_len, check) &&
           memcmp(check.data(), enc_in, desc.pixel_len) == 0;
    }
    if (ok) {
      uint32_t pay_crc = crc32_ieee_update(0u, comp.data(), comp.size());
      *emitted_jls = true;
      return emit_record(cb, inst, kRecJls, desc.xform,
                         (uint32_t)desc.pixel_len, comp.data(),
                         (uint32_t)comp.size(), raw_crc, pay_crc);
    }
  }
  return CLS_OK;
}

static int compress_chunk_auto(CLS_CALLBACK cb, void* inst, const uint8_t* buf,
                               size_t len, const Raw16Opts& opts,
                               std::vector<uint8_t>& work,
                               std::vector<uint8_t>& comp,
                               std::vector<uint8_t>& check) {
  size_t raw_start = 0;
  size_t pos = 0;
  while (pos < len) {
    uint8_t b = buf[pos];
    ImageDesc desc;
    bool matched = false;
    if ((b == 'I' || b == 'M') && opts.enable_tiff)
      matched = probe_tiff(buf, len, pos, &desc);
    else if (b == 'S' && opts.enable_fits)
      matched = probe_fits(buf, len, pos, &desc);
    else if (b == 'P' && opts.enable_pnm)
      matched = probe_pnm16(buf, len, pos, &desc);

    if (matched) {
      size_t pix_start = pos + desc.pixel_off;
      bool emitted_jls = false;
      /* Flush header & any preceding raw bytes first if JLS succeeds */
      std::vector<uint8_t> saved;
      uint32_t raw_crc =
          crc32_ieee_update(0u, buf + pix_start, desc.pixel_len);
      const uint8_t* enc_in = buf + pix_start;
      if (desc.xform != 0u) {
        try {
          work.resize(desc.pixel_len);
        } catch (const std::bad_alloc&) {
          return CLS_ERROR_NOT_ENOUGH_MEMORY;
        }
        apply_xform_forward(buf + pix_start, work.data(), desc.pixel_len,
                            desc.xform);
        enc_in = work.data();
      }
      if (jls_encode_pixels(enc_in, desc.pixel_len, desc.width, desc.height,
                            desc.channels, desc.bpp, comp) &&
          comp.size() < desc.pixel_len && comp.size() <= (size_t)UINT32_MAX) {
        bool ok = true;
        if (opts.verify_roundtrip) {
          ok = jls_decode_pixels(comp.data(), comp.size(),
                                 (uint32_t)desc.pixel_len, check) &&
               memcmp(check.data(), enc_in, desc.pixel_len) == 0;
        }
        if (ok) {
          if (pix_start > raw_start) {
            size_t rlen = pix_start - raw_start;
            uint32_t rcrc = crc32_ieee_update(0u, buf + raw_start, rlen);
            int rc = emit_record(cb, inst, kRecRaw, 0u, (uint32_t)rlen,
                                 buf + raw_start, (uint32_t)rlen, rcrc, rcrc);
            if (rc != CLS_OK) return rc;
          }
          uint32_t pay_crc = crc32_ieee_update(0u, comp.data(), comp.size());
          int rc = emit_record(cb, inst, kRecJls, desc.xform,
                               (uint32_t)desc.pixel_len, comp.data(),
                               (uint32_t)comp.size(), raw_crc, pay_crc);
          if (rc != CLS_OK) return rc;
          pos = pix_start + desc.pixel_len;
          raw_start = pos;
          emitted_jls = true;
        }
      }
      if (emitted_jls) continue;
    }
    pos++;
  }

  if (len > raw_start) {
    size_t rlen = len - raw_start;
    uint32_t rcrc = crc32_ieee_update(0u, buf + raw_start, rlen);
    return emit_record(cb, inst, kRecRaw, 0u, (uint32_t)rlen, buf + raw_start,
                       (uint32_t)rlen, rcrc, rcrc);
  }
  return CLS_OK;
}

static int do_compress(CLS_CALLBACK cb, void* inst, const Raw16Opts& opts) {
  uint8_t shdr[kStreamHdrSize];
  memcpy(shdr, kMagic, 4);
  shdr[4] = kFormatVersion;
  shdr[5] = 0;
  shdr[6] = 0;
  shdr[7] = 0;
  st32(shdr + 8, crc32_ieee_update(0u, shdr, 8));
  int rc = cls_write_all(cb, inst, shdr, sizeof(shdr));
  if (rc != CLS_OK) return rc;

  std::vector<uint8_t> chunk, work, comp, check;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  if (opts.raw_w > 0 && opts.raw_h > 0) {
    size_t frame_sz = (size_t)opts.raw_w * (size_t)opts.raw_h *
                      (size_t)opts.raw_ch * (size_t)(opts.raw_bpp / 8u);
    uint8_t xform = 0u;
    if (opts.raw_bpp == 16u) {
      if (opts.raw_be) xform |= kXformSwap16;
      if (opts.raw_signed) xform |= kXformXor8000;
    }
    try {
      chunk.resize(frame_sz);
    } catch (const std::bad_alloc&) {
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }
    for (;;) {
      size_t got_total = 0;
      while (got_total < frame_sz) {
        size_t want = std::min<size_t>(kIoQuantum, frame_sz - got_total);
        int g = cb(inst, CLS_PARTIAL_READ, chunk.data() + got_total, (int)want);
        if (g < 0) return g;
        if (g == 0) break;
        got_total += (size_t)g;
      }
      if (got_total == 0) break;
      total_raw += (uint64_t)got_total;
      stream_crc = crc32_ieee_update(stream_crc, chunk.data(), got_total);

      bool emitted_jls = false;
      if (got_total == frame_sz) {
        ImageDesc desc = {0, frame_sz, opts.raw_w, opts.raw_h, opts.raw_bpp,
                          opts.raw_ch, xform};
        rc = emit_maybe_jls(cb, inst, chunk.data(), desc, opts.verify_roundtrip,
                            work, comp, check, &emitted_jls);
        if (rc != CLS_OK) return rc;
      }
      if (!emitted_jls) {
        uint32_t rcrc = crc32_ieee_update(0u, chunk.data(), got_total);
        rc = emit_record(cb, inst, kRecRaw, 0u, (uint32_t)got_total,
                         chunk.data(), (uint32_t)got_total, rcrc, rcrc);
        if (rc != CLS_OK) return rc;
      }
    }
  } else {
    for (;;) {
      chunk.clear();
      while (chunk.size() < opts.chunk_size) {
        size_t want =
            std::min<size_t>(kIoQuantum, opts.chunk_size - chunk.size());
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

      rc = compress_chunk_auto(cb, inst, chunk.data(), chunk.size(), opts, work,
                               comp, check);
      if (rc != CLS_OK) return rc;
    }
  }

  return emit_record(cb, inst, kRecEnd, 0u, (uint32_t)(total_raw & 0xFFFFFFFFu),
                     NULL, (uint32_t)(total_raw >> 32), stream_crc, 0u);
}

static int do_decompress(CLS_CALLBACK cb, void* inst) {
  uint8_t shdr[kStreamHdrSize];
  int hr = cls_read_full(cb, inst, shdr, sizeof(shdr));
  if (hr < 0) return hr;
  if (hr != (int)sizeof(shdr)) return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (memcmp(shdr, kMagic, 4) != 0 || shdr[4] != kFormatVersion ||
      shdr[5] != 0 || shdr[6] != 0 || shdr[7] != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (ld32_le(shdr + 8) != crc32_ieee_update(0u, shdr, 8))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  std::vector<uint8_t> pay, dec, out;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    uint8_t rhdr[kRecHdrSize];
    int rr = cls_read_full(cb, inst, rhdr, sizeof(rhdr));
    if (rr < 0) return rr;
    if (rr != (int)sizeof(rhdr)) return CLS_ERROR_BAD_COMPRESSED_DATA;

    uint8_t kind = rhdr[0];
    uint8_t xform = rhdr[1];
    if (rhdr[2] != 0 || rhdr[3] != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
    uint32_t raw_len = ld32_le(rhdr + 4);
    uint32_t pay_len = ld32_le(rhdr + 8);
    uint32_t want_raw_crc = ld32_le(rhdr + 12);
    uint32_t want_pay_crc = ld32_le(rhdr + 16);

    if (kind == kRecEnd) {
      uint64_t expected_total =
          (uint64_t)raw_len | ((uint64_t)pay_len << 32);
      if (xform != 0u || expected_total != total_raw ||
          want_raw_crc != stream_crc || want_pay_crc != 0u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint8_t extra = 0;
      int er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (er < 0) return er;
      if (er != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }

    if (kind == kRecRaw) {
      if (xform != 0u || pay_len != raw_len || want_pay_crc != want_raw_crc ||
          raw_len > kMaxChunkSize)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      try {
        pay.resize(std::min<size_t>(raw_len, kIoQuantum));
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      uint32_t rec_crc = 0;
      size_t rem = raw_len;
      while (rem > 0) {
        size_t take = std::min<size_t>(rem, pay.size());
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
    } else if (kind == kRecJls) {
      if ((xform & ~(kXformSwap16 | kXformXor8000)) != 0u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (raw_len == 0 || raw_len > kMaxSingleImage || pay_len == 0 ||
          pay_len > raw_len)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      if (xform != 0u && (raw_len & 1u) != 0u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      try {
        pay.resize(pay_len);
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      int gr = cls_read_full(cb, inst, pay.data(), pay_len);
      if (gr < 0) return gr;
      if (gr != (int)pay_len) return CLS_ERROR_BAD_COMPRESSED_DATA;

      /* Verify payload CRC-32 BEFORE invoking CharLS decoder. */
      if (crc32_ieee_update(0u, pay.data(), pay_len) != want_pay_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;

      if (!jls_decode_pixels(pay.data(), pay.size(), raw_len, dec))
        return CLS_ERROR_BAD_COMPRESSED_DATA;

      const uint8_t* emit_ptr = dec.data();
      if (xform != 0u) {
        try {
          out.resize(raw_len);
        } catch (const std::bad_alloc&) {
          return CLS_ERROR_NOT_ENOUGH_MEMORY;
        }
        apply_xform_inverse(dec.data(), out.data(), raw_len, xform);
        emit_ptr = out.data();
      }
      if (crc32_ieee_update(0u, emit_ptr, raw_len) != want_raw_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      stream_crc = crc32_ieee_update(stream_crc, emit_ptr, raw_len);
      int wr = cls_write_all(cb, inst, emit_ptr, raw_len);
      if (wr != CLS_OK) return wr;
      total_raw += raw_len;
    } else {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
  }
}

static int do_probe(CLS_CALLBACK cb, void* inst) {
  std::vector<uint8_t> buf;
  try {
    buf.resize(65536u);
  } catch (const std::bad_alloc&) {
    return 0;
  }
  int got = cls_read_full(cb, inst, buf.data(), buf.size());
  if (got < 0) return got;
  size_t avail = (size_t)got;
  const uint8_t* p = buf.data();

  /* TIFF: validate magic, IFD bounds, and basic uncompressed image tags. */
  if (avail >= 8u && ((p[0] == 'I' && p[1] == 'I') || (p[0] == 'M' && p[1] == 'M'))) {
    bool be = (p[0] == 'M');
    if (ld16_e(p + 2, be) == 42u) {
      uint32_t ifd_off = ld32_e(p + 4, be);
      if (ifd_off >= 8u && (uint64_t)ifd_off + 2u <= avail) {
        uint16_t nent = ld16_e(p + ifd_off, be);
        if (nent >= 1u && nent <= 256u &&
            (uint64_t)ifd_off + 2u + (uint64_t)nent * 12u <= avail) {
          uint32_t width = 0, height = 0, bps = 0, comp = 1, planar = 1, spp = 1;
          bool ok = true;
          for (uint16_t i = 0; i < nent && ok; i++) {
            const uint8_t* e = p + ifd_off + 2u + (size_t)i * 12u;
            uint16_t tag = ld16_e(e, be);
            switch (tag) {
            case 256u: ok = tiff_read_u32_tag(p, avail, e, be, &width); break;
            case 257u: ok = tiff_read_u32_tag(p, avail, e, be, &height); break;
            case 258u: ok = tiff_read_u32_tag(p, avail, e, be, &bps); break;
            case 259u: ok = tiff_read_u32_tag(p, avail, e, be, &comp); break;
            case 277u: ok = tiff_read_u32_tag(p, avail, e, be, &spp); break;
            case 284u: ok = tiff_read_u32_tag(p, avail, e, be, &planar); break;
            default: break;
            }
          }
          uint64_t expected = 0;
          if (ok && comp == 1u && planar == 1u &&
              check_image_bounds(width, height, spp, bps, &expected))
            return 95;
        }
      }
    }
    return 0;
  }

  /* FITS: require SIMPLE=T, valid BITPIX/NAXIS/NAXIS1/NAXIS2, and END card. */
  static const char kFitsSig[] = "SIMPLE  =                    T";
  if (avail >= 80u && memcmp(p, kFitsSig, sizeof(kFitsSig) - 1u) == 0) {
    int64_t bitpix = 0, naxis = 0, naxis1 = 0, naxis2 = 0;
    bool found_end = false;
    size_t max_hdr = std::min<size_t>(avail, 2880u * 32u);
    for (size_t off = 0; off + 80u <= max_hdr; off += 80u) {
      const uint8_t* card = p + off;
      int64_t val = 0;
      if (fits_parse_card_int(card, "BITPIX", &val)) bitpix = val;
      else if (fits_parse_card_int(card, "NAXIS", &val)) naxis = val;
      else if (fits_parse_card_int(card, "NAXIS1", &val)) naxis1 = val;
      else if (fits_parse_card_int(card, "NAXIS2", &val)) naxis2 = val;
      else if (memcmp(card, "END     ", 8u) == 0) {
        found_end = true;
        break;
      }
    }
    uint64_t expected = 0;
    if (found_end && naxis == 2 && (bitpix == 8 || bitpix == 16) &&
        naxis1 > 0 && naxis2 > 0 &&
        naxis1 <= (int64_t)UINT32_MAX && naxis2 <= (int64_t)UINT32_MAX &&
        check_image_bounds((uint32_t)naxis1, (uint32_t)naxis2, 1u,
                           (uint32_t)bitpix, &expected))
      return 95;
    return 0;
  }

  /* PNM (P5/P6): validate header and claim ONLY 16-bit (maxval 256..65535),
   * letting 8-bit PGM/PPM fall through to cls-packpnm. */
  if (avail >= 9u && p[0] == 'P' && (p[1] == '5' || p[1] == '6') &&
      (p[2] == '\n' || p[2] == ' ' || p[2] == '\t' || p[2] == '\r')) {
    uint32_t ch = (p[1] == '6') ? 3u : 1u;
    size_t max_hdr = std::min<size_t>(avail, 1024u);
    uint64_t vals[3] = {0, 0, 0};
    int parsed = 0;
    size_t i = 2;
    bool in_comment = false;
    while (i < max_hdr && parsed < 3) {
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
      if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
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
      if (sep != ' ' && sep != '\n' && sep != '\r' && sep != '\t') return 0;
      vals[parsed++] = v;
      i++;
    }
    uint64_t expected = 0;
    if (parsed == 3 && vals[2] >= 256u && vals[2] <= 65535u &&
        vals[0] > 0u && vals[1] > 0u &&
        vals[0] <= UINT32_MAX && vals[1] <= UINT32_MAX &&
        check_image_bounds((uint32_t)vals[0], (uint32_t)vals[1], ch, 16u,
                           &expected))
      return 85;
    return 0;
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
      callback(instance, CLS_ID, (void*)"raw16.freearc-c", 0);
      callback(instance, CLS_VERSION, (void*)"1.6.0", 0);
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
      Raw16Opts opts;
      rc = parse_params(raw, &opts);
      if (rc != CLS_OK) return rc;
      uint64_t blk = opts.chunk_size;
      callback(instance, CLS_BLOCK, NULL, clamp_mem_i32(blk));
      callback(instance, CLS_MEMORY, NULL, clamp_mem_i32(blk * 3ULL + (4ULL << 20)));
      callback(instance, CLS_DECOMPRESSION_MEMORY, NULL,
               clamp_mem_i32(blk * 2ULL + (4ULL << 20)));
      callback(instance, CLS_EXPAND_DATA, NULL, 1);
      return CLS_OK;
    }

    case CLS_COMPRESS: {
      char raw[CLS_MAX_PARAMSTR_SIZE];
      memset(raw, 0, sizeof(raw));
      int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      Raw16Opts opts;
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

