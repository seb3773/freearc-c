/*
 * cls-uharc.c - 64-bit FreeArc CLS v0.10 streaming UHARC 0.6b plugin
 *               (Win64 & Linux)
 *
 * Built on seb3773/uharc pure C99 reimplementation (ALZ Fast/Normal/Best,
 * PPM-II, LZP, RLE, LZ78 + x86 EXE & multimedia pre-filters), wrapped in a
 * bounded-memory chunked framing format (`UHAC`) with per-chunk CRC-32 and
 * automatic uncompressed fallback for incompressible chunks.
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alz.h"
#include "cls.h"
#include "crc32.h"
#include "encode.h"
#include "filter.h"
#include "lz78.h"
#include "lzp.h"
#include "ppm.h"
#include "rle.h"
#include "simd.h"
#include "uha.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define UHAC_MAGIC_0 'U'
#define UHAC_MAGIC_1 'H'
#define UHAC_MAGIC_2 'A'
#define UHAC_MAGIC_3 'C'
#define UHAC_FMT_VER 1U

#define UHAC_MIN_BLK (64U * 1024U)
#define UHAC_MAX_BLK (32U * 1024U * 1024U)
#define UHAC_DEFAULT_BLK (4U * 1024U * 1024U)
#define UHAC_MAX_DICT_KB 32768U

#define UHAC_FLAG_STORED 0x01U

enum {
  UHA_MODE_ALZ_FAST = 0,
  UHA_MODE_ALZ_NORMAL = 1,
  UHA_MODE_ALZ_BEST = 2,
  UHA_MODE_PPM = 3,
  UHA_MODE_LZP = 4,
  UHA_MODE_RLE = 5,
  UHA_MODE_LZ78 = 6
};

typedef struct {
  int mode;             /* UHA_MODE_* (default: UHA_MODE_ALZ_BEST) */
  uint32_t blk_size;    /* chunk size in [64 KiB, 32 MiB] (default: 4 MiB) */
  uint32_t dict_kb;     /* dictionary cap in KiB [1, 32768] (default: 4096) */
  int dict_explicit;    /* 1 if user passed md= / d= */
  int use_exe;          /* 1 = apply UHARC x86/PE/ELF filter */
  int use_mm;           /* 1 = apply UHARC BMP/WAV/VOC delta filter */
} UharcOpts;

/* Global hooks referenced by uharc C99 codecs (serialized via !CLS_THREAD_SAFE) */
static int g_uhac_dict_kb = 4096;
static int g_uhac_nomm = 0;

void uha_set_dict_kb(int dict_kb) { g_uhac_dict_kb = dict_kb; }
int uha_get_dict_kb(void) { return g_uhac_dict_kb; }
void uha_set_nomm(int nomm) { g_uhac_nomm = nomm ? 1 : 0; }
int uha_get_nomm(void) { return g_uhac_nomm ? 1 : 0; }

/* External symbols in uharc's ppm_legacy_cost.c / ppm_model.c */
extern int uharc_ppm_class;
extern uint32_t ppm_legacy_cost_select_class(
    const uint8_t *win, size_t len, uint32_t init_cls,
    uint64_t (*cost_fn)(const uint8_t *, size_t, uint32_t, uint64_t),
    uint64_t *best_cost_out);
extern uint64_t ppm_legacy_cost(const uint8_t *win, size_t len, uint32_t cls,
                                uint64_t inc);
extern void ppm_cost_set_avail(size_t n);
extern uint32_t ppm_bc_law(const uint8_t *d, uint32_t usize);

static void write_le32(uint8_t *dst, uint32_t v) {
  dst[0] = (uint8_t)(v & 0xffu);
  dst[1] = (uint8_t)((v >> 8) & 0xffu);
  dst[2] = (uint8_t)((v >> 16) & 0xffu);
  dst[3] = (uint8_t)((v >> 24) & 0xffu);
}

static uint32_t read_le32(const uint8_t *src) {
  return (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
         ((uint32_t)src[2] << 16) | ((uint32_t)src[3] << 24);
}

static int parse_blk_bytes(const char *s, uint32_t *out) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s)
    return 0;

  uint64_t bytes = 0;
  if (*endp == '\0') {
    if (v < 1ULL || v > 32ULL)
      return 0;
    bytes = v * 1048576ULL;
  } else {
    char u0 = (char)tolower((unsigned char)endp[0]);
    char u1 = (char)tolower((unsigned char)endp[1]);
    uint64_t mul = 0;
    if ((u0 == 'k' || u0 == 'm') &&
        (endp[1] == '\0' || (u1 == 'b' && endp[2] == '\0'))) {
      mul = (u0 == 'k') ? 1024ULL : 1048576ULL;
    } else if (u0 == 'b' && endp[1] == '\0') {
      mul = 1ULL;
    }
    if (mul == 0 || v > (uint64_t)UHAC_MAX_BLK / mul + 1ULL)
      return 0;
    bytes = v * mul;
  }

  if (bytes < UHAC_MIN_BLK || bytes > UHAC_MAX_BLK)
    return 0;
  *out = (uint32_t)bytes;
  return 1;
}

static int parse_dict_kb(const char *s, uint32_t *out_kb) {
  if (!s || !*s)
    return 0;
  char *endp = NULL;
  unsigned long long v = strtoull(s, &endp, 10);
  if (endp == s || v == 0)
    return 0;

  uint64_t kb = 0;
  if (*endp == '\0') {
    kb = v; /* UHARC -md convention: KiB */
  } else {
    char u0 = (char)tolower((unsigned char)endp[0]);
    char u1 = (char)tolower((unsigned char)endp[1]);
    if (u0 == 'k' && (endp[1] == '\0' || (u1 == 'b' && endp[2] == '\0'))) {
      kb = v;
    } else if (u0 == 'm' &&
               (endp[1] == '\0' || (u1 == 'b' && endp[2] == '\0'))) {
      if (v > (uint64_t)UHAC_MAX_DICT_KB / 1024ULL + 1ULL)
        return 0;
      kb = v * 1024ULL;
    } else {
      return 0;
    }
  }

  if (kb < 1ULL || kb > (uint64_t)UHAC_MAX_DICT_KB)
    return 0;
  *out_kb = (uint32_t)kb;
  return 1;
}

static int parse_uharc_opts(const char *param_str, UharcOpts *opts) {
  opts->mode = UHA_MODE_ALZ_BEST;
  opts->blk_size = UHAC_DEFAULT_BLK;
  opts->dict_kb = 4096U;
  opts->dict_explicit = 0;
  opts->use_exe = 1;
  opts->use_mm = 1;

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

    const char *mval = NULL;
    if (strncmp(tok, "m=", 2) == 0)
      mval = tok + 2;
    else if (tok[0] == 'm' &&
             (tok[1] == '1' || tok[1] == '2' || tok[1] == '3' ||
              tok[1] == 'x' || tok[1] == 'z' || tok[1] == 'r' ||
              tok[1] == 'w') &&
             tok[2] == '\0')
      mval = tok;
    else if (strcmp(tok, "1") == 0 || strcmp(tok, "2") == 0 ||
             strcmp(tok, "3") == 0 || strcmp(tok, "fast") == 0 ||
             strcmp(tok, "normal") == 0 || strcmp(tok, "best") == 0 ||
             strcmp(tok, "alz") == 0 || strcmp(tok, "ppm") == 0 ||
             strcmp(tok, "max") == 0 || strcmp(tok, "lzp") == 0 ||
             strcmp(tok, "rle") == 0 || strcmp(tok, "lz78") == 0)
      mval = tok;

    if (mval) {
      if (strcmp(mval, "m1") == 0 || strcmp(mval, "1") == 0 ||
          strcmp(mval, "fast") == 0 || strcmp(mval, "alz1") == 0) {
        opts->mode = UHA_MODE_ALZ_FAST;
      } else if (strcmp(mval, "m2") == 0 || strcmp(mval, "2") == 0 ||
                 strcmp(mval, "normal") == 0 || strcmp(mval, "alz2") == 0) {
        opts->mode = UHA_MODE_ALZ_NORMAL;
      } else if (strcmp(mval, "m3") == 0 || strcmp(mval, "3") == 0 ||
                 strcmp(mval, "best") == 0 || strcmp(mval, "alz") == 0 ||
                 strcmp(mval, "alz3") == 0) {
        opts->mode = UHA_MODE_ALZ_BEST;
      } else if (strcmp(mval, "mx") == 0 || strcmp(mval, "ppm") == 0 ||
                 strcmp(mval, "max") == 0) {
        opts->mode = UHA_MODE_PPM;
      } else if (strcmp(mval, "mz") == 0 || strcmp(mval, "lzp") == 0) {
        opts->mode = UHA_MODE_LZP;
      } else if (strcmp(mval, "mr") == 0 || strcmp(mval, "rle") == 0) {
        opts->mode = UHA_MODE_RLE;
      } else if (strcmp(mval, "mw") == 0 || strcmp(mval, "lz78") == 0) {
        return 0; /* CLS-P0-02: LZ78 placeholder decoder is not round-trip safe */
      } else {
        return 0;
      }
      continue;
    }

    if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_blk_bytes(tok + 2, &opts->blk_size))
        return 0;
    } else if (tok[0] == 'b' && isdigit((unsigned char)tok[1])) {
      if (!parse_blk_bytes(tok + 1, &opts->blk_size))
        return 0;
    } else if (strncmp(tok, "md=", 3) == 0) {
      if (!parse_dict_kb(tok + 3, &opts->dict_kb))
        return 0;
      opts->dict_explicit = 1;
    } else if (strncmp(tok, "md", 2) == 0 && isdigit((unsigned char)tok[2])) {
      if (!parse_dict_kb(tok + 2, &opts->dict_kb))
        return 0;
      opts->dict_explicit = 1;
    } else if (strncmp(tok, "d=", 2) == 0) {
      if (!parse_dict_kb(tok + 2, &opts->dict_kb))
        return 0;
      opts->dict_explicit = 1;
    } else if (strcmp(tok, "mm") == 0 || strcmp(tok, "mm+") == 0 ||
               strcmp(tok, "mm=1") == 0 || strcmp(tok, "mm1") == 0) {
      opts->use_mm = 1;
    } else if (strcmp(tok, "mm-") == 0 || strcmp(tok, "nomm") == 0 ||
               strcmp(tok, "mm=0") == 0 || strcmp(tok, "mm0") == 0) {
      opts->use_mm = 0;
    } else if (strcmp(tok, "exe") == 0 || strcmp(tok, "exe+") == 0 ||
               strcmp(tok, "exe=1") == 0 || strcmp(tok, "exe1") == 0) {
      opts->use_exe = 1;
    } else if (strcmp(tok, "exe-") == 0 || strcmp(tok, "noexe") == 0 ||
               strcmp(tok, "exe=0") == 0 || strcmp(tok, "exe0") == 0) {
      opts->use_exe = 0;
    } else if (strcmp(tok, "filter-") == 0 || strcmp(tok, "nofilter") == 0) {
      opts->use_exe = 0;
      opts->use_mm = 0;
    } else if (strcmp(tok, "filter+") == 0 || strcmp(tok, "filter") == 0) {
      opts->use_exe = 1;
      opts->use_mm = 1;
    } else {
      return 0;
    }
  }

  if (!opts->dict_explicit) {
    uint32_t blk_kb = opts->blk_size / 1024U;
    if (blk_kb > opts->dict_kb)
      opts->dict_kb = (blk_kb > UHAC_MAX_DICT_KB) ? UHAC_MAX_DICT_KB : blk_kb;
  }
  return 1;
}

static int cls_read_exact(CLS_CALLBACK callback, void *instance, uint8_t *dst,
                          size_t need, size_t *got_out) {
  size_t total = 0;
  while (total < need) {
    int want = (need - total > 65536u) ? 65536 : (int)(need - total);
    int r = callback(instance, CLS_PARTIAL_READ, dst + total, want);
    if (r < 0) {
      *got_out = total;
      return r;
    }
    if (r == 0)
      break;
    total += (size_t)r;
  }
  *got_out = total;
  return CLS_OK;
}

static int cls_write_all(CLS_CALLBACK callback, void *instance,
                         const uint8_t *src, size_t len) {
  size_t off = 0;
  while (off < len) {
    int want = (len - off > 65536u) ? 65536 : (int)(len - off);
    int w = callback(instance, CLS_FULL_WRITE, (void *)(src + off), want);
    if (w != want)
      return (w < 0) ? w : CLS_ERROR_WRITE;
    off += (size_t)w;
  }
  return CLS_OK;
}

static uint8_t select_alz_order(int method_class, uint32_t dict_kb,
                                uint32_t usize) {
  int base = 40 + 16 * method_class;
  int req_k = 0;
  uint32_t rd = 1;
  while (rd < dict_kb && req_k < 15) {
    req_k++;
    rd <<= 1;
  }
  int k = 0;
  uint32_t d = 1024;
  while (d <= usize && k < req_k) {
    k++;
    d = 1u << (k + 10);
  }
  return (uint8_t)(base + k);
}

static uint8_t select_ppm_order(uint32_t dict_kb, uint32_t usize) {
  int req_k = 0;
  uint32_t rd = 1;
  while (rd < dict_kb && req_k < 15) {
    req_k++;
    rd <<= 1;
  }
  int k = 0;
  uint32_t w = 1024;
  while (w <= usize && k < req_k) {
    k++;
    w = 1u << (k + 10);
  }
  return (uint8_t)(24 + k);
}

static uint8_t select_lzp_order(uint32_t dict_kb, uint32_t usize) {
  unsigned req_k = 10;
  uint32_t rd = 1;
  while (rd < dict_kb && req_k < 25) {
    req_k++;
    rd <<= 1;
  }
  unsigned k = 10;
  while (k < req_k && ((uint64_t)1u << k) <= (uint64_t)usize)
    k++;
  int ord = (int)k - 2;
  if (ord < UHA_ORDER_LZP_MIN)
    ord = UHA_ORDER_LZP_MIN;
  if (ord > UHA_ORDER_LZP_MAX)
    ord = UHA_ORDER_LZP_MAX;
  return (uint8_t)ord;
}

static int compress_chunk(const UharcOpts *opts, const uint8_t *raw_buf,
                          uint8_t *work_buf, uint32_t usize, uint8_t **out_pk,
                          size_t *out_pklen, uint8_t *out_order,
                          uint8_t *out_family, uint8_t *out_flags) {
  *out_pk = NULL;
  *out_pklen = 0;
  *out_family = 0;
  *out_flags = 0;

  if (usize < 16u) {
    *out_order = UHA_ORDER_STORE;
    *out_flags = UHAC_FLAG_STORED;
    return 0;
  }

  memcpy(work_buf, raw_buf, usize);
  int ppm_swap = (opts->mode == UHA_MODE_PPM) ? 1 : 0;
  uint8_t family = 0;

  if (opts->use_exe) {
    if (uha_apply_forward_filter(work_buf, usize, ppm_swap))
      family |= 0x01u;
  }
  if (opts->use_mm && !(family & 0x01u)) {
    uha_apply_forward_multimedia(work_buf, usize);
    family |= 0x02u;
  }

  uha_set_dict_kb((int)opts->dict_kb);
  uha_set_nomm(!opts->use_mm);

  uint8_t order = UHA_ORDER_STORE;
  uint8_t *pk = NULL;
  size_t pklen = 0;
  uint32_t end1 = usize;
  int rc = -1;

  switch (opts->mode) {
  case UHA_MODE_ALZ_FAST:
  case UHA_MODE_ALZ_NORMAL:
  case UHA_MODE_ALZ_BEST:
    order = select_alz_order(opts->mode, opts->dict_kb, usize);
    rc = uha_alz_encode(work_buf, usize, (int)order, &end1, 1, 0, 2, 2, 1, &pk,
                        &pklen);
    break;

  case UHA_MODE_PPM: {
    order = select_ppm_order(opts->dict_kb, usize);
    ppm_cost_set_avail((size_t)usize);
    uint32_t bc = ppm_bc_law(work_buf, usize);
    uha_ppm_set_e0law(1, bc ? 0xFFFFFFFFu : usize);
    uint32_t sel_cls = 0;
    if (bc != 0 && (size_t)usize >= 0x3100u) {
      uint64_t sel_cost = 0;
      sel_cls = ppm_legacy_cost_select_class(work_buf, 0x3100u, 0,
                                             ppm_legacy_cost, &sel_cost);
    }
    uharc_ppm_class = (int)sel_cls;
    rc = uha_ppm_encode(work_buf, usize, (int)order, (int)bc, &end1, 1, &pk,
                        &pklen);
    uharc_ppm_class = 0;
    break;
  }

  case UHA_MODE_LZP:
    order = select_lzp_order(opts->dict_kb, usize);
    rc = uha_lzp_encode(work_buf, usize, (int)order, &end1, 1, &pk, &pklen);
    break;

  case UHA_MODE_RLE:
    order = UHA_ORDER_RLE;
    rc = uha_rle_encode(work_buf, (size_t)usize, &pk, &pklen);
    break;

  case UHA_MODE_LZ78: {
    uint32_t cap = (opts->dict_kb > 32u) ? 32u : opts->dict_kb;
    order = uha_lz78_select_order(cap, (size_t)usize);
    rc = uha_lz78_encode(work_buf, (size_t)usize, order, &end1, 1, &pk, &pklen);
    break;
  }

  default:
    rc = -1;
    break;
  }

  if (rc == 0 && pk && pklen > 0 && pklen < (size_t)usize) {
    *out_pk = pk;
    *out_pklen = pklen;
    *out_order = order;
    *out_family = family;
    *out_flags = 0;
    return 0;
  }

  free(pk);
  *out_order = UHA_ORDER_STORE;
  *out_family = 0;
  *out_flags = UHAC_FLAG_STORED;
  return 0;
}

static int cls_uharc_compress(CLS_CALLBACK callback, void *instance,
                              const UharcOpts *opts) {
  uint8_t *raw_buf = (uint8_t *)malloc((size_t)opts->blk_size);
  uint8_t *work_buf = (uint8_t *)malloc((size_t)opts->blk_size);
  if (!raw_buf || !work_buf) {
    free(raw_buf);
    free(work_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  uint8_t stream_hdr[8] = {UHAC_MAGIC_0, UHAC_MAGIC_1, UHAC_MAGIC_2,
                           UHAC_MAGIC_3, UHAC_FMT_VER, 0,
                           0,            0};
  int wrc = cls_write_all(callback, instance, stream_hdr, sizeof(stream_hdr));
  if (wrc != CLS_OK) {
    free(raw_buf);
    free(work_buf);
    return wrc;
  }

  for (;;) {
    size_t got = 0;
    int rrc = cls_read_exact(callback, instance, raw_buf, opts->blk_size, &got);
    if (rrc != CLS_OK) {
      free(raw_buf);
      free(work_buf);
      return rrc;
    }
    if (got == 0)
      break;

    uint32_t usize = (uint32_t)got;
    uint32_t crc = uha_crc32(raw_buf, (size_t)usize);

    uint8_t *pk = NULL;
    size_t pklen = 0;
    uint8_t order = 0, family = 0, flags = 0;
    compress_chunk(opts, raw_buf, work_buf, usize, &pk, &pklen, &order, &family,
                   &flags);

    const uint8_t *payload = (flags & UHAC_FLAG_STORED) ? raw_buf : pk;
    uint32_t psize = (flags & UHAC_FLAG_STORED) ? usize : (uint32_t)pklen;

    uint8_t chdr[16];
    write_le32(chdr + 0, usize);
    write_le32(chdr + 4, psize);
    chdr[8] = order;
    chdr[9] = family;
    chdr[10] = flags;
    chdr[11] = 0;
    write_le32(chdr + 12, crc);

    wrc = cls_write_all(callback, instance, chdr, sizeof(chdr));
    if (wrc == CLS_OK)
      wrc = cls_write_all(callback, instance, payload, (size_t)psize);
    free(pk);
    if (wrc != CLS_OK) {
      free(raw_buf);
      free(work_buf);
      return wrc;
    }
  }

  uint8_t eof_mark[4] = {0, 0, 0, 0};
  wrc = cls_write_all(callback, instance, eof_mark, sizeof(eof_mark));
  free(raw_buf);
  free(work_buf);
  return wrc;
}

static int cls_uharc_decompress(CLS_CALLBACK callback, void *instance) {
  uint8_t stream_hdr[8];
  size_t got = 0;
  int rrc =
      cls_read_exact(callback, instance, stream_hdr, sizeof(stream_hdr), &got);
  if (rrc != CLS_OK)
    return rrc;
  if (got != sizeof(stream_hdr) || stream_hdr[0] != UHAC_MAGIC_0 ||
      stream_hdr[1] != UHAC_MAGIC_1 || stream_hdr[2] != UHAC_MAGIC_2 ||
      stream_hdr[3] != UHAC_MAGIC_3 || stream_hdr[4] != UHAC_FMT_VER)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint8_t *pk_buf = NULL;
  uint8_t *out_buf = NULL;
  size_t pk_cap = 0;
  size_t out_cap = 0;

  for (;;) {
    uint8_t size_word[4];
    rrc = cls_read_exact(callback, instance, size_word, sizeof(size_word), &got);
    if (rrc != CLS_OK) {
      free(pk_buf);
      free(out_buf);
      return rrc;
    }
    if (got != sizeof(size_word)) {
      free(pk_buf);
      free(out_buf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    uint32_t usize = read_le32(size_word);
    if (usize == 0) {
      uint8_t extra = 0;
      int er = callback(instance, CLS_PARTIAL_READ, &extra, 1);
      free(pk_buf);
      free(out_buf);
      if (er < 0)
        return er;
      if (er > 0)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      return CLS_OK;
    }
    if (usize > UHAC_MAX_BLK) {
      free(pk_buf);
      free(out_buf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    uint8_t rest_hdr[12];
    rrc = cls_read_exact(callback, instance, rest_hdr, sizeof(rest_hdr), &got);
    if (rrc != CLS_OK || got != sizeof(rest_hdr)) {
      free(pk_buf);
      free(out_buf);
      return (rrc != CLS_OK) ? rrc : CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    uint32_t psize = read_le32(rest_hdr + 0);
    uint8_t order = rest_hdr[4];
    uint8_t family = rest_hdr[5];
    uint8_t flags = rest_hdr[6];
    uint32_t expected_crc = read_le32(rest_hdr + 8);

    if (psize == 0 || psize > usize) {
      free(pk_buf);
      free(out_buf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    if ((size_t)psize > pk_cap) {
      uint8_t *nb = (uint8_t *)realloc(pk_buf, (size_t)psize);
      if (!nb) {
        free(pk_buf);
        free(out_buf);
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      pk_buf = nb;
      pk_cap = (size_t)psize;
    }
    if ((size_t)usize > out_cap) {
      uint8_t *nb = (uint8_t *)realloc(out_buf, (size_t)usize);
      if (!nb) {
        free(pk_buf);
        free(out_buf);
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      }
      out_buf = nb;
      out_cap = (size_t)usize;
    }

    rrc = cls_read_exact(callback, instance, pk_buf, (size_t)psize, &got);
    if (rrc != CLS_OK || got != (size_t)psize) {
      free(pk_buf);
      free(out_buf);
      return (rrc != CLS_OK) ? rrc : CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    if ((flags & UHAC_FLAG_STORED) || order == UHA_ORDER_STORE) {
      if (psize != usize) {
        free(pk_buf);
        free(out_buf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }
      memcpy(out_buf, pk_buf, (size_t)usize);
    } else {
      uint32_t end1 = usize;
      int drc = -3;
      if (order == UHA_ORDER_RLE) {
        drc = uha_rle_decode(pk_buf, (size_t)psize, out_buf, (size_t)usize);
      } else if (order >= UHA_ORDER_LZ78_MIN && order <= UHA_ORDER_LZ78_MAX) {
        drc = uha_lz78_decode(pk_buf, (size_t)psize, order, usize, &end1, 1,
                              out_buf, (size_t)usize);
      } else if (order >= UHA_ORDER_LZP_MIN && order <= UHA_ORDER_LZP_MAX) {
        drc = uha_lzp_decode(pk_buf, (size_t)psize, (int)order, usize, &end1, 1,
                             out_buf, (size_t)usize);
      } else if (order >= UHA_ORDER_PPM_MIN && order <= UHA_ORDER_PPM_MAX) {
        drc = uha_ppm_decode(pk_buf, (size_t)psize, (int)order, usize, &end1, 1,
                             out_buf, (size_t)usize);
      } else if (order >= UHA_ORDER_ALZ_MIN && order <= UHA_ORDER_ALZ_MAX) {
        drc = uha_alz_decode(pk_buf, (size_t)psize, (int)order, usize, &end1, 1,
                             out_buf, (size_t)usize);
      }
      if (drc != 0) {
        free(pk_buf);
        free(out_buf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
      }

      if (family != 0) {
        int ppm_swap =
            (order >= UHA_ORDER_PPM_MIN && order <= UHA_ORDER_PPM_MAX) ? 1 : 0;
        if (usize >= 1024u) {
          int exe_matched = 0;
          if (family & 0x01u)
            exe_matched = uha_restore_filter(out_buf, usize, ppm_swap);
          if ((family & 0x02u) && !exe_matched)
            uha_restore_multimedia(out_buf, usize);
        }
      }
    }

    if (uha_crc32(out_buf, (size_t)usize) != expected_crc) {
      free(pk_buf);
      free(out_buf);
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    int wrc = cls_write_all(callback, instance, out_buf, (size_t)usize);
    if (wrc != CLS_OK) {
      free(pk_buf);
      free(out_buf);
      return wrc;
    }
  }

  free(pk_buf);
  free(out_buf);
  return CLS_OK;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    uha_simd_init();
    callback(instance, CLS_ID, (void *)"freearc.uharc", 0);
    callback(instance, CLS_VERSION, (void *)"0.6b", 0);
    (void)callback(instance, CLS_DESC, (void *)"UHARC ALZ lossless compressor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -muharc[:m=1|2|3|fast|normal|best|alz|ppm|max|lzp|rle][:b=size][:md=size]", 0);
    /* Core codecs retain static config/scratch state; let C_CLS serialize calls */
    callback(instance, CLS_THREAD_SAFE, NULL, 0);
    return CLS_OK;

  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;

  case CLS_PREPARE_METHOD: {
    char params[CLS_MAX_PARAMSTR_SIZE];
    UharcOpts opts;
    memset(params, 0, sizeof(params));
    int rc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    if (!parse_uharc_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;

    uint64_t dict_bytes = (uint64_t)opts.dict_kb * 1024ULL;
    uint64_t cmem =
        (opts.mode <= UHA_MODE_ALZ_BEST) ? dict_bytes * 8ULL : dict_bytes * 4ULL;
    cmem += (uint64_t)opts.blk_size * 2ULL;
    uint64_t dmem = dict_bytes * 2ULL + (uint64_t)opts.blk_size * 2ULL;
    if (cmem > (uint64_t)INT_MAX)
      cmem = (uint64_t)INT_MAX;
    if (dmem > (uint64_t)INT_MAX)
      dmem = (uint64_t)INT_MAX;

    callback(instance, CLS_THREADS, NULL, 100);
    callback(instance, CLS_MEMORY, NULL, (int)cmem);
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL, (int)dmem);
    callback(instance, CLS_DECOMPRESSOR_VERSION, NULL, 6);
    return CLS_OK;
  }

  case CLS_COMPRESS: {
    UharcOpts opts;
    char params[CLS_MAX_PARAMSTR_SIZE];
    memset(params, 0, sizeof(params));
    int rc = callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    if (!parse_uharc_opts(params, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_uharc_compress(callback, instance, &opts);
  }

  case CLS_DECOMPRESS:
    return cls_uharc_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
