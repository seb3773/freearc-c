/*
 * cls-bitshuffle.c - 64-bit FreeArc CLS v0.10 streaming Bitshuffle filter
 * (Win64 SSE2, Linux x86_64 SSE2, Linux ARM64 NEON)
 * Built on kiyo-masui/bitshuffle (MIT License).
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bitshuffle_core.h"
#include "cls.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define BSHF_MAGIC_0 'B'
#define BSHF_MAGIC_1 'S'
#define BSHF_MAGIC_2 'H'
#define BSHF_MAGIC_3 'F'
#define BSHF_FMT_VER 1U
#define BSHF_FMT_BYTEDELTA 2U
#define BSHF_MODE_BIT 0U
#define BSHF_MODE_BYTEDELTA 1U
#define BSHF_MIN_ELEM 1U
#define BSHF_MAX_ELEM 64U
#define BSHF_MIN_BLK 65536U
#define BSHF_MAX_BLK (16U * 1024U * 1024U)
#define BSHF_DEF_BLK (1U * 1024U * 1024U)
#define BSHF_BD_SAMPLE_MAX 16384U

typedef struct {
  uint32_t mode;      /* BSHF_MODE_BIT (default) or BSHF_MODE_BYTEDELTA */
  uint32_t elem_size; /* 1..64 (bit mode default 4); 0=auto allowed in bytedelta mode */
  uint32_t blk_size;  /* chunk size [64 KiB, 16 MiB] (default 1 MiB) */
} BitshuffleOpts;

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

static int parse_uint_range(const char *s, uint32_t lo, uint32_t hi,
                            uint32_t *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long v = strtoul(s, &endp, 10);
  if (endp == s || *endp != '\0' || v < lo || v > hi)
    return 0;
  *out = (uint32_t)v;
  return 1;
}

static int parse_bshf_blk(const char *s, uint32_t *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;

  uint64_t bytes = 0;
  if (*endp == '\0') {
    if (v < 1ULL || v > 16ULL)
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
    if (mul == 0 || v > (uint64_t)BSHF_MAX_BLK / mul + 1ULL)
      return 0;
    bytes = v * mul;
  }

  if (bytes < BSHF_MIN_BLK || bytes > BSHF_MAX_BLK)
    return 0;
  *out = (uint32_t)bytes;
  return 1;
}

static uint32_t align_blk(uint32_t blk_size, uint32_t elem_size) {
  uint32_t gran = elem_size * 8U;
  uint32_t aligned = (blk_size / gran) * gran;
  if (aligned < gran)
    aligned = gran;
  return aligned;
}

static int parse_bshf_opts(const char *param_str, BitshuffleOpts *opts) {
  int elem_set = 0;
  opts->mode = BSHF_MODE_BIT;
  opts->elem_size = 4U;
  opts->blk_size = BSHF_DEF_BLK;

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

      for (char *q = tok; *q; ++q)
        *q = (char)tolower((unsigned char)*q);

      if (strcmp(tok, "mode=bit") == 0 || strcmp(tok, "bit") == 0) {
        opts->mode = BSHF_MODE_BIT;
      } else if (strcmp(tok, "mode=bytedelta") == 0 ||
                 strcmp(tok, "mode=bdelta") == 0 ||
                 strcmp(tok, "mode=bd") == 0 ||
                 strcmp(tok, "mode=struct") == 0 ||
                 strcmp(tok, "bytedelta") == 0 ||
                 strcmp(tok, "bdelta") == 0 ||
                 strcmp(tok, "bd") == 0) {
        opts->mode = BSHF_MODE_BYTEDELTA;
      } else if (strncmp(tok, "stride=", 7) == 0) {
        if (strcmp(tok + 7, "auto") == 0 || strcmp(tok + 7, "0") == 0) {
          opts->elem_size = 0U;
        } else if (!parse_uint_range(tok + 7, BSHF_MIN_ELEM, BSHF_MAX_ELEM,
                                     &opts->elem_size)) {
          return 0;
        }
        elem_set = 1;
      } else if (strncmp(tok, "e=", 2) == 0) {
        if (strcmp(tok + 2, "auto") == 0 || strcmp(tok + 2, "0") == 0) {
          opts->elem_size = 0U;
        } else if (!parse_uint_range(tok + 2, BSHF_MIN_ELEM, BSHF_MAX_ELEM,
                                     &opts->elem_size)) {
          return 0;
        }
        elem_set = 1;
      } else if (strncmp(tok, "elem=", 5) == 0) {
        if (strcmp(tok + 5, "auto") == 0 || strcmp(tok + 5, "0") == 0) {
          opts->elem_size = 0U;
        } else if (!parse_uint_range(tok + 5, BSHF_MIN_ELEM, BSHF_MAX_ELEM,
                                     &opts->elem_size)) {
          return 0;
        }
        elem_set = 1;
      } else if (tok[0] == 'e' && isdigit((unsigned char)tok[1])) {
        if (!parse_uint_range(tok + 1, BSHF_MIN_ELEM, BSHF_MAX_ELEM,
                              &opts->elem_size))
          return 0;
        elem_set = 1;
      } else if (isdigit((unsigned char)tok[0])) {
        if (!parse_uint_range(tok, BSHF_MIN_ELEM, BSHF_MAX_ELEM,
                              &opts->elem_size))
          return 0;
        elem_set = 1;
      } else if (strncmp(tok, "b=", 2) == 0) {
        if (!parse_bshf_blk(tok + 2, &opts->blk_size))
          return 0;
      } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
        if (!parse_bshf_blk(tok + 1, &opts->blk_size))
          return 0;
      } else {
        return 0;
      }
    }
  }

  if (opts->mode == BSHF_MODE_BYTEDELTA) {
    if (!elem_set)
      opts->elem_size = 0U; /* auto-detect stride 1..64 per chunk */
    if (opts->elem_size > BSHF_MAX_ELEM)
      return 0;
  } else {
    if (opts->elem_size < BSHF_MIN_ELEM || opts->elem_size > BSHF_MAX_ELEM)
      return 0;
    opts->blk_size = align_blk(opts->blk_size, opts->elem_size);
  }
  return 1;
}

static uint64_t hist_ic(const uint32_t hist[256]) {
  uint64_t sum = 0;
  for (int i = 0; i < 256; ++i) {
    uint64_t c = hist[i];
    sum += c * c;
  }
  return sum;
}

/* Auto-detect fixed record stride 1..64 using normalized byte-delta index of
 * coincidence (zero float, deterministic across all ISAs). Ascending scan with
 * >1% tie-break favors the fundamental period over harmonics (e.g. 12 over 24).
 * Returns 0 (raw passthrough) unless best stride beats raw by >= 15%. */
static uint32_t detect_bytedelta_stride(const uint8_t *buf, size_t len) {
  if (len < 128)
    return 0;
  size_t slen = (len < BSHF_BD_SAMPLE_MAX) ? len : (size_t)BSHF_BD_SAMPLE_MAX;
  uint32_t hist[256];
  memset(hist, 0, sizeof(hist));
  for (size_t i = 0; i < slen; ++i)
    hist[buf[i]]++;
  double raw_norm = (double)hist_ic(hist) / ((double)slen * (double)slen);
  double best_norm = raw_norm * 1.15;
  uint32_t best_s = 0;

  uint32_t max_s = (slen / 8U < BSHF_MAX_ELEM) ? (uint32_t)(slen / 8U) : BSHF_MAX_ELEM;
  for (uint32_t s = 1U; s <= max_s; ++s) {
    size_t n = slen - (size_t)s;
    memset(hist, 0, sizeof(hist));
    for (size_t i = (size_t)s; i < slen; ++i)
      hist[(uint8_t)(buf[i] - buf[i - (size_t)s])]++;
    double norm = (double)hist_ic(hist) / ((double)n * (double)n);
    if (norm > best_norm * (best_s == 0 ? 1.0 : 1.01)) {
      best_norm = norm;
      best_s = s;
    }
  }
  return best_s;
}

static void bytedelta_encode(const uint8_t *src, uint8_t *dst, size_t len,
                             uint32_t stride) {
  size_t rows = len / (size_t)stride;
  size_t main_bytes = rows * (size_t)stride;
  for (uint32_t col = 0; col < stride; ++col) {
    uint8_t prev = 0;
    uint8_t *out = dst + (size_t)col * rows;
    for (size_t r = 0; r < rows; ++r) {
      uint8_t v = src[r * (size_t)stride + (size_t)col];
      out[r] = (uint8_t)(v - prev);
      prev = v;
    }
  }
  if (len > main_bytes)
    memcpy(dst + main_bytes, src + main_bytes, len - main_bytes);
}

static void bytedelta_decode(const uint8_t *src, uint8_t *dst, size_t len,
                             uint32_t stride) {
  size_t rows = len / (size_t)stride;
  size_t main_bytes = rows * (size_t)stride;
  for (uint32_t col = 0; col < stride; ++col) {
    uint8_t acc = 0;
    const uint8_t *in = src + (size_t)col * rows;
    for (size_t r = 0; r < rows; ++r) {
      acc = (uint8_t)(acc + in[r]);
      dst[r * (size_t)stride + (size_t)col] = acc;
    }
  }
  if (len > main_bytes)
    memcpy(dst + main_bytes, src + main_bytes, len - main_bytes);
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

static int cls_bshf_compress(CLS_CALLBACK callback, void *instance) {
  char param_str[CLS_MAX_PARAMSTR_SIZE];
  param_str[0] = '\0';
  int prc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
    return prc;

  BitshuffleOpts opts;
  if (!parse_bshf_opts(param_str, &opts))
    return CLS_ERROR_INVALID_COMPRESSOR;

  uint8_t *in_buf = (uint8_t *)malloc(opts.blk_size);
  uint8_t *out_buf = (uint8_t *)malloc(opts.blk_size);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  uint8_t ver = (opts.mode == BSHF_MODE_BYTEDELTA) ? BSHF_FMT_BYTEDELTA : BSHF_FMT_VER;
  uint8_t hdr[10] = {BSHF_MAGIC_0, BSHF_MAGIC_1, BSHF_MAGIC_2, BSHF_MAGIC_3,
                     ver, (uint8_t)opts.elem_size, 0, 0, 0, 0};
  write_le32(hdr + 6, opts.blk_size);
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

    if (opts.mode == BSHF_MODE_BYTEDELTA) {
      uint32_t stride = (opts.elem_size == 0U)
                            ? detect_bytedelta_stride(in_buf, got)
                            : opts.elem_size;
      const uint8_t *payload = in_buf;
      if (stride > 0U && got >= (size_t)stride) {
        bytedelta_encode(in_buf, out_buf, got, stride);
        payload = out_buf;
      } else {
        stride = 0U;
      }
      uint8_t chdr[5];
      write_le32(chdr, (uint32_t)got);
      chdr[4] = (uint8_t)stride;
      rc = cls_write_all(callback, instance, chdr, 5);
      if (rc != CLS_OK)
        goto cleanup;
      rc = cls_write_all(callback, instance, payload, got);
      if (rc != CLS_OK)
        goto cleanup;
      continue;
    }

    size_t gran = (size_t)opts.elem_size * 8U;
    size_t main_elems = (got / gran) * 8U;
    size_t main_bytes = main_elems * (size_t)opts.elem_size;
    size_t tail_bytes = got - main_bytes;

    if (main_bytes > 0) {
      int64_t res = bshuf_bitshuffle(in_buf, out_buf, main_elems,
                                     (size_t)opts.elem_size, 0);
      if (res < 0) {
        rc = CLS_ERROR_GENERAL;
        goto cleanup;
      }
    }
    if (tail_bytes > 0)
      memcpy(out_buf + main_bytes, in_buf + main_bytes, tail_bytes);

    uint8_t len_le[4];
    write_le32(len_le, (uint32_t)got);
    rc = cls_write_all(callback, instance, len_le, 4);
    if (rc != CLS_OK)
      goto cleanup;
    rc = cls_write_all(callback, instance, out_buf, got);
    if (rc != CLS_OK)
      goto cleanup;
  }

  {
    uint8_t eof_le[4] = {0, 0, 0, 0};
    rc = cls_write_all(callback, instance, eof_le, 4);
  }

cleanup:
  free(in_buf);
  free(out_buf);
  return rc;
}

static int cls_bshf_decompress(CLS_CALLBACK callback, void *instance) {
  uint8_t hdr[10];
  size_t got = 0;
  int rc = cls_read_exact(callback, instance, hdr, sizeof(hdr), &got);
  if (rc != CLS_OK)
    return rc;
  if (got != sizeof(hdr) || hdr[0] != BSHF_MAGIC_0 || hdr[1] != BSHF_MAGIC_1 ||
      hdr[2] != BSHF_MAGIC_2 || hdr[3] != BSHF_MAGIC_3 ||
      (hdr[4] != BSHF_FMT_VER && hdr[4] != BSHF_FMT_BYTEDELTA))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint32_t fmt_ver = hdr[4];
  uint32_t elem_size = hdr[5];
  uint32_t blk_size = read_le32(hdr + 6);
  if (fmt_ver == BSHF_FMT_BYTEDELTA) {
    if (elem_size > BSHF_MAX_ELEM || blk_size < BSHF_MIN_BLK ||
        blk_size > BSHF_MAX_BLK)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
  } else {
    if (elem_size < BSHF_MIN_ELEM || elem_size > BSHF_MAX_ELEM ||
        blk_size < (uint32_t)elem_size * 8U || blk_size > BSHF_MAX_BLK)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
  }

  uint8_t *in_buf = (uint8_t *)malloc(blk_size);
  uint8_t *out_buf = (uint8_t *)malloc(blk_size);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  for (;;) {
    uint8_t len_le[4];
    size_t lgot = 0;
    rc = cls_read_exact(callback, instance, len_le, 4, &lgot);
    if (rc != CLS_OK)
      goto cleanup;
    if (lgot != 4) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    uint32_t chunk_len = read_le32(len_le);
    if (chunk_len == 0) {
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
    if (chunk_len > blk_size) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    uint32_t chunk_stride = 0U;
    if (fmt_ver == BSHF_FMT_BYTEDELTA) {
      uint8_t sbyte = 0;
      size_t sgot = 0;
      rc = cls_read_exact(callback, instance, &sbyte, 1, &sgot);
      if (rc != CLS_OK)
        goto cleanup;
      if (sgot != 1 || sbyte > BSHF_MAX_ELEM) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      chunk_stride = sbyte;
    }

    size_t dgot = 0;
    rc = cls_read_exact(callback, instance, in_buf, chunk_len, &dgot);
    if (rc != CLS_OK)
      goto cleanup;
    if (dgot != chunk_len) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    if (fmt_ver == BSHF_FMT_BYTEDELTA) {
      const uint8_t *out_ptr = in_buf;
      if (chunk_stride > 0U && chunk_len >= chunk_stride) {
        bytedelta_decode(in_buf, out_buf, chunk_len, chunk_stride);
        out_ptr = out_buf;
      }
      rc = cls_write_all(callback, instance, out_ptr, chunk_len);
      if (rc != CLS_OK)
        goto cleanup;
      continue;
    }

    size_t gran = (size_t)elem_size * 8U;
    size_t main_elems = ((size_t)chunk_len / gran) * 8U;
    size_t main_bytes = main_elems * (size_t)elem_size;
    size_t tail_bytes = (size_t)chunk_len - main_bytes;

    if (main_bytes > 0) {
      int64_t res = bshuf_bitunshuffle(in_buf, out_buf, main_elems,
                                       (size_t)elem_size, 0);
      if (res < 0) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
    }
    if (tail_bytes > 0)
      memcpy(out_buf + main_bytes, in_buf + main_bytes, tail_bytes);

    rc = cls_write_all(callback, instance, out_buf, chunk_len);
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
    callback(instance, CLS_ID, (void *)"cls.bitshuffle.04", 0);
    callback(instance, CLS_VERSION, (void *)"0.5.2", 0);
    (void)callback(instance, CLS_DESC, (void *)"Bit-transpose & byte-shuffle+delta filter for numeric/record arrays", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mbitshuffle[:mode=bit|bytedelta][:e=1..64][:b=64k..16m]  (aliases: bd, stride=auto|1..64, elem=<n>)", 0);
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

    BitshuffleOpts opts;
    if (!parse_bshf_opts(param_str, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    uint64_t mem = (uint64_t)opts.blk_size * 2ULL + (1ULL << 20);
    if (mem > (uint64_t)INT_MAX)
      mem = (uint64_t)INT_MAX;
    callback(instance, CLS_MEMORY, NULL, (int)mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)mem);
    return CLS_OK;
  }

  case CLS_COMPRESS:
    return cls_bshf_compress(callback, instance);

  case CLS_DECOMPRESS:
    return cls_bshf_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

