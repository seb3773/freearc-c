/*
 * cls-zlib.c - 64-bit FreeArc CLS v0.10 streaming zlib plugin (Windows x64 & Linux)
 * Built on zlib-turbo v1.2.3 (based on zlib v1.4, RFC 1950 streaming inflate/deflate).
 */

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "zlib.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

typedef struct {
  int level;       /* 0..9, default 6 */
  int mem_level;   /* 1..9, default 8 */
  int window_bits; /* 8..15, default 15 */
  int strategy;    /* Z_DEFAULT_STRATEGY..Z_FIXED */
} ZlibOpts;

static voidpf cls_zalloc(voidpf opaque, uInt items, uInt size) {
  (void)opaque;
  if (size != 0 && (size_t)items > SIZE_MAX / (size_t)size)
    return Z_NULL;
  size_t total = (size_t)items * (size_t)size;
  return calloc(1, total ? total : 1);
}

static void cls_zfree(voidpf opaque, voidpf address) {
  (void)opaque;
  free(address);
}

static int parse_int_range(const char *s, int lo, int hi, int *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  long v = strtol(s, &endp, 10);
  if (endp == s || *endp != '\0' || v < lo || v > hi)
    return 0;
  *out = (int)v;
  return 1;
}

static int parse_strategy(const char *s, int *out) {
  if (!s || !*s)
    return 0;
  if (strcmp(s, "default") == 0)
    *out = Z_DEFAULT_STRATEGY;
  else if (strcmp(s, "filtered") == 0)
    *out = Z_FILTERED;
  else if (strcmp(s, "huffman") == 0 || strcmp(s, "huff") == 0)
    *out = Z_HUFFMAN_ONLY;
  else if (strcmp(s, "rle") == 0)
    *out = Z_RLE;
  else if (strcmp(s, "fixed") == 0)
    *out = Z_FIXED;
  else
    return 0;
  return 1;
}

static int parse_zlib_opts(const char *param_str, ZlibOpts *opts) {
  opts->level = 6;
  opts->mem_level = 8;
  opts->window_bits = 15;
  opts->strategy = Z_DEFAULT_STRATEGY;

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

    if (strncmp(tok, "l=", 2) == 0 ||
        (tok[0] == 'l' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      if (!parse_int_range(val, 0, 9, &opts->level))
        return 0;
    } else if (isdigit((unsigned char)tok[0]) && tok[1] == '\0') {
      opts->level = tok[0] - '0';
    } else if (strncmp(tok, "m=", 2) == 0 || strncmp(tok, "mem=", 4) == 0 ||
               (tok[0] == 'm' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[0] == 'm' && tok[1] == 'e') ? (tok + 4)
                        : (tok[1] == '=')                ? (tok + 2)
                                                         : (tok + 1);
      if (!parse_int_range(val, 1, 9, &opts->mem_level))
        return 0;
    } else if (strncmp(tok, "w=", 2) == 0 ||
               (tok[0] == 'w' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      if (!parse_int_range(val, 8, 15, &opts->window_bits))
        return 0;
    } else if (strncmp(tok, "s=", 2) == 0) {
      if (!parse_strategy(tok + 2, &opts->strategy))
        return 0;
    } else if (strncmp(tok, "strategy=", 9) == 0) {
      if (!parse_strategy(tok + 9, &opts->strategy))
        return 0;
    } else {
      return 0;
    }
  }
  return 1;
}

static int cls_zlib_compress(CLS_CALLBACK callback, void *instance,
                             const ZlibOpts *opts) {
  const uInt in_cap = 256 * 1024;
  const uInt out_cap = 256 * 1024;
  Bytef *in_buf = (Bytef *)malloc(in_cap);
  Bytef *out_buf = (Bytef *)malloc(out_cap);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  z_stream zs;
  memset(&zs, 0, sizeof(zs));
  zs.zalloc = cls_zalloc;
  zs.zfree = cls_zfree;

  int zrc = deflateInit2(&zs, opts->level, Z_DEFLATED, opts->window_bits,
                         opts->mem_level, opts->strategy);
  if (zrc != Z_OK) {
    free(in_buf);
    free(out_buf);
    return (zrc == Z_MEM_ERROR) ? CLS_ERROR_NOT_ENOUGH_MEMORY
                                : CLS_ERROR_INVALID_COMPRESSOR;
  }

  int rc = CLS_OK;
  for (;;) {
    int n = callback(instance, CLS_PARTIAL_READ, in_buf, (int)in_cap);
    if (n < 0) {
      rc = n;
      goto cleanup;
    }
    if (n == 0)
      break;

    zs.next_in = in_buf;
    zs.avail_in = (uInt)n;
    while (zs.avail_in > 0) {
      zs.next_out = out_buf;
      zs.avail_out = out_cap;
      zrc = deflate(&zs, Z_NO_FLUSH);
      if (zrc == Z_STREAM_ERROR) {
        rc = CLS_ERROR_GENERAL;
        goto cleanup;
      }
      uInt have = out_cap - zs.avail_out;
      if (have > 0) {
        int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)have);
        if (w != (int)have) {
          rc = (w < 0) ? w : CLS_ERROR_WRITE;
          goto cleanup;
        }
      }
    }
  }

  zs.next_in = Z_NULL;
  zs.avail_in = 0;
  for (;;) {
    zs.next_out = out_buf;
    zs.avail_out = out_cap;
    zrc = deflate(&zs, Z_FINISH);
    if (zrc == Z_STREAM_ERROR) {
      rc = CLS_ERROR_GENERAL;
      goto cleanup;
    }
    uInt have = out_cap - zs.avail_out;
    if (have > 0) {
      int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)have);
      if (w != (int)have) {
        rc = (w < 0) ? w : CLS_ERROR_WRITE;
        goto cleanup;
      }
    }
    if (zrc == Z_STREAM_END)
      break;
    if (zrc != Z_OK && have == 0) {
      rc = CLS_ERROR_GENERAL;
      goto cleanup;
    }
  }

cleanup:
  deflateEnd(&zs);
  free(in_buf);
  free(out_buf);
  return rc;
}

static int cls_zlib_decompress(CLS_CALLBACK callback, void *instance) {
  const uInt in_cap = 256 * 1024;
  const uInt out_cap = 256 * 1024;
  Bytef *in_buf = (Bytef *)malloc(in_cap);
  Bytef *out_buf = (Bytef *)malloc(out_cap);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  z_stream zs;
  memset(&zs, 0, sizeof(zs));
  zs.zalloc = cls_zalloc;
  zs.zfree = cls_zfree;

  int zrc = inflateInit2(&zs, 15);
  if (zrc != Z_OK) {
    free(in_buf);
    free(out_buf);
    return (zrc == Z_MEM_ERROR) ? CLS_ERROR_NOT_ENOUGH_MEMORY
                                : CLS_ERROR_GENERAL;
  }

  int rc = CLS_OK;
  int saw_input = 0;
  int stream_ended = 0;

  for (;;) {
    int n = callback(instance, CLS_PARTIAL_READ, in_buf, (int)in_cap);
    if (n < 0) {
      rc = n;
      goto cleanup;
    }
    if (n == 0) {
      if (!saw_input || !stream_ended)
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      break;
    }
    saw_input = 1;
    if (stream_ended) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    zs.next_in = in_buf;
    zs.avail_in = (uInt)n;
    while (zs.avail_in > 0) {
      zs.next_out = out_buf;
      zs.avail_out = out_cap;
      zrc = inflate(&zs, Z_NO_FLUSH);
      if (zrc == Z_NEED_DICT || zrc == Z_DATA_ERROR || zrc == Z_STREAM_ERROR) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      if (zrc == Z_MEM_ERROR) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }
      uInt have = out_cap - zs.avail_out;
      if (have > 0) {
        int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)have);
        if (w != (int)have) {
          rc = (w < 0) ? w : CLS_ERROR_WRITE;
          goto cleanup;
        }
      }
      if (zrc == Z_STREAM_END) {
        stream_ended = 1;
        if (zs.avail_in > 0) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto cleanup;
        }
        break;
      }
      if (zrc == Z_BUF_ERROR && have == 0)
        break;
    }
  }

cleanup:
  inflateEnd(&zs);
  free(in_buf);
  free(out_buf);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"zlib.zlib.net", 0);
    callback(instance, CLS_VERSION, (void *)ZLIB_VERSION, 0);
    (void)callback(instance, CLS_DESC, (void *)"zlib-turbo (RFC 1950 zlib) stream compressor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mzlib[:l=0..9][:w=8..15][:strategy=default|filtered|huffman|rle|fixed][:m=1..9]", 0);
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
    ZlibOpts opts;
    if (!parse_zlib_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    int eff_comp_wb = opts.window_bits < 9 ? 9 : opts.window_bits;
    int comp_mem = (1 << (eff_comp_wb + 2)) + (1 << (opts.mem_level + 9)) +
                   512 * 1024 + 8192;
    int dec_mem = (1 << 15) + 512 * 1024 + 8192;
    callback(instance, CLS_MEMORY, NULL, comp_mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, dec_mem);
    callback(instance, CLS_BLOCK, NULL, 256 * 1024);
    return CLS_OK;
  }
  case CLS_COMPRESS: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    ZlibOpts opts;
    if (!parse_zlib_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_zlib_compress(callback, instance, &opts);
  }
  case CLS_DECOMPRESS:
    return cls_zlib_decompress(callback, instance);
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

