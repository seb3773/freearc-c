/*
 * cls-lzav.c - 64-bit FreeArc CLS v0.10 streaming LZAV plugin (Win64 & Linux)
 * Built on avaneev/lzav v7.2 (MIT License) with chunked raw-fallback framing.
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "../cls_crc32.h"
#include "lzav.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define LZAV_CLS_MAGIC_0 'L'
#define LZAV_CLS_MAGIC_1 'Z'
#define LZAV_CLS_MAGIC_2 'A'
#define LZAV_CLS_MAGIC_3 'V'
#define LZAV_CLS_FMT_VER_V1 1U
#define LZAV_CLS_FMT_VER 2U
#define LZAV_CLS_MIN_BLK 65536U
#define LZAV_CLS_MAX_BLK (64U * 1024U * 1024U)
#define LZAV_CLS_STORED_BIT 0x80000000U

typedef struct {
  int hi;            /* 0 = lzav_compress_default (fast), 1 = lzav_compress_hi */
  uint32_t blk_size; /* chunk size in [64 KiB, 64 MiB] (default 4 MiB) */
} LzavOpts;

static void write_le32(uint8_t *dst, uint32_t v) {
  dst[0] = (uint8_t)(v & 0xffu);
  dst[1] = (uint8_t)((v >> 8) & 0xffu);
  dst[2] = (uint8_t)((v >> 16) & 0xffu);
  dst[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t read_le32(const uint8_t *src) {
  return (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
         ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

static int parse_lzav_blk(const char *s, uint32_t *out) {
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
    if (mul == 0 || v > (uint64_t)LZAV_CLS_MAX_BLK / mul + 1ULL)
      return 0;
    bytes = v * mul;
  }

  if (bytes < LZAV_CLS_MIN_BLK || bytes > LZAV_CLS_MAX_BLK)
    return 0;
  *out = (uint32_t)bytes;
  return 1;
}

static int parse_lzav_opts(const char *param_str, LzavOpts *opts) {
  opts->hi = 0;
  opts->blk_size = 4U * 1024U * 1024U;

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

    if (strcmp(tok, "hi") == 0 || strcmp(tok, "m=hi") == 0 ||
        strcmp(tok, "max") == 0 || strcmp(tok, "l=2") == 0 ||
        strcmp(tok, "l2") == 0 || strcmp(tok, "2") == 0) {
      opts->hi = 1;
    } else if (strcmp(tok, "fast") == 0 || strcmp(tok, "default") == 0 ||
               strcmp(tok, "m=default") == 0 || strcmp(tok, "l=1") == 0 ||
               strcmp(tok, "l1") == 0 || strcmp(tok, "1") == 0) {
      opts->hi = 0;
    } else if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_lzav_blk(tok + 2, &opts->blk_size))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_lzav_blk(tok + 1, &opts->blk_size))
        return 0;
    } else {
      return 0;
    }
  }
  return 1;
}

static int cls_read_exact(CLS_CALLBACK callback, void *instance, uint8_t *dst,
                          size_t need, size_t *got_out) {
  size_t total = 0;
  while (total < need) {
    int want = (need - total > 65536u) ? 65536 : (int)(need - total);
    int r = callback(instance, CLS_PARTIAL_READ, dst + total, want);
    if (r < 0) {
      *got_out = total;
      return r;
    }
    if (r == 0)
      break;
    total += (size_t)r;
  }
  *got_out = total;
  return CLS_OK;
}

static int cls_write_all(CLS_CALLBACK callback, void *instance,
                         const uint8_t *src, size_t len) {
  size_t off = 0;
  while (off < len) {
    int chunk = (len - off > 1048576u) ? 1048576 : (int)(len - off);
    int w = callback(instance, CLS_FULL_WRITE, (void *)(src + off), chunk);
    if (w != chunk)
      return (w < 0) ? w : CLS_ERROR_WRITE;
    off += (size_t)chunk;
  }
  return CLS_OK;
}

static int cls_lzav_compress(CLS_CALLBACK callback, void *instance) {
  char param_str[CLS_MAX_PARAMSTR_SIZE];
  param_str[0] = '\0';
  int prc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
    return prc;

  LzavOpts opts;
  if (!parse_lzav_opts(param_str, &opts))
    return CLS_ERROR_INVALID_COMPRESSOR;

  int max_comp = opts.hi ? lzav_compress_bound_hi((int)opts.blk_size)
                         : lzav_compress_bound((int)opts.blk_size);
  if (max_comp <= 0 || (uint32_t)max_comp < opts.blk_size)
    max_comp = (int)opts.blk_size + 4096;

  uint8_t *in_buf = (uint8_t *)malloc(opts.blk_size);
  uint8_t *out_buf = (uint8_t *)malloc((size_t)max_comp);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  uint8_t hdr[9] = {LZAV_CLS_MAGIC_0, LZAV_CLS_MAGIC_1, LZAV_CLS_MAGIC_2,
                    LZAV_CLS_MAGIC_3, LZAV_CLS_FMT_VER, 0, 0, 0, 0};
  write_le32(hdr + 5, opts.blk_size);
  rc = cls_write_all(callback, instance, hdr, sizeof(hdr));
  if (rc != CLS_OK)
    goto cleanup;

  for (;;) {
    size_t got = 0;
    rc = cls_read_exact(callback, instance, in_buf, opts.blk_size, &got);
    if (rc != CLS_OK)
      goto cleanup;
    if (got == 0)
      break;

    uint32_t raw_crc = cls_crc32_ieee(0u, in_buf, got);
    int clen = opts.hi
                   ? lzav_compress_hi(in_buf, out_buf, (int)got, max_comp)
                   : lzav_compress_default(in_buf, out_buf, (int)got, max_comp);

    if (clen > 0 && (size_t)clen < got) {
      uint8_t blk_hdr[16];
      uint32_t comp_crc = cls_crc32_ieee(0u, out_buf, (size_t)clen);
      write_le32(blk_hdr, (uint32_t)got);
      write_le32(blk_hdr + 4, (uint32_t)clen);
      write_le32(blk_hdr + 8, raw_crc);
      write_le32(blk_hdr + 12, comp_crc);
      rc = cls_write_all(callback, instance, blk_hdr, sizeof(blk_hdr));
      if (rc != CLS_OK)
        goto cleanup;
      rc = cls_write_all(callback, instance, out_buf, (size_t)clen);
    } else {
      /* Store incompressible chunk verbatim with zero expansion */
      uint8_t blk_hdr[12];
      write_le32(blk_hdr, (uint32_t)got);
      write_le32(blk_hdr + 4, (uint32_t)got | LZAV_CLS_STORED_BIT);
      write_le32(blk_hdr + 8, raw_crc);
      rc = cls_write_all(callback, instance, blk_hdr, sizeof(blk_hdr));
      if (rc != CLS_OK)
        goto cleanup;
      rc = cls_write_all(callback, instance, in_buf, got);
    }
    if (rc != CLS_OK)
      goto cleanup;
  }

  /* Explicit EOF terminator block (orig_len = 0) */
  {
    uint8_t eof_blk[4] = {0, 0, 0, 0};
    rc = cls_write_all(callback, instance, eof_blk, sizeof(eof_blk));
  }

cleanup:
  free(in_buf);
  free(out_buf);
  return rc;
}

static int cls_lzav_decompress(CLS_CALLBACK callback, void *instance) {
  uint8_t hdr[9];
  size_t got = 0;
  int rc = cls_read_exact(callback, instance, hdr, sizeof(hdr), &got);
  if (rc != CLS_OK)
    return rc;
  if (got != sizeof(hdr) || hdr[0] != LZAV_CLS_MAGIC_0 ||
      hdr[1] != LZAV_CLS_MAGIC_1 || hdr[2] != LZAV_CLS_MAGIC_2 ||
      hdr[3] != LZAV_CLS_MAGIC_3 ||
      (hdr[4] != LZAV_CLS_FMT_VER_V1 && hdr[4] != LZAV_CLS_FMT_VER))
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  const int has_crc = (hdr[4] == LZAV_CLS_FMT_VER);

  uint32_t blk_size = read_le32(hdr + 5);
  if (blk_size < LZAV_CLS_MIN_BLK || blk_size > LZAV_CLS_MAX_BLK)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint8_t *in_buf = (uint8_t *)malloc(blk_size);
  uint8_t *out_buf = (uint8_t *)malloc(blk_size);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  for (;;) {
    uint8_t orig_bytes[4];
    size_t ogot = 0;
    rc = cls_read_exact(callback, instance, orig_bytes, 4, &ogot);
    if (rc != CLS_OK)
      goto cleanup;
    if (ogot != 4) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    uint32_t orig_len = read_le32(orig_bytes);
    if (orig_len == 0) {
      uint8_t extra = 0;
      int er = callback(instance, CLS_PARTIAL_READ, &extra, 1);
      if (er < 0)
        rc = er;
      else if (er > 0)
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      else
        rc = CLS_OK;
      break;
    }
    if (orig_len > blk_size) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    uint8_t comp_bytes[4];
    size_t cgot = 0;
    rc = cls_read_exact(callback, instance, comp_bytes, 4, &cgot);
    if (rc != CLS_OK)
      goto cleanup;
    if (cgot != 4) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    uint32_t comp_word = read_le32(comp_bytes);
    int stored = (comp_word & LZAV_CLS_STORED_BIT) != 0;
    uint32_t comp_len = comp_word & ~LZAV_CLS_STORED_BIT;
    if (comp_len == 0 || comp_len > blk_size) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }
    if (stored && comp_len != orig_len) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    uint32_t expected_raw_crc = 0u;
    uint32_t expected_comp_crc = 0u;
    if (has_crc) {
      uint8_t crc_bytes[8];
      size_t crc_want = stored ? 4u : 8u;
      size_t crc_got = 0;
      rc = cls_read_exact(callback, instance, crc_bytes, crc_want, &crc_got);
      if (rc != CLS_OK)
        goto cleanup;
      if (crc_got != crc_want) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      expected_raw_crc = read_le32(crc_bytes);
      if (!stored)
        expected_comp_crc = read_le32(crc_bytes + 4);
    }

    size_t pgot = 0;
    rc = cls_read_exact(callback, instance, in_buf, comp_len, &pgot);
    if (rc != CLS_OK)
      goto cleanup;
    if (pgot != comp_len) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    if (stored) {
      if (has_crc && cls_crc32_ieee(0u, in_buf, orig_len) != expected_raw_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      rc = cls_write_all(callback, instance, in_buf, orig_len);
    } else {
      if (has_crc && cls_crc32_ieee(0u, in_buf, comp_len) != expected_comp_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      int dec = lzav_decompress(in_buf, out_buf, (int)comp_len, (int)orig_len);
      if (dec < 0 || (uint32_t)dec != orig_len) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      if (has_crc && cls_crc32_ieee(0u, out_buf, orig_len) != expected_raw_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      rc = cls_write_all(callback, instance, out_buf, orig_len);
    }
    if (rc != CLS_OK)
      goto cleanup;
  }

cleanup:
  free(in_buf);
  free(out_buf);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"cls.lzav.70", 0);
    callback(instance, CLS_VERSION, (void *)"7.2.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"LZAV fast high-ratio LZ77 compressor (v7.2)", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mlzav[:m=default|hi][:l=1|2][:b=size]", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    return CLS_OK;

  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;

  case CLS_PREPARE_METHOD: {
    char param_str[CLS_MAX_PARAMSTR_SIZE];
    param_str[0] = '\0';
    int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;

    LzavOpts opts;
    if (!parse_lzav_opts(param_str, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    uint64_t cmem = (uint64_t)opts.blk_size * 2ULL + (8ULL << 20);
    uint64_t dmem = (uint64_t)opts.blk_size * 2ULL + (1ULL << 20);
    if (cmem > (uint64_t)INT_MAX) cmem = (uint64_t)INT_MAX;
    if (dmem > (uint64_t)INT_MAX) dmem = (uint64_t)INT_MAX;
    callback(instance, CLS_MEMORY, NULL, (int)cmem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)dmem);
    return CLS_OK;
  }

  case CLS_COMPRESS:
    return cls_lzav_compress(callback, instance);

  case CLS_DECOMPRESS:
    return cls_lzav_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

