/*
 * cls-lzham.cpp - Native 64-bit CLS v0.10 streaming LZHAM plugin for FreeArc-c.
 *
 * Wraps Rich Geldreich's LZHAM codec (lzham_codec_devel v1.1, Public Domain /
 * MIT) directly via its internal static C++ entrypoints, avoiding symbol exports
 * beyond ClsMain. Stores compression parameters (dictionary log2 and table
 * update settings) in a 12-byte self-describing LZH1 header so decompression
 * always succeeds without repeating encoder options.
 */

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#ifdef _WIN32
#ifndef WIN32
#define WIN32 1
#endif
#endif

#include "cls.h"
#include "lzham.h"
#include "lzham_comp.h"
#include "lzham_decomp.h"

#ifdef _WIN32
#define CLS_EXPORT extern "C" __declspec(dllexport)
#else
#define CLS_EXPORT extern "C" __attribute__((visibility("default")))
#endif

#define LZH1_MAGIC_0 'L'
#define LZH1_MAGIC_1 'Z'
#define LZH1_MAGIC_2 'H'
#define LZH1_MAGIC_3 '1'
#define LZH1_VERSION 1u
#define LZH1_HDR_LEN 12u

#define LZH1_FLAG_ADLER32 0x01u

#define LZH_IO_BUF (256u * 1024u)

namespace {

struct LzhamOpts {
  int level;                 /* 0..4 (default 4: UBER) */
  uint32_t dict_log2;        /* 15..29 (default 24: 16 MiB) */
  uint32_t update_rate;      /* 0 (default 8) or 1..20 */
  int helper_threads;        /* -1 (auto) or 0..64 (default 0) */
  int extreme;               /* 0/1 */
  uint32_t max_arrivals;     /* 0 or 2..8 */
  uint32_t fast_bytes;       /* 0 or 8..258 */
  int deterministic;         /* 0/1 */
  int tradeoff;              /* 0/1 */
  int low_mem;               /* 0/1 */
  int verify_adler;          /* 0/1 (default 1) */
};

static void init_default_opts(LzhamOpts *o) {
  o->level = LZHAM_COMP_LEVEL_UBER;
  o->dict_log2 = 24u; /* 16 MiB: balanced RAM for both single & 4x4 parallel */
  o->update_rate = 0u;
  o->helper_threads = 0;
  o->extreme = 0;
  o->max_arrivals = 0u;
  o->fast_bytes = 0u;
  o->deterministic = 0;
  o->tradeoff = 0;
  o->low_mem = 0;
  o->verify_adler = 1;
}

static bool ascii_ieq(const char *a, const char *b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
      return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static bool parse_u64_strict(const char *s, uint64_t *out) {
  if (!s || !isdigit((unsigned char)*s))
    return false;
  uint64_t v = 0;
  while (*s) {
    if (!isdigit((unsigned char)*s))
      return false;
    uint64_t d = (uint64_t)(*s - '0');
    if (v > (UINT64_MAX - d) / 10ULL)
      return false;
    v = v * 10ULL + d;
    s++;
  }
  *out = v;
  return true;
}

static bool parse_dict_value(const char *val, uint32_t *log2_out) {
  if (!val || !isdigit((unsigned char)*val))
    return false;
  const char *p = val;
  uint64_t num = 0;
  while (isdigit((unsigned char)*p)) {
    uint64_t d = (uint64_t)(*p - '0');
    if (num > (UINT64_MAX - d) / 10ULL)
      return false;
    num = num * 10ULL + d;
    p++;
  }
  if (*p == '\0') {
    if (num >= (uint64_t)LZHAM_MIN_DICT_SIZE_LOG2 &&
        num <= (uint64_t)LZHAM_MAX_DICT_SIZE_LOG2_X64) {
      *log2_out = (uint32_t)num;
      return true;
    }
    return false;
  }

  uint64_t mult = 0;
  char unit = (char)tolower((unsigned char)*p);
  if (unit == 'k')
    mult = 1024ULL;
  else if (unit == 'm')
    mult = 1024ULL * 1024ULL;
  else if (unit == 'b')
    mult = 1ULL;
  else
    return false;
  p++;
  if (unit != 'b' && tolower((unsigned char)*p) == 'b')
    p++;
  if (*p != '\0')
    return false;

  if (num > UINT64_MAX / mult)
    return false;
  uint64_t bytes = num * mult;
  uint64_t min_bytes = 1ULL << LZHAM_MIN_DICT_SIZE_LOG2;
  uint64_t max_bytes = 1ULL << LZHAM_MAX_DICT_SIZE_LOG2_X64;
  if (bytes < min_bytes || bytes > max_bytes)
    return false;

  uint32_t l2 = LZHAM_MIN_DICT_SIZE_LOG2;
  while ((1ULL << l2) < bytes && l2 < LZHAM_MAX_DICT_SIZE_LOG2_X64)
    l2++;
  *log2_out = l2;
  return true;
}

static bool parse_level_value(const char *val, int *level_out) {
  if (!val || !*val)
    return false;
  if (ascii_ieq(val, "fastest")) {
    *level_out = LZHAM_COMP_LEVEL_FASTEST;
    return true;
  }
  if (ascii_ieq(val, "faster")) {
    *level_out = LZHAM_COMP_LEVEL_FASTER;
    return true;
  }
  if (ascii_ieq(val, "default")) {
    *level_out = LZHAM_COMP_LEVEL_DEFAULT;
    return true;
  }
  if (ascii_ieq(val, "better")) {
    *level_out = LZHAM_COMP_LEVEL_BETTER;
    return true;
  }
  if (ascii_ieq(val, "uber")) {
    *level_out = LZHAM_COMP_LEVEL_UBER;
    return true;
  }
  uint64_t n = 0;
  if (parse_u64_strict(val, &n) && n <= (uint64_t)LZHAM_COMP_LEVEL_UBER) {
    *level_out = (int)n;
    return true;
  }
  return false;
}

static bool parse_token(const char *raw, LzhamOpts *o) {
  if (*raw == '-')
    raw++;
  if (*raw == '\0')
    return true;

  if (ascii_ieq(raw, "fastest") || ascii_ieq(raw, "faster") ||
      ascii_ieq(raw, "default") || ascii_ieq(raw, "better") ||
      ascii_ieq(raw, "uber"))
    return parse_level_value(raw, &o->level);

  uint64_t bare = 0;
  if (parse_u64_strict(raw, &bare)) {
    if (bare <= (uint64_t)LZHAM_COMP_LEVEL_UBER) {
      o->level = (int)bare;
      return true;
    }
    return false;
  }

  if (ascii_ieq(raw, "x")) {
    o->extreme = 1;
    o->max_arrivals = 0u;
    return true;
  }
  if (ascii_ieq(raw, "det") || ascii_ieq(raw, "deterministic")) {
    o->deterministic = 1;
    return true;
  }
  if (ascii_ieq(raw, "nodet")) {
    o->deterministic = 0;
    return true;
  }
  if (ascii_ieq(raw, "tradeoff")) {
    o->tradeoff = 1;
    return true;
  }
  if (ascii_ieq(raw, "notradeoff")) {
    o->tradeoff = 0;
    return true;
  }
  if (ascii_ieq(raw, "lowmem")) {
    o->low_mem = 1;
    return true;
  }
  if (ascii_ieq(raw, "nolowmem")) {
    o->low_mem = 0;
    return true;
  }
  if (ascii_ieq(raw, "nocheck") || ascii_ieq(raw, "c")) {
    o->verify_adler = 0;
    return true;
  }
  if (ascii_ieq(raw, "check")) {
    o->verify_adler = 1;
    return true;
  }

  /* Split key=val or compact prefix+val forms (d26, l4, u8, t0, fb128, x4) */
  const char *eq = strchr(raw, '=');
  if (eq) {
    size_t klen = (size_t)(eq - raw);
    const char *val = eq + 1;
    if (klen == 0 || *val == '\0')
      return false;

    char key[32];
    if (klen >= sizeof(key))
      return false;
    for (size_t i = 0; i < klen; i++)
      key[i] = (char)tolower((unsigned char)raw[i]);
    key[klen] = '\0';

    if (strcmp(key, "l") == 0 || strcmp(key, "m") == 0 || strcmp(key, "level") == 0)
      return parse_level_value(val, &o->level);
    if (strcmp(key, "d") == 0 || strcmp(key, "dict") == 0)
      return parse_dict_value(val, &o->dict_log2);
    if (strcmp(key, "u") == 0 || strcmp(key, "rate") == 0) {
      uint64_t u = 0;
      if (!parse_u64_strict(val, &u) || u > 20ULL)
        return false;
      o->update_rate = (uint32_t)u;
      return true;
    }
    if (strcmp(key, "t") == 0 || strcmp(key, "threads") == 0) {
      if (ascii_ieq(val, "auto") || strcmp(val, "-1") == 0) {
        o->helper_threads = -1;
        return true;
      }
      uint64_t t = 0;
      if (!parse_u64_strict(val, &t) || t > (uint64_t)LZHAM_MAX_HELPER_THREADS)
        return false;
      o->helper_threads = (int)t;
      return true;
    }
    if (strcmp(key, "x") == 0) {
      uint64_t x = 0;
      if (!parse_u64_strict(val, &x) ||
          x < LZHAM_EXTREME_PARSING_MAX_BEST_ARRIVALS_MIN ||
          x > LZHAM_EXTREME_PARSING_MAX_BEST_ARRIVALS_MAX)
        return false;
      o->extreme = 1;
      o->max_arrivals = (uint32_t)x;
      return true;
    }
    if (strcmp(key, "fb") == 0) {
      uint64_t fb = 0;
      if (!parse_u64_strict(val, &fb) || fb < LZHAM_MIN_FAST_BYTES ||
          fb > LZHAM_MAX_FAST_BYTES)
        return false;
      o->fast_bytes = (uint32_t)fb;
      return true;
    }
    return false;
  }

  char pfx = (char)tolower((unsigned char)raw[0]);
  const char *rest = raw + 1;
  if ((pfx == 'l' || pfx == 'm') && *rest != '\0')
    return parse_level_value(rest, &o->level);
  if (pfx == 'd' && *rest != '\0')
    return parse_dict_value(rest, &o->dict_log2);
  if (pfx == 'u' && *rest != '\0') {
    uint64_t u = 0;
    if (!parse_u64_strict(rest, &u) || u > 20ULL)
      return false;
    o->update_rate = (uint32_t)u;
    return true;
  }
  if (pfx == 't' && *rest != '\0') {
    if (ascii_ieq(rest, "auto")) {
      o->helper_threads = -1;
      return true;
    }
    uint64_t t = 0;
    if (!parse_u64_strict(rest, &t) || t > (uint64_t)LZHAM_MAX_HELPER_THREADS)
      return false;
    o->helper_threads = (int)t;
    return true;
  }
  if (pfx == 'x' && *rest != '\0') {
    uint64_t x = 0;
    if (!parse_u64_strict(rest, &x) ||
        x < LZHAM_EXTREME_PARSING_MAX_BEST_ARRIVALS_MIN ||
        x > LZHAM_EXTREME_PARSING_MAX_BEST_ARRIVALS_MAX)
      return false;
    o->extreme = 1;
    o->max_arrivals = (uint32_t)x;
    return true;
  }
  if (tolower((unsigned char)raw[0]) == 'f' &&
      tolower((unsigned char)raw[1]) == 'b' && raw[2] != '\0') {
    uint64_t fb = 0;
    if (!parse_u64_strict(raw + 2, &fb) || fb < LZHAM_MIN_FAST_BYTES ||
        fb > LZHAM_MAX_FAST_BYTES)
      return false;
    o->fast_bytes = (uint32_t)fb;
    return true;
  }
  return false;
}

static int parse_opts(const char *params, LzhamOpts *o) {
  init_default_opts(o);
  if (!params || !*params)
    return CLS_OK;

  char buf[CLS_MAX_PARAMSTR_SIZE + 1];
  size_t len = strlen(params);
  if (len > CLS_MAX_PARAMSTR_SIZE)
    return CLS_ERROR_INVALID_COMPRESSOR;
  memcpy(buf, params, len + 1);

  size_t i = 0;
  while (i < len) {
    while (i < len && (buf[i] == ':' || buf[i] == ',' ||
                       buf[i] == ' ' || buf[i] == '\t'))
      i++;
    if (i >= len)
      break;
    size_t start = i;
    while (i < len && buf[i] != ':' && buf[i] != ',' &&
           buf[i] != ' ' && buf[i] != '\t')
      i++;
    buf[i] = '\0';
    if (!parse_token(buf + start, o))
      return CLS_ERROR_INVALID_COMPRESSOR;
    i++;
  }
  return CLS_OK;
}

static int load_params(CLS_CALLBACK callback, void *instance, LzhamOpts *o) {
  char param_str[CLS_MAX_PARAMSTR_SIZE + 1];
  memset(param_str, 0, sizeof(param_str));
  int rc = callback(instance, CLS_GET_PARAMSTR, param_str, CLS_MAX_PARAMSTR_SIZE);
  if (rc == CLS_ERROR_NOT_IMPLEMENTED) {
    init_default_opts(o);
    return CLS_OK;
  }
  if (rc < 0)
    return rc;
  param_str[CLS_MAX_PARAMSTR_SIZE] = '\0';
  return parse_opts(param_str, o);
}

static void write_le16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static uint16_t read_le16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static int write_exact(CLS_CALLBACK callback, void *instance,
                       const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    int w = callback(instance, CLS_FULL_WRITE, (void *)(buf + off), (int)chunk);
    if (w != (int)chunk)
      return (w < 0) ? w : CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int read_exact(CLS_CALLBACK callback, void *instance,
                      uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    int n = callback(instance, CLS_PARTIAL_READ, buf + off, (int)(len - off));
    if (n < 0)
      return n;
    if (n == 0)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    off += (size_t)n;
  }
  return CLS_OK;
}

static int cls_compress(CLS_CALLBACK callback, void *instance, const LzhamOpts *o) {
  lzham_compress_params cp;
  memset(&cp, 0, sizeof(cp));
  cp.m_struct_size = (lzham_uint32)sizeof(cp);
  cp.m_dict_size_log2 = o->dict_log2;
  cp.m_level = (lzham_compress_level)o->level;
  cp.m_table_update_rate = o->update_rate;
  cp.m_max_helper_threads = o->helper_threads;
  cp.m_extreme_parsing_max_best_arrivals = o->max_arrivals;
  cp.m_fast_bytes = o->fast_bytes;
  if (o->extreme)
    cp.m_compress_flags |= LZHAM_COMP_FLAG_EXTREME_PARSING;
  if (o->deterministic)
    cp.m_compress_flags |= LZHAM_COMP_FLAG_DETERMINISTIC_PARSING;
  if (o->tradeoff)
    cp.m_compress_flags |= LZHAM_COMP_FLAG_TRADEOFF_DECOMPRESSION_RATE_FOR_COMP_RATIO;
  if (o->low_mem)
    cp.m_compress_flags |= LZHAM_COMP_FLAG_USE_LOW_MEMORY_MATCH_FINDER;

  lzham_compress_state_ptr comp = lzham::lzham_lib_compress_init(&cp);
  if (!comp)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  struct CompGuard {
    lzham_compress_state_ptr p;
    ~CompGuard() { if (p) lzham::lzham_lib_compress_deinit(p); }
  } comp_guard{comp};

  uint8_t hdr[LZH1_HDR_LEN];
  hdr[0] = LZH1_MAGIC_0;
  hdr[1] = LZH1_MAGIC_1;
  hdr[2] = LZH1_MAGIC_2;
  hdr[3] = LZH1_MAGIC_3;
  hdr[4] = (uint8_t)LZH1_VERSION;
  hdr[5] = (uint8_t)o->dict_log2;
  hdr[6] = (uint8_t)o->update_rate;
  hdr[7] = (uint8_t)(o->verify_adler ? LZH1_FLAG_ADLER32 : 0u);
  write_le16(hdr + 8, 0u);
  write_le16(hdr + 10, 0u);

  int rc = write_exact(callback, instance, hdr, sizeof(hdr));
  if (rc != CLS_OK)
    return rc;

  std::vector<uint8_t> in_buf(LZH_IO_BUF);
  std::vector<uint8_t> out_buf(LZH_IO_BUF);
  size_t in_off = 0, in_len = 0;
  bool in_eof = false;

  for (;;) {
    if (in_off == in_len && !in_eof) {
      int r = callback(instance, CLS_PARTIAL_READ, in_buf.data(), (int)in_buf.size());
      if (r < 0) {
        rc = r;
        break;
      }
      if (r == 0) {
        in_eof = true;
      } else {
        in_off = 0;
        in_len = (size_t)r;
      }
    }

    size_t in_rem = in_len - in_off;
    size_t out_cap = out_buf.size();
    lzham_compress_status_t st = lzham::lzham_lib_compress(
        comp, in_buf.data() + in_off, &in_rem,
        out_buf.data(), &out_cap, in_eof ? 1u : 0u);
    in_off += in_rem;

    if (st >= LZHAM_COMP_STATUS_FIRST_FAILURE_CODE) {
      rc = CLS_ERROR_GENERAL;
      break;
    }

    if (out_cap > 0) {
      rc = write_exact(callback, instance, out_buf.data(), out_cap);
      if (rc != CLS_OK)
        break;
    }

    if (st == LZHAM_COMP_STATUS_SUCCESS)
      break;

    if (in_rem == 0 && out_cap == 0 && in_eof) {
      rc = CLS_ERROR_GENERAL;
      break;
    }
  }

  return rc;
}

static int cls_decompress(CLS_CALLBACK callback, void *instance, const LzhamOpts *o) {
  uint8_t hdr[LZH1_HDR_LEN];
  int rc = read_exact(callback, instance, hdr, sizeof(hdr));
  if (rc != CLS_OK)
    return rc;

  if (hdr[0] != LZH1_MAGIC_0 || hdr[1] != LZH1_MAGIC_1 ||
      hdr[2] != LZH1_MAGIC_2 || hdr[3] != LZH1_MAGIC_3 ||
      hdr[4] != LZH1_VERSION)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint32_t dict_log2 = hdr[5];
  uint32_t update_rate = hdr[6];
  uint8_t flags = hdr[7];
  if (dict_log2 < LZHAM_MIN_DICT_SIZE_LOG2 ||
      dict_log2 > LZHAM_MAX_DICT_SIZE_LOG2_X64 ||
      update_rate > 20u || (flags & (uint8_t)~LZH1_FLAG_ADLER32) != 0u)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  lzham_decompress_params dp;
  memset(&dp, 0, sizeof(dp));
  dp.m_struct_size = (lzham_uint32)sizeof(dp);
  dp.m_dict_size_log2 = dict_log2;
  dp.m_table_update_rate = update_rate;
  dp.m_table_max_update_interval = read_le16(hdr + 8);
  dp.m_table_update_interval_slow_rate = read_le16(hdr + 10);
  if ((flags & LZH1_FLAG_ADLER32) != 0u && o->verify_adler)
    dp.m_decompress_flags |= LZHAM_DECOMP_FLAG_COMPUTE_ADLER32;

  lzham_decompress_state_ptr dec = lzham::lzham_lib_decompress_init(&dp);
  if (!dec)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  struct DecGuard {
    lzham_decompress_state_ptr p;
    ~DecGuard() { if (p) lzham::lzham_lib_decompress_deinit(p); }
  } dec_guard{dec};

  std::vector<uint8_t> in_buf(LZH_IO_BUF);
  std::vector<uint8_t> out_buf(LZH_IO_BUF);
  static const uint8_t kEofZeroPad[8] = {0};
  size_t in_off = 0, in_len = 0, total_in_read = 0;
  size_t pad_off = 0;
  bool in_eof = false;
  bool eof_pad_sent = false;
  uint64_t eof_pad_out = 0;
  const uint64_t kMaxEofPadOut = 2u * LZH_IO_BUF;

  for (;;) {
    if (!eof_pad_sent && in_off == in_len && !in_eof) {
      int r = callback(instance, CLS_PARTIAL_READ, in_buf.data(), (int)in_buf.size());
      if (r < 0) {
        rc = r;
        break;
      }
      if (r == 0) {
        in_eof = true;
      } else {
        in_off = 0;
        in_len = (size_t)r;
        total_in_read += (size_t)r;
      }
    }

    if (!eof_pad_sent && in_eof && in_off == in_len && total_in_read == 0) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      break;
    }

    const uint8_t *cur_in = eof_pad_sent ? (kEofZeroPad + pad_off)
                                         : (in_buf.data() + in_off);
    size_t in_rem = eof_pad_sent ? (sizeof(kEofZeroPad) - pad_off)
                                 : (in_len - in_off);
    size_t out_cap = out_buf.size();
    /* Keep no_more_input_bytes_flag=0 so truncated streams stop with
     * NEEDS_MORE_INPUT instead of decoding infinite virtual zeros. */
    lzham_decompress_status_t st = lzham::lzham_lib_decompress(
        dec, cur_in, &in_rem,
        out_buf.data(), &out_cap, 0u);
    if (eof_pad_sent)
      pad_off += in_rem;
    else
      in_off += in_rem;

    if (st >= LZHAM_DECOMP_STATUS_FIRST_FAILURE_CODE) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      break;
    }

    if (eof_pad_sent) {
      eof_pad_out += out_cap;
      if (eof_pad_out > kMaxEofPadOut && st != LZHAM_DECOMP_STATUS_SUCCESS) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        break;
      }
    }

    if (out_cap > 0) {
      rc = write_exact(callback, instance, out_buf.data(), out_cap);
      if (rc != CLS_OK)
        break;
    }

    if (st == LZHAM_DECOMP_STATUS_SUCCESS) {
      if (eof_pad_sent && pad_off > 0) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        break;
      }
      if (!eof_pad_sent) {
        if (in_off < in_len) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          break;
        }
        if (!in_eof) {
          uint8_t extra_b = 0;
          int extra = callback(instance, CLS_PARTIAL_READ, &extra_b, 1);
          if (extra < 0) {
            rc = extra;
            break;
          }
          if (extra > 0) {
            rc = CLS_ERROR_BAD_COMPRESSED_DATA;
            break;
          }
        }
      }
      break;
    }

    if (st == LZHAM_DECOMP_STATUS_NEEDS_MORE_INPUT) {
      if (!eof_pad_sent && in_eof && in_off == in_len) {
        eof_pad_sent = true;
        continue;
      }
      if (eof_pad_sent && pad_off == sizeof(kEofZeroPad)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        break;
      }
    }

    if (in_rem == 0 && out_cap == 0) {
      if (eof_pad_sent) {
        if (pad_off == sizeof(kEofZeroPad)) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          break;
        }
      } else if (in_off < in_len) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        break;
      }
    }
  }

  return rc;
}

static int clamp_mem_mb(uint64_t bytes) {
  if (bytes > (uint64_t)INT_MAX)
    return INT_MAX;
  return (int)bytes;
}

} /* namespace */

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  try {
    LzhamOpts opts;
    switch (op) {
    case CLS_INIT:
      callback(instance, CLS_ID, (void *)"lzham.1.1", 0);
      callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
      (void)callback(instance, CLS_DESC, (void *)"LZHAM lossless dictionary compressor", 0);
      (void)callback(instance, CLS_HELP, (void *)"Usage: -mlzham[:l=0..4][:d=15..29][:x=2..8][:t=N]  (default d=24)", 0);
      callback(instance, CLS_THREAD_SAFE, NULL, 1);
      return CLS_OK;
    case CLS_DONE:
    case CLS_FLUSH:
      return CLS_OK;
    case CLS_PREPARE_METHOD: {
      int rc = load_params(callback, instance, &opts);
      if (rc != CLS_OK)
        return rc;
      uint64_t dict_bytes = 1ULL << opts.dict_log2;
      uint64_t comp_mem = dict_bytes * 6ULL + 16ULL * 1024ULL * 1024ULL;
      uint64_t dec_mem = dict_bytes + 4ULL * 1024ULL * 1024ULL;
      callback(instance, CLS_MEMORY, NULL, clamp_mem_mb(comp_mem));
      callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, clamp_mem_mb(dec_mem));
      callback(instance, CLS_BLOCK, NULL, clamp_mem_mb(dict_bytes));
      callback(instance, CLS_EXPAND_DATA, NULL, 1);
      return CLS_OK;
    }
    case CLS_COMPRESS: {
      int rc = load_params(callback, instance, &opts);
      if (rc != CLS_OK)
        return rc;
      return cls_compress(callback, instance, &opts);
    }
    case CLS_DECOMPRESS: {
      int rc = load_params(callback, instance, &opts);
      if (rc != CLS_OK)
        return rc;
      return cls_decompress(callback, instance, &opts);
    }
    default:
      return CLS_ERROR_NOT_IMPLEMENTED;
    }
  } catch (const std::bad_alloc &) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}

