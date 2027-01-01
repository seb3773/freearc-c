/*
 * cls-lzma2.c - 64-bit FreeArc CLS v0.10 streaming LZMA2 plugin (Windows x64 & Linux)
 * Built on conor42/fast-lzma2 v1.2.1 (via YadeWira/ultra-fast-lzma2; parallel radix match-finder + XXH32 checksum, BSD-3-Clause).
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "fast-lzma2.h"
#include "fl2_errors.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

typedef struct {
  int level;        /* 1..10 (default 6) */
  int high;         /* 0 or 1 (high-compression preset table) */
  size_t dict_size; /* 0 = preset default, or FL2_DICTSIZE_MIN..FL2_DICTSIZE_MAX */
  int threads;      /* 0 = auto physical cores, or 1..FL2_MAXTHREADS */
  int overlap;      /* -1 = preset default, or 0..14 */
  int strategy;     /* -1 = preset default, or FL2_fast/FL2_opt/FL2_ultra */
} Lzma2Opts;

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

static int parse_dict_size(const char *s, size_t *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;
  while (*endp == ' ')
    endp++;
  if (*endp == 'k' || *endp == 'K') {
    if (endp[1] != '\0' || v > (unsigned long long)FL2_DICTSIZE_MAX / 1024ULL)
      return 0;
    v *= 1024ULL;
  } else if (*endp == 'm' || *endp == 'M') {
    if (endp[1] != '\0' || v > (unsigned long long)FL2_DICTSIZE_MAX / (1024ULL * 1024ULL))
      return 0;
    v *= 1024ULL * 1024ULL;
  } else if (*endp == 'g' || *endp == 'G') {
    if (endp[1] != '\0' || v > (unsigned long long)FL2_DICTSIZE_MAX / (1024ULL * 1024ULL * 1024ULL))
      return 0;
    v *= 1024ULL * 1024ULL * 1024ULL;
  } else if (*endp == '\0') {
    if (v <= 30ULL && v >= FL2_DICTLOG_MIN) {
      /* Allow log2 exponents like d=24 or d=26 */
      v = 1ULL << v;
    } else if (v <= 1024ULL) {
      /* Bare small values (1..1024) are interpreted in MiB */
      v *= 1024ULL * 1024ULL;
    }
  } else if (*endp == 'b' || *endp == 'B') {
    if (endp[1] != '\0')
      return 0;
  } else {
    return 0;
  }
  if (v < FL2_DICTSIZE_MIN || v > FL2_DICTSIZE_MAX)
    return 0;
  *out = (size_t)v;
  return 1;
}

static int parse_strategy(const char *s, int *out) {
  if (!s || !*s)
    return 0;
  if (strcmp(s, "fast") == 0)
    *out = FL2_fast;
  else if (strcmp(s, "opt") == 0)
    *out = FL2_opt;
  else if (strcmp(s, "ultra") == 0)
    *out = FL2_ultra;
  else
    return 0;
  return 1;
}

static int parse_lzma2_opts(const char *param_str, Lzma2Opts *opts) {
  opts->level = 6;
  opts->high = 0;
  opts->dict_size = 0;
  opts->threads = 0;
  opts->overlap = -1;
  opts->strategy = -1;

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

    if (strcmp(tok, "high") == 0 || strcmp(tok, "hi") == 0 ||
        strcmp(tok, "h=1") == 0) {
      opts->high = 1;
    } else if (strcmp(tok, "h=0") == 0 || strcmp(tok, "nohigh") == 0) {
      opts->high = 0;
    } else if (strcmp(tok, "ultra") == 0) {
      opts->level = 10;
      opts->high = 1;
    } else if (strcmp(tok, "max") == 0) {
      opts->level = 10;
    } else if (strncmp(tok, "l=", 2) == 0 ||
               (tok[0] == 'l' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[1] == '=') ? (tok + 2) : (tok + 1);
      if (!parse_int_range(val, 1, 10, &opts->level))
        return 0;
    } else if (isdigit((unsigned char)tok[0])) {
      if (!parse_int_range(tok, 1, 10, &opts->level))
        return 0;
    } else if (strncmp(tok, "d=", 2) == 0 || strncmp(tok, "dict=", 5) == 0 ||
               (tok[0] == 'd' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[0] == 'd' && tok[1] == 'i') ? (tok + 5)
                        : (tok[1] == '=')                ? (tok + 2)
                                                         : (tok + 1);
      if (!parse_dict_size(val, &opts->dict_size))
        return 0;
    } else if (strncmp(tok, "t=", 2) == 0 || strncmp(tok, "threads=", 8) == 0 ||
               (tok[0] == 't' && isdigit((unsigned char)tok[1]))) {
      const char *val = (tok[0] == 't' && tok[1] == 'h') ? (tok + 8)
                        : (tok[1] == '=')                ? (tok + 2)
                                                         : (tok + 1);
      if (!parse_int_range(val, 0, FL2_MAXTHREADS, &opts->threads))
        return 0;
    } else if (strncmp(tok, "ov=", 3) == 0) {
      if (!parse_int_range(tok + 3, FL2_BLOCK_OVERLAP_MIN,
                           FL2_BLOCK_OVERLAP_MAX, &opts->overlap))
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

static int apply_cstream_opts(FL2_CStream *fcs, const Lzma2Opts *opts) {
  if (FL2_isError(FL2_CStream_setParameter(fcs, FL2_p_highCompression,
                                           (size_t)opts->high)))
    return 0;
  if (FL2_isError(FL2_CStream_setParameter(fcs, FL2_p_compressionLevel,
                                           (size_t)opts->level)))
    return 0;
  if (opts->dict_size > 0 &&
      FL2_isError(FL2_CStream_setParameter(fcs, FL2_p_dictionarySize,
                                           opts->dict_size)))
    return 0;
  if (opts->overlap >= 0 &&
      FL2_isError(FL2_CStream_setParameter(fcs, FL2_p_overlapFraction,
                                           (size_t)opts->overlap)))
    return 0;
  if (opts->strategy >= 0 &&
      FL2_isError(FL2_CStream_setParameter(fcs, FL2_p_strategy,
                                           (size_t)opts->strategy)))
    return 0;
  if (FL2_isError(FL2_CStream_setParameter(fcs, FL2_p_doXXHash, 1)))
    return 0;
  return 1;
}

static int write_out_buf(CLS_CALLBACK callback, void *instance, const char *buf,
                         size_t len) {
  if (len == 0)
    return CLS_OK;
  int w = callback(instance, CLS_FULL_WRITE, (void *)buf, (int)len);
  if (w != (int)len)
    return (w < 0) ? w : CLS_ERROR_WRITE;
  return CLS_OK;
}

static int cls_lzma2_compress(CLS_CALLBACK callback, void *instance,
                              const Lzma2Opts *opts) {
  FL2_CStream *fcs = FL2_createCStreamMt((unsigned)opts->threads, 0);
  if (!fcs)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  if (!apply_cstream_opts(fcs, opts) || FL2_isError(FL2_initCStream(fcs, 0))) {
    FL2_freeCStream(fcs);
    return CLS_ERROR_INVALID_COMPRESSOR;
  }

  const size_t in_cap = 256 * 1024;
  const size_t out_cap = 256 * 1024;
  char *in_buf = (char *)malloc(in_cap);
  char *out_buf = (char *)malloc(out_cap);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    FL2_freeCStream(fcs);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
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

    FL2_inBuffer in = {in_buf, (size_t)n, 0};
    size_t res = 0;
    while (in.pos < in.size || res != 0) {
      FL2_outBuffer out = {out_buf, out_cap, 0};
      res = FL2_compressStream(fcs, &out, &in);
      if (FL2_isError(res)) {
        rc = (FL2_getErrorCode(res) == FL2_error_memory_allocation)
                 ? CLS_ERROR_NOT_ENOUGH_MEMORY
                 : CLS_ERROR_GENERAL;
        goto cleanup;
      }
      rc = write_out_buf(callback, instance, out_buf, out.pos);
      if (rc != CLS_OK)
        goto cleanup;
    }
  }

  for (;;) {
    FL2_outBuffer out = {out_buf, out_cap, 0};
    size_t rem = FL2_endStream(fcs, &out);
    if (FL2_isError(rem)) {
      rc = (FL2_getErrorCode(rem) == FL2_error_memory_allocation)
               ? CLS_ERROR_NOT_ENOUGH_MEMORY
               : CLS_ERROR_GENERAL;
      goto cleanup;
    }
    rc = write_out_buf(callback, instance, out_buf, out.pos);
    if (rc != CLS_OK)
      goto cleanup;
    if (rem == 0)
      break;
  }

cleanup:
  free(in_buf);
  free(out_buf);
  FL2_freeCStream(fcs);
  return rc;
}

static int cls_lzma2_decompress(CLS_CALLBACK callback, void *instance) {
  FL2_DStream *fds = FL2_createDStream();
  if (!fds)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  if (FL2_isError(FL2_initDStream(fds))) {
    FL2_freeDStream(fds);
    return CLS_ERROR_GENERAL;
  }

  const size_t in_cap = 256 * 1024;
  const size_t out_cap = 256 * 1024;
  char *in_buf = (char *)malloc(in_cap);
  char *out_buf = (char *)malloc(out_cap);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    FL2_freeDStream(fds);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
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
    if (!saw_input) {
      unsigned char raw_prop = (unsigned char)in_buf[0];
      if ((raw_prop & 0x40u) != 0) { /* FL2_PROP_RESERVED_MASK */
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      unsigned char prop = raw_prop & 0x3Fu; /* FL2_LZMA_PROP_MASK */
      if (prop >= 40u) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      size_t prop_dict = ((size_t)2u | (prop & 1u)) << ((prop / 2u) + 11u);
      if (prop_dict > (size_t)FL2_DICTSIZE_MAX) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
    }
    saw_input = 1;
    if (stream_ended) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    FL2_inBuffer in = {in_buf, (size_t)n, 0};
    while (in.pos < in.size || !stream_ended) {
      FL2_outBuffer out = {out_buf, out_cap, 0};
      size_t res = FL2_decompressStream(fds, &out, &in);
      if (FL2_isError(res)) {
        rc = (FL2_getErrorCode(res) == FL2_error_memory_allocation)
                 ? CLS_ERROR_NOT_ENOUGH_MEMORY
                 : CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      rc = write_out_buf(callback, instance, out_buf, out.pos);
      if (rc != CLS_OK)
        goto cleanup;
      if (res == 0) {
        stream_ended = 1;
        if (in.pos < in.size) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto cleanup;
        }
        break;
      }
      if (in.pos == in.size && out.pos == 0)
        break;
    }
  }

cleanup:
  free(in_buf);
  free(out_buf);
  FL2_freeDStream(fds);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"lzma2.fast-lzma2", 0);
    callback(instance, CLS_VERSION, (void *)FL2_versionString(), 0);
    (void)callback(instance, CLS_DESC, (void *)"Fast-LZMA2 lossless stream compressor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mlzma2[:l=1..10][:h=0|1][:d=size][:ov=N][:strategy=fast|opt|ultra][:t=N]", 0);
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
    Lzma2Opts opts;
    if (!parse_lzma2_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    FL2_compressionParameters cp;
    if (FL2_isError(FL2_getLevelParameters(opts.level, opts.high, &cp)))
      return CLS_ERROR_INVALID_COMPRESSOR;
    if (opts.dict_size > 0)
      cp.dictionarySize = opts.dict_size;
    if (opts.overlap >= 0)
      cp.overlapFraction = (unsigned)opts.overlap;
    if (opts.strategy >= 0)
      cp.strategy = (FL2_strategy)opts.strategy;

    size_t est_c = FL2_estimateCStreamSize_byParams(&cp, (unsigned)opts.threads, 0);
    size_t est_d = FL2_estimateDStreamSize(cp.dictionarySize, 1);
    int comp_mem = (est_c > (size_t)INT_MAX) ? INT_MAX : (int)est_c;
    int dec_mem = (est_d > (size_t)INT_MAX) ? INT_MAX : (int)est_d;
    int blk = (cp.dictionarySize > (size_t)INT_MAX) ? INT_MAX : (int)cp.dictionarySize;
    callback(instance, CLS_MEMORY, NULL, comp_mem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, dec_mem);
    callback(instance, CLS_BLOCK, NULL, blk);
    return CLS_OK;
  }
  case CLS_COMPRESS: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    Lzma2Opts opts;
    if (!parse_lzma2_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    if (opts.threads == 0) {
      int th = callback(instance, CLS_THREADS, NULL, 0);
      if (th >= 100)
        opts.threads = th / 100;
    }
    return cls_lzma2_compress(callback, instance, &opts);
  }
  case CLS_DECOMPRESS:
    return cls_lzma2_decompress(callback, instance);
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
