/*
 * cls-lizard.c - 64-bit FreeArc CLS v0.10 streaming Lizard plugin (Win64 & Linux)
 * Built on inikep/lizard v2.2 LizardF streaming frame API (BSD 2-Clause).
 */

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "lizard_compress.h"
#include "lizard_frame.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

typedef struct {
  int level;                 /* LIZARD_MIN_CLEVEL (10) .. LIZARD_MAX_CLEVEL (49) */
  LizardF_blockSizeID_t bsid;/* 1..7 (default LizardF_max4MB) */
  LizardF_blockMode_t bmode; /* LizardF_blockLinked or LizardF_blockIndependent */
  int checksum;              /* 1 (default) or 0 */
} LizardOpts;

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

static int parse_lizard_block(const char *s, LizardF_blockSizeID_t *out) {
  if (!s || !*s)
    return 0;
  if (strcmp(s, "128k") == 0 || strcmp(s, "128kb") == 0 || strcmp(s, "1") == 0) {
    *out = LizardF_max128KB;
    return 1;
  }
  if (strcmp(s, "256k") == 0 || strcmp(s, "256kb") == 0 || strcmp(s, "2") == 0) {
    *out = LizardF_max256KB;
    return 1;
  }
  if (strcmp(s, "1m") == 0 || strcmp(s, "1mb") == 0 || strcmp(s, "3") == 0) {
    *out = LizardF_max1MB;
    return 1;
  }
  if (strcmp(s, "4m") == 0 || strcmp(s, "4mb") == 0 || strcmp(s, "4") == 0) {
    *out = LizardF_max4MB;
    return 1;
  }
  if (strcmp(s, "16m") == 0 || strcmp(s, "16mb") == 0 || strcmp(s, "5") == 0) {
    *out = LizardF_max16MB;
    return 1;
  }
  if (strcmp(s, "64m") == 0 || strcmp(s, "64mb") == 0 || strcmp(s, "6") == 0) {
    *out = LizardF_max64MB;
    return 1;
  }
  if (strcmp(s, "256m") == 0 || strcmp(s, "256mb") == 0 || strcmp(s, "7") == 0) {
    *out = LizardF_max256MB;
    return 1;
  }
  return 0;
}

static size_t block_id_bytes(LizardF_blockSizeID_t bsid) {
  switch (bsid) {
  case LizardF_max128KB: return 128U << 10;
  case LizardF_max256KB: return 256U << 10;
  case LizardF_max1MB:   return 1U << 20;
  case LizardF_max16MB:  return 16U << 20;
  case LizardF_max64MB:  return 64U << 20;
  case LizardF_max256MB: return 256U << 20;
  case LizardF_max4MB:
  default:               return 4U << 20;
  }
}

static int parse_lizard_opts(const char *param_str, LizardOpts *opts) {
  opts->level = LIZARD_DEFAULT_CLEVEL; /* 17 */
  opts->bsid = LizardF_max4MB;
  opts->bmode = LizardF_blockLinked;
  opts->checksum = 1;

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

    if (strncmp(tok, "l=", 2) == 0) {
      if (!parse_int_in_range(tok + 2, LIZARD_MIN_CLEVEL, LIZARD_MAX_CLEVEL,
                              &opts->level))
        return 0;
    } else if (tok[0] == 'l' && isdigit((unsigned char)tok[1])) {
      if (!parse_int_in_range(tok + 1, LIZARD_MIN_CLEVEL, LIZARD_MAX_CLEVEL,
                              &opts->level))
        return 0;
    } else if (isdigit((unsigned char)tok[0])) {
      if (!parse_int_in_range(tok, LIZARD_MIN_CLEVEL, LIZARD_MAX_CLEVEL,
                              &opts->level))
        return 0;
    } else if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_lizard_block(tok + 2, &opts->bsid))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_lizard_block(tok + 1, &opts->bsid))
        return 0;
    } else if (strcmp(tok, "indep") == 0 || strcmp(tok, "independent") == 0) {
      opts->bmode = LizardF_blockIndependent;
    } else if (strcmp(tok, "linked") == 0) {
      opts->bmode = LizardF_blockLinked;
    } else if (strcmp(tok, "nochecksum") == 0 || strcmp(tok, "checksum=0") == 0) {
      opts->checksum = 0;
    } else if (strcmp(tok, "checksum") == 0 || strcmp(tok, "checksum=1") == 0) {
      opts->checksum = 1;
    } else {
      return 0;
    }
  }
  return 1;
}

static int cls_lizard_compress(CLS_CALLBACK callback, void *instance) {
  enum { IN_BUF = 65536 };
  char param_str[CLS_MAX_PARAMSTR_SIZE];
  param_str[0] = '\0';
  int prc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
    return prc;

  LizardOpts opts;
  if (!parse_lizard_opts(param_str, &opts))
    return CLS_ERROR_INVALID_COMPRESSOR;

  LizardF_preferences_t prefs;
  memset(&prefs, 0, sizeof(prefs));
  prefs.frameInfo.blockSizeID = opts.bsid;
  prefs.frameInfo.blockMode = opts.bmode;
  prefs.frameInfo.contentChecksumFlag =
      opts.checksum ? LizardF_contentChecksumEnabled : LizardF_noContentChecksum;
  prefs.compressionLevel = opts.level;

  LizardF_compressionContext_t cctx = NULL;
  LizardF_errorCode_t err =
      LizardF_createCompressionContext(&cctx, LIZARDF_VERSION);
  if (LizardF_isError(err) || !cctx)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  size_t out_cap = LizardF_compressBound(IN_BUF, &prefs);
  if (out_cap < 256)
    out_cap = 256;
  uint8_t *in_buf = (uint8_t *)malloc(IN_BUF);
  uint8_t *out_buf = (uint8_t *)malloc(out_cap);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    LizardF_freeCompressionContext(cctx);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  size_t hdr_sz = LizardF_compressBegin(cctx, out_buf, out_cap, &prefs);
  if (LizardF_isError(hdr_sz)) {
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
    int n = callback(instance, CLS_PARTIAL_READ, in_buf, IN_BUF);
    if (n < 0) {
      rc = n;
      goto cleanup;
    }
    if (n == 0)
      break;
    size_t comp_sz =
        LizardF_compressUpdate(cctx, out_buf, out_cap, in_buf, (size_t)n, NULL);
    if (LizardF_isError(comp_sz)) {
      rc = CLS_ERROR_GENERAL;
      goto cleanup;
    }
    if (comp_sz > 0) {
      int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)comp_sz);
      if (w != (int)comp_sz) {
        rc = (w < 0) ? w : CLS_ERROR_WRITE;
        goto cleanup;
      }
    }
  }

  {
    size_t end_sz = LizardF_compressEnd(cctx, out_buf, out_cap, NULL);
    if (LizardF_isError(end_sz)) {
      rc = CLS_ERROR_GENERAL;
      goto cleanup;
    }
    if (end_sz > 0) {
      int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)end_sz);
      if (w != (int)end_sz) {
        rc = (w < 0) ? w : CLS_ERROR_WRITE;
        goto cleanup;
      }
    }
  }

cleanup:
  free(in_buf);
  free(out_buf);
  LizardF_freeCompressionContext(cctx);
  return rc;
}

static int cls_lizard_decompress(CLS_CALLBACK callback, void *instance) {
  enum { IO_BUF = 65536 };

  LizardF_decompressionContext_t dctx = NULL;
  LizardF_errorCode_t err =
      LizardF_createDecompressionContext(&dctx, LIZARDF_VERSION);
  if (LizardF_isError(err) || !dctx)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  uint8_t *in_buf = (uint8_t *)malloc(IO_BUF);
  uint8_t *out_buf = (uint8_t *)malloc(IO_BUF);
  if (!in_buf || !out_buf) {
    free(in_buf);
    free(out_buf);
    LizardF_freeDecompressionContext(dctx);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int rc = CLS_OK;
  int have_frame = 0;
  size_t next_hint = 1;

  for (;;) {
    int n = callback(instance, CLS_PARTIAL_READ, in_buf, IO_BUF);
    if (n < 0) {
      rc = n;
      goto cleanup;
    }
    if (n == 0) {
      if (!have_frame || next_hint != 0)
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      else
        rc = CLS_OK;
      break;
    }

    size_t src_off = 0;
    size_t src_total = (size_t)n;
    while (src_off < src_total) {
      size_t src_sz = src_total - src_off;
      size_t dst_sz = IO_BUF;
      size_t ret = LizardF_decompress(dctx, out_buf, &dst_sz,
                                      in_buf + src_off, &src_sz, NULL);
      if (LizardF_isError(ret)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      have_frame = 1;
      next_hint = ret;
      src_off += src_sz;

      if (dst_sz > 0) {
        int w = callback(instance, CLS_FULL_WRITE, out_buf, (int)dst_sz);
        if (w != (int)dst_sz) {
          rc = (w < 0) ? w : CLS_ERROR_WRITE;
          goto cleanup;
        }
      }
      if (ret == 0) {
        if (src_off < src_total) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto cleanup;
        }
        break;
      }
    }
    if (next_hint == 0) {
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
  }

cleanup:
  free(in_buf);
  free(out_buf);
  if (LizardF_freeDecompressionContext(dctx) != 0 && rc == CLS_OK)
    rc = CLS_ERROR_BAD_COMPRESSED_DATA;
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"cls.lizard.10", 0);
    callback(instance, CLS_VERSION, (void *)"2.2.0", 0);
    (void)callback(instance, CLS_DESC, (void *)"Lizard fast LZ / LZ+Huffman compressor (v2.2)", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mlizard[:l=10..49][:b=128k..256m]  (default l=17, b=4m)", 0);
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

    LizardOpts opts;
    if (!parse_lizard_opts(param_str, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    size_t blk = block_id_bytes(opts.bsid);
    uint64_t cmem = (uint64_t)blk * 2ULL + (16ULL << 20);
    uint64_t dmem = (uint64_t)blk * 2ULL + (2ULL << 20);
    if (cmem > 0x7fffffffULL) cmem = 0x7fffffffULL;
    if (dmem > 0x7fffffffULL) dmem = 0x7fffffffULL;
    callback(instance, CLS_MEMORY, NULL, (int)cmem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)dmem);
    return CLS_OK;
  }

  case CLS_COMPRESS:
    return cls_lizard_compress(callback, instance);

  case CLS_DECOMPRESS:
    return cls_lizard_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

