/*
 * cls-unpackmp2.c - 64-bit FreeArc CLS v0.10 streaming MP2 Layer II filter
 * (Windows x64 & Linux x86_64/ARM64).
 *
 * Byte-exact C99 port by seb3773, reconstructed from Shegorat's cls-unpackmp2
 * (.um2 format, BSD-3-Clause), adapted for bounded-memory streaming
 * CLS_PARTIAL_READ / CLS_FULL_WRITE I/O and thread-safe execution
 * (CLS_THREAD_SAFE = 1).
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "block.h"
#include "bytebuf.h"
#include "cls.h"
#include "um2_internal.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define UM2_IO_WIN_INIT (256U * 1024U)
#define UM2_LIT_BUF_SZ (64U * 1024U)
#define UM2_MAX_DEC_BUF (192U * 1024U * 1024U)

typedef struct {
  unsigned fpb; /* Frames per block (1..65535, default 4096) */
} UnpackMp2Opts;

static int parse_u32_range(const char *s, unsigned lo, unsigned hi,
                           unsigned *out) {
  if (!s || !isdigit((unsigned char)s[0]))
    return 0;
  char *endp = NULL;
  unsigned long v = strtoul(s, &endp, 10);
  if (endp == s || *endp != '\0' || v < lo || v > hi)
    return 0;
  *out = (unsigned)v;
  return 1;
}

static int parse_unpackmp2_opts(const char *param_str, UnpackMp2Opts *opts) {
  opts->fpb = UM2_DEFAULT_FPB;
  if (!param_str || !*param_str)
    return 1;

  char copy[256];
  size_t plen = strlen(param_str);
  if (plen >= sizeof(copy))
    return 0;
  memcpy(copy, param_str, plen + 1);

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

    if (tok[0] == '-')
      tok++;

    if (strncmp(tok, "fpb=", 4) == 0) {
      if (!parse_u32_range(tok + 4, 1U, UM2_MAX_BLOCK_FRAMES, &opts->fpb))
        return 0;
    } else if (strncmp(tok, "f=", 2) == 0) {
      if (!parse_u32_range(tok + 2, 1U, UM2_MAX_BLOCK_FRAMES, &opts->fpb))
        return 0;
    } else if (tok[0] == 'f' && isdigit((unsigned char)tok[1])) {
      if (!parse_u32_range(tok + 1, 1U, UM2_MAX_BLOCK_FRAMES, &opts->fpb))
        return 0;
    } else if (isdigit((unsigned char)tok[0])) {
      if (!parse_u32_range(tok, 1U, UM2_MAX_BLOCK_FRAMES, &opts->fpb))
        return 0;
    } else {
      return 0;
    }
  }
  return 1;
}

static int write_exact(CLS_CALLBACK callback, void *instance, const void *buf,
                       size_t len) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    int w = callback(instance, CLS_FULL_WRITE, (void *)(p + off), (int)chunk);
    if (w != (int)chunk)
      return (w < 0) ? w : CLS_ERROR_WRITE;
    off += chunk;
  }
  return CLS_OK;
}

static int scan_um2_magic_conflict(const uint8_t *tail, size_t *tail_len,
                                   const uint8_t *data, size_t len,
                                   unsigned fpb, uint8_t new_tail[5]) {
  static const uint8_t um2_magic[4] = {'u', 'm', '2', 2};
  size_t tl = *tail_len;
  /* Check spans crossing the previous 5-byte carry-over tail and data. */
  if (tl > 0) {
    uint8_t bridge[10];
    size_t head = len < 5U ? len : 5U;
    memcpy(bridge, tail, tl);
    memcpy(bridge + tl, data, head);
    size_t blen = tl + head;
    for (size_t i = 0; i < tl && i + 6U <= blen; i++) {
      if (memcmp(bridge + i, um2_magic, 4) == 0) {
        unsigned count =
            (unsigned)bridge[i + 4] | ((unsigned)bridge[i + 5] << 8);
        if (count >= 1U && count <= fpb)
          return 1;
      }
    }
  }
  /* Fast scan within data using memchr for 'u'. */
  if (len >= 6U) {
    size_t pos = 0;
    size_t end = len - 5U;
    while (pos < end) {
      const uint8_t *hit = (const uint8_t *)memchr(data + pos, 'u', end - pos);
      if (!hit)
        break;
      size_t idx = (size_t)(hit - data);
      if (memcmp(hit, um2_magic, 4) == 0) {
        unsigned count = (unsigned)hit[4] | ((unsigned)hit[5] << 8);
        if (count >= 1U && count <= fpb)
          return 1;
      }
      pos = idx + 1U;
    }
  }
  /* Update trailing 5-byte window. */
  if (len >= 5U) {
    memcpy(new_tail, data + len - 5U, 5U);
    *tail_len = 5U;
  } else {
    uint8_t tmp[10];
    memcpy(tmp, tail, tl);
    memcpy(tmp + tl, data, len);
    size_t total = tl + len;
    if (total > 5U) {
      memcpy(new_tail, tmp + total - 5U, 5U);
      *tail_len = 5U;
    } else {
      memcpy(new_tail, tmp, total);
      *tail_len = total;
    }
  }
  return 0;
}

static int flush_literals(CLS_CALLBACK callback, void *instance,
                          uint8_t *lit_buf, size_t *lit_len,
                          uint8_t magic_tail[5], size_t *magic_tail_len,
                          unsigned fpb) {
  if (*lit_len == 0)
    return CLS_OK;
  if (magic_tail && magic_tail_len) {
    uint8_t next_tail[5];
    size_t next_len = *magic_tail_len;
    if (scan_um2_magic_conflict(magic_tail, &next_len, lit_buf, *lit_len, fpb,
                                next_tail)) {
      *lit_len = 0;
      return CLS_ERROR_GENERAL;
    }
    memcpy(magic_tail, next_tail, next_len);
    *magic_tail_len = next_len;
  }
  int rc = write_exact(callback, instance, lit_buf, *lit_len);
  *lit_len = 0;
  return rc;
}

static int fill_window(CLS_CALLBACK callback, void *instance, uint8_t *buf,
                       size_t cap, size_t *pos, size_t *avail, int *eof) {
  if (*pos > 0) {
    size_t rem = *avail - *pos;
    if (rem > 0)
      memmove(buf, buf + *pos, rem);
    *avail = rem;
    *pos = 0;
  }
  while (*avail < cap && !*eof) {
    size_t want = cap - *avail;
    if (want > (size_t)INT_MAX)
      want = (size_t)INT_MAX;
    int n = callback(instance, CLS_PARTIAL_READ, buf + *avail, (int)want);
    if (n < 0)
      return n;
    if (n == 0) {
      *eof = 1;
      break;
    }
    *avail += (size_t)n;
  }
  return CLS_OK;
}

static int cls_unpackmp2_compress(CLS_CALLBACK callback, void *instance,
                                  unsigned fpb) {
  uint8_t *in_win = (uint8_t *)malloc(UM2_IO_WIN_INIT);
  uint8_t *lit_buf = (uint8_t *)malloc(UM2_LIT_BUF_SZ);
  if (!in_win || !lit_buf) {
    free(in_win);
    free(lit_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  um2_frame *frames = NULL;
  size_t frame_cap = 0;
  um2_bytebuf out_blk = {NULL, 0, 0};

  size_t pos = 0, avail = 0, lit_len = 0;
  uint8_t magic_tail[5] = {0, 0, 0, 0, 0};
  size_t magic_tail_len = 0;
  int eof = 0;
  int rc = CLS_OK;

  for (;;) {
    if (!eof && (avail - pos) < UM2_FRAME_BUF) {
      rc = fill_window(callback, instance, in_win, UM2_IO_WIN_INIT, &pos,
                       &avail, &eof);
      if (rc != CLS_OK)
        goto cleanup;
    }
    if (pos >= avail && eof)
      break;

    unsigned count = 0;
    size_t p = pos;
    while (count < fpb) {
      if (!eof && (avail - p) < UM2_FRAME_BUF) {
        /* Keep consumed frames intact; compact window relative to p */
        if (p > 0) {
          size_t rem = avail - p;
          if (rem > 0)
            memmove(in_win, in_win + p, rem);
          avail = rem;
          p = 0;
          pos = 0;
        }
        while (avail < UM2_IO_WIN_INIT && !eof) {
          size_t want = UM2_IO_WIN_INIT - avail;
          int n =
              callback(instance, CLS_PARTIAL_READ, in_win + avail, (int)want);
          if (n < 0) {
            rc = n;
            goto cleanup;
          }
          if (n == 0) {
            eof = 1;
            break;
          }
          avail += (size_t)n;
        }
      }

      if (avail - p < 4U)
        break;
      const uint8_t *h = in_win + p;
      if (!um2_header_valid(h))
        break;
      uint32_t L = um2_rd32le(h);
      unsigned fs = um2_calc_frame_size(L);
      if (fs > UM2_FRAME_BUF || fs < 4U || (size_t)fs > avail - p)
        break;

      if (count == frame_cap) {
        size_t ncap = frame_cap ? frame_cap * 2U : 16U;
        if (ncap > (size_t)fpb)
          ncap = (size_t)fpb;
        if (ncap <= count)
          ncap = (size_t)count + 1U;
        um2_frame *nf = (um2_frame *)realloc(frames, ncap * sizeof(um2_frame));
        if (!nf) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto cleanup;
        }
        frames = nf;
        frame_cap = ncap;
      }

      um2_frame *fr = &frames[count];
      memset(fr, 0, sizeof(*fr));
      um2_frame_set_header(fr, h);
      memcpy(fr->buf, h, fs);
      if (!um2_frame_parse(fr) || !um2_frame_rebuild(fr) ||
          memcmp(fr->buf, h, fs) != 0) {
        break;
      }

      count++;
      p += fs;
      pos = p;
    }

    if (count > 0) {
      rc = flush_literals(callback, instance, lit_buf, &lit_len, magic_tail,
                          &magic_tail_len, fpb);
      if (rc != CLS_OK)
        goto cleanup;
      /* Coded block breaks literal adjacency. */
      magic_tail_len = 0;
      out_blk.len = 0;
      if (!um2_block_encode(&out_blk, frames, count)) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }
      rc = write_exact(callback, instance, out_blk.data, out_blk.len);
      if (rc != CLS_OK)
        goto cleanup;
      pos = p;
    } else if (pos < avail) {
      lit_buf[lit_len++] = in_win[pos++];
      if (lit_len == UM2_LIT_BUF_SZ) {
        rc = flush_literals(callback, instance, lit_buf, &lit_len, magic_tail,
                            &magic_tail_len, fpb);
        if (rc != CLS_OK)
          goto cleanup;
      }
    }
  }

  rc = flush_literals(callback, instance, lit_buf, &lit_len, magic_tail,
                      &magic_tail_len, fpb);

cleanup:
  um2_buf_free(&out_blk);
  free(frames);
  free(lit_buf);
  free(in_win);
  return rc;
}

static int cls_unpackmp2_decompress(CLS_CALLBACK callback, void *instance,
                                    unsigned fpb) {
  static const uint8_t um2_magic[4] = {'u', 'm', '2', 2};

  size_t win_cap = UM2_IO_WIN_INIT;
  uint8_t *in_win = (uint8_t *)malloc(win_cap);
  uint8_t *lit_buf = (uint8_t *)malloc(UM2_LIT_BUF_SZ);
  if (!in_win || !lit_buf) {
    free(in_win);
    free(lit_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  um2_bytebuf dec_out = {NULL, 0, 0};
  size_t pos = 0, avail = 0, lit_len = 0;
  int eof = 0;
  int rc = CLS_OK;
  char err[256];

  for (;;) {
    if (!eof && (avail - pos) < 6U) {
      rc = fill_window(callback, instance, in_win, win_cap, &pos, &avail, &eof);
      if (rc != CLS_OK)
        goto cleanup;
    }
    if (pos >= avail && eof)
      break;

    size_t rem = avail - pos;
    if (rem < 6U || memcmp(in_win + pos, um2_magic, 4) != 0) {
      /* Fast scan to next 'u' byte so non-MP2 spans stream at full speed */
      size_t limit = (!eof && rem > 3U) ? (rem - 3U) : rem;
      if (in_win[pos] == 'u') {
        lit_buf[lit_len++] = in_win[pos++];
      } else {
        const uint8_t *hit = (const uint8_t *)memchr(in_win + pos, 'u', limit);
        size_t skip = hit ? (size_t)(hit - (in_win + pos)) : limit;
        if (skip == 0)
          skip = 1U;
        if (lit_len + skip > UM2_LIT_BUF_SZ) {
          rc = flush_literals(callback, instance, lit_buf, &lit_len, NULL, NULL,
                              fpb);
          if (rc != CLS_OK)
            goto cleanup;
        }
        if (skip <= UM2_LIT_BUF_SZ) {
          memcpy(lit_buf + lit_len, in_win + pos, skip);
          lit_len += skip;
        } else {
          rc = write_exact(callback, instance, in_win + pos, skip);
          if (rc != CLS_OK)
            goto cleanup;
        }
        pos += skip;
      }
      if (lit_len == UM2_LIT_BUF_SZ) {
        rc = flush_literals(callback, instance, lit_buf, &lit_len, NULL, NULL,
                            fpb);
        if (rc != CLS_OK)
          goto cleanup;
      }
      continue;
    }

    unsigned count =
        (unsigned)in_win[pos + 4] | ((unsigned)in_win[pos + 5] << 8);
    if (count == 0U) {
      lit_buf[lit_len++] = in_win[pos++];
      if (lit_len == UM2_LIT_BUF_SZ) {
        rc = flush_literals(callback, instance, lit_buf, &lit_len, NULL, NULL,
                            fpb);
        if (rc != CLS_OK)
          goto cleanup;
      }
      continue;
    }

    rc = flush_literals(callback, instance, lit_buf, &lit_len, NULL, NULL, fpb);
    if (rc != CLS_OK)
      goto cleanup;

    if (count > fpb) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    if (pos > 0) {
      size_t tail = avail - pos;
      memmove(in_win, in_win + pos, tail);
      avail = tail;
      pos = 0;
    }

    for (;;) {
      size_t consumed = 0;
      dec_out.len = 0;
      err[0] = '\0';
      um2_blk_result r = um2_block_decode(in_win, avail, 0, fpb, &consumed,
                                          &dec_out, err, sizeof(err));
      if (r == UM2_BLK_OK) {
        rc = write_exact(callback, instance, dec_out.data, dec_out.len);
        if (rc != CLS_OK)
          goto cleanup;
        avail -= consumed;
        if (avail > 0)
          memmove(in_win, in_win + consumed, avail);
        break;
      }
      if (r == UM2_BLK_NOMEM) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }
      if (r == UM2_BLK_CORRUPT) {
        int is_need_more =
            !eof && (strncmp(err, "Truncated block", 15) == 0 ||
                     strncmp(err, "EOF while reading samples!", 26) == 0);
        if (!is_need_more) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto cleanup;
        }
        /* Grow exponentially for O(N) amortized block decoding */
        if (avail == win_cap) {
          if (win_cap >= UM2_MAX_DEC_BUF) {
            rc = CLS_ERROR_BAD_COMPRESSED_DATA;
            goto cleanup;
          }
          size_t new_cap = win_cap * 2U;
          if (new_cap > UM2_MAX_DEC_BUF)
            new_cap = UM2_MAX_DEC_BUF;
          uint8_t *grown = (uint8_t *)realloc(in_win, new_cap);
          if (!grown) {
            rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
            goto cleanup;
          }
          in_win = grown;
          win_cap = new_cap;
        }
        size_t before = avail;
        rc = fill_window(callback, instance, in_win, win_cap, &pos, &avail,
                         &eof);
        if (rc != CLS_OK)
          goto cleanup;
        if (avail == before && eof) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto cleanup;
        }
        continue;
      }
      /* Unexpected UM2_BLK_NOT_BLOCK */
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }
  }

  rc = flush_literals(callback, instance, lit_buf, &lit_len, NULL, NULL, fpb);

cleanup:
  um2_buf_free(&dec_out);
  free(lit_buf);
  free(in_win);
  return rc;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"unpackmp2", 0);
    callback(instance, CLS_VERSION, (void *)UM2_VERSION_STRING, 0);
    (void)callback(instance, CLS_DESC, (void *)"Lossless MP2 frame unpacker/repacker", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -munpackmp2[:fpb=1..65535]  (default fpb=4096; legacy .um2)", 0);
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
    UnpackMp2Opts opts;
    if (!parse_unpackmp2_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    uint64_t mem = (uint64_t)opts.fpb * sizeof(um2_frame) + 1048576ULL;
    int mem_i = (mem > (uint64_t)INT_MAX) ? INT_MAX : (int)mem;
    callback(instance, CLS_MEMORY, NULL, mem_i);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, mem_i);
    callback(instance, CLS_BLOCK, NULL, 8 * 1024 * 1024);
    return CLS_OK;
  }
  case CLS_COMPRESS: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    UnpackMp2Opts opts;
    if (!parse_unpackmp2_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_unpackmp2_compress(callback, instance, opts.fpb);
  }
  case CLS_DECOMPRESS: {
    char params[256];
    memset(params, 0, sizeof(params));
    int prc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (prc < 0 && prc != CLS_ERROR_NOT_IMPLEMENTED)
      return prc;
    UnpackMp2Opts opts;
    if (!parse_unpackmp2_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_unpackmp2_decompress(callback, instance, opts.fpb);
  }
  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
