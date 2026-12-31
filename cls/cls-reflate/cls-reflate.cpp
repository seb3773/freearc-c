/*
 * cls-reflate.cpp - 64-bit FreeArc CLS v0.10 streaming DEFLATE/ZLIB/GZIP/ZIP/PNG
 * lossless pre-expander ("reflate") for Win64 & Linux.
 *
 * Detects embedded compressed streams (PNG IDAT sequences, ZIP Method-8 entries,
 * GZIP members, ZLIB streams), decompresses them with libdeflate v1.24 to expose
 * uncompressed data to downstream compressors (srep/lzma/zstd/zpaq), and records
 * the exact zlib/libdeflate recompression preset (+ optional sparse RLE-XOR patch)
 * for 100% bit-exact reconstruction.
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <new>
#include <vector>

#include "cls.h"
#include "libdeflate.h"
#include "zlib.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

namespace {

#define RFLT_MAGIC_0 'R'
#define RFLT_MAGIC_1 'F'
#define RFLT_MAGIC_2 'L'
#define RFLT_MAGIC_3 'T'
#define RFLT_FMT_VER 1U

#define REC_LITERAL 0x00U
#define REC_DEFLATE 0x01U
#define REC_PNG_IDAT 0x02U
#define REC_EOF 0xFFU

#define FLAG_PNG (1U << 0)
#define FLAG_ZIP (1U << 1)
#define FLAG_GZIP (1U << 2)
#define FLAG_ZLIB (1U << 3)

#define RFLT_MIN_BLK (256U * 1024U)
#define RFLT_MAX_BLK (64U * 1024U * 1024U)
#define RFLT_DEF_BLK (8U * 1024U * 1024U)
#define RFLT_MAX_EXPAND (64U * 1024U * 1024U)
#define RFLT_NUM_METHODS 30

struct RfltIoAbort {
  int code;
};

struct ReflateOpts {
  uint32_t blk_size;
  uint8_t flags;
  int probe_mode; /* 0 = fast, 1 = default, 2 = max */
};

inline uint16_t read_le16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

inline uint32_t read_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

inline uint32_t read_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

inline void write_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

inline void write_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)((v >> 24) & 0xffu);
  p[1] = (uint8_t)((v >> 16) & 0xffu);
  p[2] = (uint8_t)((v >> 8) & 0xffu);
  p[3] = (uint8_t)(v & 0xffu);
}

int parse_rflt_blk(const char *s, uint32_t *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;

  uint64_t bytes = 0;
  if (*endp == '\0') {
    if (v < 1ULL || v > 64ULL)
      return 0;
    bytes = v * 1048576ULL;
  } else {
    char u0 = (char)tolower((unsigned char)endp[0]);
    char u1 = (char)tolower((unsigned char)endp[1]);
    uint64_t mul = 0;
    if ((u0 == 'k' || u0 == 'm') &&
        (endp[1] == '\0' || (u1 == 'b' && endp[2] == '\0'))) {
      mul = (u0 == 'k') ? 1024ULL : 1048576ULL;
    } else if (u0 == 'b' && endp[1] == '\0') {
      mul = 1ULL;
    }
    if (mul == 0 || v > (uint64_t)RFLT_MAX_BLK / mul + 1ULL)
      return 0;
    bytes = v * mul;
  }

  if (bytes < RFLT_MIN_BLK || bytes > RFLT_MAX_BLK)
    return 0;
  *out = (uint32_t)bytes;
  return 1;
}

int parse_reflate_opts(const char *param_str, ReflateOpts *opts) {
  opts->blk_size = RFLT_DEF_BLK;
  opts->flags = FLAG_PNG | FLAG_ZIP | FLAG_GZIP | FLAG_ZLIB;
  opts->probe_mode = 1;

  if (!param_str || !*param_str)
    return 1;

  char copy[512];
  size_t plen = strlen(param_str);
  if (plen >= sizeof(copy))
    return 0;
  memcpy(copy, param_str, plen + 1);

  char *p = copy;
  while (*p) {
    while (*p == ':' || *p == ' ' || *p == '\t' || *p == ',')
      p++;
    if (!*p)
      break;
    char *tok = p;
    while (*p && *p != ':' && *p != ' ' && *p != '\t' && *p != ',')
      p++;
    if (*p)
      *p++ = '\0';

    if (tok[0] == '-')
      tok++;

    for (char *q = tok; *q; ++q)
      *q = (char)tolower((unsigned char)*q);

    if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_rflt_blk(tok + 2, &opts->blk_size))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_rflt_blk(tok + 1, &opts->blk_size))
        return 0;
    } else if (strcmp(tok, "png") == 0) {
      opts->flags |= FLAG_PNG;
    } else if (strcmp(tok, "nopng") == 0) {
      opts->flags &= (uint8_t)~FLAG_PNG;
    } else if (strcmp(tok, "zip") == 0) {
      opts->flags |= FLAG_ZIP;
    } else if (strcmp(tok, "nozip") == 0) {
      opts->flags &= (uint8_t)~FLAG_ZIP;
    } else if (strcmp(tok, "gzip") == 0) {
      opts->flags |= FLAG_GZIP;
    } else if (strcmp(tok, "nogzip") == 0) {
      opts->flags &= (uint8_t)~FLAG_GZIP;
    } else if (strcmp(tok, "zlib") == 0) {
      opts->flags |= FLAG_ZLIB;
    } else if (strcmp(tok, "nozlib") == 0) {
      opts->flags &= (uint8_t)~FLAG_ZLIB;
    } else if (strcmp(tok, "fast") == 0) {
      opts->probe_mode = 0;
    } else if (strcmp(tok, "default") == 0) {
      opts->probe_mode = 1;
    } else if (strcmp(tok, "max") == 0) {
      opts->probe_mode = 2;
    } else {
      return 0;
    }
  }
  return 1;
}

class ClsIo {
  CLS_CALLBACK *cb_;
  void *inst_;
  uint8_t out_buf_[65536];
  size_t out_used_;

  static void write_raw(CLS_CALLBACK *cb, void *inst, const uint8_t *src,
                        size_t len) {
    size_t off = 0;
    while (off < len) {
      int chunk = (len - off > 1048576u) ? 1048576 : (int)(len - off);
      int w = cb(inst, CLS_FULL_WRITE, (void *)(src + off), chunk);
      if (w != chunk) {
        RfltIoAbort ab;
        ab.code = (w < 0) ? w : CLS_ERROR_WRITE;
        throw ab;
      }
      off += (size_t)chunk;
    }
  }

public:
  ClsIo(CLS_CALLBACK *cb, void *inst) : cb_(cb), inst_(inst), out_used_(0) {}

  void write_bytes(const uint8_t *src, size_t n) {
    if (n == 0)
      return;
    if (out_used_ > 0 && out_used_ + n <= sizeof(out_buf_)) {
      memcpy(out_buf_ + out_used_, src, n);
      out_used_ += n;
      return;
    }
    flush();
    if (n >= sizeof(out_buf_)) {
      write_raw(cb_, inst_, src, n);
    } else {
      memcpy(out_buf_, src, n);
      out_used_ = n;
    }
  }

  void write_u8(uint8_t v) { write_bytes(&v, 1); }

  void write_u32(uint32_t v) {
    uint8_t b[4];
    write_le32(b, v);
    write_bytes(b, 4);
  }

  void flush() {
    if (out_used_ > 0) {
      size_t n = out_used_;
      out_used_ = 0;
      write_raw(cb_, inst_, out_buf_, n);
    }
  }

  size_t read_partial(uint8_t *dst, size_t max_bytes) {
    int want = (max_bytes > 1048576u) ? 1048576 : (int)max_bytes;
    int r = cb_(inst_, CLS_PARTIAL_READ, dst, want);
    if (r < 0) {
      RfltIoAbort ab;
      ab.code = r;
      throw ab;
    }
    return (size_t)r;
  }

  size_t read_exact(uint8_t *dst, size_t need) {
    size_t got = 0;
    while (got < need) {
      size_t r = read_partial(dst + got, need - got);
      if (r == 0)
        break;
      got += r;
    }
    return got;
  }

  void read_required(uint8_t *dst, size_t need) {
    if (read_exact(dst, need) != need) {
      RfltIoAbort ab;
      ab.code = CLS_ERROR_BAD_COMPRESSED_DATA;
      throw ab;
    }
  }

  uint8_t read_u8_req() {
    uint8_t b = 0;
    read_required(&b, 1);
    return b;
  }

  uint32_t read_u32_req() {
    uint8_t b[4];
    read_required(b, 4);
    return read_le32(b);
  }
};

/*
 * Deterministic recompression engines indexed by method_id [0..29]:
 *   0..8   : zlib raw deflate (-15), level 1..9, memLevel 8
 *   9..17  : zlib raw deflate (-15), level 1..9, memLevel 9
 *   18..29 : libdeflate raw deflate, level 1..12
 */
class MethodCompressorCache {
  struct libdeflate_compressor *ld_comp_[12];

public:
  MethodCompressorCache() { memset(ld_comp_, 0, sizeof(ld_comp_)); }
  ~MethodCompressorCache() {
    for (int i = 0; i < 12; ++i) {
      if (ld_comp_[i])
        libdeflate_free_compressor(ld_comp_[i]);
    }
  }

  bool compress_raw(uint8_t method_id, const uint8_t *in, size_t in_len,
                    std::vector<uint8_t> &out) {
    if (method_id >= RFLT_NUM_METHODS)
      return false;

    if (method_id < 18) {
      int level = (method_id % 9) + 1;
      int mem_level = (method_id < 9) ? 8 : 9;
      z_stream zs;
      memset(&zs, 0, sizeof(zs));
      zs.zalloc = [](voidpf, uInt items, uInt size) -> voidpf {
        return calloc(items, size);
      };
      zs.zfree = [](voidpf, voidpf addr) { free(addr); };
      if (deflateInit2(&zs, level, Z_DEFLATED, -MAX_WBITS, mem_level,
                       Z_DEFAULT_STRATEGY) != Z_OK)
        return false;
      struct ZStreamGuard {
        z_stream *s;
        ~ZStreamGuard() { deflateEnd(s); }
      } zguard = {&zs};
      uLong bound = deflateBound(&zs, (uLong)in_len);
      if (out.size() < (size_t)bound)
        out.resize((size_t)bound);
      zs.next_in = (Bytef *)(uintptr_t)in;
      zs.avail_in = (uInt)in_len;
      zs.next_out = out.empty() ? NULL : &out[0];
      zs.avail_out = (uInt)out.size();
      int rc = deflate(&zs, Z_FINISH);
      size_t produced = (size_t)zs.total_out;
      (void)zguard;
      if (rc != Z_STREAM_END)
        return false;
      out.resize(produced);
      return true;
    }

    int ld_lvl = (method_id - 18) + 1;
    if (!ld_comp_[ld_lvl - 1]) {
      ld_comp_[ld_lvl - 1] = libdeflate_alloc_compressor(ld_lvl);
      if (!ld_comp_[ld_lvl - 1])
        return false;
    }
    size_t bound = libdeflate_deflate_compress_bound(ld_comp_[ld_lvl - 1], in_len);
    if (out.size() < bound)
      out.resize(bound);
    size_t clen = libdeflate_deflate_compress(
        ld_comp_[ld_lvl - 1], in, in_len, out.empty() ? NULL : &out[0],
        out.size());
    if (clen == 0)
      return false;
    out.resize(clen);
    return true;
  }
};

/*
 * Compact RLE-XOR patch encoding:
 *   0x80 | (n-1) : n matching zero bytes (1..128)
 *   0x00 | (n-1) : n non-zero XOR bytes follow (1..128)
 */
void encode_xor_rle(const uint8_t *orig, size_t orig_len, const uint8_t *recomp,
                    size_t recomp_len, std::vector<uint8_t> &patch) {
  patch.clear();
  size_t i = 0;
  while (i < orig_len) {
    uint8_t xr = orig[i] ^ (i < recomp_len ? recomp[i] : 0U);
    if (xr == 0) {
      size_t run = 1;
      while (i + run < orig_len && run < 128U) {
        uint8_t nx = orig[i + run] ^ ((i + run < recomp_len) ? recomp[i + run] : 0U);
        if (nx != 0)
          break;
        run++;
      }
      patch.push_back((uint8_t)(0x80U | (uint8_t)(run - 1)));
      i += run;
    } else {
      size_t run_start = i;
      size_t run = 1;
      while (i + run < orig_len && run < 128U) {
        uint8_t nx = orig[i + run] ^ ((i + run < recomp_len) ? recomp[i + run] : 0U);
        if (nx == 0) {
          /* Only split run if >= 3 consecutive zeros follow */
          size_t zc = 1;
          while (i + run + zc < orig_len && zc < 3U) {
            uint8_t zx = orig[i + run + zc] ^
                         ((i + run + zc < recomp_len) ? recomp[i + run + zc] : 0U);
            if (zx != 0)
              break;
            zc++;
          }
          if (zc >= 3U)
            break;
        }
        run++;
      }
      patch.push_back((uint8_t)(run - 1));
      for (size_t k = 0; k < run; ++k) {
        size_t idx = run_start + k;
        patch.push_back(orig[idx] ^ (idx < recomp_len ? recomp[idx] : 0U));
      }
      i += run;
    }
  }
}

bool decode_xor_rle(const uint8_t *patch, size_t patch_len,
                    const uint8_t *recomp, size_t recomp_len,
                    uint8_t *out_orig, size_t orig_len) {
  if (patch_len == 0) {
    if (recomp_len != orig_len)
      return false;
    if (orig_len > 0)
      memcpy(out_orig, recomp, orig_len);
    return true;
  }

  size_t pi = 0;
  size_t oi = 0;
  while (pi < patch_len) {
    uint8_t cmd = patch[pi++];
    size_t run = (size_t)(cmd & 0x7FU) + 1U;
    if (oi + run > orig_len)
      return false;
    if (cmd & 0x80U) {
      for (size_t k = 0; k < run; ++k) {
        out_orig[oi] = (oi < recomp_len) ? recomp[oi] : 0U;
        oi++;
      }
    } else {
      if (pi + run > patch_len)
        return false;
      for (size_t k = 0; k < run; ++k) {
        out_orig[oi] = patch[pi++] ^ ((oi < recomp_len) ? recomp[oi] : 0U);
        oi++;
      }
    }
  }
  return oi == orig_len;
}

bool decompress_raw_dynamic(struct libdeflate_decompressor *d,
                            const uint8_t *in, size_t in_max,
                            std::vector<uint8_t> &raw, size_t *actual_in) {
  size_t cap = std::max<size_t>(in_max * 4U, 65536U);
  if (cap > RFLT_MAX_EXPAND)
    cap = RFLT_MAX_EXPAND;
  for (;;) {
    if (raw.size() < cap)
      raw.resize(cap);
    size_t got_in = 0, got_out = 0;
    enum libdeflate_result r = libdeflate_deflate_decompress_ex(
        d, in, in_max, &raw[0], raw.size(), &got_in, &got_out);
    if (r == LIBDEFLATE_SUCCESS) {
      raw.resize(got_out);
      *actual_in = got_in;
      return true;
    }
    if (r == LIBDEFLATE_INSUFFICIENT_SPACE && cap < RFLT_MAX_EXPAND) {
      cap = std::min<size_t>(cap * 2U, RFLT_MAX_EXPAND);
      continue;
    }
    return false;
  }
}

bool find_best_recompression(MethodCompressorCache &cache,
                             const uint8_t *orig_deflate, size_t orig_clen,
                             const uint8_t *raw, size_t ulen, int probe_mode,
                             uint8_t &best_method, std::vector<uint8_t> &best_patch) {
  /* Ordered probe schedules: fast, default, max */
  static const uint8_t fast_sched[] = {5, 8, 0, 23}; /* z6, z9, z1, ld6 */
  static const uint8_t def_sched[] = {
      5, 8, 0, 17, 14, 23, 29, 4, 6, 7, 3, 2, 1};
  static const uint8_t max_sched[] = {
      5,  8,  0,  17, 14, 23, 29, 4,  6,  7,  3,  2,  1,  9,  10,
      11, 12, 13, 15, 16, 18, 19, 20, 21, 22, 24, 25, 26, 27, 28};

  const uint8_t *sched = def_sched;
  size_t sched_len = sizeof(def_sched);
  if (probe_mode == 0) {
    sched = fast_sched;
    sched_len = sizeof(fast_sched);
  } else if (probe_mode == 2) {
    sched = max_sched;
    sched_len = sizeof(max_sched);
  }

  std::vector<uint8_t> cand_buf;
  std::vector<uint8_t> tmp_patch;
  size_t best_patch_sz = SIZE_MAX;
  bool found_any = false;

  for (size_t s = 0; s < sched_len; ++s) {
    uint8_t mid = sched[s];
    if (!cache.compress_raw(mid, raw, ulen, cand_buf))
      continue;
    if (cand_buf.size() == orig_clen &&
        memcmp(&cand_buf[0], orig_deflate, orig_clen) == 0) {
      best_method = mid;
      best_patch.clear();
      return true;
    }
    encode_xor_rle(orig_deflate, orig_clen,
                   cand_buf.empty() ? NULL : &cand_buf[0], cand_buf.size(),
                   tmp_patch);
    if (tmp_patch.size() < best_patch_sz) {
      best_patch_sz = tmp_patch.size();
      best_method = mid;
      best_patch.swap(tmp_patch);
      found_any = true;
    }
  }

  /* Benefit gate: skip expansion if non-exact residual is >= orig_clen / 3 */
  return found_any && best_patch.size() < (orig_clen / 3U);
}

/* Check gzip header starting at buf[pos]; returns header size >= 10 or 0. */
size_t parse_gzip_header_len(const uint8_t *p, size_t avail) {
  if (avail < 18U)
    return 0;
  if (p[0] != 0x1FU || p[1] != 0x8BU || p[2] != 0x08U)
    return 0;
  uint8_t flg = p[3];
  if (flg & 0xE0U)
    return 0;
  size_t off = 10U;
  if (flg & 0x04U) {
    if (off + 2U > avail)
      return 0;
    uint16_t xlen = read_le16(p + off);
    off += 2U + (size_t)xlen;
    if (off > avail)
      return 0;
  }
  if (flg & 0x08U) {
    while (off < avail && p[off] != 0)
      off++;
    if (off >= avail)
      return 0;
    off++;
  }
  if (flg & 0x10U) {
    while (off < avail && p[off] != 0)
      off++;
    if (off >= avail)
      return 0;
    off++;
  }
  if (flg & 0x02U) {
    if (off + 2U > avail)
      return 0;
    off += 2U;
  }
  return (off + 8U <= avail) ? off : 0;
}

bool valid_zlib_header(uint8_t cmf, uint8_t flg) {
  if ((cmf & 0x0FU) != 8U || (cmf >> 4) > 7U)
    return false;
  if (flg & 0x20U) /* preset FDICT not supported for expansion */
    return false;
  return (((uint32_t)cmf << 8) | (uint32_t)flg) % 31U == 0U;
}

int cls_reflate_compress(CLS_CALLBACK *callback, void *instance) {
  char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
  int prc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
    return prc;

  ReflateOpts opts;
  if (!parse_reflate_opts(param_str, &opts))
    return CLS_ERROR_INVALID_COMPRESSOR;

  struct libdeflate_decompressor *decomp = libdeflate_alloc_decompressor();
  if (!decomp)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  try {
    ClsIo io(callback, instance);
    MethodCompressorCache mcache;

    uint8_t hdr[6] = {RFLT_MAGIC_0, RFLT_MAGIC_1, RFLT_MAGIC_2, RFLT_MAGIC_3,
                      RFLT_FMT_VER, opts.flags};
    io.write_bytes(hdr, sizeof(hdr));

    std::vector<uint8_t> buf(opts.blk_size);
    std::vector<uint8_t> raw;
    std::vector<uint8_t> patch;
    std::vector<uint8_t> png_zlib;
    std::vector<uint32_t> idat_lens;

    size_t fill = 0;
    bool eof = false;

    while (!eof || fill > 0) {
      while (!eof && fill < opts.blk_size) {
        size_t r = io.read_partial(&buf[fill], opts.blk_size - fill);
        if (r == 0) {
          eof = true;
          break;
        }
        fill += r;
      }
      if (fill == 0)
        break;

      /* Keep a tail window unparsed until EOF so streams aren't split mid-entry */
      size_t safe_end = eof ? fill : (fill > 524288U ? fill - 524288U : 0U);
      if (!eof && safe_end == 0 && fill == opts.blk_size)
        safe_end = fill / 2U;

      size_t pos = 0;
      size_t lit_start = 0;

      auto flush_literals = [&](size_t up_to) {
        if (up_to > lit_start) {
          io.write_u8(REC_LITERAL);
          io.write_u32((uint32_t)(up_to - lit_start));
          io.write_bytes(&buf[lit_start], up_to - lit_start);
          lit_start = up_to;
        }
      };

      while (pos < safe_end) {
        /* 1) PNG IDAT sequence (starts at chunk_len[4] + "IDAT") */
        if ((opts.flags & FLAG_PNG) && pos + 12U <= fill &&
            buf[pos + 4] == 'I' && buf[pos + 5] == 'D' &&
            buf[pos + 6] == 'A' && buf[pos + 7] == 'T') {
          size_t scan = pos;
          idat_lens.clear();
          png_zlib.clear();
          bool valid_seq = true;

          while (scan + 12U <= fill && buf[scan + 4] == 'I' &&
                 buf[scan + 5] == 'D' && buf[scan + 6] == 'A' &&
                 buf[scan + 7] == 'T') {
            if (idat_lens.size() >= 65536U) {
              valid_seq = false;
              break;
            }
            uint32_t clen = read_be32(&buf[scan]);
            if (clen > 16U * 1024U * 1024U ||
                scan + 12U + (size_t)clen > fill) {
              valid_seq = false;
              break;
            }
            uint32_t expected_crc = read_be32(&buf[scan + 8U + clen]);
            uint32_t actual_crc =
                (uint32_t)crc32(0L, &buf[scan + 4], (uInt)(4U + clen));
            if (expected_crc != actual_crc) {
              valid_seq = false;
              break;
            }
            idat_lens.push_back(clen);
            png_zlib.insert(png_zlib.end(), &buf[scan + 8U],
                            &buf[scan + 8U + clen]);
            scan += 12U + (size_t)clen;
          }

          if (valid_seq && !idat_lens.empty() && png_zlib.size() >= 24U &&
              valid_zlib_header(png_zlib[0], png_zlib[1])) {
            size_t in_used = 0;
            if (decompress_raw_dynamic(decomp, &png_zlib[2],
                                       png_zlib.size() - 6U, raw, &in_used) &&
                in_used == png_zlib.size() - 6U && raw.size() >= 64U &&
                raw.size() > png_zlib.size()) {
              uint32_t dec_adler =
                  (uint32_t)adler32(1L, &raw[0], (uInt)raw.size());
              uint32_t stored_adler = read_be32(&png_zlib[png_zlib.size() - 4U]);
              if (dec_adler == stored_adler) {
                uint8_t best_m = 0;
                if (find_best_recompression(mcache, &png_zlib[2], in_used,
                                            &raw[0], raw.size(),
                                            opts.probe_mode, best_m, patch)) {
                  flush_literals(pos);
                  io.write_u8(REC_PNG_IDAT);
                  io.write_u8(best_m);
                  io.write_bytes(&png_zlib[0], 2);
                  io.write_bytes(&png_zlib[png_zlib.size() - 4U], 4);
                  io.write_u32((uint32_t)idat_lens.size());
                  for (size_t c = 0; c < idat_lens.size(); ++c)
                    io.write_u32(idat_lens[c]);
                  io.write_u32((uint32_t)in_used);
                  io.write_u32((uint32_t)raw.size());
                  io.write_u32((uint32_t)patch.size());
                  io.write_bytes(&raw[0], raw.size());
                  if (!patch.empty())
                    io.write_bytes(&patch[0], patch.size());
                  pos = scan;
                  lit_start = scan;
                  continue;
                }
              }
            }
          }
        }

        /* 2) ZIP Local File Header (PK\x03\x04, method == 8 DEFLATE) */
        if ((opts.flags & FLAG_ZIP) && pos + 30U <= fill && buf[pos] == 'P' &&
            buf[pos + 1] == 'K' && buf[pos + 2] == 0x03U &&
            buf[pos + 3] == 0x04U) {
          uint16_t zflags = read_le16(&buf[pos + 6]);
          uint16_t zmethod = read_le16(&buf[pos + 8]);
          uint32_t zcrc = read_le32(&buf[pos + 14]);
          uint32_t zcsz = read_le32(&buf[pos + 18]);
          uint32_t zusz = read_le32(&buf[pos + 22]);
          uint16_t fnlen = read_le16(&buf[pos + 26]);
          uint16_t exlen = read_le16(&buf[pos + 28]);
          size_t d_off = pos + 30U + (size_t)fnlen + (size_t)exlen;
          bool encrypted = (zflags & 0x0001U) != 0;

          if (!encrypted && zmethod == 8U && d_off + 24U <= fill) {
            size_t avail = fill - d_off;
            size_t in_used = 0;
            bool ok_hdr = true;
            if ((zflags & 0x0008U) == 0 && zcsz != 0xFFFFFFFFU) {
              if ((size_t)zcsz > avail || zcsz < 20U)
                ok_hdr = false;
              else
                avail = (size_t)zcsz;
            }
            if (ok_hdr && decompress_raw_dynamic(decomp, &buf[d_off], avail,
                                                 raw, &in_used)) {
              bool size_ok =
                  ((zflags & 0x0008U) != 0) ||
                  (in_used == (size_t)zcsz && raw.size() == (size_t)zusz);
              bool crc_ok = ((zflags & 0x0008U) != 0) ||
                            ((uint32_t)crc32(0L, raw.empty() ? NULL : &raw[0],
                                             (uInt)raw.size()) == zcrc);
              if (size_ok && crc_ok && in_used >= 20U && raw.size() >= 64U &&
                  raw.size() > in_used) {
                uint8_t best_m = 0;
                if (find_best_recompression(mcache, &buf[d_off], in_used,
                                            &raw[0], raw.size(),
                                            opts.probe_mode, best_m, patch)) {
                  flush_literals(d_off);
                  io.write_u8(REC_DEFLATE);
                  io.write_u8(best_m);
                  io.write_u32((uint32_t)in_used);
                  io.write_u32((uint32_t)raw.size());
                  io.write_u32((uint32_t)patch.size());
                  io.write_bytes(&raw[0], raw.size());
                  if (!patch.empty())
                    io.write_bytes(&patch[0], patch.size());
                  pos = d_off + in_used;
                  lit_start = pos;
                  continue;
                }
              }
            }
          }
        }

        /* 3) GZIP member (1F 8B 08): leave header + 8-byte trailer literal */
        if ((opts.flags & FLAG_GZIP) && pos + 18U <= fill &&
            buf[pos] == 0x1FU && buf[pos + 1] == 0x8BU && buf[pos + 2] == 0x08U) {
          size_t gh_len = parse_gzip_header_len(&buf[pos], fill - pos);
          if (gh_len > 0 && pos + gh_len + 20U <= fill) {
            size_t d_off = pos + gh_len;
            size_t in_used = 0;
            if (decompress_raw_dynamic(decomp, &buf[d_off],
                                       fill - d_off - 8U, raw, &in_used) &&
                d_off + in_used + 8U <= fill && in_used >= 20U &&
                raw.size() >= 64U && raw.size() > in_used) {
              uint32_t exp_crc = read_le32(&buf[d_off + in_used]);
              uint32_t exp_isize = read_le32(&buf[d_off + in_used + 4U]);
              uint32_t act_crc =
                  (uint32_t)crc32(0L, &raw[0], (uInt)raw.size());
              if (act_crc == exp_crc &&
                  (uint32_t)(raw.size() & 0xFFFFFFFFULL) == exp_isize) {
                uint8_t best_m = 0;
                if (find_best_recompression(mcache, &buf[d_off], in_used,
                                            &raw[0], raw.size(),
                                            opts.probe_mode, best_m, patch)) {
                  flush_literals(d_off);
                  io.write_u8(REC_DEFLATE);
                  io.write_u8(best_m);
                  io.write_u32((uint32_t)in_used);
                  io.write_u32((uint32_t)raw.size());
                  io.write_u32((uint32_t)patch.size());
                  io.write_bytes(&raw[0], raw.size());
                  if (!patch.empty())
                    io.write_bytes(&patch[0], patch.size());
                  pos = d_off + in_used;
                  lit_start = pos;
                  continue;
                }
              }
            }
          }
        }

        /* 4) Generic ZLIB stream (CMF/FLG % 31 == 0 + Adler32 verified) */
        if ((opts.flags & FLAG_ZLIB) && pos + 26U <= fill &&
            valid_zlib_header(buf[pos], buf[pos + 1])) {
          size_t d_off = pos + 2U;
          size_t in_used = 0;
          if (decompress_raw_dynamic(decomp, &buf[d_off], fill - d_off - 4U,
                                     raw, &in_used) &&
              d_off + in_used + 4U <= fill && in_used >= 20U &&
              raw.size() >= 64U && raw.size() > in_used) {
            uint32_t act_adler =
                (uint32_t)adler32(1L, &raw[0], (uInt)raw.size());
            uint32_t exp_adler = read_be32(&buf[d_off + in_used]);
            if (act_adler == exp_adler) {
              uint8_t best_m = 0;
              if (find_best_recompression(mcache, &buf[d_off], in_used, &raw[0],
                                          raw.size(), opts.probe_mode, best_m,
                                          patch)) {
                flush_literals(d_off);
                io.write_u8(REC_DEFLATE);
                io.write_u8(best_m);
                io.write_u32((uint32_t)in_used);
                io.write_u32((uint32_t)raw.size());
                io.write_u32((uint32_t)patch.size());
                io.write_bytes(&raw[0], raw.size());
                if (!patch.empty())
                  io.write_bytes(&patch[0], patch.size());
                pos = d_off + in_used;
                lit_start = pos;
                continue;
              }
            }
          }
        }

        pos++;
      }

      size_t discard = (lit_start > safe_end) ? lit_start : safe_end;
      flush_literals(discard);
      size_t rem = fill - discard;
      if (rem > 0)
        memmove(&buf[0], &buf[discard], rem);
      fill = rem;
    }

    io.write_u8(REC_EOF);
    io.flush();
    libdeflate_free_decompressor(decomp);
    return CLS_OK;
  } catch (const RfltIoAbort &ab) {
    libdeflate_free_decompressor(decomp);
    return ab.code;
  } catch (const std::bad_alloc &) {
    libdeflate_free_decompressor(decomp);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    libdeflate_free_decompressor(decomp);
    return CLS_ERROR_GENERAL;
  }
}

int cls_reflate_decompress(CLS_CALLBACK *callback, void *instance) {
  try {
    ClsIo io(callback, instance);
    MethodCompressorCache mcache;

    uint8_t hdr[6];
    io.read_required(hdr, sizeof(hdr));
    if (hdr[0] != RFLT_MAGIC_0 || hdr[1] != RFLT_MAGIC_1 ||
        hdr[2] != RFLT_MAGIC_2 || hdr[3] != RFLT_MAGIC_3 ||
        hdr[4] != RFLT_FMT_VER)
      return CLS_ERROR_BAD_COMPRESSED_DATA;

    std::vector<uint8_t> raw;
    std::vector<uint8_t> recomp;
    std::vector<uint8_t> patch;
    std::vector<uint8_t> orig_deflate;
    std::vector<uint8_t> png_zlib;
    std::vector<uint32_t> idat_lens;

    for (;;) {
      uint8_t rec = io.read_u8_req();
      if (rec == REC_EOF) {
        uint8_t extra = 0;
        int er = (*callback)(instance, CLS_PARTIAL_READ, &extra, 1);
        if (er < 0)
          return er;
        if (er > 0)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        io.flush();
        return CLS_OK;
      }

      if (rec == REC_LITERAL) {
        uint32_t len = io.read_u32_req();
        if (len > RFLT_MAX_BLK)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (raw.size() < len)
          raw.resize(len);
        if (len > 0) {
          io.read_required(&raw[0], len);
          io.write_bytes(&raw[0], len);
        }
      } else if (rec == REC_DEFLATE) {
        uint8_t mid = io.read_u8_req();
        uint32_t orig_clen = io.read_u32_req();
        uint32_t ulen = io.read_u32_req();
        uint32_t plen = io.read_u32_req();
        if (mid >= RFLT_NUM_METHODS || ulen > RFLT_MAX_EXPAND ||
            orig_clen > RFLT_MAX_EXPAND || plen > orig_clen * 2U + 64U)
          return CLS_ERROR_BAD_COMPRESSED_DATA;

        raw.resize(ulen);
        if (ulen > 0)
          io.read_required(&raw[0], ulen);
        patch.resize(plen);
        if (plen > 0)
          io.read_required(&patch[0], plen);

        if (!mcache.compress_raw(mid, raw.empty() ? NULL : &raw[0], ulen,
                                 recomp))
          return CLS_ERROR_BAD_COMPRESSED_DATA;

        orig_deflate.resize(orig_clen);
        if (!decode_xor_rle(patch.empty() ? NULL : &patch[0], plen,
                            recomp.empty() ? NULL : &recomp[0], recomp.size(),
                            orig_deflate.empty() ? NULL : &orig_deflate[0],
                            orig_clen))
          return CLS_ERROR_BAD_COMPRESSED_DATA;

        if (orig_clen > 0)
          io.write_bytes(&orig_deflate[0], orig_clen);
      } else if (rec == REC_PNG_IDAT) {
        uint8_t mid = io.read_u8_req();
        uint8_t z_hdr2[2];
        uint8_t z_adler4[4];
        io.read_required(z_hdr2, 2);
        io.read_required(z_adler4, 4);
        uint32_t nchunks = io.read_u32_req();
        if (mid >= RFLT_NUM_METHODS || nchunks == 0 || nchunks > 65536U)
          return CLS_ERROR_BAD_COMPRESSED_DATA;

        idat_lens.resize(nchunks);
        uint64_t sum_chunks = 0;
        for (uint32_t c = 0; c < nchunks; ++c) {
          idat_lens[c] = io.read_u32_req();
          sum_chunks += idat_lens[c];
        }

        uint32_t orig_clen = io.read_u32_req();
        uint32_t ulen = io.read_u32_req();
        uint32_t plen = io.read_u32_req();
        if (sum_chunks != (uint64_t)orig_clen + 6ULL ||
            ulen > RFLT_MAX_EXPAND || orig_clen > RFLT_MAX_EXPAND ||
            plen > orig_clen * 2U + 64U)
          return CLS_ERROR_BAD_COMPRESSED_DATA;

        raw.resize(ulen);
        if (ulen > 0)
          io.read_required(&raw[0], ulen);
        patch.resize(plen);
        if (plen > 0)
          io.read_required(&patch[0], plen);

        if (!mcache.compress_raw(mid, raw.empty() ? NULL : &raw[0], ulen,
                                 recomp))
          return CLS_ERROR_BAD_COMPRESSED_DATA;

        orig_deflate.resize(orig_clen);
        if (!decode_xor_rle(patch.empty() ? NULL : &patch[0], plen,
                            recomp.empty() ? NULL : &recomp[0], recomp.size(),
                            orig_deflate.empty() ? NULL : &orig_deflate[0],
                            orig_clen))
          return CLS_ERROR_BAD_COMPRESSED_DATA;

        png_zlib.resize((size_t)sum_chunks);
        png_zlib[0] = z_hdr2[0];
        png_zlib[1] = z_hdr2[1];
        if (orig_clen > 0)
          memcpy(&png_zlib[2], &orig_deflate[0], orig_clen);
        memcpy(&png_zlib[2U + orig_clen], z_adler4, 4);

        size_t off = 0;
        for (uint32_t c = 0; c < nchunks; ++c) {
          uint32_t cl = idat_lens[c];
          uint8_t ch_hdr[8] = {0, 0, 0, 0, 'I', 'D', 'A', 'T'};
          write_be32(ch_hdr, cl);
          uint32_t crc = (uint32_t)crc32(0L, ch_hdr + 4, 4);
          if (cl > 0)
            crc = (uint32_t)crc32(crc, &png_zlib[off], (uInt)cl);
          uint8_t crc_be[4];
          write_be32(crc_be, crc);
          io.write_bytes(ch_hdr, 8);
          if (cl > 0)
            io.write_bytes(&png_zlib[off], cl);
          io.write_bytes(crc_be, 4);
          off += cl;
        }
      } else {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
    }
  } catch (const RfltIoAbort &ab) {
    return ab.code;
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
}

} /* namespace */

extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback,
                                          void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"cls.reflate.10", 0);
    callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"Lossless deflate/zlib/gzip/PNG reflate expander", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mreflate[:b=256k..64m]  (default b=8m)", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    return CLS_OK;

  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;

  case CLS_PREPARE_METHOD: {
    char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
    int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;

    ReflateOpts opts;
    if (!parse_reflate_opts(param_str, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    uint64_t mem = (uint64_t)opts.blk_size * 2ULL + (16ULL << 20);
    if (mem > (uint64_t)INT_MAX)
      mem = (uint64_t)INT_MAX;
    callback(instance, CLS_MEMORY, NULL, (int)mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)(32ULL << 20));
    callback(instance, CLS_EXPAND_DATA, NULL, 1);
    return CLS_OK;
  }

  case CLS_COMPRESS:
    return cls_reflate_compress(callback, instance);

  case CLS_DECOMPRESS:
    return cls_reflate_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

