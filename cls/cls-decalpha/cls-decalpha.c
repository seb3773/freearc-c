/*
 * cls-decalpha.c - Native 64-bit CLS v0.11 DEC Alpha branch displacement filter
 * for FreeArc-c.
 *
 * Clean-room bijective transform (zero external dependencies, pure C99):
 * Converts 21-bit signed PC-relative word displacements in DEC Alpha
 * BR (opcode 0x30) and BSR (opcode 0x34) instructions to absolute word
 * targets relative to the stream offset, improving LZ/entropy compression
 * on Alpha ELF/COFF binaries. Exact inverse restores every byte verbatim
 * on ANY input (no false-positive corruption possible).
 *
 * Stream format (ALP1 v1):
 *   Stream Header (12 bytes):
 *     "ALP1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | hdr_crc32 (4 LE)
 *   Records (20-byte header):
 *     kind (1): 0x00 RAW, 0x01 filtered ALPHA, 0xFF END
 *     reserved[3] = {0, 0, 0}
 *     raw_len (4 LE), pay_len (4 LE), raw_crc32 (4 LE), pay_crc32 (4 LE)
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define ALP_HDR_SIZE 12u
#define ALP_REC_SIZE 20u
#define ALP_REC_RAW  0x00u
#define ALP_REC_FILT 0x01u
#define ALP_REC_END  0xFFu

#define ALP_MIN_BLK  (64u * 1024u)
#define ALP_DEF_BLK  (16u * 1024u * 1024u)
#define ALP_MAX_BLK  (256u * 1024u * 1024u)

static const uint8_t kMagic[4] = {'A', 'L', 'P', '1'};

static uint32_t ld32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static void st32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

#include "../cls_crc32.h"

static uint32_t crc32_update(uint32_t crc, const uint8_t* data, size_t len) {
  return cls_crc32_ieee(crc, data, len);
}

/* Bijective DEC Alpha BR (0x30) / BSR (0x34) 21-bit displacement transform. */
static size_t decalpha_xform(uint8_t* buf, size_t len, uint32_t base_word,
                             int encode) {
  size_t hits = 0;
  for (size_t i = 0; i + 4u <= len; i += 4u) {
    uint32_t insn = ld32(buf + i);
    uint32_t op = insn >> 26;
    if (op == 0x30u || op == 0x34u) {
      uint32_t pc_word = base_word + (uint32_t)(i >> 2);
      uint32_t disp = insn & 0x1FFFFFu;
      uint32_t next_disp =
          encode ? ((disp + pc_word) & 0x1FFFFFu)
                 : ((disp - pc_word) & 0x1FFFFFu);
      st32(buf + i, (insn & 0xFFE00000u) | next_disp);
      hits++;
    }
  }
  return hits;
}

static int parse_opts(const char* raw, uint32_t* out_blk) {
  *out_blk = ALP_DEF_BLK;
  if (!raw || !*raw) return CLS_OK;
  const char* p = raw;
  while (*p) {
    const char* sep = p;
    while (*sep && *sep != ':') sep++;
    if (sep == p) return CLS_ERROR_INVALID_COMPRESSOR;
    if ((size_t)(sep - p) > 2 && p[0] == 'b' && p[1] == '=') {
      const char* q = p + 2;
      if (!isdigit((unsigned char)*q)) return CLS_ERROR_INVALID_COMPRESSOR;
      uint64_t val = 0;
      while (q < sep && isdigit((unsigned char)*q)) {
        uint64_t d = (uint64_t)(*q - '0');
        if (val > (UINT64_MAX - d) / 10u) return CLS_ERROR_INVALID_COMPRESSOR;
        val = val * 10u + d;
        q++;
      }
      uint64_t mult = 1u;
      if (q < sep) {
        if (q + 1 != sep) return CLS_ERROR_INVALID_COMPRESSOR;
        if (*q == 'k' || *q == 'K') mult = 1024u;
        else if (*q == 'm' || *q == 'M') mult = 1024u * 1024u;
        else return CLS_ERROR_INVALID_COMPRESSOR;
      }
      if (val > UINT64_MAX / mult) return CLS_ERROR_INVALID_COMPRESSOR;
      val *= mult;
      if (val < ALP_MIN_BLK || val > ALP_MAX_BLK)
        return CLS_ERROR_INVALID_COMPRESSOR;
      *out_blk = (uint32_t)val;
    } else {
      return CLS_ERROR_INVALID_COMPRESSOR;
    }
    if (*sep == ':') p = sep + 1;
    else break;
  }
  return CLS_OK;
}

static int cls_write_all(CLS_CALLBACK cb, void* inst, const uint8_t* data,
                         size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX) chunk = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_WRITE, (void*)(data + off), (int)chunk);
    if (rc < 0) return rc;
    if (rc != (int)chunk) return CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int cls_read_full(CLS_CALLBACK cb, void* inst, uint8_t* dst, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX) chunk = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_READ, dst + off, (int)chunk);
    if (rc < 0) return rc;
    if (rc == 0) break;
    off += (size_t)rc;
    if ((size_t)rc < chunk) break;
  }
  if (off > (size_t)INT_MAX) return CLS_ERROR_READ;
  return (int)off;
}

static int emit_rec(CLS_CALLBACK cb, void* inst, uint8_t kind, uint32_t raw_len,
                    uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc,
                    const uint8_t* pay) {
  uint8_t h[ALP_REC_SIZE];
  memset(h, 0, sizeof(h));
  h[0] = kind;
  st32(h + 4, raw_len);
  st32(h + 8, pay_len);
  st32(h + 12, raw_crc);
  st32(h + 16, pay_crc);
  int rc = cls_write_all(cb, inst, h, sizeof(h));
  if (rc != CLS_OK) return rc;
  if (pay_len > 0u && pay) return cls_write_all(cb, inst, pay, pay_len);
  return CLS_OK;
}

static int do_compress(CLS_CALLBACK cb, void* inst, uint32_t blk) {
  uint8_t sh[ALP_HDR_SIZE];
  memcpy(sh, kMagic, 4);
  sh[4] = 1u;
  sh[5] = sh[6] = sh[7] = 0u;
  st32(sh + 8, crc32_update(0u, sh, 8));
  int rc = cls_write_all(cb, inst, sh, sizeof(sh));
  if (rc != CLS_OK) return rc;

  uint8_t* buf = (uint8_t*)malloc(blk);
  if (!buf) return CLS_ERROR_NOT_ENOUGH_MEMORY;

  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;
  for (;;) {
    int got = cls_read_full(cb, inst, buf, blk);
    if (got < 0) {
      free(buf);
      return got;
    }
    if (got == 0) break;
    size_t n = (size_t)got;
    uint32_t raw_crc = crc32_update(0u, buf, n);
    stream_crc = cls_crc32_combine(stream_crc, raw_crc, (uint64_t)n);
    uint32_t base_word = (uint32_t)(total_raw >> 2);
    size_t hits = decalpha_xform(buf, n, base_word, 1);
    if (hits > 0u) {
      uint32_t pay_crc = crc32_update(0u, buf, n);
      rc = emit_rec(cb, inst, ALP_REC_FILT, (uint32_t)n, (uint32_t)n, raw_crc,
                    pay_crc, buf);
    } else {
      rc = emit_rec(cb, inst, ALP_REC_RAW, (uint32_t)n, (uint32_t)n, raw_crc,
                    raw_crc, buf);
    }
    if (rc != CLS_OK) {
      free(buf);
      return rc;
    }
    total_raw += n;
  }
  free(buf);
  return emit_rec(cb, inst, ALP_REC_END, (uint32_t)(total_raw & 0xFFFFFFFFu),
                  (uint32_t)(total_raw >> 32), stream_crc, 0u, NULL);
}

static int do_decompress(CLS_CALLBACK cb, void* inst) {
  uint8_t sh[ALP_HDR_SIZE];
  int hr = cls_read_full(cb, inst, sh, sizeof(sh));
  if (hr < 0) return hr;
  if (hr != (int)sizeof(sh) || memcmp(sh, kMagic, 4) != 0 || sh[4] != 1u ||
      sh[5] != 0u || sh[6] != 0u || sh[7] != 0u ||
      ld32(sh + 8) != crc32_update(0u, sh, 8))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint8_t* buf = NULL;
  size_t cap = 0;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  for (;;) {
    uint8_t h[ALP_REC_SIZE];
    int rr = cls_read_full(cb, inst, h, sizeof(h));
    if (rr < 0) {
      free(buf);
      return rr;
    }
    if (rr != (int)sizeof(h) || h[1] != 0u || h[2] != 0u || h[3] != 0u) {
      free(buf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    uint8_t kind = h[0];
    uint32_t raw_len = ld32(h + 4);
    uint32_t pay_len = ld32(h + 8);
    uint32_t raw_crc = ld32(h + 12);
    uint32_t pay_crc = ld32(h + 16);

    if (kind == ALP_REC_END) {
      free(buf);
      uint64_t want = (uint64_t)raw_len | ((uint64_t)pay_len << 32);
      if (want != total_raw || raw_crc != stream_crc || pay_crc != 0u)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      uint8_t extra = 0;
      int er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
      if (er == CLS_ERROR_NOT_IMPLEMENTED) er = cb(inst, CLS_FULL_READ, &extra, 1);
      if (er < 0) return er;
      if (er != 0) return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }
    if ((kind != ALP_REC_RAW && kind != ALP_REC_FILT) ||
        pay_len != raw_len || raw_len == 0u || raw_len > ALP_MAX_BLK) {
      free(buf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    if (raw_len > cap) {
      uint8_t* nb = (uint8_t*)realloc(buf, raw_len);
      if (!nb) {
        free(buf);
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      buf = nb;
      cap = raw_len;
    }
    int gr = cls_read_full(cb, inst, buf, pay_len);
    if (gr < 0) {
      free(buf);
      return gr;
    }
    if (gr != (int)pay_len || crc32_update(0u, buf, pay_len) != pay_crc) {
      free(buf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    if (kind == ALP_REC_FILT) {
      decalpha_xform(buf, raw_len, (uint32_t)(total_raw >> 2), 0);
    }
    if (crc32_update(0u, buf, raw_len) != raw_crc) {
      free(buf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    int wr = cls_write_all(cb, inst, buf, raw_len);
    if (wr != CLS_OK) {
      free(buf);
      return wr;
    }
    stream_crc = cls_crc32_combine(stream_crc, raw_crc, (uint64_t)raw_len);
    total_raw += raw_len;
  }
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (!callback) return CLS_ERROR_GENERAL;
  switch (op) {
    case CLS_INIT:
      callback(instance, CLS_ID, (void*)"decalpha.freearc-c", 0);
      callback(instance, CLS_VERSION, (void*)"1.0.0", 0);
      (void)callback(instance, CLS_DESC, (void *)"DEC Alpha executable branch filter", 0);
      (void)callback(instance, CLS_HELP, (void *)"Usage: -mdecalpha[:b=size]  (no required options; bit-exact)", 0);
      callback(instance, CLS_THREAD_SAFE, NULL, 1);
      callback(instance, CLS_STREAM_MODE, NULL,
               CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE |
                   CLS_MODE_DETERMINISTIC);
      return CLS_OK;
    case CLS_DONE:
    case CLS_FLUSH:
      return CLS_OK;
    case CLS_PROBE:
      return CLS_ERROR_NOT_IMPLEMENTED;
    case CLS_PREPARE_METHOD: {
      char raw[CLS_MAX_PARAMSTR_SIZE];
      memset(raw, 0, sizeof(raw));
      int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      uint32_t blk = ALP_DEF_BLK;
      rc = parse_opts(raw, &blk);
      if (rc != CLS_OK) return rc;
      int r = callback(instance, CLS_BLOCK, NULL, (int)blk);
      if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED) return r;
      r = callback(instance, CLS_MEMORY, NULL, (int)blk);
      if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED) return r;
      r = callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)blk);
      if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED) return r;
      r = callback(instance, CLS_EXPAND_DATA, NULL, 1);
      if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED) return r;
      return CLS_OK;
    }
    case CLS_COMPRESS: {
      char raw[CLS_MAX_PARAMSTR_SIZE];
      memset(raw, 0, sizeof(raw));
      int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      uint32_t blk = ALP_DEF_BLK;
      rc = parse_opts(raw, &blk);
      if (rc != CLS_OK) return rc;
      return do_compress(callback, instance, blk);
    }
    case CLS_DECOMPRESS:
      return do_decompress(callback, instance);
    default:
      return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

