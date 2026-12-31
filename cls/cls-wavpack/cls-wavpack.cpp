/*
 * cls-wavpack.cpp - 64-bit FreeArc CLS v0.10 streaming lossless audio codec
 * container filter (WAV / RF64 / BW64 / RIFX / AIFF / AIFC / raw PCM)
 * powered by dbry/WavPack (BSD-3-Clause).
 *
 * Detects RIFF/WAVE, RF64/BW64, RIFX, and FORM/AIFF/AIFC containers in solid
 * streams, preserves every header/metadata chunk/trailing byte verbatim via
 * REC_LITERAL (100% bit-exact, including missing RIFF odd padding), and encodes
 * 8/16/24/32-bit integer and IEEE 32-bit float PCM streams across 1..255 ch
 * in fixed-RAM <= 4 MiB sub-chunks via libwavpack.
 */

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <new>
#include <vector>

#include "cls.h"
#include "wavpack.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

namespace {

#define WVPK_MAGIC_0 'W'
#define WVPK_MAGIC_1 'V'
#define WVPK_MAGIC_2 'P'
#define WVPK_MAGIC_3 'K'
#define WVPK_FMT_VER 1U

#define REC_LITERAL 0x00U
#define REC_AUDIO   0x01U
#define REC_EOF     0xFFU

#define WVF_BIG_ENDIAN  (1U << 0)
#define WVF_SIGNED_8BIT (1U << 1)
#define WVF_FLOAT       (1U << 2)
#define WVF_VALID_MASK  0x07U

#define WVPK_MIN_BLK      (256U * 1024U)
#define WVPK_MAX_BLK      (64U * 1024U * 1024U)
#define WVPK_DEF_BLK      (8U * 1024U * 1024U)
#define WVPK_DEF_MINBYTES 4096U
#define WVPK_MAX_HDR_SCAN (2U * 1024U * 1024U)
#define WVPK_CHUNK_BYTES  (4U * 1024U * 1024U)
#define WVPK_MAX_AUDIO    (16U * 1024U * 1024U)

struct WvIoAbort {
  int code;
};

struct WavpackOpts {
  uint32_t blk_size;
  uint32_t min_bytes;
  int level;      /* 0=fast, 1=default, 2=high, 3=veryhigh */
  int xmode;      /* 0=off, 1..6=extra */
  bool allow_wav;
  bool allow_aiff;
  bool has_raw;
  uint32_t raw_sr;
  uint8_t raw_bps;
  uint16_t raw_ch;
  uint8_t raw_flags;
};

inline uint16_t read_le16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

inline uint32_t read_le32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

inline uint64_t read_le64(const uint8_t *p) {
  return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4) << 32);
}

inline uint16_t read_be16(const uint8_t *p) {
  return ((uint16_t)p[0] << 8) | (uint16_t)p[1];
}

inline uint32_t read_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

inline uint64_t read_be64(const uint8_t *p) {
  return ((uint64_t)read_be32(p) << 32) | (uint64_t)read_be32(p + 4);
}

inline uint16_t read_u16_e(const uint8_t *p, bool be) {
  return be ? read_be16(p) : read_le16(p);
}

inline uint32_t read_u32_e(const uint8_t *p, bool be) {
  return be ? read_be32(p) : read_le32(p);
}

inline uint64_t read_u64_e(const uint8_t *p, bool be) {
  return be ? read_be64(p) : read_le64(p);
}

inline void write_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}

inline void write_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

int parse_wv_size(const char *s, uint32_t lo, uint32_t hi, uint32_t *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;

  uint64_t bytes = 0;
  if (*endp == '\0') {
    if (lo >= 65536U && v >= 1ULL && v <= 64ULL)
      bytes = v * 1048576ULL;
    else
      bytes = v;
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
    if (mul == 0 || v > (uint64_t)hi / mul + 1ULL)
      return 0;
    bytes = v * mul;
  }

  if (bytes < lo || bytes > hi)
    return 0;
  *out = (uint32_t)bytes;
  return 1;
}

/* Parse raw=<sr>,<8|16|24|32|32f|8s>,<ch>[,be|le] (comma/slash/x delimited) */
int parse_raw_spec(const char *s, WavpackOpts *opts) {
  if (!s || !*s)
    return 0;
  char copy[128];
  size_t len = strlen(s);
  if (len >= sizeof(copy))
    return 0;
  memcpy(copy, s, len + 1);

  const char *parts[4] = {NULL, NULL, NULL, NULL};
  int np = 0;
  char *p = copy;
  while (*p && np < 4) {
    parts[np++] = p;
    while (*p && *p != ',' && *p != '/' && *p != 'x')
      ++p;
    if (*p)
      *p++ = '\0';
  }
  if (*p || np < 3)
    return 0;

  char *endp = NULL;
  unsigned long sr = strtoul(parts[0], &endp, 10);
  if (endp == parts[0] || *endp != '\0' || sr == 0 || sr > 10000000UL)
    return 0;

  uint8_t bps = 0;
  uint8_t rflags = 0;
  if (strcmp(parts[1], "8") == 0 || strcmp(parts[1], "8u") == 0) {
    bps = 1;
  } else if (strcmp(parts[1], "8s") == 0) {
    bps = 1;
    rflags |= WVF_SIGNED_8BIT;
  } else if (strcmp(parts[1], "16") == 0) {
    bps = 2;
  } else if (strcmp(parts[1], "24") == 0) {
    bps = 3;
  } else if (strcmp(parts[1], "32") == 0 || strcmp(parts[1], "32i") == 0) {
    bps = 4;
  } else if (strcmp(parts[1], "32f") == 0 || strcmp(parts[1], "f32") == 0) {
    bps = 4;
    rflags |= WVF_FLOAT;
  } else {
    return 0;
  }

  unsigned long ch = strtoul(parts[2], &endp, 10);
  if (endp == parts[2] || *endp != '\0' || ch == 0 || ch > 255UL)
    return 0;

  if (np == 4) {
    if (strcmp(parts[3], "be") == 0)
      rflags |= WVF_BIG_ENDIAN;
    else if (strcmp(parts[3], "le") != 0)
      return 0;
  }

  opts->has_raw = true;
  opts->raw_sr = (uint32_t)sr;
  opts->raw_bps = bps;
  opts->raw_ch = (uint16_t)ch;
  opts->raw_flags = rflags;
  return 1;
}

int parse_wavpack_opts(const char *param_str, WavpackOpts *opts) {
  opts->blk_size = WVPK_DEF_BLK;
  opts->min_bytes = WVPK_DEF_MINBYTES;
  opts->level = 2; /* high (balanced ratio + 1.5-2.5x faster than TTA) */
  opts->xmode = 0;
  opts->allow_wav = true;
  opts->allow_aiff = true;
  opts->has_raw = false;
  opts->raw_sr = 0;
  opts->raw_bps = 0;
  opts->raw_ch = 0;
  opts->raw_flags = 0;

  if (!param_str || !*param_str)
    return 1;

  char copy[512];
  size_t plen = strlen(param_str);
  if (plen >= sizeof(copy))
    return 0;
  memcpy(copy, param_str, plen + 1);

  char *p = copy;
  while (*p) {
    while (*p == ':' || *p == ' ' || *p == '\t')
      p++;
    if (!*p)
      break;
    char *tok = p;
    while (*p && *p != ':' && *p != ' ' && *p != '\t')
      p++;
    if (*p)
      *p++ = '\0';

    if (tok[0] == '-')
      tok++;

    for (char *q = tok; *q; ++q)
      *q = (char)tolower((unsigned char)*q);

    if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_wv_size(tok + 2, WVPK_MIN_BLK, WVPK_MAX_BLK, &opts->blk_size))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_wv_size(tok + 1, WVPK_MIN_BLK, WVPK_MAX_BLK, &opts->blk_size))
        return 0;
    } else if (strncmp(tok, "min=", 4) == 0) {
      if (!parse_wv_size(tok + 4, 256U, 1048576U, &opts->min_bytes))
        return 0;
    } else if (strncmp(tok, "raw=", 4) == 0) {
      if (!parse_raw_spec(tok + 4, opts))
        return 0;
    } else if (strcmp(tok, "f") == 0 || strcmp(tok, "fast") == 0) {
      opts->level = 0;
    } else if (strcmp(tok, "d") == 0 || strcmp(tok, "def") == 0 ||
               strcmp(tok, "default") == 0 || strcmp(tok, "normal") == 0) {
      opts->level = 1;
    } else if (strcmp(tok, "h") == 0 || strcmp(tok, "high") == 0) {
      opts->level = 2;
    } else if (strcmp(tok, "hh") == 0 || strcmp(tok, "veryhigh") == 0) {
      opts->level = 3;
    } else if (strncmp(tok, "x=", 2) == 0 ||
               (tok[0] == 'x' && isdigit((unsigned char)tok[1]) &&
                tok[2] == '\0')) {
      const char *xp = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      char *ep = NULL;
      unsigned long xv = strtoul(xp, &ep, 10);
      if (ep == xp || *ep != '\0' || xv > 6UL)
        return 0;
      opts->xmode = (int)xv;
    } else if (strcmp(tok, "x") == 0) {
      opts->xmode = 1;
    } else if (strcmp(tok, "wav") == 0) {
      opts->allow_wav = true;
    } else if (strcmp(tok, "nowav") == 0) {
      opts->allow_wav = false;
    } else if (strcmp(tok, "aiff") == 0) {
      opts->allow_aiff = true;
    } else if (strcmp(tok, "noaiff") == 0) {
      opts->allow_aiff = false;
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
        WvIoAbort ab;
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

  void write_u16(uint16_t v) {
    uint8_t b[2];
    write_le16(b, v);
    write_bytes(b, 2);
  }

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
      WvIoAbort ab;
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
      WvIoAbort ab;
      ab.code = CLS_ERROR_BAD_COMPRESSED_DATA;
      throw ab;
    }
  }

  uint8_t read_u8_req() {
    uint8_t b = 0;
    read_required(&b, 1);
    return b;
  }

  uint16_t read_u16_req() {
    uint8_t b[2];
    read_required(b, 2);
    return read_le16(b);
  }

  uint32_t read_u32_req() {
    uint8_t b[4];
    read_required(b, 4);
    return read_le32(b);
  }
};

/* Pack raw interleaved PCM bytes to WavPack's unpacked int32_t format */
void load_pcm_samples(int32_t *dst, const uint8_t *src, uint8_t flags,
                      uint8_t bps, size_t count) {
  const bool is_be = (flags & WVF_BIG_ENDIAN) != 0;
  const bool s8 = (flags & WVF_SIGNED_8BIT) != 0;

  if (bps == 1) {
    if (s8) {
      for (size_t i = 0; i < count; ++i)
        dst[i] = (int8_t)src[i];
    } else {
      for (size_t i = 0; i < count; ++i)
        dst[i] = (int32_t)src[i] - 0x80;
    }
    return;
  }

  if (bps == 2) {
    if (is_be) {
      for (size_t i = 0; i < count; ++i, src += 2)
        dst[i] = (int16_t)((uint16_t)src[1] | ((uint16_t)src[0] << 8));
    } else {
      for (size_t i = 0; i < count; ++i, src += 2)
        dst[i] = (int16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8));
    }
    return;
  }

  if (bps == 3) {
    if (is_be) {
      for (size_t i = 0; i < count; ++i, src += 3) {
        uint32_t u = ((uint32_t)src[0] << 16) | ((uint32_t)src[1] << 8) |
                     (uint32_t)src[2];
        dst[i] = (int32_t)(u << 8) >> 8;
      }
    } else {
      for (size_t i = 0; i < count; ++i, src += 3) {
        uint32_t u = (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
                     ((uint32_t)src[2] << 16);
        dst[i] = (int32_t)(u << 8) >> 8;
      }
    }
    return;
  }

  if (is_be) {
    for (size_t i = 0; i < count; ++i, src += 4)
      dst[i] = (int32_t)read_be32(src);
  } else {
    for (size_t i = 0; i < count; ++i, src += 4)
      dst[i] = (int32_t)read_le32(src);
  }
}

/* Unpack WavPack's int32_t samples back to exact raw interleaved bytes */
void store_pcm_samples(uint8_t *dst, const int32_t *src, uint8_t flags,
                       uint8_t bps, size_t count) {
  const bool is_be = (flags & WVF_BIG_ENDIAN) != 0;
  const bool s8 = (flags & WVF_SIGNED_8BIT) != 0;

  if (bps == 1) {
    if (s8) {
      for (size_t i = 0; i < count; ++i)
        dst[i] = (uint8_t)(int8_t)src[i];
    } else {
      for (size_t i = 0; i < count; ++i)
        dst[i] = (uint8_t)(src[i] + 0x80);
    }
    return;
  }

  if (bps == 2) {
    if (is_be) {
      for (size_t i = 0; i < count; ++i, dst += 2) {
        uint32_t v = (uint32_t)src[i];
        dst[0] = (uint8_t)(v >> 8);
        dst[1] = (uint8_t)v;
      }
    } else {
      for (size_t i = 0; i < count; ++i, dst += 2) {
        uint32_t v = (uint32_t)src[i];
        dst[0] = (uint8_t)v;
        dst[1] = (uint8_t)(v >> 8);
      }
    }
    return;
  }

  if (bps == 3) {
    if (is_be) {
      for (size_t i = 0; i < count; ++i, dst += 3) {
        uint32_t v = (uint32_t)src[i];
        dst[0] = (uint8_t)(v >> 16);
        dst[1] = (uint8_t)(v >> 8);
        dst[2] = (uint8_t)v;
      }
    } else {
      for (size_t i = 0; i < count; ++i, dst += 3) {
        uint32_t v = (uint32_t)src[i];
        dst[0] = (uint8_t)v;
        dst[1] = (uint8_t)(v >> 8);
        dst[2] = (uint8_t)(v >> 16);
      }
    }
    return;
  }

  if (is_be) {
    for (size_t i = 0; i < count; ++i, dst += 4) {
      uint32_t v = (uint32_t)src[i];
      dst[0] = (uint8_t)(v >> 24);
      dst[1] = (uint8_t)(v >> 16);
      dst[2] = (uint8_t)(v >> 8);
      dst[3] = (uint8_t)v;
    }
  } else {
    for (size_t i = 0; i < count; ++i, dst += 4)
      write_le32(dst, (uint32_t)src[i]);
  }
}

struct WvOutSink {
  std::vector<uint8_t> *buf;
  bool failed;
};

int wv_block_out(void *id, void *data, int32_t bcount) {
  WvOutSink *sink = (WvOutSink *)id;
  if (!sink || !sink->buf || bcount < 0)
    return 0;
  if (sink->buf->size() + (size_t)bcount > WVPK_MAX_AUDIO + 1048576U) {
    sink->failed = true;
    return 0;
  }
  const uint8_t *p = (const uint8_t *)data;
  sink->buf->insert(sink->buf->end(), p, p + bcount);
  return 1;
}

struct WvMemReaderCtx {
  const uint8_t *data;
  int64_t len;
  int64_t pos;
  int pushed_back;
};

int32_t mem_read_bytes(void *id, void *dst, int32_t bcount) {
  WvMemReaderCtx *m = (WvMemReaderCtx *)id;
  if (!m || bcount <= 0)
    return 0;
  uint8_t *out = (uint8_t *)dst;
  int32_t copied = 0;
  if (m->pushed_back != EOF) {
    *out++ = (uint8_t)m->pushed_back;
    m->pushed_back = EOF;
    ++copied;
    --bcount;
  }
  int64_t avail = m->len - m->pos;
  if (avail > 0 && bcount > 0) {
    int32_t take = (avail < (int64_t)bcount) ? (int32_t)avail : bcount;
    memcpy(out, m->data + m->pos, (size_t)take);
    m->pos += take;
    copied += take;
  }
  return copied;
}

int32_t mem_write_bytes(void *, void *, int32_t) { return 0; }

int64_t mem_get_pos(void *id) {
  WvMemReaderCtx *m = (WvMemReaderCtx *)id;
  return m->pos - ((m->pushed_back != EOF) ? 1 : 0);
}

int mem_set_pos_abs(void *id, int64_t pos) {
  WvMemReaderCtx *m = (WvMemReaderCtx *)id;
  if (pos < 0 || pos > m->len)
    return -1;
  m->pos = pos;
  m->pushed_back = EOF;
  return 0;
}

int mem_set_pos_rel(void *id, int64_t delta, int mode) {
  WvMemReaderCtx *m = (WvMemReaderCtx *)id;
  int64_t base = 0;
  if (mode == SEEK_SET)
    base = 0;
  else if (mode == SEEK_CUR)
    base = mem_get_pos(id);
  else if (mode == SEEK_END)
    base = m->len;
  else
    return -1;
  return mem_set_pos_abs(id, base + delta);
}

int mem_push_back_byte(void *id, int c) {
  WvMemReaderCtx *m = (WvMemReaderCtx *)id;
  if (m->pushed_back != EOF)
    return EOF;
  m->pushed_back = c & 0xff;
  return m->pushed_back;
}

int64_t mem_get_length(void *id) {
  return ((WvMemReaderCtx *)id)->len;
}

int mem_can_seek(void *) { return 1; }
int mem_truncate_here(void *) { return 0; }
int mem_close(void *) { return 0; }

WavpackStreamReader64 g_mem_reader = {
    mem_read_bytes,    mem_write_bytes, mem_get_pos,      mem_set_pos_abs,
    mem_set_pos_rel,   mem_push_back_byte, mem_get_length, mem_can_seek,
    mem_truncate_here, mem_close,
};

struct WpcGuard {
  WavpackContext *wpc;
  WpcGuard() : wpc(NULL) {}
  ~WpcGuard() {
    if (wpc)
      WavpackCloseFile(wpc);
  }
};

struct AudioSpec {
  size_t header_len; /* offset from start of container to first PCM sample */
  uint64_t data_bytes;
  uint32_t sample_rate;
  uint32_t channel_mask;
  uint16_t channels;
  uint8_t bps;
  uint8_t flags;
};

enum ParseStatus { PS_NO = 0, PS_NEED_MORE = 1, PS_OK = 2 };

ParseStatus try_parse_wav(const uint8_t *d, size_t avail, uint32_t min_bytes,
                          AudioSpec &spec) {
  if (avail < 12)
    return PS_NEED_MORE;

  const bool is_riff = (memcmp(d, "RIFF", 4) == 0);
  const bool is_rf64 =
      (memcmp(d, "RF64", 4) == 0 || memcmp(d, "BW64", 4) == 0);
  const bool is_rifx = (memcmp(d, "RIFX", 4) == 0);
  if ((!is_riff && !is_rf64 && !is_rifx) || memcmp(d + 8, "WAVE", 4) != 0)
    return PS_NO;

  const bool is_be = is_rifx;
  static const uint8_t kGuidTail[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
                                        0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};

  bool fmt_seen = false;
  bool ds64_seen = false;
  uint64_t ds64_data_size = 0;
  uint16_t channels = 0;
  uint32_t sample_rate = 0;
  uint8_t bps = 0;
  uint8_t flags = is_be ? WVF_BIG_ENDIAN : 0;
  uint32_t ch_mask = 0;

  size_t off = 12;
  while (off + 8 <= avail) {
    if (off > WVPK_MAX_HDR_SCAN)
      return PS_NO;

    const uint8_t *cid = d + off;
    uint32_t csz = read_u32_e(d + off + 4, is_be);
    size_t pay = off + 8;

    if (memcmp(cid, "data", 4) == 0) {
      if (!fmt_seen || (is_rf64 && !ds64_seen && csz == 0xFFFFFFFFU))
        return PS_NO;
      uint64_t db =
          (is_rf64 && ds64_seen && csz == 0xFFFFFFFFU) ? ds64_data_size : csz;
      if (db < min_bytes)
        return PS_NO;

      spec.header_len = pay;
      spec.data_bytes = db;
      spec.sample_rate = sample_rate;
      spec.channels = channels;
      spec.bps = bps;
      spec.flags = flags;
      spec.channel_mask = ch_mask;
      return PS_OK;
    }

    if (csz > WVPK_MAX_HDR_SCAN)
      return PS_NO;
    uint64_t next_off = (uint64_t)pay + (((uint64_t)csz + 1ULL) & ~1ULL);
    if (next_off > avail)
      return (next_off <= WVPK_MAX_HDR_SCAN) ? PS_NEED_MORE : PS_NO;

    if (memcmp(cid, "ds64", 4) == 0 && csz >= 28) {
      ds64_seen = true;
      ds64_data_size = read_u64_e(d + pay + 8, is_be);
    } else if (memcmp(cid, "fmt ", 4) == 0) {
      if (csz < 16 || fmt_seen)
        return PS_NO;
      uint16_t tag = read_u16_e(d + pay, is_be);
      uint16_t ch = read_u16_e(d + pay + 2, is_be);
      uint32_t sr = read_u32_e(d + pay + 4, is_be);
      uint16_t align = read_u16_e(d + pay + 12, is_be);
      uint16_t bits = read_u16_e(d + pay + 14, is_be);

      if (ch == 0 || ch > 255 || sr == 0 || sr > 10000000U)
        return PS_NO;

      bool is_float = false;
      uint32_t mask = 0;

      if (tag == 1) {
        if (bits != 8 && bits != 16 && bits != 24 && bits != 32)
          return PS_NO;
      } else if (tag == 3) {
        if (bits != 32)
          return PS_NO;
        is_float = true;
      } else if (tag == 0xFFFEU && csz >= 40) {
        uint16_t cb = read_u16_e(d + pay + 16, is_be);
        uint16_t vbits = read_u16_e(d + pay + 18, is_be);
        mask = read_u32_e(d + pay + 20, is_be);
        uint32_t subtag = read_u32_e(d + pay + 24, is_be);
        if (cb < 22 || vbits != bits ||
            memcmp(d + pay + 28, kGuidTail, 12) != 0)
          return PS_NO;
        if (subtag == 1) {
          if (bits != 8 && bits != 16 && bits != 24 && bits != 32)
            return PS_NO;
        } else if (subtag == 3) {
          if (bits != 32)
            return PS_NO;
          is_float = true;
        } else {
          return PS_NO;
        }
      } else {
        return PS_NO;
      }

      uint8_t byte_depth = (uint8_t)(bits / 8U);
      if (align != (uint16_t)(ch * byte_depth))
        return PS_NO;

      if (mask == 0) {
        if (ch <= 2)
          mask = (uint32_t)(5U - ch);
        else if (ch <= 18)
          mask = (1U << ch) - 1U;
        else
          mask = 0x3ffffU;
      }

      fmt_seen = true;
      channels = ch;
      sample_rate = sr;
      bps = byte_depth;
      ch_mask = mask;
      if (is_float)
        flags |= WVF_FLOAT;
    }

    off = (size_t)next_off;
  }

  return (off + 8 <= WVPK_MAX_HDR_SCAN) ? PS_NEED_MORE : PS_NO;
}

uint32_t parse_ieee80_sr(const uint8_t *p) {
  uint16_t exp = read_be16(p);
  uint64_t mant = read_be64(p + 2);
  if ((exp & 0x7fffU) == 0 || mant == 0 || (exp & 0x8000U) != 0)
    return 0;
  double v = ldexp((double)mant, (int)(exp & 0x7fffU) - 16446);
  if (!(v >= 1.0 && v <= 10000000.0))
    return 0;
  return (uint32_t)(v + 0.5);
}

ParseStatus try_parse_aiff(const uint8_t *d, size_t avail, uint32_t min_bytes,
                           AudioSpec &spec) {
  if (avail < 12)
    return PS_NEED_MORE;
  if (memcmp(d, "FORM", 4) != 0)
    return PS_NO;
  bool is_aiff = (memcmp(d + 8, "AIFF", 4) == 0);
  bool is_aifc = (memcmp(d + 8, "AIFC", 4) == 0);
  if (!is_aiff && !is_aifc)
    return PS_NO;

  bool comm_seen = false;
  uint16_t channels = 0;
  uint32_t sample_rate = 0;
  uint8_t bps = 0;
  uint8_t flags = WVF_BIG_ENDIAN;

  size_t off = 12;
  while (off + 8 <= avail) {
    if (off > WVPK_MAX_HDR_SCAN)
      return PS_NO;

    const uint8_t *cid = d + off;
    uint32_t csz = read_be32(d + off + 4);
    size_t pay = off + 8;

    if (memcmp(cid, "SSND", 4) == 0) {
      if (!comm_seen || csz < 8)
        return PS_NO;
      if (pay + 8 > avail)
        return PS_NEED_MORE;
      uint32_t ssnd_off = read_be32(d + pay);
      if (ssnd_off > 65536U || (uint64_t)8U + ssnd_off > csz)
        return PS_NO;
      size_t hdr_total = pay + 8U + ssnd_off;
      if (hdr_total > avail)
        return (hdr_total <= WVPK_MAX_HDR_SCAN) ? PS_NEED_MORE : PS_NO;
      uint64_t db = (uint64_t)csz - 8ULL - ssnd_off;
      if (db < min_bytes)
        return PS_NO;

      uint32_t mask = (channels <= 2)
                          ? (uint32_t)(5U - channels)
                          : (channels <= 18 ? ((1U << channels) - 1U) : 0x3ffffU);

      spec.header_len = hdr_total;
      spec.data_bytes = db;
      spec.sample_rate = sample_rate;
      spec.channels = channels;
      spec.bps = bps;
      spec.flags = flags;
      spec.channel_mask = mask;
      return PS_OK;
    }

    if (csz > WVPK_MAX_HDR_SCAN)
      return PS_NO;
    uint64_t next_off = (uint64_t)pay + (((uint64_t)csz + 1ULL) & ~1ULL);
    if (next_off > avail)
      return (next_off <= WVPK_MAX_HDR_SCAN) ? PS_NEED_MORE : PS_NO;

    if (memcmp(cid, "COMM", 4) == 0) {
      if (comm_seen || csz < 18)
        return PS_NO;
      uint16_t ch = read_be16(d + pay);
      uint16_t bits = read_be16(d + pay + 6);
      uint32_t sr = parse_ieee80_sr(d + pay + 8);
      if (ch == 0 || ch > 255 || sr == 0 ||
          (bits != 8 && bits != 16 && bits != 24 && bits != 32))
        return PS_NO;

      uint8_t fl = WVF_BIG_ENDIAN;
      if (is_aiff) {
        if (bits == 8)
          fl |= WVF_SIGNED_8BIT;
      } else {
        if (csz < 22)
          return PS_NO;
        const uint8_t *ct = d + pay + 18;
        if (memcmp(ct, "NONE", 4) == 0 || memcmp(ct, "none", 4) == 0 ||
            memcmp(ct, "TWOS", 4) == 0 || memcmp(ct, "twos", 4) == 0) {
          if (bits == 8)
            fl |= WVF_SIGNED_8BIT;
        } else if (memcmp(ct, "sowt", 4) == 0 || memcmp(ct, "SOWT", 4) == 0) {
          fl &= (uint8_t)~WVF_BIG_ENDIAN;
          if (bits == 8)
            fl |= WVF_SIGNED_8BIT;
        } else if (memcmp(ct, "FL32", 4) == 0 || memcmp(ct, "fl32", 4) == 0) {
          if (bits != 32)
            return PS_NO;
          fl |= WVF_FLOAT;
        } else if (memcmp(ct, "raw ", 4) == 0 || memcmp(ct, "RAW ", 4) == 0) {
          if (bits != 8)
            return PS_NO;
        } else {
          return PS_NO;
        }
      }

      comm_seen = true;
      channels = ch;
      sample_rate = sr;
      bps = (uint8_t)(bits / 8U);
      flags = fl;
    }

    off = (size_t)next_off;
  }

  return (off + 8 <= WVPK_MAX_HDR_SCAN) ? PS_NEED_MORE : PS_NO;
}

bool encode_wavpack_chunk(const uint8_t *pcm, size_t pcm_bytes,
                          const AudioSpec &spec, const WavpackOpts &opts,
                          std::vector<uint8_t> &wv_out,
                          std::vector<int32_t> &sample_tmp) {
  wv_out.clear();
  uint32_t frame_bytes = (uint32_t)spec.channels * spec.bps;
  if (frame_bytes == 0 || (pcm_bytes % frame_bytes) != 0)
    return false;
  uint32_t num_frames = (uint32_t)(pcm_bytes / frame_bytes);
  if (num_frames == 0)
    return false;

  WvOutSink sink;
  sink.buf = &wv_out;
  sink.failed = false;

  WpcGuard guard;
  guard.wpc = WavpackOpenFileOutput(wv_block_out, &sink, NULL);
  if (!guard.wpc)
    return false;

  WavpackConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.bytes_per_sample = spec.bps;
  cfg.bits_per_sample = (int)spec.bps * 8;
  cfg.channel_mask = (int32_t)spec.channel_mask;
  cfg.num_channels = spec.channels;
  cfg.sample_rate = (int32_t)spec.sample_rate;

  if ((spec.flags & WVF_FLOAT) != 0) {
    cfg.float_norm_exp = 127;
  } else {
    if (spec.bps >= 3)
      cfg.flags |= CONFIG_OPTIMIZE_32BIT;
  }
  if (spec.channels == 2)
    cfg.flags |= CONFIG_OPTIMIZE_MONO;

  if (opts.level == 0)
    cfg.flags |= CONFIG_FAST_FLAG;
  else if (opts.level == 2)
    cfg.flags |= CONFIG_HIGH_FLAG;
  else if (opts.level >= 3)
    cfg.flags |= CONFIG_HIGH_FLAG | CONFIG_VERY_HIGH_FLAG;

  if (opts.xmode > 0) {
    cfg.flags |= CONFIG_EXTRA_MODE;
    cfg.xmode = opts.xmode;
  }

  if (!WavpackSetConfiguration64(guard.wpc, &cfg, (int64_t)num_frames, NULL))
    return false;
  if (!WavpackPackInit(guard.wpc))
    return false;

  const uint32_t step_frames = 32768U;
  sample_tmp.resize((size_t)step_frames * spec.channels);

  size_t off = 0;
  uint32_t left = num_frames;
  while (left > 0) {
    uint32_t take = std::min(left, step_frames);
    size_t byte_take = (size_t)take * frame_bytes;
    load_pcm_samples(&sample_tmp[0], pcm + off, spec.flags, spec.bps,
                     (size_t)take * spec.channels);
    if (!WavpackPackSamples(guard.wpc, &sample_tmp[0], take) || sink.failed)
      return false;
    off += byte_take;
    left -= take;
  }

  if (!WavpackFlushSamples(guard.wpc) || sink.failed)
    return false;

  return !wv_out.empty();
}

int cls_wvpk_compress(CLS_CALLBACK *callback, void *instance) {
  try {
    char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
    int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;

    WavpackOpts opts;
    if (!parse_wavpack_opts(param_str, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    ClsIo io(callback, instance);
    uint8_t hdr[5] = {WVPK_MAGIC_0, WVPK_MAGIC_1, WVPK_MAGIC_2, WVPK_MAGIC_3,
                      WVPK_FMT_VER};
    io.write_bytes(hdr, sizeof(hdr));

    std::vector<uint8_t> pcm_buf;
    std::vector<uint8_t> wv_out;
    std::vector<int32_t> sample_tmp;

    /* Explicit raw PCM mode: bypass container search completely */
    if (opts.has_raw) {
      AudioSpec spec;
      memset(&spec, 0, sizeof(spec));
      spec.sample_rate = opts.raw_sr;
      spec.bps = opts.raw_bps;
      spec.channels = opts.raw_ch;
      spec.flags = opts.raw_flags;
      spec.channel_mask =
          (opts.raw_ch <= 2)
              ? (uint32_t)(5U - opts.raw_ch)
              : (opts.raw_ch <= 18 ? ((1U << opts.raw_ch) - 1U) : 0x3ffffU);

      uint32_t frame_bytes = (uint32_t)spec.channels * spec.bps;
      uint32_t chunk_cap =
          (WVPK_CHUNK_BYTES / frame_bytes) * frame_bytes;
      if (chunk_cap < frame_bytes)
        chunk_cap = frame_bytes;
      pcm_buf.resize(chunk_cap);

      for (;;) {
        size_t got = io.read_exact(&pcm_buf[0], chunk_cap);
        if (got == 0)
          break;
        size_t aligned = (got / frame_bytes) * frame_bytes;
        if (aligned > 0) {
          bool ok = encode_wavpack_chunk(&pcm_buf[0], aligned, spec, opts,
                                         wv_out, sample_tmp);
          if (ok && 15U + wv_out.size() < aligned) {
            io.write_u8(REC_AUDIO);
            io.write_u8(spec.flags);
            io.write_u8(spec.bps);
            io.write_u16(spec.channels);
            io.write_u32((uint32_t)aligned);
            io.write_u32((uint32_t)wv_out.size());
            io.write_bytes(&wv_out[0], wv_out.size());
          } else {
            io.write_u8(REC_LITERAL);
            io.write_u32((uint32_t)aligned);
            io.write_bytes(&pcm_buf[0], aligned);
          }
        }
        if (got > aligned) {
          uint32_t tail = (uint32_t)(got - aligned);
          io.write_u8(REC_LITERAL);
          io.write_u32(tail);
          io.write_bytes(&pcm_buf[aligned], tail);
        }
        if (got < chunk_cap)
          break;
      }

      io.write_u8(REC_EOF);
      io.flush();
      return CLS_OK;
    }

    std::vector<uint8_t> buf(opts.blk_size);
    size_t buf_pos = 0;
    size_t used = 0;
    bool eof = false;

    std::vector<uint8_t> lit;
    lit.reserve(65536);

    auto flush_lit = [&]() {
      if (!lit.empty()) {
        io.write_u8(REC_LITERAL);
        io.write_u32((uint32_t)lit.size());
        io.write_bytes(&lit[0], lit.size());
        lit.clear();
      }
    };

    auto pull_from_stream = [&](uint8_t *dst, size_t need) -> size_t {
      size_t got = 0;
      if (buf_pos < used) {
        size_t avail = used - buf_pos;
        size_t take = std::min(avail, need);
        memcpy(dst, &buf[buf_pos], take);
        buf_pos += take;
        got += take;
      }
      if (got < need && !eof) {
        size_t extra = io.read_exact(dst + got, need - got);
        got += extra;
        if (got < need)
          eof = true;
      }
      return got;
    };

    for (;;) {
      if (buf_pos > 0) {
        size_t rem = used - buf_pos;
        if (rem > 0)
          memmove(&buf[0], &buf[buf_pos], rem);
        used = rem;
        buf_pos = 0;
      }
      if (!eof && used < opts.blk_size) {
        size_t got = io.read_exact(&buf[0] + used, opts.blk_size - used);
        used += got;
        if (used < opts.blk_size)
          eof = true;
      }
      if (used == 0 && eof)
        break;

      size_t guard = std::min<size_t>(opts.blk_size / 2U, WVPK_MAX_HDR_SCAN);
      size_t safe_end = eof ? used : (used > guard ? used - guard : 0);

      while (buf_pos < safe_end) {
        uint8_t b = buf[buf_pos];
        if (b != 'R' && b != 'B' && b != 'F') {
          lit.push_back(b);
          if (lit.size() >= opts.blk_size)
            flush_lit();
          ++buf_pos;
          continue;
        }

        size_t avail = used - buf_pos;
        AudioSpec spec;
        ParseStatus ps = PS_NO;

        if (opts.allow_wav && (b == 'R' || b == 'B'))
          ps = try_parse_wav(&buf[buf_pos], avail, opts.min_bytes, spec);
        if (ps == PS_NO && opts.allow_aiff && b == 'F')
          ps = try_parse_aiff(&buf[buf_pos], avail, opts.min_bytes, spec);

        if (ps == PS_NEED_MORE) {
          if (!eof && buf_pos > 0)
            break;
          /* Single container header exceeds window or hit EOF */
          lit.push_back(b);
          if (lit.size() >= opts.blk_size)
            flush_lit();
          ++buf_pos;
          continue;
        }

        if (ps == PS_NO) {
          lit.push_back(b);
          if (lit.size() >= opts.blk_size)
            flush_lit();
          ++buf_pos;
          continue;
        }

        /* Emit exact container header + metadata chunks before audio payload */
        if (lit.size() + spec.header_len >= opts.blk_size)
          flush_lit();
        lit.insert(lit.end(), &buf[buf_pos], &buf[buf_pos + spec.header_len]);
        flush_lit();
        buf_pos += spec.header_len;

        uint32_t frame_bytes = (uint32_t)spec.channels * spec.bps;
        uint64_t pcm_rem = (spec.data_bytes / frame_bytes) * frame_bytes;
        uint32_t chunk_cap =
            (std::min<uint32_t>(WVPK_CHUNK_BYTES, opts.blk_size) / frame_bytes) *
            frame_bytes;
        if (chunk_cap < frame_bytes)
          chunk_cap = frame_bytes;
        pcm_buf.resize(chunk_cap);

        while (pcm_rem > 0) {
          size_t want = (size_t)std::min<uint64_t>(pcm_rem, chunk_cap);
          size_t got = pull_from_stream(&pcm_buf[0], want);
          if (got == 0)
            break;

          size_t aligned = (got / frame_bytes) * frame_bytes;
          if (aligned > 0) {
            bool ok = encode_wavpack_chunk(&pcm_buf[0], aligned, spec, opts,
                                           wv_out, sample_tmp);
            if (ok && 15U + wv_out.size() < aligned) {
              io.write_u8(REC_AUDIO);
              io.write_u8(spec.flags);
              io.write_u8(spec.bps);
              io.write_u16(spec.channels);
              io.write_u32((uint32_t)aligned);
              io.write_u32((uint32_t)wv_out.size());
              io.write_bytes(&wv_out[0], wv_out.size());
            } else {
              io.write_u8(REC_LITERAL);
              io.write_u32((uint32_t)aligned);
              io.write_bytes(&pcm_buf[0], aligned);
            }
          }
          if (got > aligned) {
            lit.insert(lit.end(), &pcm_buf[aligned], &pcm_buf[got]);
            flush_lit();
          }
          pcm_rem -= aligned;
          if (got < want)
            break;
        }

        if (buf_pos >= safe_end)
          break;
      }

      if (eof && buf_pos >= used)
        break;
      if (lit.size() >= opts.blk_size)
        flush_lit();
    }

    flush_lit();
    io.write_u8(REC_EOF);
    io.flush();
    return CLS_OK;
  } catch (const WvIoAbort &ab) {
    return ab.code;
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}

int cls_wvpk_decompress(CLS_CALLBACK *callback, void *instance) {
  try {
    ClsIo io(callback, instance);

    uint8_t hdr[5];
    io.read_required(hdr, sizeof(hdr));
    if (hdr[0] != WVPK_MAGIC_0 || hdr[1] != WVPK_MAGIC_1 ||
        hdr[2] != WVPK_MAGIC_2 || hdr[3] != WVPK_MAGIC_3 ||
        hdr[4] != WVPK_FMT_VER) {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    std::vector<uint8_t> raw;
    std::vector<uint8_t> wv_buf;
    std::vector<int32_t> sample_buf;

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
        if (len > WVPK_MAX_BLK)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (len > 0) {
          raw.resize(len);
          io.read_required(&raw[0], len);
          io.write_bytes(&raw[0], len);
        }
      } else if (rec == REC_AUDIO) {
        uint8_t flags = io.read_u8_req();
        uint8_t bps = io.read_u8_req();
        uint16_t channels = io.read_u16_req();
        uint32_t raw_pcm_bytes = io.read_u32_req();
        uint32_t wv_bytes = io.read_u32_req();

        if ((flags & ~WVF_VALID_MASK) != 0 || bps < 1 || bps > 4 ||
            channels == 0 || channels > 255 || raw_pcm_bytes == 0 ||
            raw_pcm_bytes > WVPK_MAX_AUDIO || wv_bytes < 32U ||
            wv_bytes > WVPK_MAX_AUDIO + 1048576U) {
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
        uint32_t frame_bytes = (uint32_t)channels * bps;
        if ((raw_pcm_bytes % frame_bytes) != 0)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        uint32_t expected_frames = raw_pcm_bytes / frame_bytes;

        wv_buf.resize(wv_bytes);
        io.read_required(&wv_buf[0], wv_bytes);

        WvMemReaderCtx mctx;
        mctx.data = &wv_buf[0];
        mctx.len = (int64_t)wv_bytes;
        mctx.pos = 0;
        mctx.pushed_back = EOF;

        char err_msg[80] = "";
        WpcGuard guard;
        guard.wpc = WavpackOpenFileInputEx64(&g_mem_reader, &mctx, NULL,
                                             err_msg, OPEN_ALT_TYPES, 0);
        if (!guard.wpc ||
            WavpackGetNumChannels(guard.wpc) != (int)channels ||
            WavpackGetBytesPerSample(guard.wpc) != (int)bps ||
            WavpackGetNumSamples64(guard.wpc) != (int64_t)expected_frames) {
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        }

        const uint32_t step_frames = 32768U;
        sample_buf.resize((size_t)step_frames * channels);
        raw.resize((size_t)step_frames * frame_bytes);

        uint32_t rem = expected_frames;
        while (rem > 0) {
          uint32_t want = std::min(rem, step_frames);
          uint32_t got =
              WavpackUnpackSamples(guard.wpc, &sample_buf[0], want);
          if (got != want)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
          store_pcm_samples(&raw[0], &sample_buf[0], flags, bps,
                            (size_t)got * channels);
          io.write_bytes(&raw[0], (size_t)got * frame_bytes);
          rem -= got;
        }

        if (WavpackGetNumErrors(guard.wpc) != 0)
          return CLS_ERROR_BAD_COMPRESSED_DATA;
      } else {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
    }
  } catch (const WvIoAbort &ab) {
    return ab.code;
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
}

static int do_probe(CLS_CALLBACK callback, void *instance) {
  uint8_t buf[16];
  int got = 0;
  while (got < (int)sizeof(buf)) {
    int n = callback(instance, CLS_PARTIAL_READ, buf + got, (int)sizeof(buf) - got);
    if (n == CLS_ERROR_NOT_IMPLEMENTED && got == 0) {
      n = callback(instance, CLS_FULL_READ, buf, (int)sizeof(buf));
      if (n < 0)
        return n;
      got = n;
      break;
    }
    if (n < 0)
      return n;
    if (n == 0)
      break;
    got += n;
  }
  if (got >= 12) {
    if ((memcmp(buf, "RIFF", 4) == 0 || memcmp(buf, "RF64", 4) == 0 ||
         memcmp(buf, "BW64", 4) == 0 || memcmp(buf, "RIFX", 4) == 0) &&
        memcmp(buf + 8, "WAVE", 4) == 0) {
      return 95;
    }
    if (memcmp(buf, "FORM", 4) == 0 &&
        (memcmp(buf + 8, "AIFF", 4) == 0 || memcmp(buf + 8, "AIFC", 4) == 0)) {
      return 95;
    }
  }
  return 0;
}

} /* namespace */

extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback,
                                          void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT: {
    callback(instance, CLS_ID, (void *)"cls.wavpack.10", 0);
    callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"Lossless WAV/AIFF/PCM audio compressor (WavPack)", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mwavpack[:fast|default|high|veryhigh][:wav|nowav][:aiff|noaiff][:b=size][:min=size][:x=N]", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    int sm_rc = callback(instance, CLS_STREAM_MODE, NULL,
                         CLS_MODE_STREAMING | CLS_MODE_DETERMINISTIC);
    if (sm_rc < 0 && sm_rc != CLS_ERROR_NOT_IMPLEMENTED)
      return sm_rc;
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
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;

    WavpackOpts opts;
    if (!parse_wavpack_opts(param_str, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    uint64_t mem = (uint64_t)opts.blk_size + (12ULL << 20);
    if (mem > (uint64_t)INT_MAX)
      mem = (uint64_t)INT_MAX;
    callback(instance, CLS_MEMORY, NULL, (int)mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)(16ULL << 20));
    return CLS_OK;
  }

  case CLS_COMPRESS:
    return cls_wvpk_compress(callback, instance);

  case CLS_DECOMPRESS:
    return cls_wvpk_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

