/*
 * cls-lzo.c - 64-bit FreeArc CLS v0.10 streaming LZO plugin
 * (Linux x86_64/ARM64 & Windows x64).
 *
 * Built on official Oberhumer LZO 2.10 (GPL-2.0-or-later) supporting all
 * 9 LZO1 / LZO1A / LZO1B / LZO1C / LZO1F / LZO1X / LZO1Y / LZO1Z / LZO2A
 * variants and levels in a hardened, self-describing, thread-safe streaming
 * container (`LZOC` v1, `CLS_THREAD_SAFE = 1`, zero mutable globals).
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "lzo/lzo1.h"
#include "lzo/lzo1a.h"
#include "lzo/lzo1b.h"
#include "lzo/lzo1c.h"
#include "lzo/lzo1f.h"
#include "lzo/lzo1x.h"
#include "lzo/lzo1y.h"
#include "lzo/lzo1z.h"
#include "lzo/lzo2a.h"
#include "lzo/lzoconf.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define LZO_CLS_MAGIC          0x434F5A4CU /* "LZOC" little-endian */
#define LZO_CLS_VERSION        1U
#define LZO_CLS_MIN_BLOCK      (4U * 1024U)
#define LZO_CLS_MAX_BLOCK      (256U * 1024U * 1024U)
#define LZO_CLS_DEFAULT_BLOCK  (32U * 1024U * 1024U)
#define LZO_CLS_INIT_CHUNK     (256U * 1024U)

#define LZO_REC_COMPRESSED     0x01U
#define LZO_REC_RAW            0x02U
#define LZO_REC_EOS            0xFFU

typedef enum {
  LZO_ALGO_LZO1 = 0,
  LZO_ALGO_LZO1A = 1,
  LZO_ALGO_LZO1B = 2,
  LZO_ALGO_LZO1C = 3,
  LZO_ALGO_LZO1F = 4,
  LZO_ALGO_LZO1X = 5,
  LZO_ALGO_LZO1Y = 6,
  LZO_ALGO_LZO1Z = 7,
  LZO_ALGO_LZO2A = 8,
  LZO_ALGO_COUNT = 9
} LzoAlgoId;

typedef int(__LZO_CDECL *LzoCompressFn)(const lzo_bytep src, lzo_uint src_len,
                                        lzo_bytep dst, lzo_uintp dst_len,
                                        lzo_voidp wrkmem);
typedef int(__LZO_CDECL *LzoDecompressFn)(const lzo_bytep src, lzo_uint src_len,
                                          lzo_bytep dst, lzo_uintp dst_len,
                                          lzo_voidp wrkmem);

/*
 * Safe bounds-checked decoders for LZO1 and LZO1A (upstream LZO 2.10 only
 * exposes *_decompress_safe starting from LZO1B). Parameters match upstream
 * src/lzo1.c and src/lzo1a.c defaults (RBITS=5, OBITS=5, MBITS=3, LBITS=8).
 */
static int __LZO_CDECL cls_lzo1_decompress_safe(const lzo_bytep in,
                                                lzo_uint in_len,
                                                lzo_bytep out,
                                                lzo_uintp out_len,
                                                lzo_voidp wrkmem) {
  enum {
    RBITS = 5,
    RSIZE = (1u << RBITS),
    R0MIN = RSIZE,
    R0MAX = R0MIN + 255u,
    R0FAST = (R0MAX & ~7u),
    OBITS = RBITS,
    OMASK = (1u << OBITS) - 1u,
    MSIZE = (1u << (8u - OBITS)),
    MIN_MATCH_LONG = 3u + (MSIZE - 2u),
    THRESHOLD = 2u
  };
  const lzo_bytep ip = in;
  const lzo_bytep const ip_end = in + in_len;
  const lzo_bytep const out_end = out + *out_len;
  lzo_bytep op = out;
  (void)wrkmem;

  if (!out_len || (!in && in_len > 0) || (!out && *out_len > 0))
    return LZO_E_ERROR;

  while (ip < ip_end) {
    lzo_uint t = *ip++;
    if (t < R0MIN) {
      if (t == 0) {
        if (ip >= ip_end)
          return LZO_E_INPUT_OVERRUN;
        t = *ip++;
        if (t >= R0FAST - R0MIN) {
          t -= (R0FAST - R0MIN);
          if (t == 0) {
            t = R0FAST;
          } else {
            if (t > 16u)
              return LZO_E_ERROR;
            lzo_uint tt = 256u;
            do {
              tt <<= 1;
            } while (--t > 0);
            t = tt;
          }
          if ((lzo_uint)(ip_end - ip) < t)
            return LZO_E_INPUT_OVERRUN;
          if ((lzo_uint)(out_end - op) < t)
            return LZO_E_OUTPUT_OVERRUN;
          memcpy(op, ip, t);
          op += t;
          ip += t;
          continue;
        }
        t += R0MIN;
      }
      if ((lzo_uint)(ip_end - ip) < t)
        return LZO_E_INPUT_OVERRUN;
      if ((lzo_uint)(out_end - op) < t)
        return LZO_E_OUTPUT_OVERRUN;
      memcpy(op, ip, t);
      op += t;
      ip += t;
    } else {
      lzo_uint off, tt, mlen;
      if (ip >= ip_end)
        return LZO_E_INPUT_OVERRUN;
      off = 1u + ((lzo_uint)(t & OMASK) | (((lzo_uint)(*ip++)) << OBITS));
      if (off > (lzo_uint)(op - out))
        return LZO_E_LOOKBEHIND_OVERRUN;
      if (t >= ((MSIZE - 1u) << OBITS)) {
        if (ip >= ip_end)
          return LZO_E_INPUT_OVERRUN;
        tt = (MIN_MATCH_LONG - THRESHOLD) + (lzo_uint)(*ip++);
      } else {
        tt = t >> OBITS;
      }
      mlen = 2u + tt;
      if ((lzo_uint)(out_end - op) < mlen)
        return LZO_E_OUTPUT_OVERRUN;
      for (lzo_uint k = 0; k < mlen; k++) {
        *op = *(op - off);
        op++;
      }
    }
  }

  *out_len = (lzo_uint)(op - out);
  return LZO_E_OK;
}

static int __LZO_CDECL cls_lzo1a_decompress_safe(const lzo_bytep in,
                                                 lzo_uint in_len,
                                                 lzo_bytep out,
                                                 lzo_uintp out_len,
                                                 lzo_voidp wrkmem) {
  enum {
    RBITS = 5,
    RSIZE = (1u << RBITS),
    R0MIN = RSIZE,
    R0MAX = R0MIN + 255u,
    R0FAST = (R0MAX & ~7u),
    OBITS = RBITS,
    OMASK = (1u << OBITS) - 1u,
    MSIZE = (1u << (8u - OBITS)),
    MIN_MATCH_LONG = 3u + (MSIZE - 2u),
    THRESHOLD = 2u
  };
  const lzo_bytep ip = in;
  const lzo_bytep const ip_end = in + in_len;
  const lzo_bytep const out_end = out + *out_len;
  lzo_bytep op = out;
  (void)wrkmem;

  if (!out_len || (!in && in_len > 0) || (!out && *out_len > 0))
    return LZO_E_ERROR;

  while (ip < ip_end) {
    lzo_uint t = *ip++;
    if (t == 0) {
      if (ip >= ip_end)
        return LZO_E_INPUT_OVERRUN;
      t = *ip++;
      if (t >= R0FAST - R0MIN) {
        t -= (R0FAST - R0MIN);
        if (t == 0) {
          t = R0FAST;
        } else {
          if (t > 16u)
            return LZO_E_ERROR;
          lzo_uint tt = 256u;
          do {
            tt <<= 1;
          } while (--t > 0);
          t = tt;
        }
        if ((lzo_uint)(ip_end - ip) < t)
          return LZO_E_INPUT_OVERRUN;
        if ((lzo_uint)(out_end - op) < t)
          return LZO_E_OUTPUT_OVERRUN;
        memcpy(op, ip, t);
        op += t;
        ip += t;
        continue;
      }
      t += R0MIN;
      goto literal;
    } else if (t < R0MIN) {
    literal:
      if ((lzo_uint)(ip_end - ip) < t)
        return LZO_E_INPUT_OVERRUN;
      if ((lzo_uint)(out_end - op) < t)
        return LZO_E_OUTPUT_OVERRUN;
      memcpy(op, ip, t);
      op += t;
      ip += t;

      while (ip < ip_end) {
        t = *ip++;
        if (t >= R0MIN)
          goto match;
        if ((lzo_uint)(ip_end - ip) < 2u)
          return LZO_E_INPUT_OVERRUN;
        lzo_uint off = 1u + (t | (((lzo_uint)(*ip++)) << OBITS));
        if (off > (lzo_uint)(op - out))
          return LZO_E_LOOKBEHIND_OVERRUN;
        if ((lzo_uint)(out_end - op) < 4u)
          return LZO_E_OUTPUT_OVERRUN;
        for (lzo_uint k = 0; k < 3u; k++) {
          *op = *(op - off);
          op++;
        }
        *op++ = *ip++;
      }
    } else {
    match: {
      lzo_uint off, tt, mlen;
      if (ip >= ip_end)
        return LZO_E_INPUT_OVERRUN;
      off = 1u + ((lzo_uint)(t & OMASK) | (((lzo_uint)(*ip++)) << OBITS));
      if (off > (lzo_uint)(op - out))
        return LZO_E_LOOKBEHIND_OVERRUN;
      if (t < ((MSIZE - 1u) << OBITS)) {
        tt = t >> OBITS;
      } else {
        if (ip >= ip_end)
          return LZO_E_INPUT_OVERRUN;
        tt = (MIN_MATCH_LONG - THRESHOLD) + (lzo_uint)(*ip++);
      }
      mlen = 2u + tt;
      if ((lzo_uint)(out_end - op) < mlen)
        return LZO_E_OUTPUT_OVERRUN;
      for (lzo_uint k = 0; k < mlen; k++) {
        *op = *(op - off);
        op++;
      }
    }
    }
  }

  *out_len = (lzo_uint)(op - out);
  return LZO_E_OK;
}

typedef struct {
  LzoAlgoId algo_id;
  const char *algo_name;
  int level;
  size_t wrkmem_bytes;
  LzoCompressFn compress_fn;
  LzoDecompressFn decompress_fn;
} LzoVariantSpec;

static const LzoVariantSpec kLzoVariants[] = {
    {LZO_ALGO_LZO1,  "lzo1",  1,   LZO1_MEM_COMPRESS,     lzo1_compress,     cls_lzo1_decompress_safe},
    {LZO_ALGO_LZO1,  "lzo1",  99,  LZO1_99_MEM_COMPRESS,  lzo1_99_compress,  cls_lzo1_decompress_safe},

    {LZO_ALGO_LZO1A, "lzo1a", 1,   LZO1A_MEM_COMPRESS,    lzo1a_compress,    cls_lzo1a_decompress_safe},
    {LZO_ALGO_LZO1A, "lzo1a", 99,  LZO1A_99_MEM_COMPRESS, lzo1a_99_compress, cls_lzo1a_decompress_safe},

    {LZO_ALGO_LZO1B, "lzo1b", 1,   LZO1B_MEM_COMPRESS,    lzo1b_1_compress,   lzo1b_decompress_safe},
    {LZO_ALGO_LZO1B, "lzo1b", 2,   LZO1B_MEM_COMPRESS,    lzo1b_2_compress,   lzo1b_decompress_safe},
    {LZO_ALGO_LZO1B, "lzo1b", 3,   LZO1B_MEM_COMPRESS,    lzo1b_3_compress,   lzo1b_decompress_safe},
    {LZO_ALGO_LZO1B, "lzo1b", 4,   LZO1B_MEM_COMPRESS,    lzo1b_4_compress,   lzo1b_decompress_safe},
    {LZO_ALGO_LZO1B, "lzo1b", 5,   LZO1B_MEM_COMPRESS,    lzo1b_5_compress,   lzo1b_decompress_safe},
    {LZO_ALGO_LZO1B, "lzo1b", 6,   LZO1B_MEM_COMPRESS,    lzo1b_6_compress,   lzo1b_decompress_safe},
    {LZO_ALGO_LZO1B, "lzo1b", 7,   LZO1B_MEM_COMPRESS,    lzo1b_7_compress,   lzo1b_decompress_safe},
    {LZO_ALGO_LZO1B, "lzo1b", 8,   LZO1B_MEM_COMPRESS,    lzo1b_8_compress,   lzo1b_decompress_safe},
    {LZO_ALGO_LZO1B, "lzo1b", 9,   LZO1B_MEM_COMPRESS,    lzo1b_9_compress,   lzo1b_decompress_safe},
    {LZO_ALGO_LZO1B, "lzo1b", 99,  LZO1B_99_MEM_COMPRESS, lzo1b_99_compress,  lzo1b_decompress_safe},
    {LZO_ALGO_LZO1B, "lzo1b", 999, LZO1B_999_MEM_COMPRESS,lzo1b_999_compress, lzo1b_decompress_safe},

    {LZO_ALGO_LZO1C, "lzo1c", 1,   LZO1C_MEM_COMPRESS,    lzo1c_1_compress,   lzo1c_decompress_safe},
    {LZO_ALGO_LZO1C, "lzo1c", 2,   LZO1C_MEM_COMPRESS,    lzo1c_2_compress,   lzo1c_decompress_safe},
    {LZO_ALGO_LZO1C, "lzo1c", 3,   LZO1C_MEM_COMPRESS,    lzo1c_3_compress,   lzo1c_decompress_safe},
    {LZO_ALGO_LZO1C, "lzo1c", 4,   LZO1C_MEM_COMPRESS,    lzo1c_4_compress,   lzo1c_decompress_safe},
    {LZO_ALGO_LZO1C, "lzo1c", 5,   LZO1C_MEM_COMPRESS,    lzo1c_5_compress,   lzo1c_decompress_safe},
    {LZO_ALGO_LZO1C, "lzo1c", 6,   LZO1C_MEM_COMPRESS,    lzo1c_6_compress,   lzo1c_decompress_safe},
    {LZO_ALGO_LZO1C, "lzo1c", 7,   LZO1C_MEM_COMPRESS,    lzo1c_7_compress,   lzo1c_decompress_safe},
    {LZO_ALGO_LZO1C, "lzo1c", 8,   LZO1C_MEM_COMPRESS,    lzo1c_8_compress,   lzo1c_decompress_safe},
    {LZO_ALGO_LZO1C, "lzo1c", 9,   LZO1C_MEM_COMPRESS,    lzo1c_9_compress,   lzo1c_decompress_safe},
    {LZO_ALGO_LZO1C, "lzo1c", 99,  LZO1C_99_MEM_COMPRESS, lzo1c_99_compress,  lzo1c_decompress_safe},
    {LZO_ALGO_LZO1C, "lzo1c", 999, LZO1C_999_MEM_COMPRESS,lzo1c_999_compress, lzo1c_decompress_safe},

    {LZO_ALGO_LZO1F, "lzo1f", 1,   LZO1F_MEM_COMPRESS,    lzo1f_1_compress,   lzo1f_decompress_safe},
    {LZO_ALGO_LZO1F, "lzo1f", 999, LZO1F_999_MEM_COMPRESS,lzo1f_999_compress, lzo1f_decompress_safe},

    {LZO_ALGO_LZO1X, "lzo1x", 1,   LZO1X_1_MEM_COMPRESS,  lzo1x_1_compress,   lzo1x_decompress_safe},
    {LZO_ALGO_LZO1X, "lzo1x", 11,  LZO1X_1_11_MEM_COMPRESS,lzo1x_1_11_compress,lzo1x_decompress_safe},
    {LZO_ALGO_LZO1X, "lzo1x", 12,  LZO1X_1_12_MEM_COMPRESS,lzo1x_1_12_compress,lzo1x_decompress_safe},
    {LZO_ALGO_LZO1X, "lzo1x", 15,  LZO1X_1_15_MEM_COMPRESS,lzo1x_1_15_compress,lzo1x_decompress_safe},
    {LZO_ALGO_LZO1X, "lzo1x", 999, LZO1X_999_MEM_COMPRESS,lzo1x_999_compress, lzo1x_decompress_safe},

    {LZO_ALGO_LZO1Y, "lzo1y", 1,   LZO1Y_MEM_COMPRESS,    lzo1y_1_compress,   lzo1y_decompress_safe},
    {LZO_ALGO_LZO1Y, "lzo1y", 999, LZO1Y_999_MEM_COMPRESS,lzo1y_999_compress, lzo1y_decompress_safe},

    {LZO_ALGO_LZO1Z, "lzo1z", 999, LZO1Z_999_MEM_COMPRESS,lzo1z_999_compress, lzo1z_decompress_safe},

    {LZO_ALGO_LZO2A, "lzo2a", 999, LZO2A_999_MEM_COMPRESS,lzo2a_999_compress, lzo2a_decompress_safe},
};

static const size_t kNumLzoVariants = sizeof(kLzoVariants) / sizeof(kLzoVariants[0]);

static const LzoDecompressFn kLzoDecoders[LZO_ALGO_COUNT] = {
    cls_lzo1_decompress_safe,
    cls_lzo1a_decompress_safe,
    lzo1b_decompress_safe,
    lzo1c_decompress_safe,
    lzo1f_decompress_safe,
    lzo1x_decompress_safe,
    lzo1y_decompress_safe,
    lzo1z_decompress_safe,
    lzo2a_decompress_safe,
};

typedef struct {
  uint32_t block_bytes;
  LzoAlgoId algo_id;
  int level;
  const LzoVariantSpec *spec;
} LzoOpts;

#include "../cls_crc32.h"

static uint32_t crc32_update(uint32_t crc, const uint8_t *buf, size_t len) {
  return cls_crc32_ieee(crc, buf, len);
}

static uint32_t get_le32(const uint8_t *p) {
  return ((uint32_t)p[0]) | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t get_le64(const uint8_t *p) {
  return ((uint64_t)get_le32(p)) | (((uint64_t)get_le32(p + 4)) << 32);
}

static void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void put_le64(uint8_t *p, uint64_t v) {
  put_le32(p, (uint32_t)(v & 0xFFFFFFFFu));
  put_le32(p + 4, (uint32_t)(v >> 32));
}

static int ascii_strcasecmp(const char *a, const char *b) {
  while (*a && *b) {
    unsigned char ca = (unsigned char)tolower((unsigned char)*a);
    unsigned char cb = (unsigned char)tolower((unsigned char)*b);
    if (ca != cb)
      return (int)ca - (int)cb;
    a++;
    b++;
  }
  return (int)(unsigned char)tolower((unsigned char)*a) -
         (int)(unsigned char)tolower((unsigned char)*b);
}

static int parse_algo_name(const char *s, LzoAlgoId *out_id) {
  static const char *const kNames[LZO_ALGO_COUNT] = {
      "lzo1", "lzo1a", "lzo1b", "lzo1c", "lzo1f",
      "lzo1x", "lzo1y", "lzo1z", "lzo2a"};
  if (!s || !*s)
    return 0;
  for (size_t i = 0; i < LZO_ALGO_COUNT; i++) {
    if (ascii_strcasecmp(s, kNames[i]) == 0) {
      *out_id = (LzoAlgoId)i;
      return 1;
    }
  }
  return 0;
}

static const LzoVariantSpec *find_lzo_spec(LzoAlgoId algo, int level) {
  for (size_t i = 0; i < kNumLzoVariants; i++) {
    if (kLzoVariants[i].algo_id == algo && kLzoVariants[i].level == level)
      return &kLzoVariants[i];
  }
  return NULL;
}

static int parse_block_size(const char *s, uint32_t *out_bytes) {
  if (!s || !isdigit((unsigned char)s[0]))
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;

  uint64_t mult = 1ULL;
  if (*endp != '\0') {
    if (ascii_strcasecmp(endp, "b") == 0) {
      mult = 1ULL;
    } else if (ascii_strcasecmp(endp, "k") == 0 ||
               ascii_strcasecmp(endp, "kb") == 0 ||
               ascii_strcasecmp(endp, "ki") == 0 ||
               ascii_strcasecmp(endp, "kib") == 0) {
      mult = 1024ULL;
    } else if (ascii_strcasecmp(endp, "m") == 0 ||
               ascii_strcasecmp(endp, "mb") == 0 ||
               ascii_strcasecmp(endp, "mi") == 0 ||
               ascii_strcasecmp(endp, "mib") == 0) {
      mult = 1024ULL * 1024ULL;
    } else if (ascii_strcasecmp(endp, "g") == 0 ||
               ascii_strcasecmp(endp, "gb") == 0 ||
               ascii_strcasecmp(endp, "gi") == 0 ||
               ascii_strcasecmp(endp, "gib") == 0) {
      mult = 1024ULL * 1024ULL * 1024ULL;
    } else {
      return 0;
    }
  }

  if (v > (uint64_t)LZO_CLS_MAX_BLOCK / mult)
    return 0;
  uint64_t bytes = v * mult;
  if (bytes < LZO_CLS_MIN_BLOCK || bytes > LZO_CLS_MAX_BLOCK)
    return 0;
  *out_bytes = (uint32_t)bytes;
  return 1;
}

static int parse_int_strict(const char *s, int *out) {
  if (!s || !isdigit((unsigned char)s[0]))
    return 0;
  char *endp = NULL;
  long v = strtol(s, &endp, 10);
  if (endp == s || *endp != '\0' || v < 0 || v > INT_MAX)
    return 0;
  *out = (int)v;
  return 1;
}

static int parse_lzo_opts(const char *param_str, LzoOpts *opts) {
  opts->block_bytes = LZO_CLS_DEFAULT_BLOCK;
  opts->algo_id = LZO_ALGO_LZO1X;
  opts->level = 1;
  opts->spec = NULL;

  int level_explicit = 0;

  if (param_str && *param_str) {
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

      if (strncmp(tok, "b=", 2) == 0 || strncmp(tok, "B=", 2) == 0) {
        if (!parse_block_size(tok + 2, &opts->block_bytes))
          return 0;
      } else if (strncmp(tok, "block=", 6) == 0) {
        if (!parse_block_size(tok + 6, &opts->block_bytes))
          return 0;
      } else if ((tok[0] == 'b' || tok[0] == 'B') &&
                 isdigit((unsigned char)tok[1])) {
        if (!parse_block_size(tok + 1, &opts->block_bytes))
          return 0;
      } else if (strncmp(tok, "a=", 2) == 0 || strncmp(tok, "A=", 2) == 0) {
        if (!parse_algo_name(tok + 2, &opts->algo_id))
          return 0;
      } else if (strncmp(tok, "algo=", 5) == 0) {
        if (!parse_algo_name(tok + 5, &opts->algo_id))
          return 0;
      } else if (parse_algo_name(tok, &opts->algo_id)) {
        /* Allow bare algorithm name such as `lzo:lzo1c:l=9` */
      } else if (strncmp(tok, "l=", 2) == 0 || strncmp(tok, "L=", 2) == 0) {
        if (!parse_int_strict(tok + 2, &opts->level))
          return 0;
        level_explicit = 1;
      } else if ((tok[0] == 'l' || tok[0] == 'L') &&
                 isdigit((unsigned char)tok[1])) {
        if (!parse_int_strict(tok + 1, &opts->level))
          return 0;
        level_explicit = 1;
      } else {
        return 0;
      }
    }
  }

  if (!level_explicit) {
    /* lzo1z and lzo2a only support level 999; default smoothly for them */
    if (opts->algo_id == LZO_ALGO_LZO1Z || opts->algo_id == LZO_ALGO_LZO2A)
      opts->level = 999;
    else
      opts->level = 1;
  }

  opts->spec = find_lzo_spec(opts->algo_id, opts->level);
  return opts->spec != NULL;
}

static size_t lzo_worst_comp_bound(size_t raw_len) {
  return raw_len + raw_len / 8u + 4096u;
}

static int read_up_to(CLS_CALLBACK callback, void *instance, uint8_t *buf,
                      size_t want, size_t *got_out) {
  size_t total = 0;
  while (total < want) {
    size_t chunk = want - total;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    int r = callback(instance, CLS_PARTIAL_READ, buf + total, (int)chunk);
    if (r < 0)
      return r;
    if (r == 0)
      break;
    total += (size_t)r;
  }
  *got_out = total;
  return CLS_OK;
}

static int read_exact(CLS_CALLBACK callback, void *instance, uint8_t *buf,
                      size_t want, size_t *got_out) {
  size_t got = 0;
  int rc = read_up_to(callback, instance, buf, want, &got);
  *got_out = got;
  if (rc < 0)
    return rc;
  return (got == want) ? CLS_OK : CLS_ERROR_BAD_COMPRESSED_DATA;
}

static int read_exact_incremental(CLS_CALLBACK callback, void *instance,
                                  uint8_t **buf, size_t *cap, size_t want) {
  static const size_t kInitCap = 64u * 1024u;
  size_t total = 0;
  size_t target = (want < kInitCap) ? want : kInitCap;
  if (target > 0 && *cap < target) {
    uint8_t *nb = (uint8_t *)realloc(*buf, target);
    if (!nb)
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    *buf = nb;
    *cap = target;
  }
  while (total < want) {
    if (total == *cap) {
      size_t next_cap = (*cap > want / 2u) ? want : (*cap * 2u);
      if (next_cap > want)
        next_cap = want;
      uint8_t *nb = (uint8_t *)realloc(*buf, next_cap);
      if (!nb)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      *buf = nb;
      *cap = next_cap;
    }
    size_t rem = want - total;
    size_t req = *cap - total;
    if (req > rem)
      req = rem;
    if (req > (size_t)LZO_CLS_INIT_CHUNK)
      req = (size_t)LZO_CLS_INIT_CHUNK;
    int r = callback(instance, CLS_PARTIAL_READ, *buf + total, (int)req);
    if (r < 0)
      return r;
    if (r == 0)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    if ((size_t)r > req)
      return CLS_ERROR_READ;
    total += (size_t)r;
  }
  return CLS_OK;
}

static int write_exact(CLS_CALLBACK callback, void *instance, const uint8_t *buf,
                       size_t len) {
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

static int ensure_buf_cap(uint8_t **buf, size_t *cap, size_t need) {
  if (need <= *cap)
    return 1;
  uint8_t *nb = (uint8_t *)realloc(*buf, need);
  if (!nb)
    return 0;
  *buf = nb;
  *cap = need;
  return 1;
}

static int cls_lzo_compress(CLS_CALLBACK callback, void *instance,
                            const LzoOpts *opts) {
  if (lzo_init() != LZO_E_OK)
    return CLS_ERROR_GENERAL;

  const LzoVariantSpec *spec = opts->spec;
  size_t in_cap = (opts->block_bytes < LZO_CLS_INIT_CHUNK)
                      ? (size_t)opts->block_bytes
                      : (size_t)LZO_CLS_INIT_CHUNK;
  uint8_t *in_buf = (uint8_t *)malloc(in_cap);
  uint8_t *out_buf = NULL;
  size_t out_cap = 0;
  void *wrkmem = malloc(spec->wrkmem_bytes ? spec->wrkmem_bytes : 16u);
  if (!in_buf || !wrkmem) {
    free(in_buf);
    free(wrkmem);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  /* 12-byte stream header: "LZOC", ver(1), algo(1), flags(1), res(1), max_block(4 LE) */
  uint8_t hdr[12];
  put_le32(hdr + 0, LZO_CLS_MAGIC);
  hdr[4] = (uint8_t)LZO_CLS_VERSION;
  hdr[5] = (uint8_t)spec->algo_id;
  hdr[6] = 0u;
  hdr[7] = 0u;
  put_le32(hdr + 8, opts->block_bytes);

  int rc = write_exact(callback, instance, hdr, sizeof(hdr));
  if (rc != CLS_OK)
    goto cleanup;

  uint64_t total_raw = 0;
  uint32_t full_crc = 0;

  for (;;) {
    /* Read up to opts->block_bytes lazily, growing in_buf on demand */
    size_t raw_len = 0;
    int eof = 0;
    while (raw_len < (size_t)opts->block_bytes) {
      if (raw_len == in_cap) {
        size_t next_cap = in_cap * 2u;
        if (next_cap > (size_t)opts->block_bytes || next_cap < in_cap)
          next_cap = (size_t)opts->block_bytes;
        if (!ensure_buf_cap(&in_buf, &in_cap, next_cap)) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto cleanup;
        }
      }
      size_t got = 0;
      rc = read_up_to(callback, instance, in_buf + raw_len, in_cap - raw_len,
                      &got);
      if (rc != CLS_OK)
        goto cleanup;
      if (got == 0) {
        eof = 1;
        break;
      }
      raw_len += got;
    }

    if (raw_len == 0)
      break;

    uint32_t blk_crc = crc32_update(0u, in_buf, raw_len);
    full_crc = cls_crc32_combine(full_crc, blk_crc, (uint64_t)raw_len);
    total_raw += (uint64_t)raw_len;

    size_t need_out = lzo_worst_comp_bound(raw_len);
    if (!ensure_buf_cap(&out_buf, &out_cap, need_out)) {
      rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto cleanup;
    }

    lzo_uint comp_len = (lzo_uint)out_cap;
    int lzo_rc = spec->compress_fn(in_buf, (lzo_uint)raw_len, out_buf,
                                   &comp_len, wrkmem);
    if (lzo_rc != LZO_E_OK && lzo_rc != LZO_E_NOT_COMPRESSIBLE) {
      rc = CLS_ERROR_GENERAL;
      goto cleanup;
    }

    /* Emit compressed block only when it strictly saves bytes vs RAW frame */
    if (lzo_rc == LZO_E_OK && comp_len > 0 &&
        (size_t)comp_len + 18u < raw_len + 9u) {
      uint8_t rhdr[18];
      rhdr[0] = (uint8_t)LZO_REC_COMPRESSED;
      rhdr[1] = (uint8_t)spec->algo_id;
      put_le32(rhdr + 2, (uint32_t)raw_len);
      put_le32(rhdr + 6, (uint32_t)comp_len);
      put_le32(rhdr + 10, blk_crc);
      put_le32(rhdr + 14, crc32_update(0u, out_buf, (size_t)comp_len));
      rc = write_exact(callback, instance, rhdr, sizeof(rhdr));
      if (rc == CLS_OK)
        rc = write_exact(callback, instance, out_buf, (size_t)comp_len);
    } else {
      uint8_t rhdr[9];
      rhdr[0] = (uint8_t)LZO_REC_RAW;
      put_le32(rhdr + 1, (uint32_t)raw_len);
      put_le32(rhdr + 5, blk_crc);
      rc = write_exact(callback, instance, rhdr, sizeof(rhdr));
      if (rc == CLS_OK)
        rc = write_exact(callback, instance, in_buf, raw_len);
    }

    if (rc != CLS_OK)
      goto cleanup;
    if (eof)
      break;
  }

  uint8_t eos[13];
  eos[0] = (uint8_t)LZO_REC_EOS;
  put_le64(eos + 1, total_raw);
  put_le32(eos + 9, full_crc);
  rc = write_exact(callback, instance, eos, sizeof(eos));

cleanup:
  free(in_buf);
  free(out_buf);
  free(wrkmem);
  return rc;
}

static int cls_lzo_decompress(CLS_CALLBACK callback, void *instance) {
  if (lzo_init() != LZO_E_OK)
    return CLS_ERROR_GENERAL;

  uint8_t hdr[12];
  size_t got = 0;
  int rc = read_exact(callback, instance, hdr, sizeof(hdr), &got);
  if (rc != CLS_OK)
    return rc;

  if (get_le32(hdr + 0) != LZO_CLS_MAGIC || hdr[4] != LZO_CLS_VERSION ||
      hdr[5] >= LZO_ALGO_COUNT || hdr[6] != 0u || hdr[7] != 0u) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }

  uint32_t max_block = get_le32(hdr + 8);
  if (max_block < LZO_CLS_MIN_BLOCK || max_block > LZO_CLS_MAX_BLOCK)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint8_t *in_buf = NULL;
  uint8_t *out_buf = NULL;
  size_t in_cap = 0;
  size_t out_cap = 0;
  uint64_t total_raw = 0;
  uint32_t full_crc = 0;
  int saw_eos = 0;

  for (;;) {
    uint8_t rec_type = 0;
    size_t r = 0;
    rc = read_up_to(callback, instance, &rec_type, 1u, &r);
    if (rc != CLS_OK)
      goto cleanup;
    if (r == 0) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    if (rec_type == LZO_REC_EOS) {
      uint8_t eos_tail[12];
      rc = read_exact(callback, instance, eos_tail, sizeof(eos_tail), &got);
      if (rc != CLS_OK)
        goto cleanup;
      uint64_t expected_total = get_le64(eos_tail + 0);
      uint32_t expected_crc = get_le32(eos_tail + 8);
      if (expected_total != total_raw || expected_crc != full_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      /* Reject trailing garbage after EOS */
      uint8_t extra = 0;
      size_t extra_got = 0;
      int trc = read_up_to(callback, instance, &extra, 1u, &extra_got);
      if (trc < 0) {
        rc = trc;
        goto cleanup;
      }
      if (extra_got != 0u) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      saw_eos = 1;
      break;
    } else if (rec_type == LZO_REC_COMPRESSED) {
      uint8_t meta[17];
      rc = read_exact(callback, instance, meta, sizeof(meta), &got);
      if (rc != CLS_OK)
        goto cleanup;
      uint8_t algo_id = meta[0];
      uint32_t raw_len = get_le32(meta + 1);
      uint32_t comp_len = get_le32(meta + 5);
      uint32_t expected_raw_crc = get_le32(meta + 9);
      uint32_t expected_comp_crc = get_le32(meta + 13);

      if (algo_id >= LZO_ALGO_COUNT || raw_len == 0u || raw_len > max_block ||
          comp_len == 0u || comp_len >= raw_len) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      rc = read_exact_incremental(callback, instance, &in_buf, &in_cap,
                                  (size_t)comp_len);
      if (rc != CLS_OK)
        goto cleanup;

      if (crc32_update(0u, in_buf, (size_t)comp_len) != expected_comp_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      if (!ensure_buf_cap(&out_buf, &out_cap, (size_t)raw_len)) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }

      lzo_uint dec_len = (lzo_uint)raw_len;
      int lzo_rc = kLzoDecoders[algo_id](in_buf, (lzo_uint)comp_len, out_buf,
                                         &dec_len, NULL);
      if (lzo_rc != LZO_E_OK || dec_len != (lzo_uint)raw_len) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      if (crc32_update(0u, out_buf, (size_t)raw_len) != expected_raw_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }

      rc = write_exact(callback, instance, out_buf, (size_t)raw_len);
      if (rc != CLS_OK)
        goto cleanup;

      total_raw += (uint64_t)raw_len;
      full_crc = cls_crc32_combine(full_crc, expected_raw_crc, (uint64_t)raw_len);
    } else if (rec_type == LZO_REC_RAW) {
      uint8_t meta[8];
      rc = read_exact(callback, instance, meta, sizeof(meta), &got);
      if (rc != CLS_OK)
        goto cleanup;
      uint32_t raw_len = get_le32(meta + 0);
      uint32_t expected_raw_crc = get_le32(meta + 4);
      if (raw_len == 0u || raw_len > max_block) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      rc = read_exact_incremental(callback, instance, &out_buf, &out_cap,
                                  (size_t)raw_len);
      if (rc != CLS_OK)
        goto cleanup;
      if (crc32_update(0u, out_buf, (size_t)raw_len) != expected_raw_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      rc = write_exact(callback, instance, out_buf, (size_t)raw_len);
      if (rc != CLS_OK)
        goto cleanup;
      total_raw += (uint64_t)raw_len;
      full_crc = cls_crc32_combine(full_crc, expected_raw_crc, (uint64_t)raw_len);
    } else {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }
  }

  rc = saw_eos ? CLS_OK : CLS_ERROR_BAD_COMPRESSED_DATA;

cleanup:
  free(in_buf);
  free(out_buf);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"lzo.oberhumer.com", 0);
    callback(instance, CLS_VERSION, (void *)"2.10", 0);
    (void)callback(instance, CLS_DESC, (void *)"LZO1X/1Y/2A real-time compressor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mlzo[:a=lzo1x|lzo1y|lzo2a][:l=1|999][:b=size]", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    return CLS_OK;
  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;
  case CLS_PREPARE_METHOD: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    LzoOpts opts;
    if (!parse_lzo_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    char canon[128];
    snprintf(canon, sizeof(canon), "b=%u:a=%s:l=%d", opts.block_bytes,
             opts.spec->algo_name, opts.spec->level);
    callback(instance, CLS_SET_PARAMSTR, canon, (int)strlen(canon) + 1);

    size_t mem_est = (size_t)opts.block_bytes * 2u + opts.spec->wrkmem_bytes +
                     65536u;
    int mem_i = (mem_est > (size_t)INT_MAX) ? INT_MAX : (int)mem_est;
    int blk_i = (opts.block_bytes > (uint32_t)INT_MAX)
                    ? INT_MAX
                    : (int)opts.block_bytes;
    size_t dmem_est = (size_t)opts.block_bytes * 2u + 512u * 1024u;
    int dmem_i = (dmem_est > (size_t)INT_MAX) ? INT_MAX : (int)dmem_est;
    callback(instance, CLS_MEMORY, NULL, mem_i);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, dmem_i);
    callback(instance, CLS_BLOCK, NULL, blk_i);
    return CLS_OK;
  }
  case CLS_COMPRESS: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    LzoOpts opts;
    if (!parse_lzo_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_lzo_compress(callback, instance, &opts);
  }
  case CLS_DECOMPRESS:
    return cls_lzo_decompress(callback, instance);
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

