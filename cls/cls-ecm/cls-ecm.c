/*
 * cls-ecm.c - Pure C99 CLS v0.10 Error Code Modeler (ECM) CD-image filter.
 *
 * Based on ecm.c (Error Code Modeler), Copyright (C) 2002-2011 Neill Corlett.
 * Licensed under the GNU General Public License, version 3 or later (GPL-3.0-or-later).
 *
 * Detects raw CD-ROM sectors (2352-byte Mode 1 and 2336-byte Mode 2 XA Form 1/2),
 * strips redundant sync/reserved/EDC/ECC bytes in a single streaming pass with O(1)
 * memory (~700 KiB), and restores bit-exact sectors during CLS_DECOMPRESS while
 * verifying the full-stream EDC checksum and exact EOF boundary.
 *
 * Thread-safe: CLS_THREAD_SAFE = 1, zero mutable globals.
 */

#include <ctype.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define ECM_QUEUE_CAP    (512u * 1024u)
#define ECM_IN_BUF_CAP   (64u * 1024u)
#define ECM_OUT_BUF_CAP  (64u * 1024u)
#define ECM_MAX_LIT_RUN  (128u * 1024u)
#define ECM_MAX_SEC_RUN  128u
#define ECM_RUN_BUF_CAP  (ECM_MAX_SEC_RUN * 2328u)

typedef struct EcmTables {
  uint8_t ecc_f_lut[256];
  uint8_t ecc_b_lut[256];
  uint32_t edc_lut[256];
} EcmTables;

static void ecm_tables_init(EcmTables *t) {
  for (size_t i = 0; i < 256u; i++) {
    uint32_t edc = (uint32_t)i;
    uint8_t j = (uint8_t)((i << 1) ^ ((i & 0x80u) ? 0x11Du : 0u));
    t->ecc_f_lut[i] = j;
    t->ecc_b_lut[(uint8_t)(i ^ j)] = (uint8_t)i;
    for (int k = 0; k < 8; k++) {
      edc = (edc >> 1) ^ ((edc & 1u) ? 0xD8018001u : 0u);
    }
    t->edc_lut[i] = edc;
  }
}

static uint32_t get32lsb(const uint8_t *src) {
  return ((uint32_t)src[0]) | ((uint32_t)src[1] << 8) | ((uint32_t)src[2] << 16) |
         ((uint32_t)src[3] << 24);
}

static void put32lsb(uint8_t *dest, uint32_t value) {
  dest[0] = (uint8_t)(value & 0xFFu);
  dest[1] = (uint8_t)((value >> 8) & 0xFFu);
  dest[2] = (uint8_t)((value >> 16) & 0xFFu);
  dest[3] = (uint8_t)((value >> 24) & 0xFFu);
}

static uint32_t edc_compute(const EcmTables *t, uint32_t edc, const uint8_t *src, size_t size) {
  for (size_t i = 0; i < size; i++) {
    edc = (edc >> 8) ^ t->edc_lut[(edc ^ src[i]) & 0xFFu];
  }
  return edc;
}

static int ecc_checkpq(const EcmTables *t, const uint8_t *address, const uint8_t *data,
                       size_t major_count, size_t minor_count, size_t major_mult,
                       size_t minor_inc, const uint8_t *ecc) {
  size_t size = major_count * minor_count;
  for (size_t major = 0; major < major_count; major++) {
    size_t index = (major >> 1) * major_mult + (major & 1u);
    uint8_t ecc_a = 0;
    uint8_t ecc_b = 0;
    for (size_t minor = 0; minor < minor_count; minor++) {
      uint8_t temp = (index < 4u) ? address[index] : data[index - 4u];
      index += minor_inc;
      if (index >= size) index -= size;
      ecc_a ^= temp;
      ecc_b ^= temp;
      ecc_a = t->ecc_f_lut[ecc_a];
    }
    ecc_a = t->ecc_b_lut[(uint8_t)(t->ecc_f_lut[ecc_a] ^ ecc_b)];
    if (ecc[major] != ecc_a || ecc[major + major_count] != (uint8_t)(ecc_a ^ ecc_b)) {
      return 0;
    }
  }
  return 1;
}

static void ecc_writepq(const EcmTables *t, const uint8_t *address, const uint8_t *data,
                        size_t major_count, size_t minor_count, size_t major_mult,
                        size_t minor_inc, uint8_t *ecc) {
  size_t size = major_count * minor_count;
  for (size_t major = 0; major < major_count; major++) {
    size_t index = (major >> 1) * major_mult + (major & 1u);
    uint8_t ecc_a = 0;
    uint8_t ecc_b = 0;
    for (size_t minor = 0; minor < minor_count; minor++) {
      uint8_t temp = (index < 4u) ? address[index] : data[index - 4u];
      index += minor_inc;
      if (index >= size) index -= size;
      ecc_a ^= temp;
      ecc_b ^= temp;
      ecc_a = t->ecc_f_lut[ecc_a];
    }
    ecc_a = t->ecc_b_lut[(uint8_t)(t->ecc_f_lut[ecc_a] ^ ecc_b)];
    ecc[major] = ecc_a;
    ecc[major + major_count] = (uint8_t)(ecc_a ^ ecc_b);
  }
}

static int ecc_checksector(const EcmTables *t, const uint8_t *address, const uint8_t *data,
                           const uint8_t *ecc) {
  return ecc_checkpq(t, address, data, 86u, 24u, 2u, 86u, ecc) &&
         ecc_checkpq(t, address, data, 52u, 43u, 86u, 88u, ecc + 0xACu);
}

static void ecc_writesector(const EcmTables *t, const uint8_t *address, const uint8_t *data,
                            uint8_t *ecc) {
  ecc_writepq(t, address, data, 86u, 24u, 2u, 86u, ecc);
  ecc_writepq(t, address, data, 52u, 43u, 86u, 88u, ecc + 0xACu);
}

static int is_cd_sync(const uint8_t *p) {
  return p[0] == 0x00u && p[1] == 0xFFu && p[2] == 0xFFu && p[3] == 0xFFu && p[4] == 0xFFu &&
         p[5] == 0xFFu && p[6] == 0xFFu && p[7] == 0xFFu && p[8] == 0xFFu && p[9] == 0xFFu &&
         p[10] == 0xFFu && p[11] == 0x00u;
}

static int detect_sector(const EcmTables *t, const uint8_t *sector, size_t size_available) {
  static const uint8_t kZeroAddr[4] = {0, 0, 0, 0};
  if (size_available >= 2352u && is_cd_sync(sector) && sector[0x0Fu] == 0x01u &&
      sector[0x814u] == 0x00u && sector[0x815u] == 0x00u && sector[0x816u] == 0x00u &&
      sector[0x817u] == 0x00u && sector[0x818u] == 0x00u && sector[0x819u] == 0x00u &&
      sector[0x81Au] == 0x00u && sector[0x81Bu] == 0x00u) {
    if (ecc_checksector(t, sector + 0x0Cu, sector + 0x10u, sector + 0x81Cu) &&
        edc_compute(t, 0u, sector, 0x810u) == get32lsb(sector + 0x810u)) {
      return 1;
    }
  } else if (size_available >= 2336u && sector[0] == sector[4] && sector[1] == sector[5] &&
             sector[2] == sector[6] && sector[3] == sector[7]) {
    if (ecc_checksector(t, kZeroAddr, sector, sector + 0x80Cu) &&
        edc_compute(t, 0u, sector, 0x808u) == get32lsb(sector + 0x808u)) {
      return 2;
    }
    if (edc_compute(t, 0u, sector, 0x91Cu) == get32lsb(sector + 0x91Cu)) {
      return 3;
    }
  }
  return 0;
}

static void reconstruct_sector(const EcmTables *t, uint8_t *sector, int type) {
  static const uint8_t kZeroAddr[4] = {0, 0, 0, 0};
  sector[0x000] = 0x00u;
  memset(sector + 0x001, 0xFFu, 10u);
  sector[0x00B] = 0x00u;
  switch (type) {
    case 1:
      sector[0x00F] = 0x01u;
      memset(sector + 0x814, 0x00u, 8u);
      put32lsb(sector + 0x810, edc_compute(t, 0u, sector, 0x810u));
      ecc_writesector(t, sector + 0x0Cu, sector + 0x10u, sector + 0x81Cu);
      break;
    case 2:
      sector[0x00F] = 0x02u;
      memcpy(sector + 0x010, sector + 0x014, 4u);
      put32lsb(sector + 0x818, edc_compute(t, 0u, sector + 0x010, 0x808u));
      ecc_writesector(t, kZeroAddr, sector + 0x010, sector + 0x81Cu);
      break;
    case 3:
      sector[0x00F] = 0x02u;
      memcpy(sector + 0x010, sector + 0x014, 4u);
      put32lsb(sector + 0x92C, edc_compute(t, 0u, sector + 0x010, 0x91Cu));
      break;
    default:
      break;
  }
}

/* ------------------------------------------------------------------------- */
/* Streaming CLS I/O helpers                                                 */
/* ------------------------------------------------------------------------- */

static int write_exact(CLS_CALLBACK callback, void *instance, const uint8_t *buf, size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    int n;
    if (chunk > (1u << 20)) chunk = (1u << 20);
    n = callback(instance, CLS_FULL_WRITE, (void *)(buf + off), (int)chunk);
    if (n < 0) return n;
    if ((size_t)n != chunk) return CLS_ERROR_WRITE;
    off += (size_t)n;
  }
  return CLS_OK;
}

static size_t encode_type_count(uint8_t out[8], int type, uint32_t count) {
  size_t pos = 0;
  count--;
  out[pos++] = (uint8_t)(((count >= 32u) << 7) | ((count & 31u) << 2) | ((uint32_t)type & 3u));
  count >>= 5;
  while (count) {
    out[pos++] = (uint8_t)(((count >= 128u) << 7) | (count & 127u));
    count >>= 7;
  }
  return pos;
}

static int flush_run(CLS_CALLBACK callback, void *instance, int type, uint32_t count,
                     const uint8_t *run_buf, size_t run_len) {
  uint8_t hdr[8];
  size_t hlen;
  int rc;
  if (count == 0u) return CLS_OK;
  hlen = encode_type_count(hdr, type, count);
  rc = write_exact(callback, instance, hdr, hlen);
  if (rc != CLS_OK) return rc;
  if (run_len > 0u) {
    rc = write_exact(callback, instance, run_buf, run_len);
  }
  return rc;
}

static int cls_ecm_compress(CLS_CALLBACK callback, void *instance) {
  static const size_t kSectorSize[4] = {1u, 2352u, 2336u, 2336u};
  static const uint8_t kMagic[4] = {'E', 'C', 'M', 0x00u};
  EcmTables tables;
  uint8_t *queue = NULL;
  uint8_t *run_buf = NULL;
  size_t q_pos = 0, q_avail = 0, run_len = 0;
  uint32_t input_edc = 0;
  int eof = 0;
  int cur_type = -1;
  uint32_t cur_count = 0;
  uint32_t literal_skip = 0;
  int rc = CLS_OK;

  ecm_tables_init(&tables);
  queue = (uint8_t *)malloc(ECM_QUEUE_CAP);
  run_buf = (uint8_t *)malloc(ECM_RUN_BUF_CAP);
  if (!queue || !run_buf) {
    free(queue);
    free(run_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  rc = write_exact(callback, instance, kMagic, sizeof(kMagic));
  while (rc == CLS_OK) {
    size_t avail = q_avail - q_pos;
    int detecttype;
    size_t ssz;

    if (avail < 2352u && !eof) {
      if (q_pos > 0u) {
        if (avail > 0u) memmove(queue, queue + q_pos, avail);
        q_avail = avail;
        q_pos = 0u;
      }
      while (q_avail < ECM_QUEUE_CAP && !eof) {
        size_t want = ECM_QUEUE_CAP - q_avail;
        int n = callback(instance, CLS_PARTIAL_READ, queue + q_avail, (int)want);
        if (n < 0) {
          rc = n;
          break;
        }
        if (n == 0) {
          eof = 1;
          break;
        }
        input_edc = edc_compute(&tables, input_edc, queue + q_avail, (size_t)n);
        q_avail += (size_t)n;
      }
      if (rc != CLS_OK) break;
      avail = q_avail - q_pos;
    }

    if (avail == 0u) break;

    if (literal_skip > 0u) {
      literal_skip--;
      detecttype = 0;
    } else if (cur_type >= 2 && avail >= 0x10u && is_cd_sync(queue + q_pos) &&
               queue[q_pos + 0x0Fu] == 0x02u) {
      detecttype = 0;
      literal_skip = 15u;
    } else {
      detecttype = detect_sector(&tables, queue + q_pos, avail);
    }

    if (cur_type >= 0 &&
        (detecttype != cur_type ||
         (cur_type == 0 && cur_count >= ECM_MAX_LIT_RUN) ||
         (cur_type > 0 && cur_count >= ECM_MAX_SEC_RUN))) {
      rc = flush_run(callback, instance, cur_type, cur_count, run_buf, run_len);
      if (rc != CLS_OK) break;
      cur_count = 0u;
      run_len = 0u;
    }
    cur_type = detecttype;

    {
      const uint8_t *sec = queue + q_pos;
      switch (detecttype) {
        case 0:
          run_buf[run_len++] = sec[0];
          break;
        case 1:
          memcpy(run_buf + run_len, sec + 0x0Cu, 3u);
          run_len += 3u;
          memcpy(run_buf + run_len, sec + 0x10u, 0x800u);
          run_len += 0x800u;
          break;
        case 2:
          memcpy(run_buf + run_len, sec + 0x04u, 0x804u);
          run_len += 0x804u;
          break;
        case 3:
          memcpy(run_buf + run_len, sec + 0x04u, 0x918u);
          run_len += 0x918u;
          break;
      }
    }
    cur_count++;
    ssz = kSectorSize[detecttype];
    q_pos += ssz;
  }

  if (rc == CLS_OK && cur_count > 0u) {
    rc = flush_run(callback, instance, cur_type, cur_count, run_buf, run_len);
  }
  if (rc == CLS_OK) {
    uint8_t end_hdr[16];
    size_t hlen = encode_type_count(end_hdr, 0, 0u);
    put32lsb(end_hdr + hlen, input_edc);
    rc = write_exact(callback, instance, end_hdr, hlen + 4u);
  }

  free(queue);
  free(run_buf);
  return rc;
}

typedef struct EcmDecIn {
  CLS_CALLBACK *callback;
  void *instance;
  uint8_t *buf;
  size_t pos;
  size_t avail;
  int eof;
  int err;
} EcmDecIn;

static int dec_refill(EcmDecIn *in) {
  if (in->eof || in->err != CLS_OK) return 0;
  in->pos = 0u;
  in->avail = 0u;
  while (in->avail < ECM_IN_BUF_CAP) {
    int n = in->callback(in->instance, CLS_PARTIAL_READ, in->buf + in->avail,
                         (int)(ECM_IN_BUF_CAP - in->avail));
    if (n < 0) {
      in->err = n;
      return 0;
    }
    if (n == 0) {
      in->eof = 1;
      break;
    }
    in->avail += (size_t)n;
    break; /* return promptly on first partial chunk */
  }
  return in->avail > 0u;
}

static int dec_get_byte(EcmDecIn *in, uint8_t *out) {
  if (in->pos >= in->avail && !dec_refill(in)) return 0;
  *out = in->buf[in->pos++];
  return 1;
}

static int dec_read_exact(EcmDecIn *in, uint8_t *dst, size_t len) {
  size_t off = 0u;
  while (off < len) {
    size_t avail = in->avail - in->pos;
    if (avail == 0u) {
      if (!dec_refill(in)) return 0;
      avail = in->avail - in->pos;
    }
    {
      size_t take = len - off;
      if (take > avail) take = avail;
      memcpy(dst + off, in->buf + in->pos, take);
      in->pos += take;
      off += take;
    }
  }
  return 1;
}

static int cls_ecm_decompress(CLS_CALLBACK callback, void *instance) {
  EcmTables tables;
  EcmDecIn in;
  uint8_t *out_buf = NULL;
  uint8_t sector[2352];
  uint8_t magic[4];
  uint8_t edc_bytes[4];
  uint8_t trailing;
  uint32_t output_edc = 0;
  int rc = CLS_OK;

  ecm_tables_init(&tables);
  memset(&in, 0, sizeof(in));
  in.callback = callback;
  in.instance = instance;
  in.err = CLS_OK;
  in.buf = (uint8_t *)malloc(ECM_IN_BUF_CAP);
  out_buf = (uint8_t *)malloc(ECM_OUT_BUF_CAP);
  if (!in.buf || !out_buf) {
    free(in.buf);
    free(out_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  if (!dec_read_exact(&in, magic, 4u)) {
    rc = (in.err != CLS_OK) ? in.err : CLS_ERROR_BAD_COMPRESSED_DATA;
    goto done;
  }
  if (magic[0] != 'E' || magic[1] != 'C' || magic[2] != 'M' || magic[3] != 0x00u) {
    rc = CLS_ERROR_BAD_COMPRESSED_DATA;
    goto done;
  }

  for (;;) {
    uint8_t c = 0;
    int type;
    uint32_t num;
    int bits = 5;
    uint64_t count;

    if (!dec_get_byte(&in, &c)) {
      rc = (in.err != CLS_OK) ? in.err : CLS_ERROR_BAD_COMPRESSED_DATA;
      goto done;
    }
    type = (int)(c & 3u);
    num = (uint32_t)((c >> 2) & 0x1Fu);
    while (c & 0x80u) {
      if (!dec_get_byte(&in, &c)) {
        rc = (in.err != CLS_OK) ? in.err : CLS_ERROR_BAD_COMPRESSED_DATA;
        goto done;
      }
      if (bits > 31 || ((uint32_t)(c & 0x7Fu)) >= (0x80000000u >> (bits - 1))) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto done;
      }
      num |= ((uint32_t)(c & 0x7Fu)) << bits;
      bits += 7;
    }
    if (num == 0xFFFFFFFFu) {
      if (type != 0) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto done;
      }
      break;
    }
    count = (uint64_t)num + 1u;

    if (type == 0) {
      while (count > 0u) {
        size_t chunk = (count > ECM_OUT_BUF_CAP) ? ECM_OUT_BUF_CAP : (size_t)count;
        if (!dec_read_exact(&in, out_buf, chunk)) {
          rc = (in.err != CLS_OK) ? in.err : CLS_ERROR_BAD_COMPRESSED_DATA;
          goto done;
        }
        output_edc = edc_compute(&tables, output_edc, out_buf, chunk);
        rc = write_exact(callback, instance, out_buf, chunk);
        if (rc != CLS_OK) goto done;
        count -= chunk;
      }
    } else {
      size_t out_fill = 0u;
      for (; count > 0u; count--) {
        const uint8_t *wptr = NULL;
        size_t wlen = 0u;
        switch (type) {
          case 1:
            if (!dec_read_exact(&in, sector + 0x0Cu, 3u) ||
                !dec_read_exact(&in, sector + 0x10u, 0x800u)) {
              rc = (in.err != CLS_OK) ? in.err : CLS_ERROR_BAD_COMPRESSED_DATA;
              goto done;
            }
            reconstruct_sector(&tables, sector, 1);
            wptr = sector;
            wlen = 2352u;
            break;
          case 2:
            if (!dec_read_exact(&in, sector + 0x14u, 0x804u)) {
              rc = (in.err != CLS_OK) ? in.err : CLS_ERROR_BAD_COMPRESSED_DATA;
              goto done;
            }
            reconstruct_sector(&tables, sector, 2);
            wptr = sector + 0x10u;
            wlen = 2336u;
            break;
          case 3:
            if (!dec_read_exact(&in, sector + 0x14u, 0x918u)) {
              rc = (in.err != CLS_OK) ? in.err : CLS_ERROR_BAD_COMPRESSED_DATA;
              goto done;
            }
            reconstruct_sector(&tables, sector, 3);
            wptr = sector + 0x10u;
            wlen = 2336u;
            break;
        }
        output_edc = edc_compute(&tables, output_edc, wptr, wlen);
        if (out_fill + wlen > ECM_OUT_BUF_CAP) {
          rc = write_exact(callback, instance, out_buf, out_fill);
          if (rc != CLS_OK) goto done;
          out_fill = 0u;
        }
        memcpy(out_buf + out_fill, wptr, wlen);
        out_fill += wlen;
      }
      if (out_fill > 0u) {
        rc = write_exact(callback, instance, out_buf, out_fill);
        if (rc != CLS_OK) goto done;
      }
    }
  }

  if (!dec_read_exact(&in, edc_bytes, 4u)) {
    rc = (in.err != CLS_OK) ? in.err : CLS_ERROR_BAD_COMPRESSED_DATA;
    goto done;
  }
  if (dec_get_byte(&in, &trailing)) {
    rc = CLS_ERROR_BAD_COMPRESSED_DATA;
    goto done;
  }
  if (in.err != CLS_OK) {
    rc = in.err;
    goto done;
  }
  if (get32lsb(edc_bytes) != output_edc) {
    rc = CLS_ERROR_BAD_COMPRESSED_DATA;
    goto done;
  }

done:
  free(in.buf);
  free(out_buf);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* Parameter validation & CLS v0.10 entrypoint                               */
/* ------------------------------------------------------------------------- */

static int check_params(CLS_CALLBACK callback, void *instance) {
  char buf[256];
  int rc;
  buf[0] = '\0';
  rc = callback(instance, CLS_GET_PARAMSTR, buf, (int)sizeof(buf));
  if (rc == CLS_ERROR_NOT_IMPLEMENTED) return CLS_OK;
  if (rc < 0) return rc;
  for (const char *p = buf; *p != '\0'; p++) {
    if (!isspace((unsigned char)*p) && *p != ':' && *p != ',') {
      return CLS_ERROR_INVALID_COMPRESSOR;
    }
  }
  return CLS_OK;
}

static int do_probe(CLS_CALLBACK callback, void *instance) {
  static const uint8_t sync12[12] = {
      0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
      0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00
  };
  uint8_t buf[32];
  int got = 0;
  while (got < (int)sizeof(buf)) {
    int n = callback(instance, CLS_PARTIAL_READ, buf + got, (int)sizeof(buf) - got);
    if (n == CLS_ERROR_NOT_IMPLEMENTED && got == 0) {
      n = callback(instance, CLS_FULL_READ, buf, (int)sizeof(buf));
      if (n < 0) return n;
      got = n;
      break;
    }
    if (n < 0) return n;
    if (n == 0) break;
    got += n;
  }
  if (got >= 16 && memcmp(buf, sync12, 12) == 0 &&
      (buf[15] == 1u || buf[15] == 2u)) {
    return 90;
  }
  return 0;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  int rc;
  switch (op) {
    case CLS_INIT:
      callback(instance, CLS_ID, (void *)"ecm.cdimage", 0);
      callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
      (void)callback(instance, CLS_DESC, (void *)"Lossless CD-ROM ECM sector preprocessor", 0);
      (void)callback(instance, CLS_HELP, (void *)"Usage: -mecm  (no options; bit-exact CD sync/ECC stripping)", 0);
      callback(instance, CLS_THREAD_SAFE, NULL, 1);
      rc = callback(instance, CLS_STREAM_MODE, NULL,
                    CLS_MODE_STREAMING | CLS_MODE_DETERMINISTIC);
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      return CLS_OK;
    case CLS_PROBE:
      return do_probe(callback, instance);
    case CLS_DONE:
    case CLS_FLUSH:
      return CLS_OK;
    case CLS_PREPARE_METHOD:
      rc = check_params(callback, instance);
      if (rc != CLS_OK) return rc;
      callback(instance, CLS_MEMORY, NULL, (int)(ECM_QUEUE_CAP + ECM_RUN_BUF_CAP));
      callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)(ECM_IN_BUF_CAP + ECM_OUT_BUF_CAP));
      callback(instance, CLS_EXPAND_DATA, NULL, 0);
      return CLS_OK;
    case CLS_COMPRESS:
      rc = check_params(callback, instance);
      if (rc != CLS_OK) return rc;
      return cls_ecm_compress(callback, instance);
    case CLS_DECOMPRESS:
      return cls_ecm_decompress(callback, instance);
    default:
      return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
