/*
 * cls-bzip3.c - 64-bit FreeArc CLS v0.10 streaming BZip3 plugin (Win64 & Linux)
 * Built on official iczelia/bzip3 v1.5.5 (LGPL-3.0-or-later) using the
 * standard BZ3v1 framing format.
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "libbz3.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define BZ3_MIN_BLOCK (65 * 1024)
#define BZ3_MAX_BLOCK (511 * 1024 * 1024)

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

static int level_to_block_size(int lvl) {
  static const int tbl[9] = {
      1 * 1048576,  2 * 1048576,  4 * 1048576,
      8 * 1048576,  12 * 1048576, 16 * 1048576,
      32 * 1048576, 48 * 1048576, 64 * 1048576};
  return tbl[lvl - 1];
}

static int parse_int_in_range(const char *s, int lo, int hi, int *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  long v = strtol(s, &endp, 10);
  if (endp == s || *endp != '\0' || v < lo || v > hi)
    return 0;
  *out = (int)v;
  return 1;
}

static int parse_bz3_block_size(const char *s, int *out_bytes) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;

  uint64_t bytes = 0;
  if (*endp == '\0') {
    /* Bare number in b=<N> means N MiB (matching bzip3 CLI -b N) */
    if (v < 1ULL || v > 511ULL)
      return 0;
    bytes = v * 1048576ULL;
  } else {
    char u0 = (char)tolower((unsigned char)endp[0]);
    char u1 = (char)tolower((unsigned char)endp[1]);
    int valid_unit = 0;
    uint64_t mul = 1;
    if ((u0 == 'k' || u0 == 'm') && (endp[1] == '\0' || (u1 == 'b' && endp[2] == '\0'))) {
      mul = (u0 == 'k') ? 1024ULL : 1048576ULL;
      valid_unit = 1;
    } else if (u0 == 'b' && endp[1] == '\0') {
      mul = 1ULL;
      valid_unit = 1;
    }
    if (!valid_unit || v > (uint64_t)BZ3_MAX_BLOCK / mul + 1ULL)
      return 0;
    bytes = v * mul;
  }

  if (bytes < (uint64_t)BZ3_MIN_BLOCK || bytes > (uint64_t)BZ3_MAX_BLOCK)
    return 0;
  *out_bytes = (int)bytes;
  return 1;
}

static int parse_bzip3_opts(const char *param_str, int *block_size) {
  *block_size = 16 * 1048576; /* 16 MiB default (same as bzip3 CLI) */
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

    if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_bz3_block_size(tok + 2, block_size))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_bz3_block_size(tok + 1, block_size))
        return 0;
    } else if (strncmp(tok, "l=", 2) == 0) {
      int lvl = 0;
      if (!parse_int_in_range(tok + 2, 1, 9, &lvl))
        return 0;
      *block_size = level_to_block_size(lvl);
    } else if (tok[0] == 'l' && isdigit((unsigned char)tok[1])) {
      int lvl = 0;
      if (!parse_int_in_range(tok + 1, 1, 9, &lvl))
        return 0;
      *block_size = level_to_block_size(lvl);
    } else if (isdigit((unsigned char)tok[0])) {
      int lvl = 0;
      if (!parse_int_in_range(tok, 1, 9, &lvl))
        return 0;
      *block_size = level_to_block_size(lvl);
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

static int estimate_bz3_mem(int block_size) {
  size_t est = bz3_min_memory_needed(block_size) + bz3_bound((size_t)block_size);
  if (est > (size_t)INT_MAX)
    est = (size_t)INT_MAX;
  return (int)est;
}

static int cls_bzip3_compress(CLS_CALLBACK callback, void *instance) {
  char param_str[CLS_MAX_PARAMSTR_SIZE];
  param_str[0] = '\0';
  int prc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
    return prc;

  int block_size = 0;
  if (!parse_bzip3_opts(param_str, &block_size))
    return CLS_ERROR_INVALID_COMPRESSOR;

  struct bz3_state *state = bz3_new(block_size);
  if (!state)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  size_t buf_cap = bz3_bound((size_t)block_size);
  uint8_t *buf = (uint8_t *)malloc(buf_cap);
  if (!buf) {
    bz3_free(state);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  uint8_t hdr[9];
  memcpy(hdr, "BZ3v1", 5);
  write_le32(hdr + 5, (uint32_t)block_size);
  rc = cls_write_all(callback, instance, hdr, sizeof(hdr));
  if (rc != CLS_OK)
    goto cleanup;

  for (;;) {
    size_t got = 0;
    rc = cls_read_exact(callback, instance, buf, (size_t)block_size, &got);
    if (rc != CLS_OK)
      goto cleanup;
    if (got == 0)
      break;

    int32_t comp_sz = bz3_encode_block(state, buf, (int32_t)got);
    if (comp_sz < 0) {
      rc = CLS_ERROR_GENERAL;
      goto cleanup;
    }

    uint8_t blk_hdr[8];
    write_le32(blk_hdr, (uint32_t)comp_sz);
    write_le32(blk_hdr + 4, (uint32_t)got);
    rc = cls_write_all(callback, instance, blk_hdr, sizeof(blk_hdr));
    if (rc != CLS_OK)
      goto cleanup;
    rc = cls_write_all(callback, instance, buf, (size_t)comp_sz);
    if (rc != CLS_OK)
      goto cleanup;
  }

cleanup:
  free(buf);
  bz3_free(state);
  return rc;
}

static int cls_read_exact_incremental(CLS_CALLBACK callback, void *instance,
                                      uint8_t **buf_out, size_t need) {
  size_t cap = (need < 65536u) ? need : 65536u;
  if (cap == 0)
    cap = 1u;
  uint8_t *buf = (uint8_t *)malloc(cap);
  if (!buf)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  size_t total = 0;
  while (total < need) {
    if (total == cap) {
      size_t ncap = (cap > need / 2u) ? need : cap * 2u;
      uint8_t *nb = (uint8_t *)realloc(buf, ncap);
      if (!nb) {
        free(buf);
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      buf = nb;
      cap = ncap;
    }
    size_t rem = need - total;
    size_t space = cap - total;
    size_t want = rem < space ? rem : space;
    if (want > 65536u)
      want = 65536u;
    int r = callback(instance, CLS_PARTIAL_READ, buf + total, (int)want);
    if (r < 0) {
      free(buf);
      return r;
    }
    if (r == 0) {
      free(buf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    total += (size_t)r;
  }
  *buf_out = buf;
  return CLS_OK;
}

static int cls_bzip3_decompress(CLS_CALLBACK callback, void *instance) {
  uint8_t hdr[9];
  size_t got = 0;
  int rc = cls_read_exact(callback, instance, hdr, sizeof(hdr), &got);
  if (rc != CLS_OK)
    return rc;
  if (got != sizeof(hdr) || memcmp(hdr, "BZ3v1", 5) != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint32_t blk_u = read_le32(hdr + 5);
  if (blk_u < (uint32_t)BZ3_MIN_BLOCK || blk_u > (uint32_t)BZ3_MAX_BLOCK)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  int32_t block_size = (int32_t)blk_u;
  size_t buf_cap = bz3_bound((size_t)block_size);

  struct bz3_state *state = NULL;
  uint8_t *buf = NULL;
  int first = 1;

  for (;;) {
    uint8_t blk_hdr[8];
    size_t hdr_got = 0;
    rc = cls_read_exact(callback, instance, blk_hdr, 4, &hdr_got);
    if (rc != CLS_OK)
      goto cleanup;
    if (hdr_got == 0) {
      rc = CLS_OK;
      break;
    }
    if (hdr_got != 4) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }
    size_t orig_got = 0;
    rc = cls_read_exact(callback, instance, blk_hdr + 4, 4, &orig_got);
    if (rc != CLS_OK)
      goto cleanup;
    if (orig_got != 4) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    uint32_t comp_u = read_le32(blk_hdr);
    uint32_t orig_u = read_le32(blk_hdr + 4);
    if (comp_u < 9U || comp_u > (uint32_t)buf_cap || orig_u == 0U ||
        orig_u > (uint32_t)block_size) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    if (first) {
      /* Read first block payload incrementally BEFORE allocating bz3_state,
       * so a forged 9-byte/17-byte header claiming 511 MiB cannot OOM. */
      uint8_t *first_buf = NULL;
      rc = cls_read_exact_incremental(callback, instance, &first_buf,
                                      (size_t)comp_u);
      if (rc != CLS_OK)
        goto cleanup;
      state = bz3_new(block_size);
      if (!state) {
        free(first_buf);
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }
      buf = (uint8_t *)malloc(buf_cap);
      if (!buf) {
        free(first_buf);
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }
      memcpy(buf, first_buf, (size_t)comp_u);
      free(first_buf);
      first = 0;
    } else {
      size_t payload_got = 0;
      rc = cls_read_exact(callback, instance, buf, (size_t)comp_u, &payload_got);
      if (rc != CLS_OK)
        goto cleanup;
      if (payload_got != (size_t)comp_u) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
    }
    if (comp_u < 17U)
      memset(buf + comp_u, 0, 17U - (size_t)comp_u);

    if (bz3_decode_block(state, buf, buf_cap, (int32_t)comp_u,
                         (int32_t)orig_u) < 0) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    rc = cls_write_all(callback, instance, buf, (size_t)orig_u);
    if (rc != CLS_OK)
      goto cleanup;
  }

cleanup:
  free(buf);
  if (state)
    bz3_free(state);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"cls.bzip3.155", 0);
    callback(instance, CLS_VERSION, (void *)"1.5.5", 0);
    (void)callback(instance, CLS_DESC, (void *)"BWT + LZP + range-coded compressor (bzip3)", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mbzip3[:b=65k..511m]  (default b=16m)", 0);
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

    int block_size = 0;
    if (!parse_bzip3_opts(param_str, &block_size))
      return CLS_ERROR_INVALID_COMPRESSOR;

    int mem = estimate_bz3_mem(block_size);
    callback(instance, CLS_MEMORY, NULL, mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, mem);
    return CLS_OK;
  }

  case CLS_COMPRESS:
    return cls_bzip3_compress(callback, instance);

  case CLS_DECOMPRESS:
    return cls_bzip3_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

