/*
 * cls-lz4.c - 64-bit FreeArc CLS v0.10 streaming LZ4 plugin (Windows x64 & Linux)
 * Built on LZ4 v1.11.1 (lz4frame streaming API).
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "lz4.h"
#include "lz4frame.h"
#include "lz4hc.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

typedef struct {
  int is_hc;
  int level;                 /* 0 for fast, 2..12 for HC */
  LZ4F_blockSizeID_t bsid;   /* 64KB, 256KB, 1MB, 4MB */
  int block_bytes;
} Lz4Opts;

static int parse_block_size(const char *s, LZ4F_blockSizeID_t *out_id,
                            int *out_bytes) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;
  while (*endp == ' ')
    endp++;
  if (*endp == 'k' || *endp == 'K') {
    v *= 1024ULL;
    endp++;
  } else if (*endp == 'm' || *endp == 'M') {
    v *= 1024ULL * 1024ULL;
    endp++;
  } else if (*endp == 'b' || *endp == 'B') {
    endp++;
  }
  if (*endp != '\0')
    return 0;

  if (v == 65536ULL) {
    *out_id = LZ4F_max64KB;
    *out_bytes = 64 * 1024;
  } else if (v == 262144ULL) {
    *out_id = LZ4F_max256KB;
    *out_bytes = 256 * 1024;
  } else if (v == 1048576ULL) {
    *out_id = LZ4F_max1MB;
    *out_bytes = 1024 * 1024;
  } else if (v == 4194304ULL) {
    *out_id = LZ4F_max4MB;
    *out_bytes = 4 * 1024 * 1024;
  } else {
    return 0;
  }
  return 1;
}

static int parse_lz4_opts(const char *param_str, Lz4Opts *opts) {
  opts->is_hc = 0;
  opts->level = 9;
  opts->bsid = LZ4F_max4MB;
  opts->block_bytes = 4 * 1024 * 1024;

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

    if (strcmp(tok, "hc") == 0 || strcmp(tok, "m=hc") == 0 ||
        strcmp(tok, "mhc") == 0) {
      opts->is_hc = 1;
    } else if (strcmp(tok, "default") == 0 || strcmp(tok, "fast") == 0 ||
               strcmp(tok, "m=default") == 0 || strcmp(tok, "mdefault") == 0) {
      opts->is_hc = 0;
    } else if (strncmp(tok, "l=", 2) == 0 ||
               (tok[0] == 'l' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      char *endp = NULL;
      long lv = strtol(val, &endp, 10);
      if (endp == val || *endp != '\0' || lv < 1 || lv > 12)
        return 0;
      opts->level = (int)lv;
      if (lv >= 2)
        opts->is_hc = 1;
    } else if (strncmp(tok, "b=", 2) == 0 ||
               (tok[0] == 'b' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      if (!parse_block_size(val, &opts->bsid, &opts->block_bytes))
        return 0;
    } else {
      return 0;
    }
  }
  return 1;
}

static int cls_lz4_compress(CLS_CALLBACK callback, void *instance,
                            const Lz4Opts *opts) {
  LZ4F_compressionContext_t ctx = NULL;
  if (LZ4F_isError(LZ4F_createCompressionContext(&ctx, LZ4F_VERSION)))
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  LZ4F_preferences_t prefs = LZ4F_INIT_PREFERENCES;
  prefs.frameInfo.blockSizeID = opts->bsid;
  prefs.frameInfo.blockMode = LZ4F_blockIndependent;
  prefs.frameInfo.contentChecksumFlag = LZ4F_contentChecksumEnabled;
  prefs.compressionLevel = opts->is_hc ? opts->level : 0;

  const int in_cap = 256 * 1024;
  size_t out_cap = LZ4F_compressBound((size_t)in_cap, &prefs);
  if (out_cap < 65536)
    out_cap = 65536;

  char *in_buf = (char *)malloc((size_t)in_cap);
  char *out_buf = (char *)malloc(out_cap);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    LZ4F_freeCompressionContext(ctx);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  size_t hdr_sz = LZ4F_compressBegin(ctx, out_buf, out_cap, &prefs);
  if (LZ4F_isError(hdr_sz)) {
    rc = CLS_ERROR_GENERAL;
    goto cleanup;
  }
  if (hdr_sz > 0) {
    int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)hdr_sz);
    if (w != (int)hdr_sz) {
      rc = (w < 0) ? w : CLS_ERROR_WRITE;
      goto cleanup;
    }
  }

  for (;;) {
    int n = callback(instance, CLS_PARTIAL_READ, in_buf, in_cap);
    if (n < 0) {
      rc = n;
      goto cleanup;
    }
    if (n == 0)
      break;
    size_t csz = LZ4F_compressUpdate(ctx, out_buf, out_cap, in_buf, (size_t)n,
                                     NULL);
    if (LZ4F_isError(csz)) {
      rc = CLS_ERROR_GENERAL;
      goto cleanup;
    }
    if (csz > 0) {
      int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)csz);
      if (w != (int)csz) {
        rc = (w < 0) ? w : CLS_ERROR_WRITE;
        goto cleanup;
      }
    }
  }

  {
    size_t esz = LZ4F_compressEnd(ctx, out_buf, out_cap, NULL);
    if (LZ4F_isError(esz)) {
      rc = CLS_ERROR_GENERAL;
      goto cleanup;
    }
    if (esz > 0) {
      int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)esz);
      if (w != (int)esz) {
        rc = (w < 0) ? w : CLS_ERROR_WRITE;
        goto cleanup;
      }
    }
  }

cleanup:
  free(in_buf);
  free(out_buf);
  LZ4F_freeCompressionContext(ctx);
  return rc;
}

static int cls_lz4_decompress(CLS_CALLBACK callback, void *instance) {
  LZ4F_decompressionContext_t dctx = NULL;
  if (LZ4F_isError(LZ4F_createDecompressionContext(&dctx, LZ4F_VERSION)))
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  const size_t in_cap = 256 * 1024;
  const size_t out_cap = 256 * 1024;
  char *in_buf = (char *)malloc(in_cap);
  char *out_buf = (char *)malloc(out_cap);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    LZ4F_freeDecompressionContext(dctx);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  int saw_frame = 0;
  size_t expect = 1;

  for (;;) {
    int n = callback(instance, CLS_PARTIAL_READ, in_buf, (int)in_cap);
    if (n < 0) {
      rc = n;
      goto cleanup;
    }
    if (n == 0) {
      if (!saw_frame || expect != 0)
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      break;
    }
    saw_frame = 1;

    size_t pos = 0;
    while (pos < (size_t)n) {
      size_t src_sz = (size_t)n - pos;
      size_t dst_sz = out_cap;
      expect = LZ4F_decompress(dctx, out_buf, &dst_sz, in_buf + pos, &src_sz,
                               NULL);
      if (LZ4F_isError(expect)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      pos += src_sz;
      if (dst_sz > 0) {
        int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)dst_sz);
        if (w != (int)dst_sz) {
          rc = (w < 0) ? w : CLS_ERROR_WRITE;
          goto cleanup;
        }
      }
      if (src_sz == 0 && dst_sz == 0 && expect != 0) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
    }
  }

cleanup:
  free(in_buf);
  free(out_buf);
  LZ4F_freeDecompressionContext(dctx);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"lz4.lz4.org", 0);
    callback(instance, CLS_VERSION, (void *)"1.11.1", 0);
    (void)callback(instance, CLS_DESC, (void *)"LZ4 / LZ4-HC fast frame compressor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mlz4[:m=default|hc][:l=1..12][:b=64k|256k|1m|4m]  (default b=4m)", 0);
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
    Lz4Opts opts;
    if (!parse_lz4_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    int mem = 2 * opts.block_bytes + 65536;
    callback(instance, CLS_MEMORY, NULL, mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, 512 * 1024);
    callback(instance, CLS_BLOCK, NULL, opts.block_bytes);
    return CLS_OK;
  }
  case CLS_COMPRESS: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    Lz4Opts opts;
    if (!parse_lz4_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_lz4_compress(callback, instance, &opts);
  }
  case CLS_DECOMPRESS:
    return cls_lz4_decompress(callback, instance);
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
