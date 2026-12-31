/*
 * cls-brunsli.cpp - Native 64-bit CLS v0.10 Brunsli JPEG filter for FreeArc-c.
 *
 * Dedicated, thread-safe ($jpg) lossless JPEG recompression plugin built
 * directly over Google's Brunsli library and Brotli (already vendored in
 * cls/third_party/). Ideal as a lightweight alternative to cls-precomp when
 * only lossless JPEG compaction is needed.
 *
 * Stream format (BRN1):
 *   Stream Header (12 bytes):
 *     "BRN1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | header_crc32 (4 LE)
 *   Sequence of 16-byte-headed records until BRN_REC_END:
 *     kind (1): 0x00 = RAW literal, 0x01 = BRUNSLI JPEG, 0xFF = END
 *     flags (1): bit0 = use_brotli (for kind=0x01; 0 otherwise)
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
#include <brunsli/brunsli_decode.h>
#include <brunsli/brunsli_encode.h>
#include <brunsli/jpeg_data.h>
#include <brunsli/jpeg_data_reader.h>
#include <brunsli/jpeg_data_writer.h>

#ifdef _WIN32
#define CLS_EXPORT extern "C" __declspec(dllexport)
#else
#define CLS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

namespace {

constexpr uint8_t kMagic[4] = {'B', 'R', 'N', '1'};
constexpr uint8_t kFormatVersion = 1u;
constexpr size_t kStreamHdrSize = 12u;
constexpr size_t kRecHdrSize = 16u;

constexpr uint8_t kRecRaw = 0x00u;
constexpr uint8_t kRecBrunsli = 0x01u;
constexpr uint8_t kRecEnd = 0xFFu;

constexpr uint8_t kFlagBrotli = 0x01u;

constexpr uint32_t kMinChunkSize = 64u * 1024u;
constexpr uint32_t kDefaultChunkSize = 16u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 256u * 1024u * 1024u;

constexpr uint32_t kMinJpegSize = 64u;
constexpr uint32_t kDefaultMinJpeg = 256u;
constexpr uint32_t kMaxMinJpeg = 16u * 1024u * 1024u;

constexpr uint32_t kMaxSingleJpeg = 128u * 1024u * 1024u;
constexpr size_t kIoReadQuantum = 256u * 1024u;

struct BrunsliOpts {
  uint32_t chunk_size;
  uint32_t min_jpg;
  int use_brotli;
  int verify_roundtrip;
};

static void init_default_opts(BrunsliOpts* o) {
  o->chunk_size = kDefaultChunkSize;
  o->min_jpg = kDefaultMinJpeg;
  o->use_brotli = 1;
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

#include "../cls_crc32.h"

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
    if (val > (UINT64_MAX - d) / 10ULL) return false;
    val = val * 10ULL + d;
    p++;
  }
  uint64_t mult = 1ULL;
  if (*p != '\0') {
    char c = (char)tolower((unsigned char)*p);
    if (c == 'k') mult = 1024ULL;
    else if (c == 'm') mult = 1024ULL * 1024ULL;
    else if (c == 'g') mult = 1024ULL * 1024ULL * 1024ULL;
    else return false;
    p++;
    if (*p != '\0' && tolower((unsigned char)*p) == 'b') p++;
    if (*p != '\0') return false;
  }
  if (val > UINT64_MAX / mult) return false;
  *out = val * mult;
  return true;
}

static bool parse_bool01(const char* val, int* out) {
  if (strcmp(val, "0") == 0 || ascii_ieq(val, "off") || ascii_ieq(val, "false") ||
      ascii_ieq(val, "no")) {
    *out = 0;
    return true;
  }
  if (strcmp(val, "1") == 0 || ascii_ieq(val, "on") || ascii_ieq(val, "true") ||
      ascii_ieq(val, "yes")) {
    *out = 1;
    return true;
  }
  return false;
}

static bool parse_params(const char* param_str, BrunsliOpts* opt) {
  init_default_opts(opt);
  if (!param_str || param_str[0] == '\0') return true;

  std::string s(param_str);
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t sep = s.find(':', pos);
    if (sep == std::string::npos) sep = s.size();
    std::string tok = s.substr(pos, sep - pos);
    pos = sep + 1;
    if (tok.empty()) continue;

    size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      if (ascii_ieq(tok.c_str(), "brotli")) {
        opt->use_brotli = 1;
      } else if (ascii_ieq(tok.c_str(), "nobrotli")) {
        opt->use_brotli = 0;
      } else if (ascii_ieq(tok.c_str(), "verify")) {
        opt->verify_roundtrip = 1;
      } else if (ascii_ieq(tok.c_str(), "noverify")) {
        opt->verify_roundtrip = 0;
      } else {
        return false;
      }
      continue;
    }

    std::string key = tok.substr(0, eq);
    std::string val = tok.substr(eq + 1);
    if (val.empty()) return false;

    if (ascii_ieq(key.c_str(), "b") || ascii_ieq(key.c_str(), "block")) {
      uint64_t sz = 0;
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinChunkSize ||
          sz > kMaxChunkSize) {
        return false;
      }
      opt->chunk_size = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "min")) {
      uint64_t sz = 0;
      if (!parse_u64_size(val.c_str(), &sz) || sz < kMinJpegSize ||
          sz > kMaxMinJpeg) {
        return false;
      }
      opt->min_jpg = (uint32_t)sz;
    } else if (ascii_ieq(key.c_str(), "brotli")) {
      if (!parse_bool01(val.c_str(), &opt->use_brotli)) return false;
    } else if (ascii_ieq(key.c_str(), "verify")) {
      if (!parse_bool01(val.c_str(), &opt->verify_roundtrip)) return false;
    } else {
      return false;
    }
  }
  return true;
}

static int cls_write_all(CLS_CALLBACK* cb, void* inst, const uint8_t* buf,
                         size_t len) {
  size_t off = 0;
  while (off < len) {
    int chunk = (len - off > (size_t)INT_MAX) ? INT_MAX : (int)(len - off);
    int w = cb(inst, CLS_FULL_WRITE, (void*)(buf + off), chunk);
    if (w < 0) return w;
    if (w == 0) return CLS_ERROR_WRITE;
    off += (size_t)w;
  }
  return CLS_OK;
}

static int cls_read_exact(CLS_CALLBACK* cb, void* inst, uint8_t* buf, size_t len,
                          bool* eof_at_start) {
  if (eof_at_start) *eof_at_start = false;
  size_t off = 0;
  while (off < len) {
    int chunk = (len - off > (size_t)INT_MAX) ? INT_MAX : (int)(len - off);
    int r = cb(inst, CLS_FULL_READ, buf + off, chunk);
    if (r < 0) return r;
    if (r == 0) {
      if (off == 0 && eof_at_start) *eof_at_start = true;
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    off += (size_t)r;
  }
  return CLS_OK;
}

enum JpegScanStatus {
  JPEG_SCAN_FOUND = 0,
  JPEG_SCAN_INVALID = 1,
  JPEG_SCAN_INCOMPLETE = 2,
};

/**
 * Scan JPEG markers from SOI (FF D8 FF ...) to EOI (FF D9).
 * Skips APPn/EXIF/ICC segments by declared length so embedded thumbnails do not
 * falsely terminate the outer JPEG stream.
 */
static JpegScanStatus scan_jpeg_bounds(const uint8_t* p, size_t avail,
                                       size_t* out_len) {
  if (avail < 4 || p[0] != 0xFFu || p[1] != 0xD8u || p[2] != 0xFFu) {
    return JPEG_SCAN_INVALID;
  }

  size_t i = 2;
  while (true) {
    while (i < avail && p[i] == 0xFFu) {
      if (i + 1 >= avail) return JPEG_SCAN_INCOMPLETE;
      if (p[i + 1] != 0xFFu) break;
      i++;
    }
    if (i >= avail) return JPEG_SCAN_INCOMPLETE;
    if (p[i] != 0xFFu) return JPEG_SCAN_INVALID;
    if (i + 1 >= avail) return JPEG_SCAN_INCOMPLETE;

    uint8_t marker = p[i + 1];
    i += 2;
    if (marker == 0x00u) return JPEG_SCAN_INVALID;
    if (marker == 0xD9u) {
      *out_len = i;
      return JPEG_SCAN_FOUND;
    }
    if (marker == 0xD8u || marker == 0x01u ||
        (marker >= 0xD0u && marker <= 0xD7u)) {
      continue;
    }

    if (i + 2 > avail) return JPEG_SCAN_INCOMPLETE;
    uint16_t seg_len = (uint16_t)(((uint16_t)p[i] << 8) | (uint16_t)p[i + 1]);
    if (seg_len < 2u) return JPEG_SCAN_INVALID;
    if ((size_t)seg_len > avail - i) return JPEG_SCAN_INCOMPLETE;
    i += (size_t)seg_len;

    if (marker == 0xDAu) {
      while (true) {
        if (i >= avail) return JPEG_SCAN_INCOMPLETE;
        const void* hit = memchr(p + i, 0xFF, avail - i);
        if (!hit) return JPEG_SCAN_INCOMPLETE;
        i = (size_t)((const uint8_t*)hit - p);
        if (i + 1 >= avail) return JPEG_SCAN_INCOMPLETE;
        uint8_t next_b = p[i + 1];
        if (next_b == 0x00u) {
          i += 2;
          continue;
        }
        if (next_b == 0xFFu) {
          i += 1;
          continue;
        }
        if (next_b >= 0xD0u && next_b <= 0xD7u) {
          i += 2;
          continue;
        }
        break;
      }
    }
  }
}

static int vec_jpeg_sink(void* data, const uint8_t* buf, size_t count) {
  auto* out = static_cast<std::vector<uint8_t>*>(data);
  if (count == 0) return 0;
  try {
    out->insert(out->end(), buf, buf + count);
  } catch (...) {
    return -1;
  }
  return (count > (size_t)INT_MAX) ? -1 : (int)count;
}

static bool brunsli_decompress_to_vec(const uint8_t* data, size_t len,
                                      bool use_brotli,
                                      size_t expected_max,
                                      std::vector<uint8_t>& out) {
  out.clear();
  brunsli::JPEGData jpg;
  if (brunsli::BrunsliDecodeJpeg(data, len, &jpg, use_brotli) !=
      brunsli::BRUNSLI_OK) {
    return false;
  }
  if (expected_max > 0) {
    out.reserve(std::min<size_t>(expected_max, 64u << 20));
  }
  brunsli::JPEGOutput writer(vec_jpeg_sink, &out);
  if (!brunsli::WriteJpeg(jpg, writer)) {
    out.clear();
    return false;
  }
  return true;
}

static bool try_compress_jpeg(const uint8_t* jpg_bytes, size_t jpg_len,
                              const BrunsliOpts& opt,
                              std::vector<uint8_t>& brn_out,
                              bool* was_valid_jpeg) {
  *was_valid_jpeg = false;
  brunsli::JPEGData jpg;
  if (!brunsli::ReadJpeg(jpg_bytes, jpg_len, brunsli::JPEG_READ_ALL, &jpg)) {
    return false;
  }
  *was_valid_jpeg = true;

  size_t max_out = brunsli::GetMaximumBrunsliEncodedSize(jpg);
  if (max_out == 0 || max_out > (size_t)kMaxSingleJpeg * 2u) return false;
  brn_out.resize(max_out);

  size_t out_len = max_out;
  bool use_brotli = (opt.use_brotli != 0);
  if (!brunsli::BrunsliEncodeJpeg(jpg, brn_out.data(), &out_len, use_brotli)) {
    return false;
  }
  if (out_len == 0 || out_len >= jpg_len) return false;
  brn_out.resize(out_len);

  if (opt.verify_roundtrip) {
    std::vector<uint8_t> check;
    if (!brunsli_decompress_to_vec(brn_out.data(), out_len, use_brotli, jpg_len,
                                   check)) {
      return false;
    }
    if (check.size() != jpg_len || memcmp(check.data(), jpg_bytes, jpg_len) != 0) {
      return false;
    }
  }
  return true;
}

static int write_record(CLS_CALLBACK* cb, void* inst, uint8_t kind, uint8_t flags,
                        uint32_t raw_len, uint32_t payload_len,
                        uint32_t crc32_val, const uint8_t* payload) {
  uint8_t hdr[kRecHdrSize];
  hdr[0] = kind;
  hdr[1] = flags;
  hdr[2] = 0;
  hdr[3] = 0;
  st32(hdr + 4, raw_len);
  st32(hdr + 8, payload_len);
  st32(hdr + 12, crc32_val);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc < 0) return rc;
  if (payload && payload_len > 0) {
    rc = cls_write_all(cb, inst, payload, payload_len);
    if (rc < 0) return rc;
  }
  return CLS_OK;
}

static int emit_raw_span(CLS_CALLBACK* cb, void* inst, const uint8_t* p,
                         size_t len, uint64_t* total_raw,
                         uint32_t* stream_crc) {
  if (len == 0) return CLS_OK;
  uint32_t rcrc = crc32_ieee_update(0u, p, len);
  *stream_crc = cls_crc32_combine(*stream_crc, rcrc, (uint64_t)len);
  *total_raw += (uint64_t)len;
  return write_record(cb, inst, kRecRaw, 0u, (uint32_t)len, (uint32_t)len, rcrc,
                      p);
}

static int handle_compress(CLS_CALLBACK* cb, void* inst) {
  char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
  int rc = cb(inst, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
  param_str[CLS_MAX_PARAMSTR_SIZE - 1] = '\0';

  BrunsliOpts opt;
  if (!parse_params(param_str, &opt)) return CLS_ERROR_INVALID_COMPRESSOR;

  uint8_t shdr[kStreamHdrSize];
  memcpy(shdr, kMagic, 4);
  shdr[4] = kFormatVersion;
  shdr[5] = 0;
  shdr[6] = 0;
  shdr[7] = 0;
  st32(shdr + 8, crc32_ieee_update(0u, shdr, 8));
  rc = cls_write_all(cb, inst, shdr, sizeof(shdr));
  if (rc < 0) return rc;

  std::vector<uint8_t> win;
  std::vector<uint8_t> brn_tmp;
  win.reserve(std::min<size_t>(opt.chunk_size, 1024u * 1024u));

  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;
  bool eof = false;

  while (!eof || !win.empty()) {
    size_t target = (win.empty()) ? (size_t)opt.chunk_size
                                  : std::min<size_t>(std::max<size_t>(win.size() * 2u,
                                                                      opt.chunk_size),
                                                     kMaxSingleJpeg);
    while (!eof && win.size() < target) {
      size_t want = std::min<size_t>(target - win.size(), kIoReadQuantum);
      size_t prev = win.size();
      win.resize(prev + want);
      int r = cb(inst, CLS_FULL_READ, win.data() + prev, (int)want);
      if (r < 0) return r;
      win.resize(prev + (size_t)r);
      if (r == 0) {
        eof = true;
        break;
      }
    }
    if (win.empty()) break;

    size_t pos = 0;
    size_t lit_start = 0;
    size_t keep_tail = 0;

    while (pos < win.size()) {
      const size_t avail = win.size() - pos;
      if (avail < 4) {
        if (!eof) {
          keep_tail = avail;
          break;
        }
        pos = win.size();
        break;
      }

      if (win[pos] != 0xFFu) {
        const void* hit = memchr(win.data() + pos + 1, 0xFF, avail - 1);
        if (!hit) {
          pos = win.size();
          break;
        }
        pos = (size_t)((const uint8_t*)hit - win.data());
        continue;
      }

      if (win[pos + 1] != 0xD8u || win[pos + 2] != 0xFFu) {
        pos++;
        continue;
      }

      size_t jpg_len = 0;
      JpegScanStatus st = scan_jpeg_bounds(win.data() + pos, avail, &jpg_len);
      if (st == JPEG_SCAN_INCOMPLETE) {
        if (!eof && (pos > 0 || win.size() < kMaxSingleJpeg)) {
          keep_tail = avail;
          break;
        }
        pos += 2;
        continue;
      }
      if (st == JPEG_SCAN_INVALID || jpg_len < (size_t)opt.min_jpg ||
          jpg_len > (size_t)kMaxSingleJpeg) {
        if (st == JPEG_SCAN_INVALID) pos += 2;
        else pos += jpg_len;
        continue;
      }

      bool valid_jpg = false;
      if (try_compress_jpeg(win.data() + pos, jpg_len, opt, brn_tmp,
                            &valid_jpg)) {
        rc = emit_raw_span(cb, inst, win.data() + lit_start, pos - lit_start,
                           &total_raw, &stream_crc);
        if (rc < 0) return rc;

        uint32_t jcrc = crc32_ieee_update(0u, win.data() + pos, jpg_len);
        stream_crc = cls_crc32_combine(stream_crc, jcrc, (uint64_t)jpg_len);
        total_raw += (uint64_t)jpg_len;

        uint8_t flags = (opt.use_brotli != 0) ? kFlagBrotli : 0u;
        rc = write_record(cb, inst, kRecBrunsli, flags, (uint32_t)jpg_len,
                          (uint32_t)brn_tmp.size(), jcrc, brn_tmp.data());
        if (rc < 0) return rc;

        pos += jpg_len;
        lit_start = pos;
      } else {
        pos += valid_jpg ? jpg_len : 2;
      }
    }

    size_t flush_end = win.size() - keep_tail;
    if (flush_end > lit_start) {
      rc = emit_raw_span(cb, inst, win.data() + lit_start,
                         flush_end - lit_start, &total_raw, &stream_crc);
      if (rc < 0) return rc;
    }

    if (keep_tail > 0) {
      if (flush_end > 0) {
        memmove(win.data(), win.data() + flush_end, keep_tail);
        win.resize(keep_tail);
      }
    } else {
      win.clear();
    }
  }

  rc = write_record(cb, inst, kRecEnd, 0u, (uint32_t)total_raw,
                    (uint32_t)(total_raw >> 32), stream_crc, nullptr);
  return (rc < 0) ? rc : CLS_OK;
}

static int handle_decompress(CLS_CALLBACK* cb, void* inst) {
  uint8_t shdr[kStreamHdrSize];
  int rc = cls_read_exact(cb, inst, shdr, sizeof(shdr), nullptr);
  if (rc < 0) return rc;
  if (memcmp(shdr, kMagic, 4) != 0 || shdr[4] != kFormatVersion ||
      shdr[5] != 0 || shdr[6] != 0 || shdr[7] != 0 ||
      ld32(shdr + 8) != crc32_ieee_update(0u, shdr, 8)) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }

  std::vector<uint8_t> in_buf;
  std::vector<uint8_t> jpg_out;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    uint8_t rhdr[kRecHdrSize];
    rc = cls_read_exact(cb, inst, rhdr, sizeof(rhdr), nullptr);
    if (rc < 0) return rc;

    uint8_t kind = rhdr[0];
    uint8_t flags = rhdr[1];
    uint16_t res = (uint16_t)((uint16_t)rhdr[2] | ((uint16_t)rhdr[3] << 8));
    uint32_t raw_len = ld32(rhdr + 4);
    uint32_t payload_len = ld32(rhdr + 8);
    uint32_t expected_crc = ld32(rhdr + 12);
    if (res != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;

    if (kind == kRecEnd) {
      if (flags != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint64_t expected_total =
          ((uint64_t)payload_len << 32) | (uint64_t)raw_len;
      if (expected_total != total_raw || expected_crc != stream_crc) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      uint8_t extra = 0;
      int er = cb(inst, CLS_FULL_READ, &extra, 1);
      if (er < 0) return er;
      if (er > 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }

    if (kind == kRecRaw) {
      if (flags != 0 || raw_len == 0 || payload_len != raw_len ||
          raw_len > kMaxChunkSize) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      in_buf.resize(payload_len);
      rc = cls_read_exact(cb, inst, in_buf.data(), payload_len, nullptr);
      if (rc < 0) return rc;
      if (crc32_ieee_update(0u, in_buf.data(), payload_len) != expected_crc) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      stream_crc = cls_crc32_combine(stream_crc, expected_crc, (uint64_t)payload_len);
      total_raw += (uint64_t)payload_len;
      rc = cls_write_all(cb, inst, in_buf.data(), payload_len);
      if (rc < 0) return rc;
      continue;
    }

    if (kind == kRecBrunsli) {
      if ((flags & ~kFlagBrotli) != 0 || raw_len == 0 || payload_len == 0 ||
          raw_len > kMaxSingleJpeg || payload_len > kMaxSingleJpeg * 2u) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      in_buf.resize(payload_len);
      rc = cls_read_exact(cb, inst, in_buf.data(), payload_len, nullptr);
      if (rc < 0) return rc;

      bool use_brotli = (flags & kFlagBrotli) != 0;
      if (!brunsli_decompress_to_vec(in_buf.data(), payload_len, use_brotli,
                                     raw_len, jpg_out)) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      if (jpg_out.size() != (size_t)raw_len ||
          crc32_ieee_update(0u, jpg_out.data(), jpg_out.size()) != expected_crc) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      stream_crc = cls_crc32_combine(stream_crc, expected_crc, (uint64_t)jpg_out.size());
      total_raw += (uint64_t)jpg_out.size();
      rc = cls_write_all(cb, inst, jpg_out.data(), jpg_out.size());
      if (rc < 0) return rc;
      continue;
    }

    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
}

static int do_probe(CLS_CALLBACK callback, void* instance) {
  uint8_t buf[64];
  int got = 0;
  while (got < (int)sizeof(buf)) {
    int n = callback(instance, CLS_PARTIAL_READ, buf + got, (int)sizeof(buf) - got);
    if (n == CLS_ERROR_NOT_IMPLEMENTED && got == 0) {
      n = callback(instance, CLS_FULL_READ, buf, (int)sizeof(buf));
      if (n < 0) return n;
      got = n;
      break;
    }
    if (n < 0) return n;
    if (n == 0) break;
    got += n;
  }
  if (got >= 4 && buf[0] == 0xFFu && buf[1] == 0xD8u && buf[2] == 0xFFu &&
      (buf[3] == 0xE0u || buf[3] == 0xE1u || buf[3] == 0xE2u || buf[3] == 0xE3u ||
       buf[3] == 0xE8u || buf[3] == 0xDBu || buf[3] == 0xC0u || buf[3] == 0xC1u ||
       buf[3] == 0xC2u || buf[3] == 0xFEu || (buf[3] >= 0xE0u && buf[3] <= 0xEFu))) {
    return 95;
  }
  return 0;
}

} // namespace

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
    case CLS_INIT: {
      callback(instance, CLS_ID, (void*)"cls.brunsli.10", 0);
      callback(instance, CLS_VERSION, (void*)"1.0.0", 0);
      (void)callback(instance, CLS_DESC, (void *)"Lossless JPEG <-> Brunsli transcoder", 0);
      (void)callback(instance, CLS_HELP, (void *)"Usage: -mbrunsli[:brotli=0|1][:b=size][:min=size][:verify=0|1]", 0);
      callback(instance, CLS_THREAD_SAFE, nullptr, 1);
      int sm_rc = callback(instance, CLS_STREAM_MODE, nullptr,
                           CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC);
      if (sm_rc < 0 && sm_rc != CLS_ERROR_NOT_IMPLEMENTED) return sm_rc;
      return CLS_OK;
    }
    case CLS_PROBE:
      return do_probe(callback, instance);
    case CLS_DONE:
    case CLS_FLUSH:
      return CLS_OK;
    case CLS_PREPARE_METHOD: {
      char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
      int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      param_str[CLS_MAX_PARAMSTR_SIZE - 1] = '\0';

      BrunsliOpts opt;
      if (!parse_params(param_str, &opt)) return CLS_ERROR_INVALID_COMPRESSOR;

      uint64_t cmem = (uint64_t)opt.chunk_size * 2ULL + (16ULL << 20);
      if (cmem > (uint64_t)INT_MAX) cmem = (uint64_t)INT_MAX;
      uint64_t dmem = (uint64_t)64ULL << 20;
      callback(instance, CLS_MEMORY, nullptr, (int)cmem);
      callback(instance, CLS_DECOMPRESSION_MEMORY, nullptr, (int)dmem);
      callback(instance, CLS_EXPAND_DATA, nullptr, 0);
      return CLS_OK;
    }
    case CLS_COMPRESS:
      try {
        return handle_compress(callback, instance);
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      } catch (...) {
        return CLS_ERROR_GENERAL;
      }
    case CLS_DECOMPRESS:
      try {
        return handle_decompress(callback, instance);
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      } catch (...) {
        return CLS_ERROR_GENERAL;
      }
    default:
      return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
