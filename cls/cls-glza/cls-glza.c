/*
 * cls-glza.c - Native 64-bit CLS v0.10 GLZA grammar compressor for FreeArc-c.
 *
 * Wraps Kennon Conrad's GLZA (Apache-2.0, Copyright 2014-2026) in a hardened,
 * chunked streaming container (GLZ1 v1) with dual IEEE CRC-32 validation:
 * payload CRC-32 is verified BEFORE invoking GLZAdecode, and raw CRC-32 is
 * verified after decoding.
 *
 * Note: GLZA uses global mutable state, so CLS_THREAD_SAFE = 0 is reported and
 * FreeArc-c serializes calls safely. Decoding always runs single-threaded
 * (two_threads = 0).
 *
 * Stream format (GLZ1):
 *   Stream Header (12 bytes):
 *     "GLZ1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | header_crc32 (4 LE)
 *   Sequence of 20-byte-headed records until kRecEnd:
 *     kind (1): 0x00 = RAW literal, 0x01 = GLZA compressed, 0xFF = END
 *     flags (1): 0
 *     reserved (2): 0
 *     raw_len (4 LE): restored byte size (for END: low32 of total_raw)
 *     pay_len (4 LE): stored payload byte size (for END: high32 of total_raw)
 *     raw_crc (4 LE): IEEE CRC-32 of raw bytes (for END: full-stream raw CRC-32)
 *     pay_crc (4 LE): IEEE CRC-32 of payload bytes (for END: 0)
 *     payload[pay_len] (none for END)
 */

#include <ctype.h>
#include <inttypes.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "GLZA.h"
#include "GLZAcomp.h"
#include "GLZAdecode.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

static const uint8_t kMagic[4] = {'G', 'L', 'Z', '1'};
static const uint8_t kFormatVersion = 1u;

#define STREAM_HDR_SIZE 12u
#define REC_HDR_SIZE    20u
#define REC_RAW         0x00u
#define REC_GLZA        0x01u
#define REC_END         0xFFu

#define MIN_CHUNK_SIZE     (4u * 1024u)
#define DEFAULT_CHUNK_SIZE (4u * 1024u * 1024u)
#define MAX_CHUNK_SIZE     (256u * 1024u * 1024u)
#define MIN_GLZA_INPUT     32u
#define IO_QUANTUM         (256u * 1024u)
#define DECODE_SLACK       0x40100u

typedef struct {
  uint32_t chunk_size;
  uint32_t ram_mb;
  int extreme;
  int enable_delta;
  int enable_cap_lock;
  int cap_mode;       /* 0 = auto, 1 = force, 2 = disable */
  int mtf_mode;       /* 0 = off, 1 = on, 2 = auto */
  int create_words;
  int user_profit;
  double profit_power;
  double order_ratio;
} GlzaOpts;

static void init_default_opts(GlzaOpts *o) {
  o->chunk_size = DEFAULT_CHUNK_SIZE;
  o->ram_mb = 0;
  o->extreme = 0;
  o->enable_delta = 1;
  o->enable_cap_lock = 1;
  o->cap_mode = 0;
  o->mtf_mode = 2;
  o->create_words = 1;
  o->user_profit = 0;
  o->profit_power = 0.0;
  o->order_ratio = 0.0;
}

static void st32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static uint32_t ld32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t crc32_ieee_update(uint32_t crc, const uint8_t *data, size_t len) {
  static uint32_t table[256];
  static int initialized = 0;
  if (!initialized) {
    for (uint32_t i = 0; i < 256u; i++) {
      uint32_t c = i;
      for (int b = 0; b < 8; b++)
        c = (c & 1u) ? ((c >> 1) ^ 0xEDB88320u) : (c >> 1);
      table[i] = c;
    }
    initialized = 1;
  }
  uint32_t c = ~crc;
  for (size_t i = 0; i < len; i++)
    c = table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
  return ~c;
}

static int ascii_ieq(const char *a, const char *b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b))
      return 0;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static int parse_u64_size(const char *raw, uint64_t *out) {
  if (!raw || !isdigit((unsigned char)*raw))
    return 0;
  uint64_t val = 0;
  const char *p = raw;
  while (isdigit((unsigned char)*p)) {
    uint64_t d = (uint64_t)(*p - '0');
    if (val > (UINT64_MAX - d) / 10u)
      return 0;
    val = val * 10u + d;
    p++;
  }
  uint64_t mult = 1u;
  if (*p != '\0') {
    if (ascii_ieq(p, "b"))
      mult = 1u;
    else if (ascii_ieq(p, "k") || ascii_ieq(p, "kb") || ascii_ieq(p, "kib"))
      mult = 1024u;
    else if (ascii_ieq(p, "m") || ascii_ieq(p, "mb") || ascii_ieq(p, "mib"))
      mult = 1024u * 1024u;
    else if (ascii_ieq(p, "g") || ascii_ieq(p, "gb") || ascii_ieq(p, "gib"))
      mult = 1024u * 1024u * 1024u;
    else
      return 0;
  }
  if (val > UINT64_MAX / mult)
    return 0;
  *out = val * mult;
  return 1;
}

static int parse_int_range(const char *raw, int min_v, int max_v, int *out) {
  if (!raw || !isdigit((unsigned char)*raw))
    return 0;
  long v = 0;
  const char *p = raw;
  while (isdigit((unsigned char)*p)) {
    v = v * 10L + (long)(*p - '0');
    if (v > max_v)
      return 0;
    p++;
  }
  if (*p != '\0' || v < min_v)
    return 0;
  *out = (int)v;
  return 1;
}

static int parse_double_range(const char *raw, double min_v, double max_v,
                              double *out) {
  if (!raw || !*raw)
    return 0;
  char *end = NULL;
  double v = strtod(raw, &end);
  if (end == raw || !end || *end != '\0')
    return 0;
  if (!(v >= min_v && v <= max_v))
    return 0;
  *out = v;
  return 1;
}

static int parse_params(const char *raw, GlzaOpts *opts) {
  init_default_opts(opts);
  if (!raw || !*raw)
    return CLS_OK;

  char copy[CLS_MAX_PARAMSTR_SIZE];
  size_t len = strlen(raw);
  if (len >= sizeof(copy))
    return CLS_ERROR_INVALID_COMPRESSOR;
  memcpy(copy, raw, len + 1u);

  char *p = copy;
  while (*p) {
    char *sep = strchr(p, ':');
    if (sep)
      *sep = '\0';
    if (*p) {
      char *eq = strchr(p, '=');
      if (!eq) {
        if (ascii_ieq(p, "x")) {
          opts->extreme = 1;
        } else {
          return CLS_ERROR_INVALID_COMPRESSOR;
        }
      } else {
        *eq = '\0';
        const char *key = p;
        const char *val = eq + 1;
        if (!*key || !*val)
          return CLS_ERROR_INVALID_COMPRESSOR;

        if (ascii_ieq(key, "b") || ascii_ieq(key, "block")) {
          uint64_t sz = 0;
          if (!parse_u64_size(val, &sz) || sz < MIN_CHUNK_SIZE ||
              sz > MAX_CHUNK_SIZE)
            return CLS_ERROR_INVALID_COMPRESSOR;
          opts->chunk_size = (uint32_t)sz;
        } else if (ascii_ieq(key, "r") || ascii_ieq(key, "ram")) {
          int mb = 0;
          if (!parse_int_range(val, 0, 16384, &mb))
            return CLS_ERROR_INVALID_COMPRESSOR;
          opts->ram_mb = (uint32_t)mb;
        } else if (ascii_ieq(key, "x")) {
          if (!parse_int_range(val, 0, 1, &opts->extreme))
            return CLS_ERROR_INVALID_COMPRESSOR;
        } else if (ascii_ieq(key, "d")) {
          if (!parse_int_range(val, 0, 1, &opts->enable_delta))
            return CLS_ERROR_INVALID_COMPRESSOR;
        } else if (ascii_ieq(key, "l")) {
          if (!parse_int_range(val, 0, 1, &opts->enable_cap_lock))
            return CLS_ERROR_INVALID_COMPRESSOR;
        } else if (ascii_ieq(key, "c")) {
          if (!parse_int_range(val, 0, 2, &opts->cap_mode))
            return CLS_ERROR_INVALID_COMPRESSOR;
        } else if (ascii_ieq(key, "m")) {
          if (!parse_int_range(val, 0, 2, &opts->mtf_mode))
            return CLS_ERROR_INVALID_COMPRESSOR;
        } else if (ascii_ieq(key, "w")) {
          if (!parse_int_range(val, 0, 1, &opts->create_words))
            return CLS_ERROR_INVALID_COMPRESSOR;
        } else if (ascii_ieq(key, "p")) {
          if (!parse_double_range(val, 0.0, 10.0, &opts->profit_power))
            return CLS_ERROR_INVALID_COMPRESSOR;
          opts->user_profit = 1;
        } else if (ascii_ieq(key, "o")) {
          if (!parse_double_range(val, 0.0, 1.0, &opts->order_ratio))
            return CLS_ERROR_INVALID_COMPRESSOR;
        } else {
          return CLS_ERROR_INVALID_COMPRESSOR;
        }
      }
    }
    if (!sep)
      break;
    p = sep + 1;
  }
  return CLS_OK;
}

static int cls_write_all(CLS_CALLBACK cb, void *inst, const uint8_t *data,
                         size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_WRITE, (void *)(data + off), (int)chunk);
    if (rc < 0)
      return rc;
    if (rc != (int)chunk)
      return CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int cls_read_full(CLS_CALLBACK cb, void *inst, uint8_t *dst,
                         size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_READ, dst + off, (int)chunk);
    if (rc < 0)
      return rc;
    if (rc == 0)
      break;
    off += (size_t)rc;
    if ((size_t)rc < chunk)
      break;
  }
  if (off > (size_t)INT_MAX)
    return CLS_ERROR_READ;
  return (int)off;
}

static int emit_record(CLS_CALLBACK cb, void *inst, uint8_t kind,
                       uint32_t raw_len, const uint8_t *payload,
                       uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc) {
  uint8_t hdr[REC_HDR_SIZE];
  hdr[0] = kind;
  hdr[1] = 0;
  hdr[2] = 0;
  hdr[3] = 0;
  st32(hdr + 4, raw_len);
  st32(hdr + 8, pay_len);
  st32(hdr + 12, raw_crc);
  st32(hdr + 16, pay_crc);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc != CLS_OK)
    return rc;
  if (pay_len > 0 && payload != NULL) {
    rc = cls_write_all(cb, inst, payload, pay_len);
    if (rc != CLS_OK)
      return rc;
  }
  return CLS_OK;
}

static void build_glza_params(const GlzaOpts *opts, struct param_data *gp) {
  memset(gp, 0, sizeof(*gp));
  gp->max_rules = 0xA00000u;
  gp->cap_encoded = (uint8_t)opts->cap_mode;
  gp->cap_lock_disabled = opts->enable_cap_lock ? 0u : 1u;
  gp->delta_disabled = opts->enable_delta ? 0u : 1u;
  gp->create_words = opts->create_words ? 1u : 0u;
  gp->fast_mode = opts->extreme ? 0u : 1u;
  if (opts->ram_mb > 0u) {
    gp->user_set_RAM_size = 1u;
    gp->RAM_usage = (double)opts->ram_mb;
  }
  if (opts->user_profit) {
    gp->user_set_profit_ratio_power = 1u;
    gp->profit_ratio_power = opts->profit_power;
  }
  gp->print_dictionary = 0u;
  gp->use_mtf = (uint8_t)opts->mtf_mode;
  gp->two_threads = 0u;
  gp->order = opts->order_ratio;
}

static int do_compress(CLS_CALLBACK cb, void *inst, const GlzaOpts *opts) {
  uint8_t shdr[STREAM_HDR_SIZE];
  memcpy(shdr, kMagic, 4);
  shdr[4] = kFormatVersion;
  shdr[5] = 0;
  shdr[6] = 0;
  shdr[7] = 0;
  st32(shdr + 8, crc32_ieee_update(0u, shdr, 8));
  int rc = cls_write_all(cb, inst, shdr, sizeof(shdr));
  if (rc != CLS_OK)
    return rc;

  uint8_t *inbuf = (uint8_t *)malloc(opts->chunk_size);
  if (!inbuf)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  size_t out_cap = 0;
  uint8_t *outbuf = NULL;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;
  struct param_data gp;
  build_glza_params(opts, &gp);

  for (;;) {
    size_t got_total = 0;
    while (got_total < opts->chunk_size) {
      size_t want = opts->chunk_size - got_total;
      if (want > IO_QUANTUM)
        want = IO_QUANTUM;
      int got = cb(inst, CLS_PARTIAL_READ, inbuf + got_total, (int)want);
      if (got < 0) {
        free(outbuf);
        free(inbuf);
        return got;
      }
      if (got == 0)
        break;
      got_total += (size_t)got;
    }

    if (got_total == 0)
      break;

    uint32_t raw_crc = crc32_ieee_update(0u, inbuf, got_total);
    stream_crc = crc32_ieee_update(stream_crc, inbuf, got_total);
    total_raw += (uint64_t)got_total;

    int stored = 1;
    size_t comp_sz = 0;
    if (got_total >= MIN_GLZA_INPUT) {
      size_t need = got_total * 2u + 131072u;
      if (need > out_cap) {
        uint8_t *nb = (uint8_t *)realloc(outbuf, need);
        if (!nb) {
          free(outbuf);
          free(inbuf);
          return CLS_ERROR_NOT_ENOUGH_MEMORY;
        }
        outbuf = nb;
        out_cap = need;
      }
      if (GLZAcomp(got_total, inbuf, &comp_sz, outbuf, NULL, &gp) != 0 &&
          comp_sz >= 5u && comp_sz < got_total &&
          comp_sz <= (size_t)UINT32_MAX) {
        stored = 0;
      }
    }

    if (stored) {
      rc = emit_record(cb, inst, REC_RAW, (uint32_t)got_total, inbuf,
                       (uint32_t)got_total, raw_crc, raw_crc);
    } else {
      uint32_t pay_crc = crc32_ieee_update(0u, outbuf, comp_sz);
      rc = emit_record(cb, inst, REC_GLZA, (uint32_t)got_total, outbuf,
                       (uint32_t)comp_sz, raw_crc, pay_crc);
    }
    if (rc != CLS_OK) {
      free(outbuf);
      free(inbuf);
      return rc;
    }
  }

  free(outbuf);
  free(inbuf);
  return emit_record(cb, inst, REC_END, (uint32_t)(total_raw & 0xFFFFFFFFu),
                     NULL, (uint32_t)(total_raw >> 32), stream_crc, 0u);
}

static int do_decompress(CLS_CALLBACK cb, void *inst) {
  uint8_t shdr[STREAM_HDR_SIZE];
  int hr = cls_read_full(cb, inst, shdr, sizeof(shdr));
  if (hr < 0)
    return hr;
  if (hr != (int)sizeof(shdr))
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (memcmp(shdr, kMagic, 4) != 0 || shdr[4] != kFormatVersion ||
      shdr[5] != 0 || shdr[6] != 0 || shdr[7] != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (ld32(shdr + 8) != crc32_ieee_update(0u, shdr, 8))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint8_t *paybuf = NULL;
  size_t pay_cap = 0;
  uint8_t *decbuf = NULL;
  size_t dec_cap = 0;
  uint64_t total_raw = 0;
  uint32_t stream_crc = 0;

  struct param_data gp;
  memset(&gp, 0, sizeof(gp));
  gp.two_threads = 0u;

  for (;;) {
    uint8_t rhdr[REC_HDR_SIZE];
    int rr = cls_read_full(cb, inst, rhdr, sizeof(rhdr));
    if (rr < 0) {
      free(decbuf);
      free(paybuf);
      return rr;
    }
    if (rr != (int)sizeof(rhdr)) {
      free(decbuf);
      free(paybuf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    uint8_t kind = rhdr[0];
    if (rhdr[1] != 0 || rhdr[2] != 0 || rhdr[3] != 0) {
      free(decbuf);
      free(paybuf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    uint32_t raw_len = ld32(rhdr + 4);
    uint32_t pay_len = ld32(rhdr + 8);
    uint32_t want_raw_crc = ld32(rhdr + 12);
    uint32_t want_pay_crc = ld32(rhdr + 16);

    if (kind == REC_END) {
      uint64_t expected_total = (uint64_t)raw_len | ((uint64_t)pay_len << 32);
      int rc = CLS_OK;
      if (expected_total != total_raw || want_raw_crc != stream_crc ||
          want_pay_crc != 0u) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      } else {
        uint8_t extra = 0;
        int er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
        if (er < 0)
          rc = er;
        else if (er != 0)
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      free(decbuf);
      free(paybuf);
      return rc;
    }

    if (kind == REC_RAW) {
      if (pay_len != raw_len || want_pay_crc != want_raw_crc ||
          raw_len > MAX_CHUNK_SIZE) {
        free(decbuf);
        free(paybuf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      size_t buf_need = raw_len < IO_QUANTUM ? raw_len : IO_QUANTUM;
      if (buf_need > pay_cap) {
        uint8_t *nb = (uint8_t *)realloc(paybuf, buf_need);
        if (!nb) {
          free(decbuf);
          free(paybuf);
          return CLS_ERROR_NOT_ENOUGH_MEMORY;
        }
        paybuf = nb;
        pay_cap = buf_need;
      }
      uint32_t rec_crc = 0;
      size_t rem = raw_len;
      while (rem > 0) {
        size_t take = rem < pay_cap ? rem : pay_cap;
        int gr = cls_read_full(cb, inst, paybuf, take);
        if (gr < 0) {
          free(decbuf);
          free(paybuf);
          return gr;
        }
        if (gr != (int)take) {
          free(decbuf);
          free(paybuf);
          return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
        rec_crc = crc32_ieee_update(rec_crc, paybuf, take);
        stream_crc = crc32_ieee_update(stream_crc, paybuf, take);
        int wr = cls_write_all(cb, inst, paybuf, take);
        if (wr != CLS_OK) {
          free(decbuf);
          free(paybuf);
          return wr;
        }
        rem -= take;
      }
      if (rec_crc != want_raw_crc) {
        free(decbuf);
        free(paybuf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      total_raw += raw_len;
    } else if (kind == REC_GLZA) {
      if (raw_len == 0 || raw_len > MAX_CHUNK_SIZE || pay_len < 5u ||
          pay_len > raw_len) {
        free(decbuf);
        free(paybuf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      if (pay_len > pay_cap) {
        uint8_t *nb = (uint8_t *)realloc(paybuf, pay_len);
        if (!nb) {
          free(decbuf);
          free(paybuf);
          return CLS_ERROR_NOT_ENOUGH_MEMORY;
        }
        paybuf = nb;
        pay_cap = pay_len;
      }
      int gr = cls_read_full(cb, inst, paybuf, pay_len);
      if (gr < 0) {
        free(decbuf);
        free(paybuf);
        return gr;
      }
      if (gr != (int)pay_len) {
        free(decbuf);
        free(paybuf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      /* Verify payload CRC-32 BEFORE invoking GLZAdecode on untrusted bytes. */
      if (crc32_ieee_update(0u, paybuf, pay_len) != want_pay_crc) {
        free(decbuf);
        free(paybuf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      size_t dec_need = (size_t)raw_len + DECODE_SLACK;
      if (dec_need > dec_cap) {
        uint8_t *nb = (uint8_t *)realloc(decbuf, dec_need);
        if (!nb) {
          free(decbuf);
          free(paybuf);
          return CLS_ERROR_NOT_ENOUGH_MEMORY;
        }
        decbuf = nb;
        dec_cap = dec_need;
      }
      size_t out_sz = 0;
      uint8_t *ret = GLZAdecode_bounded(pay_len, paybuf, &out_sz, decbuf,
                                        dec_need, NULL, &gp);
      if (!ret || out_sz != (size_t)raw_len) {
        free(decbuf);
        free(paybuf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      if (crc32_ieee_update(0u, decbuf, out_sz) != want_raw_crc) {
        free(decbuf);
        free(paybuf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      stream_crc = crc32_ieee_update(stream_crc, decbuf, out_sz);
      int wr = cls_write_all(cb, inst, decbuf, out_sz);
      if (wr != CLS_OK) {
        free(decbuf);
        free(paybuf);
        return wr;
      }
      total_raw += out_sz;
    } else {
      free(decbuf);
      free(paybuf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
  }
}

static int clamp_mem_i32(uint64_t bytes) {
  if (bytes > (uint64_t)INT_MAX)
    return INT_MAX;
  return (int)bytes;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (!callback)
    return CLS_ERROR_GENERAL;

  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"glza.freearc-c", 0);
    callback(instance, CLS_VERSION, (void *)"1.6.0", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 0);
    callback(instance, CLS_STREAM_MODE, NULL,
             CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC);
    return CLS_OK;

  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;

  case CLS_PREPARE_METHOD: {
    char raw[CLS_MAX_PARAMSTR_SIZE];
    memset(raw, 0, sizeof(raw));
    int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    GlzaOpts opts;
    rc = parse_params(raw, &opts);
    if (rc != CLS_OK)
      return rc;
    uint64_t blk = opts.chunk_size;
    /* Match GLZAcompress.c upfront RAM budget (in_size*250 + 40 MB, capped). */
    uint64_t cmem;
    if (opts.ram_mb > 0) {
      cmem = ((uint64_t)opts.ram_mb << 20) + blk * 2ULL + (16ULL << 20);
    } else {
      uint64_t avail = blk * 250ULL + 40000000ULL;
      uint64_t cap = 0x80000000ULL + 6ULL * blk;
      if (avail > cap) avail = cap;
      cmem = avail + blk * 2ULL + (64ULL << 20);
    }
    uint64_t dmem = blk * 3ULL + (16ULL << 20);
    callback(instance, CLS_BLOCK, NULL, clamp_mem_i32(blk));
    callback(instance, CLS_MEMORY, NULL, clamp_mem_i32(cmem));
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, clamp_mem_i32(dmem));
    callback(instance, CLS_EXPAND_DATA, NULL, 1);
    return CLS_OK;
  }

  case CLS_COMPRESS: {
    char raw[CLS_MAX_PARAMSTR_SIZE];
    memset(raw, 0, sizeof(raw));
    int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    GlzaOpts opts;
    rc = parse_params(raw, &opts);
    if (rc != CLS_OK)
      return rc;
    return do_compress(callback, instance, &opts);
  }

  case CLS_DECOMPRESS:
    return do_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

