/*
 * cls-zipnn.c - 64-bit FreeArc CLS v0.11 lossless AI weight precompressor
 * (Windows x64, Linux x86_64 & ARM64).
 *
 * Pure C99, zero external dependencies. Applies ZipNN-style exponent/sign/mantissa
 * byte-plane separation (inspired by IBM Research's Apache-2.0 zipnn/zipnn) to
 * BF16, FP16, and FP32 tensors so downstream entropy/LZ codecs (zstd, lzma,
 * brotli, bsc) achieve significantly better ratios at multi-GB/s throughput.
 *
 * Supported inputs:
 *   - .safetensors (auto-detected): parses the JSON header, transforms BF16/F16/F32
 *     tensor spans in bounded chunks; preserves JSON header, __metadata__, padding,
 *     and all other dtypes (F8_*, I*, U*, F64, BOOL, etc.) verbatim.
 *   - .gguf v2/v3 (auto-detected): parses metadata KV (honouring general.alignment)
 *     and tensor descriptors, transforms F32/F16/BF16 tensor spans; preserves
 *     headers, alignment padding, and quantized tensors (Q*_K, Q8_0, IQ*, etc.)
 *     verbatim. Unknown GGML types trigger a safe verbatim fallback.
 *   - Headerless/raw tensors (opt-in raw=bf16|fp16|fp32, alias dtype=): transforms
 *     arbitrary raw BF16/FP16/FP32 streams (e.g. extracted PyTorch .bin blobs).
 *   - All other inputs pass through verbatim in TAG_LIT spans.
 *
 * Bijective bit transforms (100% bit-exact including NaN, Inf, subnormals, -0.0):
 *   - BF16 (16-bit): rotate sign bit 15 down to bit 7 -> p0 = exp[7:0],
 *                    p1 = {sign, mant[6:0]}.
 *   - FP16 (16-bit): rotate sign bit 15 down to bit 7 -> p0 = {exp[4:0], mant[9:7]},
 *                    p1 = {sign, mant[6:0]}.
 *   - FP32 (32-bit): rotate sign bit 31 down to bit 23 -> p0 = exp[7:0],
 *                    p1 = {sign, mant[22:16]}, p2 = mant[15:8], p3 = mant[7:0].
 *
 * Outer container ZNN1 v1:
 *   Header (12 B): "ZNN1", ver=1, flags=0, reserved=0, hdr_crc32(u32 LE)
 *   Records:
 *     0x00 TAG_END:    orig_len(u64 LE), orig_crc32(u32 LE), trl_crc32(u32 LE)
 *     0x01 TAG_LIT:    len(u32 LE), bytes[len]
 *     0x02 TAG_TENSOR: dtype(u8: 1=BF16,2=FP16,3=FP32), reserved(u8=0),
 *                      elem_count(u32 LE), planes[elem_count * elem_bytes]
 *
 * Thread-safe (CLS_THREAD_SAFE = 1), zero mutable globals.
 */

#include <ctype.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cls.h"
#include "cls_crc32.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define ZNN_VERSION_STR   "1.0.0"
#define ZNN_MAGIC         "ZNN1"
#define ZNN_FMT_VER       1u

#define ZNN_TAG_END       0x00u
#define ZNN_TAG_LIT       0x01u
#define ZNN_TAG_TENSOR    0x02u

#define ZNN_DT_NONE       0u
#define ZNN_DT_BF16       1u
#define ZNN_DT_FP16       2u
#define ZNN_DT_FP32       3u

#define ZNN_DEF_CHUNK     (16u * 1024u * 1024u)
#define ZNN_MIN_CHUNK     (64u * 1024u)
#define ZNN_MAX_CHUNK     (64u * 1024u * 1024u)
#define ZNN_MAX_LIT       (64u * 1024u * 1024u)
#define ZNN_LIT_BUF_SZ    (256u * 1024u)
#define ZNN_IN_BUF_SZ     (256u * 1024u)

#define ZNN_MAX_ST_HDR    (16u * 1024u * 1024u)
#define ZNN_MAX_GGUF_HDR  (64u * 1024u * 1024u)
#define ZNN_MAX_GGUF_STR  (16u * 1024u * 1024u)
#define ZNN_MAX_GGUF_ARR  (16u * 1024u * 1024u)
#define ZNN_MAX_TENSORS   262144u
#define ZNN_MAX_GGUF_KV   262144u
#define ZNN_MAX_JSON_DEP  16u
#define ZNN_MAX_ARR_DEP   8u
#define ZNN_MAX_GGUF_ALN  (16u * 1024u * 1024u)

/* ------------------------------------------------------------------------- */
/* Endian helpers                                                            */
/* ------------------------------------------------------------------------- */

static uint16_t ld16_le(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t ld32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t ld64_le(const uint8_t *p) {
  return (uint64_t)ld32_le(p) | ((uint64_t)ld32_le(p + 4) << 32);
}

static void st16_le(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}

static void st32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void st64_le(uint8_t *p, uint64_t v) {
  st32_le(p, (uint32_t)(v & 0xFFFFFFFFu));
  st32_le(p + 4, (uint32_t)(v >> 32));
}

static size_t dt_elem_bytes(uint8_t dt) {
  if (dt == ZNN_DT_BF16 || dt == ZNN_DT_FP16)
    return 2u;
  if (dt == ZNN_DT_FP32)
    return 4u;
  return 0u;
}

static int ascii_icmp(const char *a, const char *b) {
  while (*a && *b) {
    unsigned char ca = (unsigned char)*a;
    unsigned char cb = (unsigned char)*b;
    if (tolower(ca) != tolower(cb))
      return (int)tolower(ca) - (int)tolower(cb);
    a++;
    b++;
  }
  return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

/* ------------------------------------------------------------------------- */
/* Bijective ZipNN-style bit-plane transforms                                */
/* ------------------------------------------------------------------------- */

/*
 * BF16: [15]=sign, [14:7]=exp, [6:0]=mant
 * FP16: [15]=sign, [14:10]=exp, [9:0]=mant
 * Rotating sign bit 15 down to bit 7 puts pure exp[7:0] (BF16) or
 * {exp[4:0], mant[9:7]} (FP16) into plane 0, and {sign, mant[6:0]} into plane 1.
 */
static void encode_16(const uint8_t *src, uint8_t *dst, size_t count) {
  uint8_t *p0 = dst;
  uint8_t *p1 = dst + count;
  for (size_t i = 0; i < count; i++) {
    uint16_t x = ld16_le(src + i * 2u);
    p0[i] = (uint8_t)(x >> 7);
    p1[i] = (uint8_t)(((x >> 8) & 0x80u) | (x & 0x7Fu));
  }
}

static void decode_16(const uint8_t *src, uint8_t *dst, size_t count) {
  const uint8_t *p0 = src;
  const uint8_t *p1 = src + count;
  for (size_t i = 0; i < count; i++) {
    uint8_t b0 = p0[i];
    uint8_t b1 = p1[i];
    uint16_t x = (uint16_t)(((uint16_t)(b1 & 0x80u) << 8) |
                            ((uint16_t)b0 << 7) | (uint16_t)(b1 & 0x7Fu));
    st16_le(dst + i * 2u, x);
  }
}

/*
 * FP32: [31]=sign, [30:23]=exp, [22:0]=mant
 * Rotating sign bit 31 down to bit 23 yields:
 *   p0 = exp[7:0]
 *   p1 = {sign, mant[22:16]}
 *   p2 = mant[15:8]
 *   p3 = mant[7:0]
 */
static void encode_32(const uint8_t *src, uint8_t *dst, size_t count) {
  uint8_t *p0 = dst;
  uint8_t *p1 = dst + count;
  uint8_t *p2 = dst + count * 2u;
  uint8_t *p3 = dst + count * 3u;
  for (size_t i = 0; i < count; i++) {
    uint32_t x = ld32_le(src + i * 4u);
    p0[i] = (uint8_t)(x >> 23);
    p1[i] = (uint8_t)(((x >> 24) & 0x80u) | ((x >> 16) & 0x7Fu));
    p2[i] = (uint8_t)(x >> 8);
    p3[i] = (uint8_t)(x & 0xFFu);
  }
}

static void decode_32(const uint8_t *src, uint8_t *dst, size_t count) {
  const uint8_t *p0 = src;
  const uint8_t *p1 = src + count;
  const uint8_t *p2 = src + count * 2u;
  const uint8_t *p3 = src + count * 3u;
  for (size_t i = 0; i < count; i++) {
    uint8_t b0 = p0[i];
    uint8_t b1 = p1[i];
    uint32_t x = ((uint32_t)(b1 & 0x80u) << 24) | ((uint32_t)b0 << 23) |
                 ((uint32_t)(b1 & 0x7Fu) << 16) | ((uint32_t)p2[i] << 8) |
                 (uint32_t)p3[i];
    st32_le(dst + i * 4u, x);
  }
}

/* ------------------------------------------------------------------------- */
/* Callback I/O and buffered reader                                          */
/* ------------------------------------------------------------------------- */

static int cb_write_all(CLS_CALLBACK cb, void *inst, const uint8_t *buf,
                        size_t len, uint32_t *crc_opt) {
  size_t off = 0;
  while (off < len) {
    size_t rem = len - off;
    int chunk = (rem > (size_t)(16u << 20)) ? (int)(16u << 20) : (int)rem;
    int w = cb(inst, CLS_FULL_WRITE, (void *)(buf + off), chunk);
    if (w < 0)
      return w;
    if (w == 0)
      return CLS_ERROR_WRITE;
    if ((size_t)w > rem)
      return CLS_ERROR_WRITE;
    off += (size_t)w;
  }
  if (crc_opt && len > 0u)
    *crc_opt = cls_crc32_ieee(*crc_opt, buf, len);
  return CLS_OK;
}

static int cb_read_some(CLS_CALLBACK cb, void *inst, uint8_t *buf, size_t cap,
                        size_t *out_n) {
  if (cap > (size_t)(16u << 20))
    cap = (size_t)(16u << 20);
  int r = cb(inst, CLS_FULL_READ, buf, (int)cap);
  if (r < 0)
    return r;
  if ((size_t)r > cap)
    return CLS_ERROR_READ;
  *out_n = (size_t)r;
  return CLS_OK;
}

static int cb_read_exact(CLS_CALLBACK cb, void *inst, uint8_t *buf, size_t n,
                         uint32_t *crc_opt) {
  size_t off = 0;
  while (off < n) {
    size_t got = 0;
    int rc = cb_read_some(cb, inst, buf + off, n - off, &got);
    if (rc != CLS_OK)
      return rc;
    if (got == 0u)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    off += got;
  }
  if (crc_opt && n > 0u)
    *crc_opt = cls_crc32_ieee(*crc_opt, buf, n);
  return CLS_OK;
}

typedef struct {
  CLS_CALLBACK *cb;
  void *inst;
  uint8_t *buf;
  size_t cap;
  size_t pos;
  size_t end;
  int eof;
  uint64_t orig_len;
  uint32_t orig_crc;
} InStream;

static int in_fill(InStream *in) {
  if (in->pos < in->end)
    return CLS_OK;
  in->pos = 0;
  in->end = 0;
  if (in->eof)
    return CLS_OK;
  size_t got = 0;
  int rc = cb_read_some(in->cb, in->inst, in->buf, in->cap, &got);
  if (rc != CLS_OK)
    return rc;
  if (got == 0u) {
    in->eof = 1;
    return CLS_OK;
  }
  in->end = got;
  return CLS_OK;
}

/*
 * Ensure at least `want` bytes (<= in->cap) are buffered, or EOF is reached.
 * Does NOT consume bytes, so orig_len / orig_crc remain untouched until read.
 */
static int in_peek(InStream *in, size_t want, const uint8_t **out_ptr,
                   size_t *out_avail) {
  if (want > in->cap)
    return CLS_ERROR_GENERAL;
  size_t avail = in->end - in->pos;
  if (avail < want && !in->eof) {
    if (in->pos > 0u) {
      if (avail > 0u)
        memmove(in->buf, in->buf + in->pos, avail);
      in->pos = 0;
      in->end = avail;
    }
    while (in->end < want && !in->eof) {
      size_t got = 0;
      int rc =
          cb_read_some(in->cb, in->inst, in->buf + in->end, in->cap - in->end, &got);
      if (rc != CLS_OK)
        return rc;
      if (got == 0u) {
        in->eof = 1;
        break;
      }
      in->end += got;
    }
  }
  *out_ptr = in->buf + in->pos;
  *out_avail = in->end - in->pos;
  return CLS_OK;
}

static int in_read_up_to(InStream *in, uint8_t *dst, size_t n, size_t *out_got) {
  size_t done = 0;
  while (done < n) {
    size_t avail = in->end - in->pos;
    if (avail > 0u) {
      size_t take = (avail < n - done) ? avail : (n - done);
      memcpy(dst + done, in->buf + in->pos, take);
      in->pos += take;
      in->orig_crc = cls_crc32_ieee(in->orig_crc, dst + done, take);
      in->orig_len += take;
      done += take;
      continue;
    }
    if (in->eof)
      break;
    if (n - done >= in->cap) {
      size_t got = 0;
      int rc = cb_read_some(in->cb, in->inst, dst + done, n - done, &got);
      if (rc != CLS_OK)
        return rc;
      if (got == 0u) {
        in->eof = 1;
        break;
      }
      in->orig_crc = cls_crc32_ieee(in->orig_crc, dst + done, got);
      in->orig_len += got;
      done += got;
    } else {
      int rc = in_fill(in);
      if (rc != CLS_OK)
        return rc;
      if (in->pos == in->end)
        break;
    }
  }
  *out_got = done;
  return CLS_OK;
}

/* ------------------------------------------------------------------------- */
/* ZNN1 framing helpers                                                      */
/* ------------------------------------------------------------------------- */

static uint32_t compute_hdr_crc(const uint8_t hdr[8]) {
  return cls_crc32_ieee(0u, hdr, 8u);
}

static uint32_t compute_trl_crc(const uint8_t trl_input[16]) {
  return cls_crc32_ieee(0u, trl_input, 16u);
}

static int emit_header(CLS_CALLBACK cb, void *inst, uint32_t *out_hdr_crc) {
  uint8_t hdr[12];
  memcpy(hdr, ZNN_MAGIC, 4u);
  hdr[4] = ZNN_FMT_VER;
  hdr[5] = 0u;
  hdr[6] = 0u;
  hdr[7] = 0u;
  uint32_t hcrc = compute_hdr_crc(hdr);
  st32_le(hdr + 8u, hcrc);
  *out_hdr_crc = hcrc;
  return cb_write_all(cb, inst, hdr, sizeof(hdr), NULL);
}

static int emit_end(CLS_CALLBACK cb, void *inst, uint64_t orig_len,
                    uint32_t orig_crc, uint32_t hdr_crc) {
  uint8_t rec[17];
  uint8_t trl_in[16];
  st64_le(trl_in, orig_len);
  st32_le(trl_in + 8u, orig_crc);
  st32_le(trl_in + 12u, hdr_crc);
  uint32_t tcrc = compute_trl_crc(trl_in);
  rec[0] = ZNN_TAG_END;
  st64_le(rec + 1u, orig_len);
  st32_le(rec + 9u, orig_crc);
  st32_le(rec + 13u, tcrc);
  return cb_write_all(cb, inst, rec, sizeof(rec), NULL);
}

static int emit_lit(CLS_CALLBACK cb, void *inst, const uint8_t *data,
                    size_t len) {
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > ZNN_MAX_LIT)
      chunk = ZNN_MAX_LIT;
    uint8_t rh[5];
    rh[0] = ZNN_TAG_LIT;
    st32_le(rh + 1u, (uint32_t)chunk);
    int rc = cb_write_all(cb, inst, rh, sizeof(rh), NULL);
    if (rc != CLS_OK)
      return rc;
    rc = cb_write_all(cb, inst, data + off, chunk, NULL);
    if (rc != CLS_OK)
      return rc;
    off += chunk;
  }
  return CLS_OK;
}

static int emit_tensor_chunk(CLS_CALLBACK cb, void *inst, uint8_t dtype,
                             const uint8_t *raw, size_t elems, uint8_t *work) {
  if (elems == 0u)
    return CLS_OK;
  size_t eb = dt_elem_bytes(dtype);
  if (eb == 0u || elems > UINT32_MAX)
    return CLS_ERROR_GENERAL;
  size_t nbytes = elems * eb;
  if (eb == 2u)
    encode_16(raw, work, elems);
  else
    encode_32(raw, work, elems);
  uint8_t rh[7];
  rh[0] = ZNN_TAG_TENSOR;
  rh[1] = dtype;
  rh[2] = 0u;
  st32_le(rh + 3u, (uint32_t)elems);
  int rc = cb_write_all(cb, inst, rh, sizeof(rh), NULL);
  if (rc != CLS_OK)
    return rc;
  return cb_write_all(cb, inst, work, nbytes, NULL);
}

static int copy_lit_n(CLS_CALLBACK cb, void *inst, InStream *in, uint64_t n,
                      uint8_t *lit_buf, size_t lit_cap, uint64_t *out_copied) {
  uint64_t done = 0;
  while (done < n) {
    uint64_t rem = n - done;
    size_t want = (rem > lit_cap) ? lit_cap : (size_t)rem;
    size_t got = 0;
    int rc = in_read_up_to(in, lit_buf, want, &got);
    if (rc != CLS_OK)
      return rc;
    if (got == 0u)
      break;
    rc = emit_lit(cb, inst, lit_buf, got);
    if (rc != CLS_OK)
      return rc;
    done += got;
  }
  if (out_copied)
    *out_copied = done;
  return CLS_OK;
}

static int copy_lit_all(CLS_CALLBACK cb, void *inst, InStream *in,
                        uint8_t *lit_buf, size_t lit_cap) {
  for (;;) {
    size_t got = 0;
    int rc = in_read_up_to(in, lit_buf, lit_cap, &got);
    if (rc != CLS_OK)
      return rc;
    if (got == 0u)
      break;
    rc = emit_lit(cb, inst, lit_buf, got);
    if (rc != CLS_OK)
      return rc;
  }
  return CLS_OK;
}

/* ------------------------------------------------------------------------- */
/* Options parser                                                            */
/* ------------------------------------------------------------------------- */

typedef struct {
  uint32_t chunk_bytes;
  uint8_t raw_dtype; /* ZNN_DT_NONE for auto container mode */
} ZipnnOpts;

static int parse_size_arg(const char *s, uint32_t *out) {
  if (!s || !*s)
    return 0;
  uint64_t v = 0;
  const char *p = s;
  if (!isdigit((unsigned char)*p))
    return 0;
  while (isdigit((unsigned char)*p)) {
    uint64_t d = (uint64_t)(*p - '0');
    if (v > (UINT64_MAX - d) / 10u)
      return 0;
    v = v * 10u + d;
    p++;
  }
  uint64_t mult = 1u;
  if (*p == 'k' || *p == 'K') {
    mult = 1024u;
    p++;
  } else if (*p == 'm' || *p == 'M') {
    mult = 1024u * 1024u;
    p++;
  }
  if (*p != '\0')
    return 0;
  if (v == 0u || v > ZNN_MAX_CHUNK / mult)
    return 0;
  v *= mult;
  if (v < ZNN_MIN_CHUNK || v > ZNN_MAX_CHUNK)
    return 0;
  *out = (uint32_t)v;
  return 1;
}

static int parse_dtype_arg(const char *s, uint8_t *out) {
  if (!s || !*s)
    return 0;
  if (ascii_icmp(s, "off") == 0 || ascii_icmp(s, "none") == 0 ||
      ascii_icmp(s, "auto") == 0) {
    *out = ZNN_DT_NONE;
    return 1;
  }
  if (ascii_icmp(s, "bf16") == 0) {
    *out = ZNN_DT_BF16;
    return 1;
  }
  if (ascii_icmp(s, "fp16") == 0 || ascii_icmp(s, "f16") == 0) {
    *out = ZNN_DT_FP16;
    return 1;
  }
  if (ascii_icmp(s, "fp32") == 0 || ascii_icmp(s, "f32") == 0) {
    *out = ZNN_DT_FP32;
    return 1;
  }
  return 0;
}

static int parse_opts(const char *raw, ZipnnOpts *opts) {
  opts->chunk_bytes = ZNN_DEF_CHUNK;
  opts->raw_dtype = ZNN_DT_NONE;
  if (!raw || !*raw)
    return 1;

  char buf[CLS_MAX_PARAMSTR_SIZE];
  size_t n = strlen(raw);
  if (n >= sizeof(buf))
    return 0;
  memcpy(buf, raw, n + 1u);

  char *p = buf;
  while (*p) {
    while (*p == ':' || *p == ',' || *p == ';' || isspace((unsigned char)*p))
      p++;
    if (!*p)
      break;
    char *tok = p;
    while (*p && *p != ':' && *p != ',' && *p != ';' &&
           !isspace((unsigned char)*p))
      p++;
    if (*p)
      *p++ = '\0';

    char *eq = strchr(tok, '=');
    if (!eq || eq == tok || eq[1] == '\0')
      return 0;
    *eq++ = '\0';

    if (ascii_icmp(tok, "b") == 0 || ascii_icmp(tok, "chunk") == 0) {
      if (!parse_size_arg(eq, &opts->chunk_bytes))
        return 0;
    } else if (ascii_icmp(tok, "raw") == 0 || ascii_icmp(tok, "dtype") == 0) {
      if (!parse_dtype_arg(eq, &opts->raw_dtype))
        return 0;
    } else {
      return 0;
    }
  }
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Tensor span list                                                          */
/* ------------------------------------------------------------------------- */

typedef struct {
  uint64_t start;
  uint64_t end;
  uint8_t dtype; /* ZNN_DT_NONE if verbatim, else BF16/FP16/FP32 */
} TensorSpan;

typedef struct {
  TensorSpan *items;
  size_t count;
  size_t cap;
} SpanList;

static void spans_free(SpanList *sl) {
  free(sl->items);
  sl->items = NULL;
  sl->count = 0;
  sl->cap = 0;
}

static int spans_push(SpanList *sl, uint64_t start, uint64_t end,
                      uint8_t dtype) {
  if (sl->count >= ZNN_MAX_TENSORS)
    return 0;
  if (sl->count == sl->cap) {
    size_t ncap = (sl->cap == 0u) ? 64u : sl->cap * 2u;
    if (ncap > ZNN_MAX_TENSORS)
      ncap = ZNN_MAX_TENSORS;
    TensorSpan *ni =
        (TensorSpan *)realloc(sl->items, ncap * sizeof(TensorSpan));
    if (!ni)
      return -1; /* OOM */
    sl->items = ni;
    sl->cap = ncap;
  }
  sl->items[sl->count].start = start;
  sl->items[sl->count].end = end;
  sl->items[sl->count].dtype = dtype;
  sl->count++;
  return 1;
}

static int cmp_span(const void *a, const void *b) {
  const TensorSpan *sa = (const TensorSpan *)a;
  const TensorSpan *sb = (const TensorSpan *)b;
  if (sa->start < sb->start)
    return -1;
  if (sa->start > sb->start)
    return 1;
  if (sa->end < sb->end)
    return -1;
  if (sa->end > sb->end)
    return 1;
  return 0;
}

static int validate_spans(SpanList *sl) {
  if (sl->count == 0u)
    return 0;
  qsort(sl->items, sl->count, sizeof(TensorSpan), cmp_span);
  uint64_t prev_end = 0;
  for (size_t i = 0; i < sl->count; i++) {
    TensorSpan *s = &sl->items[i];
    if (s->start > s->end || s->start < prev_end)
      return 0;
    size_t eb = dt_elem_bytes(s->dtype);
    if (eb > 0u && ((s->end - s->start) % eb) != 0u)
      return 0;
    prev_end = s->end;
  }
  return 1;
}

typedef struct {
  uint8_t *src;
  uint8_t *dst;
  size_t cap;
} WorkBufs;

static void work_free(WorkBufs *wb) {
  free(wb->src);
  free(wb->dst);
  wb->src = NULL;
  wb->dst = NULL;
  wb->cap = 0;
}

static int work_ensure(WorkBufs *wb, size_t need) {
  if (wb->cap >= need)
    return CLS_OK;
  uint8_t *ns = (uint8_t *)malloc(need);
  if (!ns)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  uint8_t *nd = (uint8_t *)malloc(need);
  if (!nd) {
    free(ns);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }
  free(wb->src);
  free(wb->dst);
  wb->src = ns;
  wb->dst = nd;
  wb->cap = need;
  return CLS_OK;
}

static int stream_tensor_span(CLS_CALLBACK cb, void *inst, InStream *in,
                              uint64_t span_bytes, uint8_t dtype,
                              uint32_t chunk_bytes, WorkBufs *wb,
                              int *out_eof) {
  size_t eb = dt_elem_bytes(dtype);
  size_t max_bytes = (size_t)chunk_bytes - ((size_t)chunk_bytes % eb);
  if (max_bytes < eb)
    return CLS_ERROR_GENERAL;
  int rc = work_ensure(wb, max_bytes);
  if (rc != CLS_OK)
    return rc;

  uint64_t rem = span_bytes;
  *out_eof = 0;
  while (rem > 0u) {
    size_t want = (rem > max_bytes) ? max_bytes : (size_t)rem;
    size_t got = 0;
    rc = in_read_up_to(in, wb->src, want, &got);
    if (rc != CLS_OK)
      return rc;
    if (got == 0u) {
      *out_eof = 1;
      break;
    }
    size_t elems = got / eb;
    size_t aligned = elems * eb;
    if (elems > 0u) {
      rc = emit_tensor_chunk(cb, inst, dtype, wb->src, elems, wb->dst);
      if (rc != CLS_OK)
        return rc;
    }
    if (got > aligned) {
      rc = emit_lit(cb, inst, wb->src + aligned, got - aligned);
      if (rc != CLS_OK)
        return rc;
    }
    rem -= got;
    if (got < want) {
      *out_eof = 1;
      break;
    }
  }
  return CLS_OK;
}

static int stream_spans(CLS_CALLBACK cb, void *inst, InStream *in,
                        const SpanList *sl, uint32_t chunk_bytes,
                        uint8_t *lit_buf, size_t lit_cap, WorkBufs *wb,
                        int *out_eof) {
  uint64_t cur = 0;
  *out_eof = 0;
  for (size_t i = 0; i < sl->count; i++) {
    const TensorSpan *s = &sl->items[i];
    if (s->start > cur) {
      uint64_t want = s->start - cur;
      uint64_t got = 0;
      int rc = copy_lit_n(cb, inst, in, want, lit_buf, lit_cap, &got);
      if (rc != CLS_OK)
        return rc;
      cur += got;
      if (got < want) {
        *out_eof = 1;
        return CLS_OK;
      }
    }
    uint64_t len = s->end - s->start;
    if (len == 0u)
      continue;
    if (s->dtype == ZNN_DT_NONE) {
      uint64_t got = 0;
      int rc = copy_lit_n(cb, inst, in, len, lit_buf, lit_cap, &got);
      if (rc != CLS_OK)
        return rc;
      cur += got;
      if (got < len) {
        *out_eof = 1;
        return CLS_OK;
      }
    } else {
      int eof = 0;
      int rc = stream_tensor_span(cb, inst, in, len, s->dtype, chunk_bytes, wb,
                                  &eof);
      if (rc != CLS_OK)
        return rc;
      cur += len;
      if (eof) {
        *out_eof = 1;
        return CLS_OK;
      }
    }
  }
  return CLS_OK;
}

/* ------------------------------------------------------------------------- */
/* Bounded .safetensors JSON header parser                                   */
/* ------------------------------------------------------------------------- */

typedef struct {
  const uint8_t *s;
  size_t len;
  size_t pos;
} JsonParser;

static void jp_skip_ws(JsonParser *jp) {
  while (jp->pos < jp->len) {
    uint8_t c = jp->s[jp->pos];
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
      jp->pos++;
    else
      break;
  }
}

static int jp_hex_digit(uint8_t c) {
  if (c >= '0' && c <= '9')
    return (int)(c - '0');
  if (c >= 'a' && c <= 'f')
    return (int)(c - 'a') + 10;
  if (c >= 'A' && c <= 'F')
    return (int)(c - 'A') + 10;
  return -1;
}

/*
 * Parse a JSON string token. If `out` is non-NULL, copies raw unescaped bytes
 * only when the string contains no escapes and fits in `out_cap - 1`.
 */
static int jp_string(JsonParser *jp, char *out, size_t out_cap, int *out_exact) {
  if (jp->pos >= jp->len || jp->s[jp->pos] != '"')
    return 0;
  jp->pos++;
  size_t start = jp->pos;
  int has_esc = 0;
  while (jp->pos < jp->len) {
    uint8_t c = jp->s[jp->pos++];
    if (c == '"') {
      if (out && out_cap > 0u) {
        size_t slen = (jp->pos - 1u) - start;
        if (!has_esc && slen < out_cap) {
          memcpy(out, jp->s + start, slen);
          out[slen] = '\0';
          if (out_exact)
            *out_exact = 1;
        } else {
          out[0] = '\0';
          if (out_exact)
            *out_exact = 0;
        }
      }
      return 1;
    }
    if (c < 0x20u)
      return 0;
    if (c == '\\') {
      has_esc = 1;
      if (jp->pos >= jp->len)
        return 0;
      uint8_t e = jp->s[jp->pos++];
      if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' ||
          e == 'n' || e == 'r' || e == 't')
        continue;
      if (e == 'u') {
        if (jp->pos + 4u > jp->len)
          return 0;
        for (size_t k = 0; k < 4u; k++) {
          if (jp_hex_digit(jp->s[jp->pos + k]) < 0)
            return 0;
        }
        jp->pos += 4u;
        continue;
      }
      return 0;
    }
  }
  return 0;
}

static int jp_uint64(JsonParser *jp, uint64_t *out) {
  if (jp->pos >= jp->len)
    return 0;
  uint8_t c = jp->s[jp->pos];
  if (c == '0') {
    jp->pos++;
    if (jp->pos < jp->len && isdigit(jp->s[jp->pos]))
      return 0;
    if (jp->pos < jp->len &&
        (jp->s[jp->pos] == '.' || jp->s[jp->pos] == 'e' || jp->s[jp->pos] == 'E'))
      return 0;
    *out = 0;
    return 1;
  }
  if (c < '1' || c > '9')
    return 0;
  uint64_t v = 0;
  while (jp->pos < jp->len && isdigit(jp->s[jp->pos])) {
    uint64_t d = (uint64_t)(jp->s[jp->pos++] - '0');
    if (v > (UINT64_MAX - d) / 10u)
      return 0;
    v = v * 10u + d;
  }
  if (jp->pos < jp->len &&
      (jp->s[jp->pos] == '.' || jp->s[jp->pos] == 'e' || jp->s[jp->pos] == 'E'))
    return 0;
  *out = v;
  return 1;
}

static int jp_skip_number(JsonParser *jp) {
  if (jp->pos < jp->len && jp->s[jp->pos] == '-')
    jp->pos++;
  if (jp->pos >= jp->len)
    return 0;
  if (jp->s[jp->pos] == '0') {
    jp->pos++;
  } else if (jp->s[jp->pos] >= '1' && jp->s[jp->pos] <= '9') {
    while (jp->pos < jp->len && isdigit(jp->s[jp->pos]))
      jp->pos++;
  } else {
    return 0;
  }
  if (jp->pos < jp->len && jp->s[jp->pos] == '.') {
    jp->pos++;
    if (jp->pos >= jp->len || !isdigit(jp->s[jp->pos]))
      return 0;
    while (jp->pos < jp->len && isdigit(jp->s[jp->pos]))
      jp->pos++;
  }
  if (jp->pos < jp->len && (jp->s[jp->pos] == 'e' || jp->s[jp->pos] == 'E')) {
    jp->pos++;
    if (jp->pos < jp->len && (jp->s[jp->pos] == '+' || jp->s[jp->pos] == '-'))
      jp->pos++;
    if (jp->pos >= jp->len || !isdigit(jp->s[jp->pos]))
      return 0;
    while (jp->pos < jp->len && isdigit(jp->s[jp->pos]))
      jp->pos++;
  }
  return 1;
}

static int jp_skip_value(JsonParser *jp, unsigned depth) {
  if (depth > ZNN_MAX_JSON_DEP)
    return 0;
  jp_skip_ws(jp);
  if (jp->pos >= jp->len)
    return 0;
  uint8_t c = jp->s[jp->pos];
  if (c == '"')
    return jp_string(jp, NULL, 0u, NULL);
  if (c == '{') {
    jp->pos++;
    jp_skip_ws(jp);
    if (jp->pos < jp->len && jp->s[jp->pos] == '}') {
      jp->pos++;
      return 1;
    }
    for (;;) {
      jp_skip_ws(jp);
      if (!jp_string(jp, NULL, 0u, NULL))
        return 0;
      jp_skip_ws(jp);
      if (jp->pos >= jp->len || jp->s[jp->pos++] != ':')
        return 0;
      if (!jp_skip_value(jp, depth + 1u))
        return 0;
      jp_skip_ws(jp);
      if (jp->pos >= jp->len)
        return 0;
      if (jp->s[jp->pos] == '}') {
        jp->pos++;
        return 1;
      }
      if (jp->s[jp->pos++] != ',')
        return 0;
    }
  }
  if (c == '[') {
    jp->pos++;
    jp_skip_ws(jp);
    if (jp->pos < jp->len && jp->s[jp->pos] == ']') {
      jp->pos++;
      return 1;
    }
    for (;;) {
      if (!jp_skip_value(jp, depth + 1u))
        return 0;
      jp_skip_ws(jp);
      if (jp->pos >= jp->len)
        return 0;
      if (jp->s[jp->pos] == ']') {
        jp->pos++;
        return 1;
      }
      if (jp->s[jp->pos++] != ',')
        return 0;
    }
  }
  if (c == 't') {
    if (jp->pos + 4u <= jp->len && memcmp(jp->s + jp->pos, "true", 4u) == 0) {
      jp->pos += 4u;
      return 1;
    }
    return 0;
  }
  if (c == 'f') {
    if (jp->pos + 5u <= jp->len && memcmp(jp->s + jp->pos, "false", 5u) == 0) {
      jp->pos += 5u;
      return 1;
    }
    return 0;
  }
  if (c == 'n') {
    if (jp->pos + 4u <= jp->len && memcmp(jp->s + jp->pos, "null", 4u) == 0) {
      jp->pos += 4u;
      return 1;
    }
    return 0;
  }
  return jp_skip_number(jp);
}

static uint8_t st_dtype_from_str(const char *s) {
  if (strcmp(s, "BF16") == 0)
    return ZNN_DT_BF16;
  if (strcmp(s, "F16") == 0)
    return ZNN_DT_FP16;
  if (strcmp(s, "F32") == 0)
    return ZNN_DT_FP32;
  return ZNN_DT_NONE;
}

static int parse_safetensors_header(const uint8_t *buf, size_t len,
                                    SpanList *sl) {
  JsonParser jp;
  jp.s = buf;
  jp.len = len;
  jp.pos = 0;

  jp_skip_ws(&jp);
  if (jp.pos >= jp.len || jp.s[jp.pos++] != '{')
    return 0;
  jp_skip_ws(&jp);
  if (jp.pos < jp.len && jp.s[jp.pos] == '}') {
    jp.pos++;
    jp_skip_ws(&jp);
    return 0; /* empty metadata-only object: leave verbatim */
  }

  for (;;) {
    jp_skip_ws(&jp);
    char key[32];
    int key_exact = 0;
    if (!jp_string(&jp, key, sizeof(key), &key_exact))
      return 0;
    jp_skip_ws(&jp);
    if (jp.pos >= jp.len || jp.s[jp.pos++] != ':')
      return 0;
    jp_skip_ws(&jp);

    if (key_exact && strcmp(key, "__metadata__") == 0) {
      if (!jp_skip_value(&jp, 1u))
        return 0;
    } else {
      if (jp.pos >= jp.len || jp.s[jp.pos++] != '{')
        return 0;
      int has_dtype = 0;
      int has_shape = 0;
      int has_offsets = 0;
      uint8_t dt = ZNN_DT_NONE;
      uint64_t off0 = 0, off1 = 0;

      jp_skip_ws(&jp);
      if (jp.pos >= jp.len || jp.s[jp.pos] == '}')
        return 0;

      for (;;) {
        jp_skip_ws(&jp);
        char fkey[32];
        int fexact = 0;
        if (!jp_string(&jp, fkey, sizeof(fkey), &fexact))
          return 0;
        jp_skip_ws(&jp);
        if (jp.pos >= jp.len || jp.s[jp.pos++] != ':')
          return 0;
        jp_skip_ws(&jp);

        if (fexact && strcmp(fkey, "dtype") == 0) {
          char dstr[32];
          int dexact = 0;
          if (!jp_string(&jp, dstr, sizeof(dstr), &dexact) || !dexact ||
              dstr[0] == '\0')
            return 0;
          dt = st_dtype_from_str(dstr);
          has_dtype = 1;
        } else if (fexact && strcmp(fkey, "shape") == 0) {
          if (jp.pos >= jp.len || jp.s[jp.pos++] != '[')
            return 0;
          jp_skip_ws(&jp);
          if (jp.pos < jp.len && jp.s[jp.pos] == ']') {
            jp.pos++;
          } else {
            for (;;) {
              jp_skip_ws(&jp);
              uint64_t dim = 0;
              if (!jp_uint64(&jp, &dim))
                return 0;
              (void)dim;
              jp_skip_ws(&jp);
              if (jp.pos >= jp.len)
                return 0;
              if (jp.s[jp.pos] == ']') {
                jp.pos++;
                break;
              }
              if (jp.s[jp.pos++] != ',')
                return 0;
            }
          }
          has_shape = 1;
        } else if (fexact && strcmp(fkey, "data_offsets") == 0) {
          if (jp.pos >= jp.len || jp.s[jp.pos++] != '[')
            return 0;
          jp_skip_ws(&jp);
          if (!jp_uint64(&jp, &off0))
            return 0;
          jp_skip_ws(&jp);
          if (jp.pos >= jp.len || jp.s[jp.pos++] != ',')
            return 0;
          jp_skip_ws(&jp);
          if (!jp_uint64(&jp, &off1))
            return 0;
          jp_skip_ws(&jp);
          if (jp.pos >= jp.len || jp.s[jp.pos++] != ']')
            return 0;
          has_offsets = 1;
        } else {
          if (!jp_skip_value(&jp, 2u))
            return 0;
        }

        jp_skip_ws(&jp);
        if (jp.pos >= jp.len)
          return 0;
        if (jp.s[jp.pos] == '}') {
          jp.pos++;
          break;
        }
        if (jp.s[jp.pos++] != ',')
          return 0;
      }

      if (!has_dtype || !has_shape || !has_offsets || off0 > off1)
        return 0;
      int pr = spans_push(sl, off0, off1, dt);
      if (pr < 0)
        return -1;
      if (pr == 0)
        return 0;
    }

    jp_skip_ws(&jp);
    if (jp.pos >= jp.len)
      return 0;
    if (jp.s[jp.pos] == '}') {
      jp.pos++;
      break;
    }
    if (jp.s[jp.pos++] != ',')
      return 0;
  }

  jp_skip_ws(&jp);
  if (jp.pos != jp.len)
    return 0;
  return validate_spans(sl);
}

/* ------------------------------------------------------------------------- */
/* Bounded .gguf v2/v3 header parser                                         */
/* ------------------------------------------------------------------------- */

typedef struct {
  uint8_t *data;
  size_t len;
  size_t cap;
} ByteBuf;

static void bb_free(ByteBuf *bb) {
  free(bb->data);
  bb->data = NULL;
  bb->len = 0;
  bb->cap = 0;
}

static int bb_append_from_in(ByteBuf *bb, InStream *in, size_t n,
                             size_t max_total) {
  if (n > max_total || bb->len > max_total - n)
    return 0;
  size_t need = bb->len + n;
  if (need > bb->cap) {
    size_t ncap = (bb->cap == 0u) ? 4096u : bb->cap;
    while (ncap < need) {
      if (ncap > max_total / 2u) {
        ncap = max_total;
        break;
      }
      ncap *= 2u;
    }
    uint8_t *nd = (uint8_t *)realloc(bb->data, ncap);
    if (!nd)
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    bb->data = nd;
    bb->cap = ncap;
  }
  size_t got = 0;
  int rc = in_read_up_to(in, bb->data + bb->len, n, &got);
  if (rc != CLS_OK)
    return rc;
  bb->len += got;
  if (got < n)
    return 0; /* truncated */
  return 1;
}

static int gguf_read_bytes(ByteBuf *hdr, InStream *in, size_t n,
                           const uint8_t **out_ptr) {
  size_t off = hdr->len;
  int r = bb_append_from_in(hdr, in, n, ZNN_MAX_GGUF_HDR);
  if (r <= 0)
    return r;
  *out_ptr = hdr->data + off;
  return 1;
}

static int gguf_skip_string(ByteBuf *hdr, InStream *in, char *out,
                            size_t out_cap, int *out_exact) {
  const uint8_t *p = NULL;
  int r = gguf_read_bytes(hdr, in, 8u, &p);
  if (r <= 0)
    return r;
  uint64_t slen = ld64_le(p);
  if (slen > ZNN_MAX_GGUF_STR || slen > ZNN_MAX_GGUF_HDR - hdr->len)
    return 0;
  r = gguf_read_bytes(hdr, in, (size_t)slen, &p);
  if (r <= 0)
    return r;
  if (out && out_cap > 0u) {
    if (slen < out_cap) {
      if (slen > 0u)
        memcpy(out, p, (size_t)slen);
      out[slen] = '\0';
      if (out_exact)
        *out_exact = 1;
    } else {
      out[0] = '\0';
      if (out_exact)
        *out_exact = 0;
    }
  }
  return 1;
}

static int gguf_scalar_size(uint32_t vtype, size_t *out) {
  switch (vtype) {
  case 0u: /* UINT8 */
  case 1u: /* INT8 */
  case 7u: /* BOOL */
    *out = 1u;
    return 1;
  case 2u: /* UINT16 */
  case 3u: /* INT16 */
    *out = 2u;
    return 1;
  case 4u: /* UINT32 */
  case 5u: /* INT32 */
  case 6u: /* FLOAT32 */
    *out = 4u;
    return 1;
  case 10u: /* UINT64 */
  case 11u: /* INT64 */
  case 12u: /* FLOAT64 */
    *out = 8u;
    return 1;
  default:
    return 0;
  }
}

static int gguf_skip_value(ByteBuf *hdr, InStream *in, uint32_t vtype,
                           unsigned depth) {
  if (depth > ZNN_MAX_ARR_DEP)
    return 0;
  size_t sz = 0;
  if (gguf_scalar_size(vtype, &sz)) {
    const uint8_t *p = NULL;
    return gguf_read_bytes(hdr, in, sz, &p);
  }
  if (vtype == 8u) /* STRING */
    return gguf_skip_string(hdr, in, NULL, 0u, NULL);
  if (vtype == 9u) { /* ARRAY */
    const uint8_t *p = NULL;
    int r = gguf_read_bytes(hdr, in, 12u, &p);
    if (r <= 0)
      return r;
    uint32_t etype = ld32_le(p);
    uint64_t count = ld64_le(p + 4u);
    if (count > ZNN_MAX_GGUF_ARR)
      return 0;
    if (gguf_scalar_size(etype, &sz)) {
      if (count > (ZNN_MAX_GGUF_HDR - hdr->len) / sz)
        return 0;
      size_t total = (size_t)count * sz;
      return gguf_read_bytes(hdr, in, total, &p);
    }
    for (uint64_t i = 0; i < count; i++) {
      r = gguf_skip_value(hdr, in, etype, depth + 1u);
      if (r <= 0)
        return r;
    }
    return 1;
  }
  return 0;
}

static int ggml_type_info(uint32_t t, uint64_t *blk_elems, uint64_t *blk_bytes,
                          uint8_t *znn_dt) {
  *znn_dt = ZNN_DT_NONE;
  switch (t) {
  case 0u:  *blk_elems = 1u;   *blk_bytes = 4u;   *znn_dt = ZNN_DT_FP32; return 1;
  case 1u:  *blk_elems = 1u;   *blk_bytes = 2u;   *znn_dt = ZNN_DT_FP16; return 1;
  case 2u:  *blk_elems = 32u;  *blk_bytes = 18u;  return 1; /* Q4_0 */
  case 3u:  *blk_elems = 32u;  *blk_bytes = 20u;  return 1; /* Q4_1 */
  case 6u:  *blk_elems = 32u;  *blk_bytes = 22u;  return 1; /* Q5_0 */
  case 7u:  *blk_elems = 32u;  *blk_bytes = 24u;  return 1; /* Q5_1 */
  case 8u:  *blk_elems = 32u;  *blk_bytes = 34u;  return 1; /* Q8_0 */
  case 9u:  *blk_elems = 32u;  *blk_bytes = 36u;  return 1; /* Q8_1 */
  case 10u: *blk_elems = 256u; *blk_bytes = 84u;  return 1; /* Q2_K */
  case 11u: *blk_elems = 256u; *blk_bytes = 110u; return 1; /* Q3_K */
  case 12u: *blk_elems = 256u; *blk_bytes = 144u; return 1; /* Q4_K */
  case 13u: *blk_elems = 256u; *blk_bytes = 176u; return 1; /* Q5_K */
  case 14u: *blk_elems = 256u; *blk_bytes = 210u; return 1; /* Q6_K */
  case 15u: *blk_elems = 256u; *blk_bytes = 292u; return 1; /* Q8_K */
  case 16u: *blk_elems = 256u; *blk_bytes = 66u;  return 1; /* IQ2_XXS */
  case 17u: *blk_elems = 256u; *blk_bytes = 74u;  return 1; /* IQ2_XS */
  case 18u: *blk_elems = 256u; *blk_bytes = 98u;  return 1; /* IQ3_XXS */
  case 19u: *blk_elems = 256u; *blk_bytes = 50u;  return 1; /* IQ1_S */
  case 20u: *blk_elems = 32u;  *blk_bytes = 18u;  return 1; /* IQ4_NL */
  case 21u: *blk_elems = 256u; *blk_bytes = 110u; return 1; /* IQ3_S */
  case 22u: *blk_elems = 256u; *blk_bytes = 82u;  return 1; /* IQ2_S */
  case 23u: *blk_elems = 256u; *blk_bytes = 136u; return 1; /* IQ4_XS */
  case 24u: *blk_elems = 1u;   *blk_bytes = 1u;   return 1; /* I8 */
  case 25u: *blk_elems = 1u;   *blk_bytes = 2u;   return 1; /* I16 */
  case 26u: *blk_elems = 1u;   *blk_bytes = 4u;   return 1; /* I32 */
  case 27u: *blk_elems = 1u;   *blk_bytes = 8u;   return 1; /* I64 */
  case 28u: *blk_elems = 1u;   *blk_bytes = 8u;   return 1; /* F64 */
  case 29u: *blk_elems = 256u; *blk_bytes = 56u;  return 1; /* IQ1_M */
  case 30u: *blk_elems = 1u;   *blk_bytes = 2u;   *znn_dt = ZNN_DT_BF16; return 1;
  case 34u: *blk_elems = 256u; *blk_bytes = 54u;  return 1; /* TQ1_0 */
  case 35u: *blk_elems = 256u; *blk_bytes = 66u;  return 1; /* TQ2_0 */
  case 39u: *blk_elems = 32u;  *blk_bytes = 17u;  return 1; /* MXFP4 */
  default:
    return 0;
  }
}

/*
 * Try to parse and stream a GGUF v2/v3 file starting at the current InStream
 * position. Returns:
 *   1  = container parsed and streamed cleanly (check *out_eof)
 *   0  = not a valid/supported GGUF; header bytes already emitted as TAG_LIT
 *   <0 = fatal CLS error code
 */
static int try_handle_gguf(CLS_CALLBACK cb, void *inst, InStream *in,
                           uint32_t chunk_bytes, uint8_t *lit_buf,
                           size_t lit_cap, WorkBufs *wb, int *out_eof) {
  ByteBuf hdr = {NULL, 0, 0};
  SpanList sl = {NULL, 0, 0};
  int result = 0;
  *out_eof = 0;

  const uint8_t *p = NULL;
  int r = gguf_read_bytes(&hdr, in, 24u, &p);
  if (r < 0) {
    result = r;
    goto done;
  }
  if (r == 0)
    goto fallback;

  uint32_t ver = ld32_le(p + 4u);
  uint64_t n_tensors = ld64_le(p + 8u);
  uint64_t n_kv = ld64_le(p + 16u);
  if ((ver != 2u && ver != 3u) || n_tensors == 0u ||
      n_tensors > ZNN_MAX_TENSORS || n_kv > ZNN_MAX_GGUF_KV)
    goto fallback;

  uint64_t alignment = 32u;
  for (uint64_t i = 0; i < n_kv; i++) {
    char key[32];
    int kexact = 0;
    r = gguf_skip_string(&hdr, in, key, sizeof(key), &kexact);
    if (r < 0) {
      result = r;
      goto done;
    }
    if (r == 0)
      goto fallback;
    r = gguf_read_bytes(&hdr, in, 4u, &p);
    if (r < 0) {
      result = r;
      goto done;
    }
    if (r == 0)
      goto fallback;
    uint32_t vtype = ld32_le(p);
    if (kexact && strcmp(key, "general.alignment") == 0 && vtype == 4u) {
      r = gguf_read_bytes(&hdr, in, 4u, &p);
      if (r < 0) {
        result = r;
        goto done;
      }
      if (r == 0)
        goto fallback;
      uint32_t a = ld32_le(p);
      if (a == 0u || a > ZNN_MAX_GGUF_ALN || (a & (a - 1u)) != 0u)
        goto fallback;
      alignment = (uint64_t)a;
    } else {
      r = gguf_skip_value(&hdr, in, vtype, 0u);
      if (r < 0) {
        result = r;
        goto done;
      }
      if (r == 0)
        goto fallback;
    }
  }

  for (uint64_t i = 0; i < n_tensors; i++) {
    r = gguf_skip_string(&hdr, in, NULL, 0u, NULL);
    if (r < 0) {
      result = r;
      goto done;
    }
    if (r == 0)
      goto fallback;
    r = gguf_read_bytes(&hdr, in, 4u, &p);
    if (r < 0) {
      result = r;
      goto done;
    }
    if (r == 0)
      goto fallback;
    uint32_t n_dims = ld32_le(p);
    if (n_dims == 0u || n_dims > 16u)
      goto fallback;
    r = gguf_read_bytes(&hdr, in, (size_t)n_dims * 8u + 12u, &p);
    if (r < 0) {
      result = r;
      goto done;
    }
    if (r == 0)
      goto fallback;
    uint64_t ne = 1u;
    for (uint32_t d = 0; d < n_dims; d++) {
      uint64_t dim = ld64_le(p + (size_t)d * 8u);
      if (dim > 0u && ne > UINT64_MAX / dim)
        goto fallback;
      ne *= dim;
    }
    const uint8_t *tp = p + (size_t)n_dims * 8u;
    uint32_t gtype = ld32_le(tp);
    uint64_t off = ld64_le(tp + 4u);
    uint64_t blk_e = 0, blk_b = 0;
    uint8_t dt = ZNN_DT_NONE;
    if (!ggml_type_info(gtype, &blk_e, &blk_b, &dt))
      goto fallback;
    if ((ne % blk_e) != 0u)
      goto fallback;
    uint64_t blocks = ne / blk_e;
    if (blocks > UINT64_MAX / blk_b)
      goto fallback;
    uint64_t nbytes = blocks * blk_b;
    if (off > UINT64_MAX - nbytes)
      goto fallback;
    int pr = spans_push(&sl, off, off + nbytes, dt);
    if (pr < 0) {
      result = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto done;
    }
    if (pr == 0)
      goto fallback;
  }

  if (!validate_spans(&sl))
    goto fallback;

  /* Emit header verbatim, then alignment padding verbatim, then tensors. */
  int rc = emit_lit(cb, inst, hdr.data, hdr.len);
  if (rc != CLS_OK) {
    result = rc;
    goto done;
  }
  uint64_t hdr_len = (uint64_t)hdr.len;
  bb_free(&hdr);

  uint64_t rem = hdr_len % alignment;
  if (rem != 0u) {
    uint64_t pad = alignment - rem;
    uint64_t got = 0;
    rc = copy_lit_n(cb, inst, in, pad, lit_buf, lit_cap, &got);
    if (rc != CLS_OK) {
      result = rc;
      goto done;
    }
    if (got < pad) {
      *out_eof = 1;
      result = 1;
      goto done;
    }
  }

  rc = stream_spans(cb, inst, in, &sl, chunk_bytes, lit_buf, lit_cap, wb,
                    out_eof);
  if (rc != CLS_OK) {
    result = rc;
    goto done;
  }
  result = 1;
  goto done;

fallback:
  if (hdr.len > 0u) {
    int frc = emit_lit(cb, inst, hdr.data, hdr.len);
    if (frc != CLS_OK) {
      result = frc;
      goto done;
    }
  }
  result = 0;

done:
  spans_free(&sl);
  bb_free(&hdr);
  return result;
}

/*
 * Try to parse and stream a .safetensors file starting at the current InStream
 * position. Returns 1 on success, 0 on verbatim fallback (header emitted as
 * TAG_LIT), or <0 on fatal CLS error.
 */
static int try_handle_safetensors(CLS_CALLBACK cb, void *inst, InStream *in,
                                  uint64_t hdr_len, uint32_t chunk_bytes,
                                  uint8_t *lit_buf, size_t lit_cap,
                                  WorkBufs *wb, int *out_eof) {
  uint8_t lbuf[8];
  size_t lgot = 0;
  int rc = in_read_up_to(in, lbuf, 8u, &lgot);
  if (rc != CLS_OK)
    return rc;
  rc = emit_lit(cb, inst, lbuf, lgot);
  if (rc != CLS_OK)
    return rc;
  if (lgot < 8u) {
    *out_eof = 1;
    return 0;
  }

  uint8_t *jbuf = (uint8_t *)malloc((size_t)hdr_len);
  if (!jbuf)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  size_t jgot = 0;
  rc = in_read_up_to(in, jbuf, (size_t)hdr_len, &jgot);
  if (rc != CLS_OK) {
    free(jbuf);
    return rc;
  }
  rc = emit_lit(cb, inst, jbuf, jgot);
  if (rc != CLS_OK) {
    free(jbuf);
    return rc;
  }
  if (jgot < (size_t)hdr_len) {
    free(jbuf);
    *out_eof = 1;
    return 0;
  }

  SpanList sl = {NULL, 0, 0};
  int ok = parse_safetensors_header(jbuf, (size_t)hdr_len, &sl);
  free(jbuf);
  if (ok < 0) {
    spans_free(&sl);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }
  if (ok == 0) {
    spans_free(&sl);
    return 0;
  }

  rc = stream_spans(cb, inst, in, &sl, chunk_bytes, lit_buf, lit_cap, wb,
                    out_eof);
  spans_free(&sl);
  if (rc != CLS_OK)
    return rc;
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Compress / Decompress entry points                                        */
/* ------------------------------------------------------------------------- */

static int cls_zipnn_compress(CLS_CALLBACK cb, void *inst,
                              const ZipnnOpts *opts) {
  uint8_t *in_buf = (uint8_t *)malloc(ZNN_IN_BUF_SZ);
  uint8_t *lit_buf = (uint8_t *)malloc(ZNN_LIT_BUF_SZ);
  WorkBufs wb = {NULL, NULL, 0};
  if (!in_buf || !lit_buf) {
    free(in_buf);
    free(lit_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  InStream in;
  in.cb = cb;
  in.inst = inst;
  in.buf = in_buf;
  in.cap = ZNN_IN_BUF_SZ;
  in.pos = 0;
  in.end = 0;
  in.eof = 0;
  in.orig_len = 0;
  in.orig_crc = 0;

  uint32_t hdr_crc = 0;
  int rc = emit_header(cb, inst, &hdr_crc);
  if (rc != CLS_OK)
    goto cleanup;

  if (opts->raw_dtype != ZNN_DT_NONE) {
    int eof = 0;
    rc = stream_tensor_span(cb, inst, &in, UINT64_MAX, opts->raw_dtype,
                            opts->chunk_bytes, &wb, &eof);
    if (rc != CLS_OK)
      goto cleanup;
  } else {
    /*
     * Auto-detect containers at offset 0 and immediately after each completed
     * container (handles both single files and solid concatenated archives).
     */
    for (;;) {
      const uint8_t *peek = NULL;
      size_t avail = 0;
      rc = in_peek(&in, 16u, &peek, &avail);
      if (rc != CLS_OK)
        goto cleanup;
      if (avail == 0u)
        break;

      if (avail >= 24u || (avail >= 8u && memcmp(peek, "GGUF", 4u) == 0)) {
        if (memcmp(peek, "GGUF", 4u) == 0) {
          uint32_t ver = ld32_le(peek + 4u);
          if (ver == 2u || ver == 3u) {
            int eof = 0;
            int gr = try_handle_gguf(cb, inst, &in, opts->chunk_bytes, lit_buf,
                                     ZNN_LIT_BUF_SZ, &wb, &eof);
            if (gr < 0) {
              rc = gr;
              goto cleanup;
            }
            if (eof)
              break;
            if (gr == 1)
              continue;
            rc = copy_lit_all(cb, inst, &in, lit_buf, ZNN_LIT_BUF_SZ);
            if (rc != CLS_OK)
              goto cleanup;
            break;
          }
        }
      }

      if (avail >= 9u) {
        uint64_t st_hlen = ld64_le(peek);
        if (st_hlen >= 2u && st_hlen <= ZNN_MAX_ST_HDR && peek[8] == '{') {
          int eof = 0;
          int sr = try_handle_safetensors(cb, inst, &in, st_hlen,
                                          opts->chunk_bytes, lit_buf,
                                          ZNN_LIT_BUF_SZ, &wb, &eof);
          if (sr < 0) {
            rc = sr;
            goto cleanup;
          }
          if (eof)
            break;
          if (sr == 1)
            continue;
          rc = copy_lit_all(cb, inst, &in, lit_buf, ZNN_LIT_BUF_SZ);
          if (rc != CLS_OK)
            goto cleanup;
          break;
        }
      }

      rc = copy_lit_all(cb, inst, &in, lit_buf, ZNN_LIT_BUF_SZ);
      if (rc != CLS_OK)
        goto cleanup;
      break;
    }
  }

  rc = emit_end(cb, inst, in.orig_len, in.orig_crc, hdr_crc);

cleanup:
  work_free(&wb);
  free(lit_buf);
  free(in_buf);
  return rc;
}

static int cls_zipnn_decompress(CLS_CALLBACK cb, void *inst) {
  uint8_t hdr[12];
  int rc = cb_read_exact(cb, inst, hdr, sizeof(hdr), NULL);
  if (rc != CLS_OK)
    return rc;
  uint32_t hdr_crc = ld32_le(hdr + 8u);
  if (memcmp(hdr, ZNN_MAGIC, 4u) != 0 || hdr[4] != ZNN_FMT_VER ||
      hdr[5] != 0u || hdr[6] != 0u || hdr[7] != 0u ||
      compute_hdr_crc(hdr) != hdr_crc) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }

  uint8_t *lit_buf = (uint8_t *)malloc(ZNN_LIT_BUF_SZ);
  if (!lit_buf)
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  WorkBufs wb = {NULL, NULL, 0};

  uint64_t out_len = 0;
  uint32_t out_crc = 0;
  int saw_end = 0;

  for (;;) {
    uint8_t tag = 0;
    size_t got = 0;
    rc = cb_read_some(cb, inst, &tag, 1u, &got);
    if (rc != CLS_OK)
      goto cleanup;
    if (got == 0u) {
      rc = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto cleanup;
    }

    if (tag == ZNN_TAG_END) {
      uint8_t trl[16];
      rc = cb_read_exact(cb, inst, trl, sizeof(trl), NULL);
      if (rc != CLS_OK)
        goto cleanup;
      uint64_t exp_len = ld64_le(trl);
      uint32_t exp_crc = ld32_le(trl + 8u);
      uint32_t exp_tcrc = ld32_le(trl + 12u);
      uint8_t trl_in[16];
      memcpy(trl_in, trl, 12u);
      st32_le(trl_in + 12u, hdr_crc);
      if (compute_trl_crc(trl_in) != exp_tcrc || exp_len != out_len ||
          exp_crc != out_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      /* Reject trailing garbage after TAG_END. */
      uint8_t extra = 0;
      size_t xgot = 0;
      rc = cb_read_some(cb, inst, &extra, 1u, &xgot);
      if (rc != CLS_OK)
        goto cleanup;
      if (xgot != 0u) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      saw_end = 1;
      break;
    }

    if (tag == ZNN_TAG_LIT) {
      uint8_t lb[4];
      rc = cb_read_exact(cb, inst, lb, 4u, NULL);
      if (rc != CLS_OK)
        goto cleanup;
      uint32_t len = ld32_le(lb);
      if (len == 0u || len > ZNN_MAX_LIT) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      uint32_t rem = len;
      while (rem > 0u) {
        size_t chunk = (rem > ZNN_LIT_BUF_SZ) ? ZNN_LIT_BUF_SZ : (size_t)rem;
        rc = cb_read_exact(cb, inst, lit_buf, chunk, NULL);
        if (rc != CLS_OK)
          goto cleanup;
        rc = cb_write_all(cb, inst, lit_buf, chunk, &out_crc);
        if (rc != CLS_OK)
          goto cleanup;
        out_len += chunk;
        rem -= (uint32_t)chunk;
      }
      continue;
    }

    if (tag == ZNN_TAG_TENSOR) {
      uint8_t th[6];
      rc = cb_read_exact(cb, inst, th, sizeof(th), NULL);
      if (rc != CLS_OK)
        goto cleanup;
      uint8_t dtype = th[0];
      uint8_t rsv = th[1];
      uint32_t elems = ld32_le(th + 2u);
      size_t eb = dt_elem_bytes(dtype);
      if (eb == 0u || rsv != 0u || elems == 0u ||
          (uint64_t)elems > (uint64_t)ZNN_MAX_CHUNK / eb) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      size_t nbytes = (size_t)elems * eb;
      rc = work_ensure(&wb, nbytes);
      if (rc != CLS_OK)
        goto cleanup;
      rc = cb_read_exact(cb, inst, wb.src, nbytes, NULL);
      if (rc != CLS_OK)
        goto cleanup;
      if (eb == 2u)
        decode_16(wb.src, wb.dst, (size_t)elems);
      else
        decode_32(wb.src, wb.dst, (size_t)elems);
      rc = cb_write_all(cb, inst, wb.dst, nbytes, &out_crc);
      if (rc != CLS_OK)
        goto cleanup;
      out_len += nbytes;
      continue;
    }

    rc = CLS_ERROR_BAD_COMPRESSED_DATA;
    goto cleanup;
  }

  if (!saw_end)
    rc = CLS_ERROR_BAD_COMPRESSED_DATA;

cleanup:
  work_free(&wb);
  free(lit_buf);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* ClsMain export                                                            */
/* ------------------------------------------------------------------------- */

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (!callback)
    return CLS_ERROR_GENERAL;
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"zipnn", 0);
    callback(instance, CLS_VERSION, (void *)ZNN_VERSION_STR, 0);
    (void)callback(instance, CLS_DESC, (void *)"Lossless BF16/FP16/FP32 AI tensor compressor", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mzipnn[:dtype=auto|bf16|fp16|fp32|off][:b=64k..64m]  (default auto, b=16m)", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    callback(instance, CLS_STREAM_MODE, NULL,
             CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE |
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
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    ZipnnOpts opts;
    if (!parse_opts(raw, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    uint64_t blk = opts.chunk_bytes;
    uint64_t mem = blk * 2ULL + (8ULL << 20);
    uint64_t dmem = blk * 2ULL + (8ULL << 20);
    callback(instance, CLS_BLOCK, NULL, (int)(blk > INT_MAX ? INT_MAX : blk));
    callback(instance, CLS_MEMORY, NULL, (int)(mem > INT_MAX ? INT_MAX : mem));
    callback(instance, CLS_DECOMPRESSION_MEMORY, NULL,
             (int)(dmem > INT_MAX ? INT_MAX : dmem));
    callback(instance, CLS_EXPAND_DATA, NULL, 1);
    return CLS_OK;
  }

  case CLS_COMPRESS: {
    char raw[CLS_MAX_PARAMSTR_SIZE];
    memset(raw, 0, sizeof(raw));
    int rc = callback(instance, CLS_GET_PARAMSTR, raw, sizeof(raw));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
      return rc;
    ZipnnOpts opts;
    if (!parse_opts(raw, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_zipnn_compress(callback, instance, &opts);
  }

  case CLS_DECOMPRESS:
    return cls_zipnn_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
