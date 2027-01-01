/*
 * cls-rz.c - 64-bit FreeArc CLS v0.10 streaming Razor RZ 1.03.7 plugin
 *
 * Built on seb3773/RZ-c pure C11 reimplementation of Razor RZ 1.03.7
 * (ROLZ + optimal DP parser + 16 jump-table predictors + LMS audio filters +
 * x86 EXE call/branch relocation filter + backward 16-bit range coder),
 * wrapped in a bounded-memory chunked framing format (`RZC1`) with IEEE
 * CRC-32 integrity checks and automatic uncompressed fallback.
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "rz_common.h"
#include "rz_decode.h"
#include "rz_enc_priv.h"
#include "rz_encode.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define RZC_MAGIC_0 'R'
#define RZC_MAGIC_1 'Z'
#define RZC_MAGIC_2 'C'
#define RZC_MAGIC_3 '1'
#define RZC_FMT_VER 1U
#define RZC_HDR_LEN 12U

#define RZC_FLAG_STORED 0x01U

#define RZC_MIN_WIN (1U * 1024U * 1024U)
#define RZC_MAX_WIN (1023U * 1024U * 1024U)
#define RZC_DEFAULT_WIN (64U * 1024U * 1024U)

#define RZC_MIN_BLK (64U * 1024U)
#define RZC_MAX_BLK (64U * 1024U * 1024U)
#define RZC_DEFAULT_BLK (16U * 1024U * 1024U)

#define RZC_MAX_BLOCKS 4096U
#define RZC_MAX_REPEATS (1U << 24)

typedef struct {
  uint32_t window;   /* RZ window in bytes [1 MiB, 1023 MiB] (default: 64 MiB) */
  uint32_t blk_size; /* chunk size in bytes [64 KiB, 64 MiB] (default: 16 MiB) */
  int verify;        /* 1 = verify decoded raw_crc (default: 1) */
} RzOpts;

static void write_le16(uint8_t *dst, uint16_t v) {
  dst[0] = (uint8_t)(v & 0xffu);
  dst[1] = (uint8_t)((v >> 8) & 0xffu);
}

static void write_le32(uint8_t *dst, uint32_t v) {
  dst[0] = (uint8_t)(v & 0xffu);
  dst[1] = (uint8_t)((v >> 8) & 0xffu);
  dst[2] = (uint8_t)((v >> 16) & 0xffu);
  dst[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint16_t read_le16(const uint8_t *src) {
  return (uint16_t)((uint16_t)src[0] | ((uint16_t)src[1] << 8));
}

static uint32_t read_le32(const uint8_t *src) {
  return (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
         ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

static uint32_t rz_crc32_buf(const uint8_t *p, size_t n) {
  return n ? (rz_crc32_update(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu) : 0u;
}

static int cls_read_exact(CLS_CALLBACK cb, void *inst, uint8_t *buf,
                          size_t need, size_t *got_out) {
  size_t done = 0;
  while (done < need) {
    size_t rem = need - done;
    int req = (rem > (size_t)INT_MAX) ? INT_MAX : (int)rem;
    int n = cb(inst, CLS_PARTIAL_READ, buf + done, req);
    if (n == CLS_ERROR_NOT_IMPLEMENTED) {
      n = cb(inst, CLS_FULL_READ, buf + done, req);
    }
    if (n < 0)
      return n;
    if (n == 0)
      break;
    done += (size_t)n;
  }
  *got_out = done;
  return CLS_OK;
}

static int cls_write_all(CLS_CALLBACK cb, void *inst, const uint8_t *buf,
                         size_t len) {
  size_t done = 0;
  while (done < len) {
    size_t rem = len - done;
    int req = (rem > (size_t)INT_MAX) ? INT_MAX : (int)rem;
    int n = cb(inst, CLS_PARTIAL_WRITE, (void *)(buf + done), req);
    if (n == CLS_ERROR_NOT_IMPLEMENTED) {
      n = cb(inst, CLS_FULL_WRITE, (void *)(buf + done), req);
    }
    if (n < 0)
      return n;
    if (n == 0)
      return CLS_ERROR_WRITE;
    done += (size_t)n;
  }
  return CLS_OK;
}

static int parse_size_bytes(const char *s, uint32_t min_b, uint32_t max_b,
                            uint32_t *out) {
  if (!s || !*s || !isdigit((unsigned char)s[0]))
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s || v == 0)
    return 0;

  uint64_t mul = 0;
  if (*endp == '\0') {
    /* Bare number means MiB (matches rz -d convention). */
    mul = 1048576ULL;
  } else {
    char u0 = (char)tolower((unsigned char)endp[0]);
    char u1 = (char)tolower((unsigned char)endp[1]);
    if (u0 == 'b' && endp[1] == '\0') {
      mul = 1ULL;
    } else if (u0 == 'k' && (endp[1] == '\0' || (u1 == 'b' && endp[2] == '\0'))) {
      mul = 1024ULL;
    } else if (u0 == 'm' && (endp[1] == '\0' || (u1 == 'b' && endp[2] == '\0'))) {
      mul = 1048576ULL;
    } else {
      return 0;
    }
  }
  if (v > (uint64_t)max_b / mul)
    return 0;
  uint64_t bytes = v * mul;
  if (bytes < (uint64_t)min_b || bytes > (uint64_t)max_b)
    return 0;
  *out = (uint32_t)bytes;
  return 1;
}

static int parse_rz_opts(const char *params, RzOpts *opts) {
  opts->window = RZC_DEFAULT_WIN;
  opts->blk_size = RZC_DEFAULT_BLK;
  opts->verify = 1;

  if (!params || !*params)
    return 1;

  char copy[CLS_MAX_PARAMSTR_SIZE];
  size_t plen = strlen(params);
  if (plen >= sizeof(copy))
    return 0;
  memcpy(copy, params, plen + 1);

  char *p = copy;
  while (*p) {
    while (*p == ':' || *p == ' ' || *p == '\t')
      p++;
    if (!*p)
      break;
    char *tok = p;
    while (*p && *p != ':' && *p != ' ' && *p != '\t')
      p++;
    if (*p)
      *p++ = '\0';

    if ((tok[0] == 'd' || tok[0] == 'w') && tok[1] == '=') {
      if (!parse_size_bytes(tok + 2, RZC_MIN_WIN, RZC_MAX_WIN, &opts->window))
        return 0;
    } else if ((tok[0] == 'd' || tok[0] == 'w') &&
               isdigit((unsigned char)tok[1])) {
      if (!parse_size_bytes(tok + 1, RZC_MIN_WIN, RZC_MAX_WIN, &opts->window))
        return 0;
    } else if (tok[0] == 'b' && tok[1] == '=') {
      if (!parse_size_bytes(tok + 2, RZC_MIN_BLK, RZC_MAX_BLK, &opts->blk_size))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_size_bytes(tok + 1, RZC_MIN_BLK, RZC_MAX_BLK, &opts->blk_size))
        return 0;
    } else if (strcmp(tok, "verify=0") == 0) {
      opts->verify = 0;
    } else if (strcmp(tok, "verify=1") == 0) {
      opts->verify = 1;
    } else {
      return 0;
    }
  }
  return 1;
}

static void free_enc_blocks(RzEncBlock *blocks, size_t n) {
  if (!blocks)
    return;
  for (size_t i = 0; i < n; i++)
    free(blocks[i].payload);
  free(blocks);
}

static int compress_chunk_rz(CLS_CALLBACK cb, void *inst,
                             const uint8_t *raw_in, uint32_t raw_len,
                             uint32_t win_opt) {
  uint32_t raw_crc = rz_crc32_buf(raw_in, (size_t)raw_len);
  uint32_t eff_win = RZC_MIN_WIN;
  if (raw_len > eff_win)
    eff_win = (raw_len + 1023u) & ~1023u;
  if (eff_win > win_opt)
    eff_win = win_opt;
  if (eff_win < RZC_MIN_WIN)
    eff_win = RZC_MIN_WIN;

  uint8_t *solid = (uint8_t *)malloc((size_t)raw_len);
  if (!solid)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  memcpy(solid, raw_in, (size_t)raw_len);

  uint8_t *cmd_payload = NULL;
  uint8_t *filt_a = NULL, *filt_b = NULL, *ctrl_payload = NULL;
  size_t cmd_pn = 0, filt_a_n = 0, filt_b_n = 0, ctrl_pn = 0;
  uint32_t *chunk_a = NULL, *chunk_b = NULL;
  size_t chunk_n = 0;
  RzEncBlock *data_blocks = NULL, *table_blocks = NULL;
  size_t data_bn = 0, table_bn = 0;
  size_t *data_flush = NULL, *table_flush = NULL;
  size_t data_flush_n = 0, table_flush_n = 0;
  RepeatRec *reps = NULL;
  size_t nrep = 0;
  size_t solid_n = (size_t)raw_len;
  int rc = CLS_OK;
  int use_stored = 0;

  if (find_repeats(solid, solid_n, &reps, &nrep) != 0) {
    rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
    goto done;
  }
  for (size_t i = nrep; i-- > 0;) {
    size_t head = reps[i].head;
    size_t len = reps[i].len;
    size_t tail = solid_n - head - len;
    if (tail)
      memmove(solid + head, solid + head + len, tail);
    solid_n -= len;
  }
  cmd_payload = encode_commands((uint32_t)solid_n, reps, nrep, &cmd_pn);
  free(reps);
  reps = NULL;
  if (!cmd_payload) {
    rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
    goto done;
  }

  if (solid_n > 0) {
    if (filter_encode(solid, solid_n, &filt_a, &filt_a_n, &filt_b, &filt_b_n,
                      &ctrl_payload, &ctrl_pn, &chunk_a, &chunk_b,
                      &chunk_n) != 0) {
      rc = CLS_ERROR_GENERAL;
      goto done;
    }
    allow_rolz = 1;
    allow_rolz_comb = 1;
    if (filt_a_n > 0 &&
        compress_bytes(filt_a, filt_a_n, eff_win, &data_blocks, &data_bn,
                       &data_flush, &data_flush_n) != 0) {
      rc = CLS_ERROR_GENERAL;
      goto done;
    }
    allow_rolz = 0;
    allow_rolz_comb = 0;
    if (filt_b_n > 0 &&
        compress_bytes(filt_b, filt_b_n, eff_win, &table_blocks, &table_bn,
                       &table_flush, &table_flush_n) != 0) {
      rc = CLS_ERROR_GENERAL;
      goto done;
    }
  }

  /* Check encoded payload size vs raw chunk for automatic stored fallback. */
  if (data_bn > RZC_MAX_BLOCKS || table_bn > RZC_MAX_BLOCKS ||
      cmd_pn > (size_t)UINT32_MAX || ctrl_pn > (size_t)UINT32_MAX) {
    use_stored = 1;
  } else {
    uint64_t pay_sz = 20ULL + (uint64_t)cmd_pn + (uint64_t)ctrl_pn;
    for (size_t i = 0; i < data_bn; i++)
      pay_sz += 4ULL + (uint64_t)data_blocks[i].len;
    for (size_t i = 0; i < table_bn; i++)
      pay_sz += 4ULL + (uint64_t)table_blocks[i].len;
    if (pay_sz + 4ULL >= (uint64_t)raw_len)
      use_stored = 1;
  }

  uint8_t chdr[9];
  write_le32(chdr + 0, raw_len);
  chdr[4] = use_stored ? RZC_FLAG_STORED : 0u;
  write_le32(chdr + 5, raw_crc);
  rc = cls_write_all(cb, inst, chdr, sizeof(chdr));
  if (rc != CLS_OK)
    goto done;

  if (use_stored) {
    rc = cls_write_all(cb, inst, raw_in, (size_t)raw_len);
    goto done;
  }

  {
    uint8_t meta[20];
    write_le32(meta + 0, eff_win);
    write_le32(meta + 4, (uint32_t)solid_n);
    write_le32(meta + 8, (uint32_t)cmd_pn);
    write_le32(meta + 12, (uint32_t)ctrl_pn);
    write_le16(meta + 16, (uint16_t)data_bn);
    write_le16(meta + 18, (uint16_t)table_bn);

    uint32_t pcrc = 0xFFFFFFFFu;
    pcrc = rz_crc32_update(pcrc, meta, sizeof(meta));
    if (cmd_pn)
      pcrc = rz_crc32_update(pcrc, cmd_payload, cmd_pn);
    if (ctrl_pn)
      pcrc = rz_crc32_update(pcrc, ctrl_payload, ctrl_pn);
    for (size_t i = 0; i < data_bn; i++) {
      uint8_t lb[4];
      write_le32(lb, (uint32_t)data_blocks[i].len);
      pcrc = rz_crc32_update(pcrc, lb, 4);
      if (data_blocks[i].len)
        pcrc = rz_crc32_update(pcrc, data_blocks[i].payload, data_blocks[i].len);
    }
    for (size_t i = 0; i < table_bn; i++) {
      uint8_t lb[4];
      write_le32(lb, (uint32_t)table_blocks[i].len);
      pcrc = rz_crc32_update(pcrc, lb, 4);
      if (table_blocks[i].len)
        pcrc = rz_crc32_update(pcrc, table_blocks[i].payload, table_blocks[i].len);
    }
    pcrc ^= 0xFFFFFFFFu;

    uint8_t crc_buf[4];
    write_le32(crc_buf, pcrc);
    if ((rc = cls_write_all(cb, inst, meta, sizeof(meta))) != CLS_OK)
      goto done;
    if (cmd_pn && (rc = cls_write_all(cb, inst, cmd_payload, cmd_pn)) != CLS_OK)
      goto done;
    if (ctrl_pn && (rc = cls_write_all(cb, inst, ctrl_payload, ctrl_pn)) != CLS_OK)
      goto done;
    for (size_t i = 0; i < data_bn; i++) {
      uint8_t lb[4];
      write_le32(lb, (uint32_t)data_blocks[i].len);
      if ((rc = cls_write_all(cb, inst, lb, 4)) != CLS_OK)
        goto done;
      if (data_blocks[i].len &&
          (rc = cls_write_all(cb, inst, data_blocks[i].payload,
                              data_blocks[i].len)) != CLS_OK)
        goto done;
    }
    for (size_t i = 0; i < table_bn; i++) {
      uint8_t lb[4];
      write_le32(lb, (uint32_t)table_blocks[i].len);
      if ((rc = cls_write_all(cb, inst, lb, 4)) != CLS_OK)
        goto done;
      if (table_blocks[i].len &&
          (rc = cls_write_all(cb, inst, table_blocks[i].payload,
                              table_blocks[i].len)) != CLS_OK)
        goto done;
    }
    rc = cls_write_all(cb, inst, crc_buf, sizeof(crc_buf));
  }

done:
  allow_rolz = 1;
  allow_rolz_comb = 1;
  free(reps);
  free(solid);
  free(cmd_payload);
  free(filt_a);
  free(filt_b);
  free(ctrl_payload);
  free(chunk_a);
  free(chunk_b);
  free(data_flush);
  free(table_flush);
  free_enc_blocks(data_blocks, data_bn);
  free_enc_blocks(table_blocks, table_bn);
  return rc;
}

static int cls_rz_compress(CLS_CALLBACK cb, void *inst, const RzOpts *opts) {
  init_enc_tables();

  uint8_t hdr[RZC_HDR_LEN];
  hdr[0] = RZC_MAGIC_0;
  hdr[1] = RZC_MAGIC_1;
  hdr[2] = RZC_MAGIC_2;
  hdr[3] = RZC_MAGIC_3;
  hdr[4] = RZC_FMT_VER;
  hdr[5] = 0;
  write_le16(hdr + 6, 0);
  write_le32(hdr + 8, opts->blk_size);
  int rc = cls_write_all(cb, inst, hdr, sizeof(hdr));
  if (rc != CLS_OK)
    return rc;

  uint8_t *in_buf = (uint8_t *)malloc((size_t)opts->blk_size);
  if (!in_buf)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  for (;;) {
    size_t got = 0;
    rc = cls_read_exact(cb, inst, in_buf, (size_t)opts->blk_size, &got);
    if (rc != CLS_OK) {
      free(in_buf);
      return rc;
    }
    if (got == 0)
      break;
    rc = compress_chunk_rz(cb, inst, in_buf, (uint32_t)got, opts->window);
    if (rc != CLS_OK) {
      free(in_buf);
      return rc;
    }
    if (got < (size_t)opts->blk_size)
      break;
  }

  free(in_buf);
  uint8_t eof_mark[4] = {0, 0, 0, 0};
  return cls_write_all(cb, inst, eof_mark, sizeof(eof_mark));
}

static void rz_repeat_expand(uint8_t *out, size_t head, size_t len,
                             size_t back) {
  if (back >= len) {
    memcpy(out + head, out + head - back, len);
    return;
  }
  memcpy(out + head, out + head - back, back);
  size_t filled = back;
  while (filled < len) {
    size_t chunk = (filled < len - filled) ? filled : (len - filled);
    memcpy(out + head + filled, out + head, chunk);
    filled += chunk;
  }
}

static int read_repeats_bounded(const uint8_t *cmd, size_t cmd_len,
                                uint32_t *literal_count, RzRepeat *stack,
                                size_t stack_cap, size_t *rec_n,
                                RzRepeat **out) {
  char err[128];
  if (rz_read_commands(cmd, cmd_len, literal_count, stack, stack_cap, rec_n,
                       err, sizeof(err)) == 0) {
    *out = stack;
    return 0;
  }
  if (!strstr(err, "too many repeat records"))
    return -1;
  size_t cap = 4096;
  while (cap <= RZC_MAX_REPEATS) {
    RzRepeat *nr = (RzRepeat *)malloc(cap * sizeof(*nr));
    if (!nr)
      return -2;
    if (rz_read_commands(cmd, cmd_len, literal_count, nr, cap, rec_n, err,
                         sizeof(err)) == 0) {
      *out = nr;
      return 0;
    }
    free(nr);
    if (!strstr(err, "too many repeat records"))
      return -1;
    cap *= 2;
  }
  return -1;
}

static void free_payloads(RzPayload *arr, size_t n) {
  if (!arr)
    return;
  for (size_t i = 0; i < n; i++)
    free((void *)arr[i].payload);
  free(arr);
}

static int read_payload_array(CLS_CALLBACK cb, void *inst, uint16_t count,
                              uint32_t max_total, uint32_t *pcrc,
                              uint64_t *budget_rem, RzPayload **out_arr) {
  *out_arr = NULL;
  if (count == 0)
    return CLS_OK;
  if (count > RZC_MAX_BLOCKS)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  RzPayload *arr = (RzPayload *)calloc(count, sizeof(*arr));
  if (!arr)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;

  for (uint16_t i = 0; i < count; i++) {
    uint8_t lb[4];
    size_t got = 0;
    int rc = cls_read_exact(cb, inst, lb, 4, &got);
    if (rc != CLS_OK) {
      free_payloads(arr, count);
      return rc;
    }
    if (got != 4) {
      free_payloads(arr, count);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    *pcrc = rz_crc32_update(*pcrc, lb, 4);
    uint32_t blen = read_le32(lb);
    if (blen > max_total || (uint64_t)blen > *budget_rem) {
      free_payloads(arr, count);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    *budget_rem -= (uint64_t)blen;
    uint8_t *buf = (uint8_t *)malloc(blen ? (size_t)blen : 1u);
    if (!buf) {
      free_payloads(arr, count);
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }
    if (blen > 0) {
      rc = cls_read_exact(cb, inst, buf, (size_t)blen, &got);
      if (rc != CLS_OK) {
        free(buf);
        free_payloads(arr, count);
        return rc;
      }
      if (got != (size_t)blen) {
        free(buf);
        free_payloads(arr, count);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      *pcrc = rz_crc32_update(*pcrc, buf, (size_t)blen);
    }
    arr[i].payload = buf;
    arr[i].len = (size_t)blen;
  }
  *out_arr = arr;
  return CLS_OK;
}

static int cls_rz_decompress(CLS_CALLBACK cb, void *inst, const RzOpts *opts) {
  uint8_t hdr[RZC_HDR_LEN];
  size_t got = 0;
  int rc = cls_read_exact(cb, inst, hdr, sizeof(hdr), &got);
  if (rc != CLS_OK)
    return rc;
  if (got != sizeof(hdr))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  if (hdr[0] != RZC_MAGIC_0 || hdr[1] != RZC_MAGIC_1 ||
      hdr[2] != RZC_MAGIC_2 || hdr[3] != RZC_MAGIC_3 ||
      hdr[4] != RZC_FMT_VER || hdr[5] != 0 || read_le16(hdr + 6) != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint32_t blk_size = read_le32(hdr + 8);
  if (blk_size < RZC_MIN_BLK || blk_size > RZC_MAX_BLK)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  for (;;) {
    uint8_t len_b[4];
    rc = cls_read_exact(cb, inst, len_b, 4, &got);
    if (rc != CLS_OK)
      return rc;
    if (got != 4)
      return CLS_ERROR_BAD_COMPRESSED_DATA;

    uint32_t raw_len = read_le32(len_b);
    if (raw_len == 0)
      break;
    if (raw_len > blk_size)
      return CLS_ERROR_BAD_COMPRESSED_DATA;

    uint8_t fh[5];
    rc = cls_read_exact(cb, inst, fh, 5, &got);
    if (rc != CLS_OK)
      return rc;
    if (got != 5)
      return CLS_ERROR_BAD_COMPRESSED_DATA;

    uint8_t flags = fh[0];
    uint32_t raw_crc = read_le32(fh + 1);
    if (flags & ~RZC_FLAG_STORED)
      return CLS_ERROR_BAD_COMPRESSED_DATA;

    if (flags & RZC_FLAG_STORED) {
      uint8_t *raw_buf = (uint8_t *)malloc((size_t)raw_len);
      if (!raw_buf)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      rc = cls_read_exact(cb, inst, raw_buf, (size_t)raw_len, &got);
      if (rc != CLS_OK) {
        free(raw_buf);
        return rc;
      }
      if (got != (size_t)raw_len ||
          rz_crc32_buf(raw_buf, (size_t)raw_len) != raw_crc) {
        free(raw_buf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      rc = cls_write_all(cb, inst, raw_buf, (size_t)raw_len);
      free(raw_buf);
      if (rc != CLS_OK)
        return rc;
      continue;
    }

    uint8_t meta[20];
    rc = cls_read_exact(cb, inst, meta, sizeof(meta), &got);
    if (rc != CLS_OK)
      return rc;
    if (got != sizeof(meta))
      return CLS_ERROR_BAD_COMPRESSED_DATA;

    uint32_t win_bytes = read_le32(meta + 0);
    uint32_t expected_lit = read_le32(meta + 4);
    uint32_t cmd_len = read_le32(meta + 8);
    uint32_t ctrl_len = read_le32(meta + 12);
    uint16_t n_data = read_le16(meta + 16);
    uint16_t n_tab = read_le16(meta + 18);

    uint64_t max_pay = (uint64_t)raw_len + 65536ULL;
    if (win_bytes < RZC_MIN_WIN || win_bytes > RZC_MAX_WIN ||
        expected_lit > raw_len || cmd_len == 0 ||
        n_data > RZC_MAX_BLOCKS || n_tab > RZC_MAX_BLOCKS ||
        (uint64_t)cmd_len + (uint64_t)ctrl_len > max_pay)
      return CLS_ERROR_BAD_COMPRESSED_DATA;

    uint64_t budget = max_pay - (uint64_t)cmd_len - (uint64_t)ctrl_len;
    uint32_t pcrc = rz_crc32_update(0xFFFFFFFFu, meta, sizeof(meta));
    uint8_t *cmd_buf = (uint8_t *)malloc((size_t)cmd_len);
    uint8_t *ctrl_buf = ctrl_len ? (uint8_t *)malloc((size_t)ctrl_len) : NULL;
    RzPayload *data_blocks = NULL, *table_blocks = NULL;
    uint8_t *lit_buf = NULL;
    uint8_t *out_buf = NULL;
    RzRepeat recs_stack[64];
    RzRepeat *recs = NULL;
    size_t rec_n = 0;

    if (!cmd_buf || (ctrl_len && !ctrl_buf)) {
      rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto chunk_fail;
    }
    rc = cls_read_exact(cb, inst, cmd_buf, (size_t)cmd_len, &got);
    if (rc != CLS_OK)
      goto chunk_fail;
    if (got != (size_t)cmd_len) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto chunk_fail;
    }
    pcrc = rz_crc32_update(pcrc, cmd_buf, (size_t)cmd_len);

    if (ctrl_len > 0) {
      rc = cls_read_exact(cb, inst, ctrl_buf, (size_t)ctrl_len, &got);
      if (rc != CLS_OK)
        goto chunk_fail;
      if (got != (size_t)ctrl_len) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto chunk_fail;
      }
      pcrc = rz_crc32_update(pcrc, ctrl_buf, (size_t)ctrl_len);
    }

    rc = read_payload_array(cb, inst, n_data, (uint32_t)max_pay, &pcrc, &budget,
                            &data_blocks);
    if (rc != CLS_OK)
      goto chunk_fail;
    rc = read_payload_array(cb, inst, n_tab, (uint32_t)max_pay, &pcrc, &budget,
                            &table_blocks);
    if (rc != CLS_OK)
      goto chunk_fail;

    uint8_t crc_b[4];
    rc = cls_read_exact(cb, inst, crc_b, 4, &got);
    if (rc != CLS_OK)
      goto chunk_fail;
    if (got != 4 || (pcrc ^ 0xFFFFFFFFu) != read_le32(crc_b)) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto chunk_fail;
    }

    uint32_t literal_count = 0;
    int rrc = read_repeats_bounded(cmd_buf, (size_t)cmd_len, &literal_count,
                                   recs_stack,
                                   sizeof(recs_stack) / sizeof(recs_stack[0]),
                                   &rec_n, &recs);
    if (rrc == -2) {
      rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto chunk_fail;
    }
    if (rrc != 0 || literal_count != expected_lit) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto chunk_fail;
    }

    if (literal_count > 0) {
      if (rz_decode_literal(data_blocks, (size_t)n_data, table_blocks,
                            (size_t)n_tab, ctrl_buf, (size_t)ctrl_len,
                            literal_count, &lit_buf, NULL, 0) != 0) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto chunk_fail;
      }
    }

    if (rec_n == 0) {
      if ((size_t)literal_count != (size_t)raw_len ||
          (raw_len > 0 && !lit_buf)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto chunk_fail;
      }
      if (opts->verify &&
          rz_crc32_buf(lit_buf, (size_t)raw_len) != raw_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto chunk_fail;
      }
      rc = cls_write_all(cb, inst, lit_buf, (size_t)raw_len);
    } else {
      uint64_t final_n = (uint64_t)literal_count;
      for (size_t i = 0; i < rec_n; i++) {
        final_n += (uint64_t)recs[i].length;
        if (final_n > (uint64_t)raw_len) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto chunk_fail;
        }
      }
      if (final_n != (uint64_t)raw_len) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto chunk_fail;
      }
      out_buf = (uint8_t *)malloc((size_t)raw_len);
      if (!out_buf) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto chunk_fail;
      }
      size_t prev_end = 0, shift = 0;
      for (size_t i = 0; i < rec_n; i++) {
        size_t head = (size_t)recs[i].dist;
        size_t len = (size_t)recs[i].length;
        size_t end = head + len;
        size_t period = recs[i].period ? recs[i].period : (uint32_t)head;
        size_t back = (recs[i].period && recs[i].period < head)
                          ? (head - recs[i].period)
                          : period;
        if (head == 0 || end < head || end > (size_t)raw_len || back == 0 ||
            head < prev_end || back > head) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto chunk_fail;
        }
        if (head > prev_end) {
          size_t copy_n = head - prev_end;
          if (!lit_buf || prev_end < shift ||
              (prev_end - shift) + copy_n > (size_t)literal_count) {
            rc = CLS_ERROR_BAD_COMPRESSED_DATA;
            goto chunk_fail;
          }
          memcpy(out_buf + prev_end, lit_buf + (prev_end - shift), copy_n);
        }
        rz_repeat_expand(out_buf, head, len, back);
        shift += len;
        prev_end = end;
      }
      if ((size_t)raw_len > prev_end) {
        size_t copy_n = (size_t)raw_len - prev_end;
        if (!lit_buf || prev_end < shift ||
            (prev_end - shift) + copy_n > (size_t)literal_count) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto chunk_fail;
        }
        memcpy(out_buf + prev_end, lit_buf + (prev_end - shift), copy_n);
      }
      if (opts->verify &&
          rz_crc32_buf(out_buf, (size_t)raw_len) != raw_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto chunk_fail;
      }
      rc = cls_write_all(cb, inst, out_buf, (size_t)raw_len);
    }

  chunk_fail:
    if (recs && recs != recs_stack)
      free(recs);
    free(out_buf);
    free(lit_buf);
    free_payloads(data_blocks, n_data);
    free_payloads(table_blocks, n_tab);
    free(ctrl_buf);
    free(cmd_buf);
    if (rc != CLS_OK)
      return rc;
  }

  /* Reject trailing garbage after EOF sentinel. */
  uint8_t trail;
  int trc = cb(inst, CLS_PARTIAL_READ, &trail, 1);
  if (trc < 0 && trc != CLS_ERROR_NOT_IMPLEMENTED)
    return trc;
  if (trc == CLS_ERROR_NOT_IMPLEMENTED) {
    trc = cb(inst, CLS_FULL_READ, &trail, 1);
    if (trc < 0)
      return trc;
  }
  if (trc > 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  return CLS_OK;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback)
    return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"freearc.rz", 0);
    callback(instance, CLS_VERSION, (void *)"1.03.7", 0);
    (void)callback(instance, CLS_DESC,
                   (void *)"Razor RZ 1.03.7 high-ratio compressor", 0);
    (void)callback(
        instance, CLS_HELP,
        (void *)"Usage: -mrz[:d=1m..1023m][:b=64k..64m][:verify=0|1]", 0);
    /* Core encoder uses static tables and allow_rolz globals; serialize calls. */
    callback(instance, CLS_THREAD_SAFE, NULL, 0);
    return CLS_OK;

  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;

  case CLS_PREPARE_METHOD: {
    char params[CLS_MAX_PARAMSTR_SIZE];
    RzOpts opts;
    memset(params, 0, sizeof(params));
    int rc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    if (!parse_rz_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    uint64_t eff_w = (opts.window < opts.blk_size) ? opts.window : opts.blk_size;
    uint64_t cmem = eff_w * 4ULL + (uint64_t)opts.blk_size * 2ULL;
    uint64_t dmem = eff_w + (uint64_t)opts.blk_size * 2ULL;
    if (cmem > (uint64_t)INT_MAX)
      cmem = (uint64_t)INT_MAX;
    if (dmem > (uint64_t)INT_MAX)
      dmem = (uint64_t)INT_MAX;

    callback(instance, CLS_THREADS, NULL, 100);
    callback(instance, CLS_MEMORY, NULL, (int)cmem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)dmem);
    callback(instance, CLS_DECOMPRESSOR_VERSION, NULL, 1);
    return CLS_OK;
  }

  case CLS_COMPRESS: {
    char params[CLS_MAX_PARAMSTR_SIZE];
    RzOpts opts;
    memset(params, 0, sizeof(params));
    int rc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    if (!parse_rz_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_rz_compress(callback, instance, &opts);
  }

  case CLS_DECOMPRESS: {
    char params[CLS_MAX_PARAMSTR_SIZE];
    RzOpts opts;
    memset(params, 0, sizeof(params));
    int rc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    if (!parse_rz_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_rz_decompress(callback, instance, &opts);
  }

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}

