/*
 * cls-zstd.c - 64-bit FreeArc CLS v0.10 streaming Zstandard plugin (Windows x64 & Linux)
 * Built on Zstandard v1.5.7 streaming API.
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "zstd.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

typedef struct {
  int level;      /* 1..22 (default 3) */
  int window_log; /* 0 (auto) or 10..30 */
  int hash_log;   /* 0 (auto) or 6..30 */
  int chain_log;  /* 0 (auto) or 6..29 */
  int strategy;   /* 0 (auto) or ZSTD_strategy 1..9 */
  int ldm;        /* -1 (auto), 0, or 1 */
  int threads;    /* 0 (auto) or explicit worker count */
} ZstdOpts;

static int parse_strategy_val(const char *s) {
  if (strcmp(s, "fast") == 0) return (int)ZSTD_fast;
  if (strcmp(s, "dfast") == 0) return (int)ZSTD_dfast;
  if (strcmp(s, "greedy") == 0) return (int)ZSTD_greedy;
  if (strcmp(s, "lazy") == 0) return (int)ZSTD_lazy;
  if (strcmp(s, "lazy2") == 0) return (int)ZSTD_lazy2;
  if (strcmp(s, "btlazy2") == 0) return (int)ZSTD_btlazy2;
  if (strcmp(s, "btopt") == 0) return (int)ZSTD_btopt;
  if (strcmp(s, "btultra") == 0) return (int)ZSTD_btultra;
  if (strcmp(s, "btultra2") == 0) return (int)ZSTD_btultra2;
  return -1;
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

static int parse_zstd_opts(const char *param_str, ZstdOpts *opts) {
  opts->level = 3;
  opts->window_log = 0;
  opts->hash_log = 0;
  opts->chain_log = 0;
  opts->strategy = 0;
  opts->ldm = -1;
  opts->threads = 0;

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

    if (strcmp(tok, "ldm") == 0 || strcmp(tok, "ldm=1") == 0) {
      opts->ldm = 1;
    } else if (strcmp(tok, "ldm=0") == 0 || strcmp(tok, "ldm-") == 0) {
      opts->ldm = 0;
    } else if (strncmp(tok, "l=", 2) == 0) {
      if (!parse_int_in_range(tok + 2, 1, 22, &opts->level))
        return 0;
    } else if (tok[0] == 'l' && isdigit((unsigned char)tok[1])) {
      if (!parse_int_in_range(tok + 1, 1, 22, &opts->level))
        return 0;
    } else if (isdigit((unsigned char)tok[0])) {
      if (!parse_int_in_range(tok, 1, 22, &opts->level))
        return 0;
    } else if (strncmp(tok, "ws=", 3) == 0) {
      if (!parse_int_in_range(tok + 3, 10, 30, &opts->window_log))
        return 0;
    } else if (strncmp(tok, "hs=", 3) == 0) {
      if (!parse_int_in_range(tok + 3, 6, 30, &opts->hash_log))
        return 0;
    } else if (strncmp(tok, "cs=", 3) == 0) {
      if (!parse_int_in_range(tok + 3, 6, 29, &opts->chain_log))
        return 0;
    } else if (strncmp(tok, "strategy=", 9) == 0) {
      int st = parse_strategy_val(tok + 9);
      if (st < 0)
        return 0;
      opts->strategy = st;
    } else if (strncmp(tok, "t=", 2) == 0) {
      if (!parse_int_in_range(tok + 2, 0, 256, &opts->threads))
        return 0;
    } else if (strncmp(tok, "threads=", 8) == 0) {
      if (!parse_int_in_range(tok + 8, 0, 256, &opts->threads))
        return 0;
    } else {
      return 0;
    }
  }
  return 1;
}

static int apply_cctx_params(ZSTD_CCtx *cctx, const ZstdOpts *opts) {
  if (ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_compressionLevel,
                                          opts->level)))
    return 0;
  if (ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_checksumFlag, 1)))
    return 0;
  if (opts->window_log > 0 &&
      ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_windowLog,
                                          opts->window_log)))
    return 0;
  if (opts->hash_log > 0 &&
      ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_hashLog, opts->hash_log)))
    return 0;
  if (opts->chain_log > 0 &&
      ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_chainLog,
                                          opts->chain_log)))
    return 0;
  if (opts->strategy > 0 &&
      ZSTD_isError(ZSTD_CCtx_setParameter(cctx, ZSTD_c_strategy, opts->strategy)))
    return 0;
  if (opts->ldm >= 0 &&
      ZSTD_isError(ZSTD_CCtx_setParameter(cctx,
                                          ZSTD_c_enableLongDistanceMatching,
                                          opts->ldm)))
    return 0;
#ifdef ZSTD_MULTITHREAD
  if (opts->threads > 1) {
    ZSTD_CCtx_setParameter(cctx, ZSTD_c_nbWorkers, opts->threads);
  }
#endif
  return 1;
}

static int cls_zstd_compress(CLS_CALLBACK callback, void *instance,
                             const ZstdOpts *opts) {
  ZSTD_CCtx *cctx = ZSTD_createCCtx();
  if (!cctx)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  if (!apply_cctx_params(cctx, opts)) {
    ZSTD_freeCCtx(cctx);
    return CLS_ERROR_INVALID_COMPRESSOR;
  }

  size_t in_cap = ZSTD_CStreamInSize();
  size_t out_cap = ZSTD_CStreamOutSize();
  char *in_buf = (char *)malloc(in_cap);
  char *out_buf = (char *)malloc(out_cap);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    ZSTD_freeCCtx(cctx);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  for (;;) {
    int n = callback(instance, CLS_PARTIAL_READ, in_buf, (int)in_cap);
    if (n < 0) {
      rc = n;
      goto cleanup;
    }
    ZSTD_EndDirective mode = (n == 0) ? ZSTD_e_end : ZSTD_e_continue;
    ZSTD_inBuffer input = {in_buf, (size_t)n, 0};
    int finished = 0;
    do {
      ZSTD_outBuffer output = {out_buf, out_cap, 0};
      size_t rem = ZSTD_compressStream2(cctx, &output, &input, mode);
      if (ZSTD_isError(rem)) {
        rc = CLS_ERROR_GENERAL;
        goto cleanup;
      }
      if (output.pos > 0) {
        int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)output.pos);
        if (w != (int)output.pos) {
          rc = (w < 0) ? w : CLS_ERROR_WRITE;
          goto cleanup;
        }
      }
      finished = (n == 0) ? (rem == 0) : (input.pos == input.size);
    } while (!finished);

    if (n == 0)
      break;
  }

cleanup:
  free(in_buf);
  free(out_buf);
  ZSTD_freeCCtx(cctx);
  return rc;
}

static int cls_zstd_decompress(CLS_CALLBACK callback, void *instance) {
  ZSTD_DCtx *dctx = ZSTD_createDCtx();
  if (!dctx)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  /* Allow decoding up to ws=30 (1 GiB window), matching parse_zstd_opts */
  ZSTD_DCtx_setParameter(dctx, ZSTD_d_windowLogMax, 30);

  size_t in_cap = ZSTD_DStreamInSize();
  size_t out_cap = ZSTD_DStreamOutSize();
  char *in_buf = (char *)malloc(in_cap);
  char *out_buf = (char *)malloc(out_cap);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    ZSTD_freeDCtx(dctx);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  int saw_data = 0;
  size_t last_ret = 0;

  for (;;) {
    int n = callback(instance, CLS_PARTIAL_READ, in_buf, (int)in_cap);
    if (n < 0) {
      rc = n;
      goto cleanup;
    }
    if (n == 0) {
      if (!saw_data || last_ret != 0)
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      break;
    }
    saw_data = 1;

    ZSTD_inBuffer input = {in_buf, (size_t)n, 0};
    while (input.pos < input.size) {
      ZSTD_outBuffer output = {out_buf, out_cap, 0};
      size_t ret = ZSTD_decompressStream(dctx, &output, &input);
      if (ZSTD_isError(ret)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      last_ret = ret;
      if (output.pos > 0) {
        int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)output.pos);
        if (w != (int)output.pos) {
          rc = (w < 0) ? w : CLS_ERROR_WRITE;
          goto cleanup;
        }
      }
    }
  }

cleanup:
  free(in_buf);
  free(out_buf);
  ZSTD_freeDCtx(dctx);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"zstd.facebook.com", 0);
    callback(instance, CLS_VERSION, (void *)"1.5.7", 0);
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
    ZstdOpts opts;
    if (!parse_zstd_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    int win_log = opts.window_log > 0 ? opts.window_log : 23;
    size_t win_bytes = (size_t)1 << (win_log > 28 ? 28 : win_log);
    int est_cmem = (int)(win_bytes > (size_t)(512 * 1024 * 1024)
                             ? (512 * 1024 * 1024)
                             : win_bytes);
    int est_dmem = (int)(win_bytes > (size_t)(256 * 1024 * 1024)
                             ? (256 * 1024 * 1024)
                             : win_bytes);
    callback(instance, CLS_MEMORY, NULL, est_cmem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, est_dmem);
    return CLS_OK;
  }
  case CLS_COMPRESS: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    ZstdOpts opts;
    if (!parse_zstd_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    if (opts.threads == 0) {
      int th = callback(instance, CLS_THREADS, NULL, 0);
      if (th >= 200)
        opts.threads = th / 100;
    }
    return cls_zstd_compress(callback, instance, &opts);
  }
  case CLS_DECOMPRESS:
    return cls_zstd_decompress(callback, instance);
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

