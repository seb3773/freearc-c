/*
 * cls-sqx.c - 64-bit FreeArc CLS v0.11 streaming SQX (Squeez) v1.1/v2.0 plugin
 *
 * Built on seb3773/Squeez-c pure ANSI C99 reimplementation of SQX v1.1/v2.0:
 *   m=1..4 : LZH (LZ77 + canonical Huffman, runtime AVX2/AVX-512 match finder)
 *   m=5    : Audio 2.0 (16-bit PCM WAV, adaptive FIR + Rice, v2.0 only)
 *   m=6    : Text / PPMd var. I ("Ppmd8" + carryless range coder, v2.0 only)
 *   m=7    : Ultra (LZ77 + carryless range coder + Fenwick models, v2.0 only)
 *
 * Wrapped in a bounded-memory chunked framing format (`SQX1`) with dual IEEE
 * CRC-32 integrity checks and automatic uncompressed fallback.
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "cls_crc32.h"

#include "audio.h"
#include "create.h"
#include "lz.h"
#include "ppm8.h"
#include "sqx.h"
#include "ultra.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define SQXC_MAGIC_0 'S'
#define SQXC_MAGIC_1 'Q'
#define SQXC_MAGIC_2 'X'
#define SQXC_MAGIC_3 '1'
#define SQXC_FMT_VER 1U
#define SQXC_HDR_LEN 12U
#define SQXC_META_LEN 12U

#define SQXC_FLAG_STORED 0x01U
#define SQXC_FLAG_METHOD_SHIFT 1U
#define SQXC_FLAG_METHOD_MASK 0x0EU
#define SQXC_FLAG_FMT20 0x10U
#define SQXC_FLAG_RESERVED_MASK 0xE0U

#define SQXC_MIN_DICT (32U * 1024U)
#define SQXC_MAX_DICT_11 (4U * 1024U * 1024U)
#define SQXC_MAX_DICT_20 (64U * 1024U * 1024U)
#define SQXC_DEFAULT_DICT (4U * 1024U * 1024U)

#define SQXC_MIN_BLK (64U * 1024U)
#define SQXC_MAX_BLK (64U * 1024U * 1024U)
#define SQXC_DEFAULT_BLK (16U * 1024U * 1024U)

#define SQXC_DEFAULT_METHOD 4
#define SQXC_DEFAULT_FMT 20
#define SQXC_DEFAULT_PPM_ORDER 6U
#define SQXC_DEFAULT_PPM_MEM 32U

typedef struct {
  int method;          /* 1..7 (default: 4) */
  int arcer_ver;       /* 11 or 20 (default: 20) */
  uint32_t dict_size;  /* power of 2 in [32k, 4m/64m] (default: 4m) */
  uint32_t blk_size;   /* chunk size in [64k, 64m] (default: 16m) */
  uint32_t ppm_order;  /* PPMd order [2, 16] (default: 6) */
  uint32_t ppm_mem_mb; /* PPMd arena [1, 256] MiB (default: 32) */
  int verify;          /* 1 = verify decoded raw_crc (default: 1) */
} SqxOpts;

static void write_le32(uint8_t *dst, uint32_t v) {
  dst[0] = (uint8_t)(v & 0xFFU);
  dst[1] = (uint8_t)((v >> 8) & 0xFFU);
  dst[2] = (uint8_t)((v >> 16) & 0xFFU);
  dst[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t read_le32(const uint8_t *src) {
  return (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
         ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

static uint32_t sqxc_crc32(const uint8_t *p, size_t n) {
  return n ? (cls_crc32_acc(0xFFFFFFFFU, p, n) ^ 0xFFFFFFFFU) : 0U;
}

static uint32_t round_up_pow2(uint32_t v, uint32_t min_v, uint32_t max_v) {
  uint32_t p = min_v;
  while (p < v && p < max_v)
    p <<= 1;
  return p;
}

static int cls_read_exact(CLS_CALLBACK cb, void *inst, uint8_t *buf,
                          size_t need, size_t *got_out) {
  size_t done = 0;
  while (done < need) {
    size_t rem = need - done;
    int req = (rem > (size_t)INT_MAX) ? INT_MAX : (int)rem;
    int n = cb(inst, CLS_PARTIAL_READ, buf + done, req);
    if (n == CLS_ERROR_NOT_IMPLEMENTED)
      n = cb(inst, CLS_FULL_READ, buf + done, req);
    if (n < 0)
      return n;
    if (n == 0)
      break;
    done += (size_t)n;
  }
  *got_out = done;
  return CLS_OK;
}

static int cls_write_all(CLS_CALLBACK cb, void *inst, const uint8_t *buf,
                         size_t len) {
  size_t done = 0;
  while (done < len) {
    size_t rem = len - done;
    int req = (rem > (size_t)INT_MAX) ? INT_MAX : (int)rem;
    int n = cb(inst, CLS_PARTIAL_WRITE, (void *)(buf + done), req);
    if (n == CLS_ERROR_NOT_IMPLEMENTED)
      n = cb(inst, CLS_FULL_WRITE, (void *)(buf + done), req);
    if (n < 0)
      return n;
    if (n == 0)
      return CLS_ERROR_WRITE;
    done += (size_t)n;
  }
  return CLS_OK;
}

static int parse_uint(const char *s, uint32_t min_v, uint32_t max_v,
                      uint32_t *out) {
  if (!s || !*s)
    return 0;
  uint64_t val = 0;
  for (const char *p = s; *p; p++) {
    if (*p < '0' || *p > '9')
      return 0;
    val = val * 10ULL + (uint64_t)(*p - '0');
    if (val > (uint64_t)max_v)
      return 0;
  }
  if (val < (uint64_t)min_v || val > (uint64_t)max_v)
    return 0;
  *out = (uint32_t)val;
  return 1;
}

static int parse_size_bytes(const char *s, uint32_t min_b, uint32_t max_b,
                            uint32_t *out) {
  if (!s || !*s)
    return 0;
  uint64_t val = 0;
  const char *p = s;
  if (*p < '0' || *p > '9')
    return 0;
  while (*p >= '0' && *p <= '9') {
    val = val * 10ULL + (uint64_t)(*p - '0');
    if (val > (uint64_t)max_b)
      return 0;
    p++;
  }
  uint64_t mult = 1ULL;
  if (*p == 'k' || *p == 'K') {
    mult = 1024ULL;
    p++;
  } else if (*p == 'm' || *p == 'M') {
    mult = 1024ULL * 1024ULL;
    p++;
  } else if (*p != '\0') {
    return 0;
  }
  if (*p != '\0')
    return 0;
  if (val > (uint64_t)max_b / mult)
    return 0;
  uint64_t total = val * mult;
  if (total < (uint64_t)min_b || total > (uint64_t)max_b)
    return 0;
  *out = (uint32_t)total;
  return 1;
}

static int str_eq_ci(const char *a, const char *b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
      return 0;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static int parse_sqx_opts(const char *params, SqxOpts *o) {
  o->method = SQXC_DEFAULT_METHOD;
  o->arcer_ver = SQXC_DEFAULT_FMT;
  o->dict_size = SQXC_DEFAULT_DICT;
  o->blk_size = SQXC_DEFAULT_BLK;
  o->ppm_order = SQXC_DEFAULT_PPM_ORDER;
  o->ppm_mem_mb = SQXC_DEFAULT_PPM_MEM;
  o->verify = 1;

  if (!params || !*params)
    return 1;

  char copy[CLS_MAX_PARAMSTR_SIZE];
  size_t plen = strlen(params);
  if (plen >= sizeof(copy))
    return 0;
  memcpy(copy, params, plen + 1);

  char *tok = copy;
  while (*tok) {
    while (*tok == ':' || *tok == ' ' || *tok == '\t')
      tok++;
    if (!*tok)
      break;
    char *end = tok;
    while (*end && *end != ':' && *end != ' ' && *end != '\t')
      end++;
    char saved = *end;
    *end = '\0';

    char *eq = strchr(tok, '=');
    if (!eq)
      return 0;
    *eq = '\0';
    const char *k = tok;
    const char *v = eq + 1;

    uint32_t u = 0;
    if (str_eq_ci(k, "m") || str_eq_ci(k, "method")) {
      if (!parse_uint(v, 1U, 7U, &u))
        return 0;
      o->method = (int)u;
    } else if (str_eq_ci(k, "fmt")) {
      if (!parse_uint(v, 11U, 20U, &u) || (u != 11U && u != 20U))
        return 0;
      o->arcer_ver = (int)u;
    } else if (str_eq_ci(k, "d") || str_eq_ci(k, "dict")) {
      if (!parse_size_bytes(v, SQXC_MIN_DICT, SQXC_MAX_DICT_20, &u))
        return 0;
      o->dict_size = u;
    } else if (str_eq_ci(k, "b") || str_eq_ci(k, "blk")) {
      if (!parse_size_bytes(v, SQXC_MIN_BLK, SQXC_MAX_BLK, &u))
        return 0;
      o->blk_size = u;
    } else if (str_eq_ci(k, "order")) {
      if (!parse_uint(v, 2U, 16U, &u))
        return 0;
      o->ppm_order = u;
    } else if (str_eq_ci(k, "mem")) {
      if (!parse_uint(v, 1U, 256U, &u))
        return 0;
      o->ppm_mem_mb = u;
    } else if (str_eq_ci(k, "verify")) {
      if (!parse_uint(v, 0U, 1U, &u))
        return 0;
      o->verify = (int)u;
    } else {
      return 0;
    }

    if (saved == '\0')
      break;
    tok = end + 1;
  }

  /* SQX 1.1 supports only methods 1..4 and dicts up to 4 MiB. */
  if (o->arcer_ver < SQX_ARCVER_20) {
    if (o->method >= SQX_METHOD_AUDIO)
      return 0;
    if (o->dict_size > SQXC_MAX_DICT_11)
      return 0;
    o->dict_size = round_up_pow2(o->dict_size, SQXC_MIN_DICT, SQXC_MAX_DICT_11);
  } else {
    o->dict_size = round_up_pow2(o->dict_size, SQXC_MIN_DICT, SQXC_MAX_DICT_20);
  }
  return 1;
}

static int cls_sqx_compress(CLS_CALLBACK cb, void *inst, const SqxOpts *opts) {
  uint8_t hdr[SQXC_HDR_LEN];
  hdr[0] = SQXC_MAGIC_0;
  hdr[1] = SQXC_MAGIC_1;
  hdr[2] = SQXC_MAGIC_2;
  hdr[3] = SQXC_MAGIC_3;
  hdr[4] = SQXC_FMT_VER;
  hdr[5] = 0U;
  hdr[6] = 0U;
  hdr[7] = 0U;
  write_le32(hdr + 8, opts->blk_size);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc != CLS_OK)
    return rc;

  /* Allocate +8 zero-padded tail matching Squeez-c create.c expectations. */
  uint8_t *in_buf = (uint8_t *)malloc((size_t)opts->blk_size + 8U);
  if (!in_buf)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  sqx_ppm8 *p8 = NULL;
  sqx_audio audio;
  sqx_ultra ultra;
  int audio_ready = 0;
  int ultra_ready = 0;

  if (opts->method == SQX_METHOD_TEXT) {
    p8 = sqx_ppm8_new();
    if (!p8) {
      rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto out;
    }
  } else if (opts->method == SQX_METHOD_AUDIO) {
    if (!sqx_audio_alloc(&audio)) {
      rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto out;
    }
    audio_ready = 1;
  } else if (opts->method == SQX_METHOD_ULTRA) {
    sqx_ultra_init(&ultra);
    if (!ultra.model_pool) {
      rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto out;
    }
    ultra_ready = 1;
  }

  for (;;) {
    size_t got = 0;
    rc = cls_read_exact(cb, inst, in_buf, (size_t)opts->blk_size, &got);
    if (rc != CLS_OK)
      goto out;
    if (got == 0) {
      uint8_t eof[4];
      write_le32(eof, 0U);
      rc = cls_write_all(cb, inst, eof, sizeof(eof));
      goto out;
    }
    memset(in_buf + got, 0, 8U);

    uint32_t raw_len = (uint32_t)got;
    uint32_t raw_crc = sqxc_crc32(in_buf, got);
    uint8_t *comp = NULL;
    size_t comp_len = 0;
    int enc_ok = 0;
    uint32_t meta_dict = 0;
    uint8_t meta_aux = 0;

    if (opts->method == SQX_METHOD_TEXT) {
      enc_ok = sqx_ppm8_encode(p8, in_buf, got, opts->ppm_order,
                               opts->ppm_mem_mb, 1, &comp, &comp_len);
      meta_dict = opts->ppm_mem_mb;
      meta_aux = (uint8_t)opts->ppm_order;
    } else if (opts->method == SQX_METHOD_AUDIO) {
      uint32_t acrc = 0;
      enc_ok = sqx_audio_encode(&audio, in_buf, got, &comp, &comp_len, &acrc);
    } else if (opts->method == SQX_METHOD_ULTRA) {
      uint32_t eff_dict =
          round_up_pow2((raw_len < opts->dict_size) ? raw_len : opts->dict_size,
                        SQXC_MIN_DICT, SQXC_MAX_DICT_20);
      enc_ok = sqx_ultra_encode(&ultra, in_buf, got, eff_dict, &comp, &comp_len);
      meta_dict = eff_dict;
    } else {
      uint32_t max_d =
          (opts->arcer_ver >= SQX_ARCVER_20) ? SQXC_MAX_DICT_20 : SQXC_MAX_DICT_11;
      uint32_t eff_dict =
          round_up_pow2((raw_len < opts->dict_size) ? raw_len : opts->dict_size,
                        SQXC_MIN_DICT, max_d);
      enc_ok = sqx_create_stream(in_buf, got, opts->arcer_ver, eff_dict,
                                 opts->method, &comp, &comp_len);
      meta_dict = eff_dict;
    }

    int use_stored = 0;
    if (!enc_ok || !comp || comp_len == 0 || comp_len > (size_t)UINT32_MAX ||
        (uint64_t)comp_len + SQXC_META_LEN + 4ULL >= (uint64_t)raw_len) {
      use_stored = 1;
    }

    uint8_t chdr[9];
    write_le32(chdr + 0, raw_len);
    if (use_stored) {
      chdr[4] = SQXC_FLAG_STORED;
      write_le32(chdr + 5, raw_crc);
      rc = cls_write_all(cb, inst, chdr, sizeof(chdr));
      if (rc == CLS_OK)
        rc = cls_write_all(cb, inst, in_buf, got);
    } else {
      uint8_t hflags = (uint8_t)(((unsigned)opts->method << SQXC_FLAG_METHOD_SHIFT) &
                                 SQXC_FLAG_METHOD_MASK);
      if (opts->arcer_ver >= SQX_ARCVER_20)
        hflags |= SQXC_FLAG_FMT20;
      chdr[4] = hflags;
      write_le32(chdr + 5, raw_crc);

      uint8_t meta[SQXC_META_LEN];
      write_le32(meta + 0, (uint32_t)comp_len);
      write_le32(meta + 4, meta_dict);
      meta[8] = meta_aux;
      meta[9] = 0U;
      meta[10] = 0U;
      meta[11] = 0U;

      uint32_t pcrc = cls_crc32_acc(0xFFFFFFFFU, meta, sizeof(meta));
      pcrc = cls_crc32_acc(pcrc, comp, comp_len) ^ 0xFFFFFFFFU;
      uint8_t crc_buf[4];
      write_le32(crc_buf, pcrc);

      if ((rc = cls_write_all(cb, inst, chdr, sizeof(chdr))) == CLS_OK &&
          (rc = cls_write_all(cb, inst, meta, sizeof(meta))) == CLS_OK &&
          (rc = cls_write_all(cb, inst, comp, comp_len)) == CLS_OK) {
        rc = cls_write_all(cb, inst, crc_buf, sizeof(crc_buf));
      }
    }
    free(comp);
    if (rc != CLS_OK)
      goto out;
  }

out:
  if (p8)
    sqx_ppm8_free(p8);
  if (audio_ready)
    sqx_audio_free(&audio);
  if (ultra_ready)
    sqx_ultra_free(&ultra);
  free(in_buf);
  return rc;
}

static int cls_sqx_decompress(CLS_CALLBACK cb, void *inst, const SqxOpts *opts) {
  uint8_t hdr[SQXC_HDR_LEN];
  size_t got = 0;
  int rc = cls_read_exact(cb, inst, hdr, sizeof(hdr), &got);
  if (rc != CLS_OK)
    return rc;
  if (got != sizeof(hdr) || hdr[0] != SQXC_MAGIC_0 || hdr[1] != SQXC_MAGIC_1 ||
      hdr[2] != SQXC_MAGIC_2 || hdr[3] != SQXC_MAGIC_3 ||
      hdr[4] != SQXC_FMT_VER || hdr[5] != 0U || hdr[6] != 0U || hdr[7] != 0U) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
  uint32_t blk_size = read_le32(hdr + 8);
  if (blk_size < SQXC_MIN_BLK || blk_size > SQXC_MAX_BLK)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  sqx_lz lz;
  sqx_ppm8 *p8 = NULL;
  sqx_audio audio;
  sqx_ultra ultra;
  int lz_ready = 0, audio_ready = 0, ultra_ready = 0;
  uint8_t *buf = NULL;
  uint8_t *ppm_out = NULL;
  size_t ppm_cap = 0;

  for (;;) {
    uint8_t len_b[4];
    rc = cls_read_exact(cb, inst, len_b, 4, &got);
    if (rc != CLS_OK)
      goto fail;
    if (got != 4) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }
    uint32_t raw_len = read_le32(len_b);
    if (raw_len == 0)
      break;
    if (raw_len > blk_size) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }

    uint8_t f_crc[5];
    rc = cls_read_exact(cb, inst, f_crc, 5, &got);
    if (rc != CLS_OK)
      goto fail;
    if (got != 5) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }
    uint8_t hflags = f_crc[0];
    uint32_t raw_crc = read_le32(f_crc + 1);
    if (hflags & SQXC_FLAG_RESERVED_MASK) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }

    if (hflags & SQXC_FLAG_STORED) {
      if (hflags != SQXC_FLAG_STORED) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto fail;
      }
      buf = (uint8_t *)malloc((size_t)raw_len);
      if (!buf) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto fail;
      }
      rc = cls_read_exact(cb, inst, buf, (size_t)raw_len, &got);
      if (rc != CLS_OK)
        goto fail;
      if (got != (size_t)raw_len) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto fail;
      }
      /* Always verify CRC on RAW fallback chunks even with verify=0. */
      if (sqxc_crc32(buf, (size_t)raw_len) != raw_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto fail;
      }
      rc = cls_write_all(cb, inst, buf, (size_t)raw_len);
      free(buf);
      buf = NULL;
      if (rc != CLS_OK)
        goto fail;
      continue;
    }

    int method = (int)((hflags & SQXC_FLAG_METHOD_MASK) >> SQXC_FLAG_METHOD_SHIFT);
    uint8_t arcer_ver = (hflags & SQXC_FLAG_FMT20) ? SQX_ARCVER_20 : SQX_ARCVER_11;
    if (method < 1 || method > 7 || (arcer_ver < SQX_ARCVER_20 && method >= 5)) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }

    uint8_t meta[SQXC_META_LEN];
    rc = cls_read_exact(cb, inst, meta, sizeof(meta), &got);
    if (rc != CLS_OK)
      goto fail;
    if (got != sizeof(meta)) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }
    uint32_t comp_len = read_le32(meta + 0);
    uint32_t dic_size = read_le32(meta + 4);
    if (comp_len == 0 || comp_len >= raw_len || meta[9] != 0U ||
        meta[10] != 0U || meta[11] != 0U) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }
    if (method <= 4) {
      uint32_t max_d =
          (arcer_ver >= SQX_ARCVER_20) ? SQXC_MAX_DICT_20 : SQXC_MAX_DICT_11;
      if (dic_size < SQXC_MIN_DICT || dic_size > max_d ||
          (dic_size & (dic_size - 1U)) != 0U) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto fail;
      }
    } else if (method == SQX_METHOD_ULTRA) {
      if (dic_size < SQXC_MIN_DICT || dic_size > SQXC_MAX_DICT_20 ||
          (dic_size & (dic_size - 1U)) != 0U) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto fail;
      }
    }

    buf = (uint8_t *)malloc((size_t)comp_len + 8U);
    if (!buf) {
      rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto fail;
    }
    rc = cls_read_exact(cb, inst, buf, (size_t)comp_len, &got);
    if (rc != CLS_OK)
      goto fail;
    if (got != (size_t)comp_len) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }
    memset(buf + comp_len, 0, 8U);

    uint8_t crc_b[4];
    rc = cls_read_exact(cb, inst, crc_b, 4, &got);
    if (rc != CLS_OK)
      goto fail;
    if (got != 4) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }
    uint32_t pcrc = cls_crc32_acc(0xFFFFFFFFU, meta, sizeof(meta));
    pcrc = cls_crc32_acc(pcrc, buf, (size_t)comp_len) ^ 0xFFFFFFFFU;
    if (pcrc != read_le32(crc_b)) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }

    const uint8_t *decoded = NULL;
    size_t decoded_len = 0;

    if (method == SQX_METHOD_TEXT) {
      if (!p8) {
        p8 = sqx_ppm8_new();
        if (!p8) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto fail;
        }
      }
      if ((size_t)raw_len > ppm_cap) {
        uint8_t *np = (uint8_t *)realloc(ppm_out, (size_t)raw_len);
        if (!np) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto fail;
        }
        ppm_out = np;
        ppm_cap = (size_t)raw_len;
      }
      if (!sqx_ppm8_decode(p8, buf, (size_t)comp_len, (uint64_t)raw_len,
                           ppm_out, (size_t)raw_len)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto fail;
      }
      decoded = ppm_out;
      decoded_len = (size_t)raw_len;
    } else if (method == SQX_METHOD_AUDIO) {
      if (!audio_ready) {
        if (!sqx_audio_alloc(&audio)) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto fail;
        }
        audio_ready = 1;
      }
      if (!sqx_audio_decode(&audio, buf, (size_t)comp_len, (uint64_t)raw_len,
                            arcer_ver)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto fail;
      }
      decoded = audio.out;
      decoded_len = audio.out_len;
    } else if (method == SQX_METHOD_ULTRA) {
      if (!ultra_ready) {
        sqx_ultra_init(&ultra);
        if (!ultra.model_pool) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto fail;
        }
        ultra_ready = 1;
      }
      if (!sqx_ultra_decode(&ultra, buf, (size_t)comp_len, (uint64_t)raw_len, 0,
                            dic_size)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto fail;
      }
      decoded = ultra.out;
      decoded_len = ultra.out_len;
    } else {
      if (!lz_ready) {
        if (!sqx_lz_alloc(&lz)) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto fail;
        }
        lz_ready = 1;
      }
      if (!sqx_lz_decode(&lz, buf, (size_t)comp_len, (uint64_t)raw_len, 0,
                         dic_size, 0, arcer_ver)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto fail;
      }
      decoded = lz.out;
      decoded_len = lz.out_len;
    }

    free(buf);
    buf = NULL;

    if (!decoded || decoded_len != (size_t)raw_len) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }
    if (opts->verify && sqxc_crc32(decoded, decoded_len) != raw_crc) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }
    rc = cls_write_all(cb, inst, decoded, decoded_len);
    if (rc != CLS_OK)
      goto fail;
  }

  /* Reject trailing garbage after EOF sentinel. */
  {
    uint8_t trail;
    int trc = cb(inst, CLS_PARTIAL_READ, &trail, 1);
    if (trc < 0 && trc != CLS_ERROR_NOT_IMPLEMENTED) {
      rc = trc;
      goto fail;
    }
    if (trc == CLS_ERROR_NOT_IMPLEMENTED) {
      trc = cb(inst, CLS_FULL_READ, &trail, 1);
      if (trc < 0) {
        rc = trc;
        goto fail;
      }
    }
    if (trc > 0) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto fail;
    }
  }
  rc = CLS_OK;

fail:
  free(buf);
  free(ppm_out);
  if (lz_ready)
    sqx_lz_free(&lz);
  if (p8)
    sqx_ppm8_free(p8);
  if (audio_ready)
    sqx_audio_free(&audio);
  if (ultra_ready)
    sqx_ultra_free(&ultra);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback)
    return CLS_ERROR_GENERAL;

  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"freearc.sqx", 0);
    callback(instance, CLS_VERSION, (void *)"2.0", 0);
    (void)callback(instance, CLS_DESC,
                   (void *)"SQX (Squeez) v1.1/v2.0 compressor (methods 1-7)", 0);
    (void)callback(
        instance, CLS_HELP,
        (void *)"Usage: -msqx[:m=1..7][:fmt=11|20][:d=32k..64m]"
                "[:order=2..16][:mem=1..256][:b=64k..64m][:verify=0|1]",
        0);
    /* Upstream codec has lazy static tables and trace flags; serialize calls. */
    callback(instance, CLS_THREAD_SAFE, NULL, 0);
    return CLS_OK;

  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;

  case CLS_PREPARE_METHOD: {
    char params[CLS_MAX_PARAMSTR_SIZE];
    SqxOpts opts;
    memset(params, 0, sizeof(params));
    int rc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    if (!parse_sqx_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    uint64_t eff_w =
        (opts.dict_size < opts.blk_size) ? opts.dict_size : opts.blk_size;
    uint64_t cmem = (opts.method == SQX_METHOD_TEXT)
                        ? ((uint64_t)opts.ppm_mem_mb * 1024ULL * 1024ULL +
                           (uint64_t)opts.blk_size)
                        : ((opts.method == SQX_METHOD_ULTRA)
                               ? (eff_w * 4ULL + 32ULL * 1024ULL * 1024ULL +
                                  (uint64_t)opts.blk_size)
                               : (eff_w * 4ULL + (uint64_t)opts.blk_size));
    uint64_t dmem = (opts.method == SQX_METHOD_TEXT)
                        ? ((uint64_t)opts.ppm_mem_mb * 1024ULL * 1024ULL +
                           (uint64_t)opts.blk_size)
                        : (eff_w + (uint64_t)opts.blk_size * 2ULL);
    if (cmem > (uint64_t)INT_MAX)
      cmem = (uint64_t)INT_MAX;
    if (dmem > (uint64_t)INT_MAX)
      dmem = (uint64_t)INT_MAX;

    callback(instance, CLS_THREADS, NULL, 100);
    callback(instance, CLS_MEMORY, NULL, (int)cmem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)dmem);
    callback(instance, CLS_DECOMPRESSOR_VERSION, NULL, 1);
    return CLS_OK;
  }

  case CLS_COMPRESS: {
    char params[CLS_MAX_PARAMSTR_SIZE];
    SqxOpts opts;
    memset(params, 0, sizeof(params));
    int rc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    if (!parse_sqx_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_sqx_compress(callback, instance, &opts);
  }

  case CLS_DECOMPRESS: {
    char params[CLS_MAX_PARAMSTR_SIZE];
    SqxOpts opts;
    memset(params, 0, sizeof(params));
    int rc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    if (!parse_sqx_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_sqx_decompress(callback, instance, &opts);
  }

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
