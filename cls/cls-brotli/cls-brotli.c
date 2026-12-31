/*
 * cls-brotli.c - 64-bit FreeArc CLS v0.10 streaming Brotli plugin (Win64 & Linux)
 * Built on official google/brotli v1.2.1 (MIT License).
 */

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "brotli/decode.h"
#include "brotli/encode.h"
#include "cls.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

typedef struct {
  int quality;  /* 0..11 (default 6) */
  int lgwin;    /* 10..30 (default 22 = 4 MiB; >24 uses large window) */
  int mode;     /* BROTLI_MODE_GENERIC / TEXT / FONT */
} BrotliOpts;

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

static int parse_brotli_opts(const char *param_str, BrotliOpts *opts) {
  opts->quality = 6;
  opts->lgwin = BROTLI_DEFAULT_WINDOW;
  opts->mode = (int)BROTLI_MODE_GENERIC;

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

    if (strcmp(tok, "t") == 0 || strcmp(tok, "text") == 0 ||
        strcmp(tok, "mode=text") == 0) {
      opts->mode = (int)BROTLI_MODE_TEXT;
    } else if (strcmp(tok, "font") == 0 || strcmp(tok, "mode=font") == 0) {
      opts->mode = (int)BROTLI_MODE_FONT;
    } else if (strcmp(tok, "generic") == 0 ||
               strcmp(tok, "mode=generic") == 0) {
      opts->mode = (int)BROTLI_MODE_GENERIC;
    } else if (strncmp(tok, "q=", 2) == 0 || strncmp(tok, "l=", 2) == 0) {
      if (!parse_int_in_range(tok + 2, BROTLI_MIN_QUALITY, BROTLI_MAX_QUALITY,
                              &opts->quality))
        return 0;
    } else if ((tok[0] == 'q' || tok[0] == 'l') &&
               isdigit((unsigned char)tok[1])) {
      if (!parse_int_in_range(tok + 1, BROTLI_MIN_QUALITY, BROTLI_MAX_QUALITY,
                              &opts->quality))
        return 0;
    } else if (isdigit((unsigned char)tok[0])) {
      if (!parse_int_in_range(tok, BROTLI_MIN_QUALITY, BROTLI_MAX_QUALITY,
                              &opts->quality))
        return 0;
    } else if (strncmp(tok, "w=", 2) == 0) {
      if (!parse_int_in_range(tok + 2, BROTLI_MIN_WINDOW_BITS,
                              BROTLI_LARGE_MAX_WINDOW_BITS, &opts->lgwin))
        return 0;
    } else if (strncmp(tok, "lgwin=", 6) == 0) {
      if (!parse_int_in_range(tok + 6, BROTLI_MIN_WINDOW_BITS,
                              BROTLI_LARGE_MAX_WINDOW_BITS, &opts->lgwin))
        return 0;
    } else if (tok[0] == 'w' && isdigit((unsigned char)tok[1])) {
      if (!parse_int_in_range(tok + 1, BROTLI_MIN_WINDOW_BITS,
                              BROTLI_LARGE_MAX_WINDOW_BITS, &opts->lgwin))
        return 0;
    } else {
      return 0;
    }
  }
  return 1;
}

static uint32_t estimate_brotli_cmem(const BrotliOpts *opts) {
  uint64_t win = (uint64_t)1 << opts->lgwin;
  uint64_t mult = (opts->quality >= 10) ? 8ULL : 4ULL;
  uint64_t est = win * mult + (8ULL << 20);
  if (est > (uint64_t)0x7fffffffU)
    est = (uint64_t)0x7fffffffU;
  return (uint32_t)est;
}

static uint32_t estimate_brotli_dmem(const BrotliOpts *opts) {
  uint64_t est = ((uint64_t)1 << opts->lgwin) + (2ULL << 20);
  if (est > (uint64_t)0x7fffffffU)
    est = (uint64_t)0x7fffffffU;
  return (uint32_t)est;
}

static int cls_brotli_compress(CLS_CALLBACK callback, void *instance) {
  enum { IO_BUF = 65536 };
  char param_str[CLS_MAX_PARAMSTR_SIZE];
  param_str[0] = '\0';
  int prc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
    return prc;

  BrotliOpts opts;
  if (!parse_brotli_opts(param_str, &opts))
    return CLS_ERROR_INVALID_COMPRESSOR;

  BrotliEncoderState *state = BrotliEncoderCreateInstance(NULL, NULL, NULL);
  if (!state)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  if (opts.lgwin > BROTLI_MAX_WINDOW_BITS) {
    if (!BrotliEncoderSetParameter(state, BROTLI_PARAM_LARGE_WINDOW, 1)) {
      BrotliEncoderDestroyInstance(state);
      return CLS_ERROR_INVALID_COMPRESSOR;
    }
  }
  if (!BrotliEncoderSetParameter(state, BROTLI_PARAM_QUALITY,
                                 (uint32_t)opts.quality) ||
      !BrotliEncoderSetParameter(state, BROTLI_PARAM_LGWIN,
                                 (uint32_t)opts.lgwin) ||
      !BrotliEncoderSetParameter(state, BROTLI_PARAM_MODE,
                                 (uint32_t)opts.mode)) {
    BrotliEncoderDestroyInstance(state);
    return CLS_ERROR_INVALID_COMPRESSOR;
  }

  uint8_t *in_buf = (uint8_t *)malloc(IO_BUF);
  uint8_t *out_buf = (uint8_t *)malloc(IO_BUF);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    BrotliEncoderDestroyInstance(state);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  int eof = 0;

  while (!eof) {
    int n = callback(instance, CLS_PARTIAL_READ, in_buf, IO_BUF);
    if (n < 0) {
      rc = n;
      goto cleanup;
    }
    BrotliEncoderOperation op;
    size_t avail_in;
    const uint8_t *next_in = in_buf;
    if (n == 0) {
      eof = 1;
      op = BROTLI_OPERATION_FINISH;
      avail_in = 0;
    } else {
      op = BROTLI_OPERATION_PROCESS;
      avail_in = (size_t)n;
    }

    while (avail_in > 0 || (op == BROTLI_OPERATION_FINISH &&
                            !BrotliEncoderIsFinished(state))) {
      size_t avail_out = IO_BUF;
      uint8_t *next_out = out_buf;
      if (!BrotliEncoderCompressStream(state, op, &avail_in, &next_in,
                                       &avail_out, &next_out, NULL)) {
        rc = CLS_ERROR_GENERAL;
        goto cleanup;
      }
      size_t produced = (size_t)(IO_BUF - avail_out);
      if (produced > 0) {
        int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)produced);
        if (w != (int)produced) {
          rc = (w < 0) ? w : CLS_ERROR_WRITE;
          goto cleanup;
        }
      }
    }
  }

cleanup:
  free(in_buf);
  free(out_buf);
  BrotliEncoderDestroyInstance(state);
  return rc;
}

static int cls_brotli_decompress(CLS_CALLBACK callback, void *instance) {
  enum { IO_BUF = 65536 };

  BrotliDecoderState *state = BrotliDecoderCreateInstance(NULL, NULL, NULL);
  if (!state)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  BrotliDecoderSetParameter(state, BROTLI_DECODER_PARAM_LARGE_WINDOW, 1);

  uint8_t *in_buf = (uint8_t *)malloc(IO_BUF);
  uint8_t *out_buf = (uint8_t *)malloc(IO_BUF);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    BrotliDecoderDestroyInstance(state);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  size_t avail_in = 0;
  const uint8_t *next_in = in_buf;

  for (;;) {
    size_t avail_out = IO_BUF;
    uint8_t *next_out = out_buf;
    BrotliDecoderResult res = BrotliDecoderDecompressStream(
        state, &avail_in, &next_in, &avail_out, &next_out, NULL);

    size_t produced = (size_t)(IO_BUF - avail_out);
    if (produced > 0) {
      int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)produced);
      if (w != (int)produced) {
        rc = (w < 0) ? w : CLS_ERROR_WRITE;
        goto cleanup;
      }
    }

    if (res == BROTLI_DECODER_RESULT_SUCCESS) {
      if (avail_in > 0) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      } else {
        uint8_t extra = 0;
        int er = callback(instance, CLS_PARTIAL_READ, &extra, 1);
        if (er < 0)
          rc = er;
        else if (er > 0)
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        else
          rc = CLS_OK;
      }
      break;
    } else if (res == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
      continue;
    } else if (res == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT) {
      int n = callback(instance, CLS_PARTIAL_READ, in_buf, IO_BUF);
      if (n < 0) {
        rc = n;
        goto cleanup;
      }
      if (n == 0) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      avail_in = (size_t)n;
      next_in = in_buf;
    } else {
      BrotliDecoderErrorCode err = BrotliDecoderGetErrorCode(state);
      rc = (err <= BROTLI_DECODER_ERROR_ALLOC_CONTEXT_MODES &&
            err >= BROTLI_DECODER_ERROR_ALLOC_BLOCK_TYPE_TREES)
               ? CLS_ERROR_NOT_ENOUGH_MEMORY
               : CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }
  }

cleanup:
  free(in_buf);
  free(out_buf);
  BrotliDecoderDestroyInstance(state);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"cls.brotli.121", 0);
    callback(instance, CLS_VERSION, (void *)"1.2.1", 0);
    (void)callback(instance, CLS_DESC, (void *)"Google Brotli lossless stream compressor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mbrotli[:q=0..11][:w=10..30][:mode=generic|text|font]  (default q=6, w=22)", 0);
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

    BrotliOpts opts;
    if (!parse_brotli_opts(param_str, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    callback(instance, CLS_MEMORY, NULL, (int)estimate_brotli_cmem(&opts));
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL,
             (int)estimate_brotli_dmem(&opts));
    return CLS_OK;
  }

  case CLS_COMPRESS:
    return cls_brotli_compress(callback, instance);

  case CLS_DECOMPRESS:
    return cls_brotli_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
