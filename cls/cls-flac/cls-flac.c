/*
 * cls-flac.c - 64-bit FreeArc CLS v0.11 bit-exact FLAC -> RIFF-WAV precompressor
 * (Windows x64, Linux x86_64 & ARM64).
 *
 * Pure C99, zero external dependencies. Implements the RFC 9639 FLAC frame
 * decoder and deterministic inverse re-encoder with a compact per-frame recipe
 * (exact original frame header bytes, subframe headers, LPC coefficients, and
 * Rice partition parameters).
 *
 * Every unfolded frame is re-encoded and compared byte-for-byte against the
 * original FLAC frame during compression. Any frame that cannot be reproduced
 * bit-identically (malformed CRC, reserved bits, non-zero pad bits, exotic
 * negative LPC shift, etc.) is emitted verbatim as a literal fallback span.
 * All non-FLAC bytes, ID3v2 tags, fLaC magic, STREAMINFO (including MD5),
 * VORBIS_COMMENT, SEEKTABLE, PICTURE, PADDING, and trailing bytes are stored
 * verbatim.
 *
 * PCM samples are grouped into bounded (default 16 MiB) standard RIFF WAVE
 * chunks so downstream codecs such as cls-wavpack (-mflac+wavpack:hh),
 * delta+lzma, or srep operate directly on contiguous audio samples.
 *
 * Outer container FLC1 v1:
 *   Header (12 B): "FLC1", ver=1, flags=0, reserved=0, hdr_crc32(u32 LE)
 *   Records:
 *     0x00 TAG_END:    orig_len(u64 LE), orig_crc32(u32 LE), trl_crc32(u32 LE)
 *     0x01 TAG_LIT:    len(u32 LE), bytes[len]
 *     0x02 TAG_GROUP:  frame_count(u32), channels(u8), container_bps(u8),
 *                      reserved(u16), sample_rate(u32), wav_len(u32),
 *                      recipe_len(u32), wav[wav_len], recipe[recipe_len]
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

#define FLC_VERSION_STR "1.0.0"
#define FLC_MAGIC       "FLC1"
#define FLC_FMT_VER     1u

#define FLC_TAG_END     0x00u
#define FLC_TAG_LIT     0x01u
#define FLC_TAG_GROUP   0x02u

#define FLC_DEF_CHUNK   (16u * 1024u * 1024u)
#define FLC_MIN_CHUNK   (64u * 1024u)
#define FLC_MAX_CHUNK   (64u * 1024u * 1024u)
#define FLC_MAX_LIT     (64u * 1024u * 1024u)
#define FLC_MAX_RECIPE  (16u * 1024u * 1024u)
#define FLC_MAX_FRAMES  1000000u
#define FLC_LIT_BUF_SZ  (64u * 1024u)
#define FLC_IN_WIN_SZ   (512u * 1024u)
#define FLC_MAX_FRAME   (4u * 1024u * 1024u)
#define FLC_MAX_BLK     65536u
#define FLC_MAX_CH      8u
#define FLC_MAX_PORDER  15u
#define FLC_MAX_RICE_Q  100000u

#define cls_crc32_update(crc, data, len) cls_crc32_ieee((crc), (data), (len))
#define cls_crc32_compute(data, len)     cls_crc32_ieee(0u, (data), (len))

/* ------------------------------------------------------------------------- */
/* Endian, CRC-8, CRC-16 helpers                                             */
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

static uint8_t flac_crc8(const uint8_t *data, size_t len) {
  uint8_t crc = 0;
  for (size_t i = 0; i < len; i++) {
    crc ^= data[i];
    for (int b = 0; b < 8; b++)
      crc = (crc & 0x80u) ? (uint8_t)((crc << 1) ^ 0x07u) : (uint8_t)(crc << 1);
  }
  return crc;
}

static uint16_t flac_crc16(const uint8_t *data, size_t len) {
  static const uint16_t tbl[256] = {
    0x0000u,0x8005u,0x800fu,0x000au,0x801bu,0x001eu,0x0014u,0x8011u,
    0x8033u,0x0036u,0x003cu,0x8039u,0x0028u,0x802du,0x8027u,0x0022u,
    0x8063u,0x0066u,0x006cu,0x8069u,0x0078u,0x807du,0x8077u,0x0072u,
    0x0050u,0x8055u,0x805fu,0x005au,0x804bu,0x004eu,0x0044u,0x8041u,
    0x80c3u,0x00c6u,0x00ccu,0x80c9u,0x00d8u,0x80ddu,0x80d7u,0x00d2u,
    0x00f0u,0x80f5u,0x80ffu,0x00fau,0x80ebu,0x00eeu,0x00e4u,0x80e1u,
    0x00a0u,0x80a5u,0x80afu,0x00aau,0x80bbu,0x00beu,0x00b4u,0x80b1u,
    0x8093u,0x0096u,0x009cu,0x8099u,0x0088u,0x808du,0x8087u,0x0082u,
    0x8183u,0x0186u,0x018cu,0x8189u,0x0198u,0x819du,0x8197u,0x0192u,
    0x01b0u,0x81b5u,0x81bfu,0x01bau,0x81abu,0x01aeu,0x01a4u,0x81a1u,
    0x01e0u,0x81e5u,0x81efu,0x01eau,0x81fbu,0x01feu,0x01f4u,0x81f1u,
    0x81d3u,0x01d6u,0x01dcu,0x81d9u,0x01c8u,0x81cdu,0x81c7u,0x01c2u,
    0x0140u,0x8145u,0x814fu,0x014au,0x815bu,0x015eu,0x0154u,0x8151u,
    0x8173u,0x0176u,0x017cu,0x8179u,0x0168u,0x816du,0x8167u,0x0162u,
    0x8123u,0x0126u,0x012cu,0x8129u,0x0138u,0x813du,0x8137u,0x0132u,
    0x0110u,0x8115u,0x811fu,0x011au,0x810bu,0x010eu,0x0104u,0x8101u,
    0x8303u,0x0306u,0x030cu,0x8309u,0x0318u,0x831du,0x8317u,0x0312u,
    0x0330u,0x8335u,0x833fu,0x033au,0x832bu,0x032eu,0x0324u,0x8321u,
    0x0360u,0x8365u,0x836fu,0x036au,0x837bu,0x037eu,0x0374u,0x8371u,
    0x8353u,0x0356u,0x035cu,0x8359u,0x0348u,0x834du,0x8347u,0x0342u,
    0x03c0u,0x83c5u,0x83cfu,0x03cau,0x83dbu,0x03deu,0x03d4u,0x83d1u,
    0x83f3u,0x03f6u,0x03fcu,0x83f9u,0x03e8u,0x83edu,0x83e7u,0x03e2u,
    0x83a3u,0x03a6u,0x03acu,0x83a9u,0x03b8u,0x83bdu,0x83b7u,0x03b2u,
    0x0390u,0x8395u,0x839fu,0x039au,0x838bu,0x038eu,0x0384u,0x8381u,
    0x0280u,0x8285u,0x828fu,0x028au,0x829bu,0x029eu,0x0294u,0x8291u,
    0x82b3u,0x02b6u,0x02bcu,0x82b9u,0x02a8u,0x82adu,0x82a7u,0x02a2u,
    0x82e3u,0x02e6u,0x02ecu,0x82e9u,0x02f8u,0x82fdu,0x82f7u,0x02f2u,
    0x02d0u,0x82d5u,0x82dfu,0x02dau,0x82cbu,0x02ceu,0x02c4u,0x82c1u,
    0x8243u,0x0246u,0x024cu,0x8249u,0x0258u,0x825du,0x8257u,0x0252u,
    0x0270u,0x8275u,0x827fu,0x027au,0x826bu,0x026eu,0x0264u,0x8261u,
    0x0220u,0x8225u,0x822fu,0x022au,0x823bu,0x023eu,0x0234u,0x8231u,
    0x8213u,0x0216u,0x021cu,0x8219u,0x0208u,0x820du,0x8207u,0x0202u
  };
  uint16_t crc = 0;
  for (size_t i = 0; i < len; i++)
    crc = (uint16_t)((crc << 8) ^ tbl[((crc >> 8) ^ data[i]) & 0xFFu]);
  return crc;
}

static int64_t floor_rshift64(int64_t v, unsigned sh) {
  if (sh == 0)
    return v;
  if (sh >= 63u)
    return (v < 0) ? -1 : 0;
  if (v >= 0)
    return (int64_t)((uint64_t)v >> sh);
  uint64_t mag = (~(uint64_t)v) >> sh;
  return (int64_t)(~mag);
}

static int64_t sign_ext64(uint64_t v, unsigned bits) {
  if (bits == 0 || bits >= 64u)
    return (int64_t)v;
  uint64_t mask = 1ULL << (bits - 1u);
  return (int64_t)((v ^ mask) - mask);
}

static uint64_t zigzag_enc(int64_t r) {
  if (r >= 0)
    return ((uint64_t)r) << 1;
  return (((~(uint64_t)r) << 1) | 1ULL);
}

static int64_t zigzag_dec(uint64_t u) {
  if ((u & 1ULL) == 0)
    return (int64_t)(u >> 1);
  return (int64_t)(~(u >> 1));
}

static unsigned container_bps_for(unsigned bps) {
  if (bps <= 8u)
    return 8u;
  if (bps <= 16u)
    return 16u;
  if (bps <= 24u)
    return 24u;
  return 32u;
}

/* ------------------------------------------------------------------------- */
/* Growable byte buffer                                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
  uint8_t *data;
  size_t len;
  size_t cap;
} ByteBuf;

static void bb_free(ByteBuf *b) {
  free(b->data);
  b->data = NULL;
  b->len = 0;
  b->cap = 0;
}

static int bb_reserve(ByteBuf *b, size_t need) {
  if (need <= b->cap)
    return 1;
  size_t nc = b->cap ? b->cap : 4096u;
  while (nc < need) {
    if (nc > (SIZE_MAX / 2u)) {
      nc = need;
      break;
    }
    nc *= 2u;
  }
  uint8_t *p = (uint8_t *)realloc(b->data, nc);
  if (!p)
    return 0;
  b->data = p;
  b->cap = nc;
  return 1;
}

static int bb_push_u8(ByteBuf *b, uint8_t v) {
  if (!bb_reserve(b, b->len + 1u))
    return 0;
  b->data[b->len++] = v;
  return 1;
}

static int bb_push_bytes(ByteBuf *b, const void *src, size_t n) {
  if (n == 0)
    return 1;
  if (b->len > SIZE_MAX - n || !bb_reserve(b, b->len + n))
    return 0;
  memcpy(b->data + b->len, src, n);
  b->len += n;
  return 1;
}

static int bb_push_varint(ByteBuf *b, uint64_t v) {
  uint8_t tmp[10];
  size_t k = 0;
  do {
    uint8_t byte = (uint8_t)(v & 0x7Fu);
    v >>= 7;
    if (v != 0)
      byte |= 0x80u;
    tmp[k++] = byte;
  } while (v != 0 && k < sizeof(tmp));
  return bb_push_bytes(b, tmp, k);
}

static int rd_varint(const uint8_t *buf, size_t len, size_t *pos,
                     uint64_t *out) {
  uint64_t v = 0;
  unsigned sh = 0;
  for (int i = 0; i < 10; i++) {
    if (*pos >= len)
      return 0;
    uint8_t byte = buf[(*pos)++];
    if (sh == 63u && byte > 1u)
      return 0;
    v |= (uint64_t)(byte & 0x7Fu) << sh;
    if ((byte & 0x80u) == 0) {
      *out = v;
      return 1;
    }
    sh += 7u;
  }
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Bit reader & bit writer (MSB-first, RFC 9639)                             */
/* ------------------------------------------------------------------------- */

typedef struct {
  const uint8_t *buf;
  size_t len;
  size_t byte_pos;
  unsigned bit_pos; /* 0..7 */
} BitReader;

static int br_read_bits(BitReader *r, unsigned n, uint64_t *out) {
  if (n == 0) {
    *out = 0;
    return 1;
  }
  if (n > 64u)
    return 0;
  uint64_t acc = 0;
  while (n > 0) {
    if (r->byte_pos >= r->len)
      return 0;
    unsigned avail = 8u - r->bit_pos;
    unsigned take = (n < avail) ? n : avail;
    unsigned shift = avail - take;
    uint8_t mask = (uint8_t)((1u << take) - 1u);
    acc = (acc << take) | (uint64_t)((r->buf[r->byte_pos] >> shift) & mask);
    r->bit_pos += take;
    if (r->bit_pos == 8u) {
      r->bit_pos = 0;
      r->byte_pos++;
    }
    n -= take;
  }
  *out = acc;
  return 1;
}

static int br_read_unary(BitReader *r, uint32_t max_zeros, uint32_t *out) {
  uint32_t z = 0;
  for (;;) {
    if (r->byte_pos >= r->len)
      return 0;
    uint8_t b = r->buf[r->byte_pos];
    while (r->bit_pos < 8u) {
      if ((b >> (7u - r->bit_pos)) & 1u) {
        r->bit_pos++;
        if (r->bit_pos == 8u) {
          r->bit_pos = 0;
          r->byte_pos++;
        }
        *out = z;
        return 1;
      }
      if (++z > max_zeros)
        return 0;
      r->bit_pos++;
    }
    r->bit_pos = 0;
    r->byte_pos++;
  }
}

static int br_align_zero(BitReader *r) {
  if (r->bit_pos == 0)
    return 1;
  if (r->byte_pos >= r->len)
    return 0;
  unsigned rem = 8u - r->bit_pos;
  uint8_t mask = (uint8_t)((1u << rem) - 1u);
  if ((r->buf[r->byte_pos] & mask) != 0)
    return 0; /* non-zero padding bits */
  r->bit_pos = 0;
  r->byte_pos++;
  return 1;
}

typedef struct {
  ByteBuf buf;
  uint8_t cur;
  unsigned bit_pos; /* 0..7 */
} BitWriter;

static void bw_free(BitWriter *w) {
  bb_free(&w->buf);
  w->cur = 0;
  w->bit_pos = 0;
}

static int bw_write_bits(BitWriter *w, uint64_t val, unsigned n) {
  while (n > 0) {
    unsigned avail = 8u - w->bit_pos;
    unsigned take = (n < avail) ? n : avail;
    unsigned shift = n - take;
    uint8_t chunk = (uint8_t)((val >> shift) & ((1ULL << take) - 1ULL));
    w->cur = (uint8_t)(w->cur | (chunk << (avail - take)));
    w->bit_pos += take;
    if (w->bit_pos == 8u) {
      if (!bb_push_u8(&w->buf, w->cur))
        return 0;
      w->cur = 0;
      w->bit_pos = 0;
    }
    n -= take;
  }
  return 1;
}

static int bw_write_zeros(BitWriter *w, uint32_t count) {
  if (w->bit_pos > 0 && count > 0) {
    unsigned avail = 8u - w->bit_pos;
    if (count < avail) {
      w->bit_pos += count;
      return 1;
    }
    if (!bb_push_u8(&w->buf, w->cur))
      return 0;
    w->cur = 0;
    w->bit_pos = 0;
    count -= avail;
  }
  while (count >= 8u) {
    if (!bb_push_u8(&w->buf, 0))
      return 0;
    count -= 8u;
  }
  if (count > 0) {
    w->cur = 0;
    w->bit_pos = count;
  }
  return 1;
}

static int bw_write_unary(BitWriter *w, uint32_t zeros) {
  if (!bw_write_zeros(w, zeros))
    return 0;
  return bw_write_bits(w, 1u, 1u);
}

static int bw_align_zero(BitWriter *w) {
  if (w->bit_pos == 0)
    return 1;
  if (!bb_push_u8(&w->buf, w->cur))
    return 0;
  w->cur = 0;
  w->bit_pos = 0;
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Callback I/O wrappers (strict error propagation, -9 safe)                 */
/* ------------------------------------------------------------------------- */

static int cb_write_all(CLS_CALLBACK cb, void *inst, const void *buf,
                        size_t len, uint32_t *crc_opt) {
  const uint8_t *p = (const uint8_t *)buf;
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > (size_t)INT_MAX)
      chunk = (size_t)INT_MAX;
    int rc = cb(inst, CLS_FULL_WRITE, (void *)(p + off), (int)chunk);
    if (rc < 0)
      return rc;
    if (rc != (int)chunk)
      return CLS_ERROR_WRITE;
    if (crc_opt)
      *crc_opt = cls_crc32_update(*crc_opt, p + off, chunk);
    off += chunk;
  }
  return CLS_OK;
}

static int cb_read_exact(CLS_CALLBACK cb, void *inst, uint8_t *buf, size_t n) {
  size_t got = 0;
  while (got < n) {
    size_t want = n - got;
    if (want > (size_t)INT_MAX)
      want = (size_t)INT_MAX;
    int r = cb(inst, CLS_FULL_READ, buf + got, (int)want);
    if (r < 0)
      return r;
    if (r == 0)
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    got += (size_t)r;
  }
  return CLS_OK;
}

static int cb_read_some(CLS_CALLBACK cb, void *inst, uint8_t *buf, size_t cap,
                        size_t *out_n) {
  size_t want = cap > (size_t)INT_MAX ? (size_t)INT_MAX : cap;
  int r = cb(inst, CLS_PARTIAL_READ, buf, (int)want);
  if (r == CLS_ERROR_NOT_IMPLEMENTED)
    r = cb(inst, CLS_FULL_READ, buf, (int)want);
  if (r < 0)
    return r;
  *out_n = (size_t)r;
  return CLS_OK;
}

/* ------------------------------------------------------------------------- */
/* Option parsing                                                            */
/* ------------------------------------------------------------------------- */

typedef struct {
  uint32_t chunk_bytes;
} FlacOpts;

static int parse_size_u32(const char *s, uint32_t *out) {
  if (!s || !isdigit((unsigned char)s[0]))
    return 0;
  uint64_t val = 0;
  const char *p = s;
  while (isdigit((unsigned char)*p)) {
    val = val * 10u + (uint64_t)(*p - '0');
    if (val > 0xFFFFFFFFULL)
      return 0;
    p++;
  }
  uint64_t mult = 1u;
  if (*p == '\0') {
    mult = 1u;
  } else if (strcmp(p, "k") == 0 || strcmp(p, "K") == 0 ||
             strcmp(p, "kb") == 0 || strcmp(p, "KB") == 0) {
    mult = 1024u;
  } else if (strcmp(p, "m") == 0 || strcmp(p, "M") == 0 ||
             strcmp(p, "mb") == 0 || strcmp(p, "MB") == 0) {
    mult = 1024u * 1024u;
  } else {
    return 0;
  }
  if (val > 0xFFFFFFFFULL / mult)
    return 0;
  uint64_t total = val * mult;
  if (total < FLC_MIN_CHUNK || total > FLC_MAX_CHUNK)
    return 0;
  *out = (uint32_t)total;
  return 1;
}

static int parse_opts(const char *raw, FlacOpts *opts) {
  opts->chunk_bytes = FLC_DEF_CHUNK;
  if (!raw || !*raw)
    return 1;
  char buf[256];
  size_t len = strlen(raw);
  if (len >= sizeof(buf))
    return 0;
  memcpy(buf, raw, len + 1u);
  char *p = buf;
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
    if (strncmp(tok, "b=", 2) == 0) {
      if (!parse_size_u32(tok + 2, &opts->chunk_bytes))
        return 0;
    } else {
      return 0;
    }
  }
  return 1;
}

/* ------------------------------------------------------------------------- */
/* FLAC STREAMINFO & frame header parsing                                    */
/* ------------------------------------------------------------------------- */

typedef struct {
  int valid;
  uint16_t min_block;
  uint16_t max_block;
  uint32_t sample_rate;
  uint8_t channels;
  uint8_t bps;
} FlacStreamInfo;

static int parse_streaminfo(const uint8_t *p, size_t n, FlacStreamInfo *si) {
  memset(si, 0, sizeof(*si));
  if (n < 38u || memcmp(p, "fLaC", 4) != 0)
    return 0;
  /* First metadata block MUST be STREAMINFO (type 0) of length 34 */
  if ((p[4] & 0x7Fu) != 0u)
    return 0;
  uint32_t len = ((uint32_t)p[5] << 16) | ((uint32_t)p[6] << 8) | p[7];
  if (len != 34u || n < 42u)
    return 0;
  const uint8_t *s = p + 8;
  uint16_t minb = (uint16_t)(((uint16_t)s[0] << 8) | s[1]);
  uint16_t maxb = (uint16_t)(((uint16_t)s[2] << 8) | s[3]);
  if (minb < 16u || maxb < minb)
    return 0;
  uint32_t sr = ((uint32_t)s[10] << 12) | ((uint32_t)s[11] << 4) |
                ((uint32_t)s[12] >> 4);
  uint8_t ch = (uint8_t)(((s[12] >> 1) & 0x07u) + 1u);
  uint8_t bps = (uint8_t)((((s[12] & 0x01u) << 4) | (s[13] >> 4)) + 1u);
  if (sr == 0u || ch < 1u || ch > FLC_MAX_CH || bps < 4u || bps > 32u)
    return 0;
  si->valid = 1;
  si->min_block = minb;
  si->max_block = maxb;
  si->sample_rate = sr;
  si->channels = ch;
  si->bps = bps;
  return 1;
}

typedef struct {
  uint8_t hdr_len;
  uint32_t blocksize;
  uint32_t sample_rate;
  uint8_t ch_assign; /* 0..10 */
  uint8_t channels;
  uint8_t bps;
} FrameHdr;

static int parse_utf8_num(const uint8_t *p, size_t n, size_t *pos,
                          uint64_t *out) {
  if (*pos >= n)
    return 0;
  uint8_t c = p[(*pos)++];
  if (c < 0x80u) {
    *out = c;
    return 1;
  }
  unsigned extra = 0;
  uint64_t v = 0;
  if ((c & 0xE0u) == 0xC0u) { extra = 1; v = c & 0x1Fu; }
  else if ((c & 0xF0u) == 0xE0u) { extra = 2; v = c & 0x0Fu; }
  else if ((c & 0xF8u) == 0xF0u) { extra = 3; v = c & 0x07u; }
  else if ((c & 0xFCu) == 0xF8u) { extra = 4; v = c & 0x03u; }
  else if ((c & 0xFEu) == 0xFCu) { extra = 5; v = c & 0x01u; }
  else if (c == 0xFEu) { extra = 6; v = 0; }
  else return 0;
  if (extra > n - *pos)
    return 0;
  for (unsigned i = 0; i < extra; i++) {
    uint8_t x = p[(*pos)++];
    if ((x & 0xC0u) != 0x80u)
      return 0;
    v = (v << 6) | (uint64_t)(x & 0x3Fu);
  }
  *out = v;
  return 1;
}

static int parse_frame_header(const uint8_t *p, size_t n,
                              const FlacStreamInfo *si, FrameHdr *fh) {
  memset(fh, 0, sizeof(*fh));
  if (n < 6u || p[0] != 0xFFu || (p[1] & 0xFEu) != 0xF8u)
    return 0;
  uint8_t bs_code = (uint8_t)(p[2] >> 4);
  uint8_t sr_code = (uint8_t)(p[2] & 0x0Fu);
  uint8_t ch_code = (uint8_t)(p[3] >> 4);
  uint8_t bps_code = (uint8_t)((p[3] >> 1) & 0x07u);
  if ((p[3] & 0x01u) != 0u) /* reserved bit must be 0 */
    return 0;
  if (bs_code == 0u || sr_code == 15u || ch_code > 10u || bps_code == 3u ||
      bps_code == 7u)
    return 0;

  size_t pos = 4u;
  uint64_t num = 0;
  if (!parse_utf8_num(p, n, &pos, &num))
    return 0;
  (void)num;

  uint32_t bs = 0;
  switch (bs_code) {
  case 1: bs = 192u; break;
  case 2: bs = 576u; break;
  case 3: bs = 1152u; break;
  case 4: bs = 2304u; break;
  case 5: bs = 4608u; break;
  case 6:
    if (pos >= n) return 0;
    bs = (uint32_t)p[pos++] + 1u;
    break;
  case 7:
    if (pos + 2u > n) return 0;
    bs = (((uint32_t)p[pos] << 8) | p[pos + 1]) + 1u;
    pos += 2u;
    break;
  default:
    bs = 256u << (bs_code - 8u);
    break;
  }
  if (bs == 0u || bs > FLC_MAX_BLK)
    return 0;

  uint32_t sr = 0;
  switch (sr_code) {
  case 0: sr = si ? si->sample_rate : 0u; break;
  case 1: sr = 88200u; break;
  case 2: sr = 176400u; break;
  case 3: sr = 192000u; break;
  case 4: sr = 8000u; break;
  case 5: sr = 16000u; break;
  case 6: sr = 22050u; break;
  case 7: sr = 24000u; break;
  case 8: sr = 32000u; break;
  case 9: sr = 44100u; break;
  case 10: sr = 48000u; break;
  case 11: sr = 96000u; break;
  case 12:
    if (pos >= n) return 0;
    sr = (uint32_t)p[pos++] * 1000u;
    break;
  case 13:
    if (pos + 2u > n) return 0;
    sr = ((uint32_t)p[pos] << 8) | p[pos + 1];
    pos += 2u;
    break;
  case 14:
    if (pos + 2u > n) return 0;
    sr = (((uint32_t)p[pos] << 8) | p[pos + 1]) * 10u;
    pos += 2u;
    break;
  default: return 0;
  }
  if (sr == 0u)
    return 0;

  uint8_t bps = 0;
  switch (bps_code) {
  case 0: bps = si ? si->bps : 0u; break;
  case 1: bps = 8u; break;
  case 2: bps = 12u; break;
  case 4: bps = 16u; break;
  case 5: bps = 20u; break;
  case 6: bps = 24u; break;
  default: return 0;
  }
  if (bps < 4u || bps > 32u)
    return 0;

  uint8_t ch = (ch_code < 8u) ? (uint8_t)(ch_code + 1u) : 2u;
  if (pos >= n)
    return 0;
  uint8_t crc = flac_crc8(p, pos);
  if (p[pos++] != crc || pos > 16u)
    return 0;

  fh->hdr_len = (uint8_t)pos;
  fh->blocksize = bs;
  fh->sample_rate = sr;
  fh->ch_assign = ch_code;
  fh->channels = ch;
  fh->bps = bps;
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Prediction helpers                                                        */
/* ------------------------------------------------------------------------- */

static int64_t predict_fixed(const int64_t *s, uint32_t i, unsigned order) {
  switch (order) {
  case 0: return 0;
  case 1: return s[i - 1];
  case 2: return 2 * s[i - 1] - s[i - 2];
  case 3: return 3 * s[i - 1] - 3 * s[i - 2] + s[i - 3];
  case 4: return 4 * s[i - 1] - 6 * s[i - 2] + 4 * s[i - 3] - s[i - 4];
  default: return 0;
  }
}

static int64_t predict_lpc(const int64_t *s, uint32_t i, unsigned order,
                           const int32_t *coeffs, unsigned shift) {
  int64_t sum = 0;
  for (unsigned j = 0; j < order; j++)
    sum += (int64_t)coeffs[j] * s[i - 1u - j];
  return floor_rshift64(sum, shift);
}

/* ------------------------------------------------------------------------- */
/* Decode one FLAC frame -> interleaved PCM + compact recipe                 */
/* ------------------------------------------------------------------------- */

static int decode_frame_to_recipe(const uint8_t *buf, size_t avail,
                                  const FlacStreamInfo *si, FrameHdr *fh_out,
                                  size_t *consumed_out, int64_t *samples_buf,
                                  ByteBuf *recipe_out) {
  FrameHdr fh;
  if (!parse_frame_header(buf, avail, si, &fh))
    return 0;

  recipe_out->len = 0;
  if (!bb_push_u8(recipe_out, fh.hdr_len) ||
      !bb_push_bytes(recipe_out, buf, fh.hdr_len))
    return 0;

  BitReader br;
  br.buf = buf;
  br.len = avail;
  br.byte_pos = fh.hdr_len;
  br.bit_pos = 0;

  for (unsigned ch = 0; ch < fh.channels; ch++) {
    int64_t *ch_s = samples_buf + (size_t)ch * fh.blocksize;
    unsigned sf_bps = fh.bps;
    if ((fh.ch_assign == 8u && ch == 1u) ||
        (fh.ch_assign == 9u && ch == 0u) ||
        (fh.ch_assign == 10u && ch == 1u)) {
      sf_bps += 1u; /* side channel carries 1 extra bit */
    }
    if (sf_bps > 33u)
      return 0;

    uint64_t sf_byte = 0;
    if (!br_read_bits(&br, 8u, &sf_byte))
      return 0;
    if ((sf_byte & 0x80u) != 0u) /* leading zero pad bit */
      return 0;
    uint8_t sf_type = (uint8_t)((sf_byte >> 1) & 0x3Fu);
    int has_wasted = (int)(sf_byte & 0x01u);
    uint32_t wasted = 0;
    if (has_wasted) {
      uint32_t z = 0;
      if (!br_read_unary(&br, sf_bps, &z))
        return 0;
      wasted = z + 1u;
      if (wasted >= sf_bps)
        return 0;
      sf_bps -= wasted;
    }

    if (!bb_push_u8(recipe_out, (uint8_t)sf_byte))
      return 0;
    if (has_wasted && !bb_push_varint(recipe_out, wasted))
      return 0;

    if (sf_type == 0u) {
      /* CONSTANT */
      uint64_t u = 0;
      if (!br_read_bits(&br, sf_bps, &u))
        return 0;
      int64_t v = sign_ext64(u, sf_bps);
      for (uint32_t i = 0; i < fh.blocksize; i++)
        ch_s[i] = v;
    } else if (sf_type == 1u) {
      /* VERBATIM */
      for (uint32_t i = 0; i < fh.blocksize; i++) {
        uint64_t u = 0;
        if (!br_read_bits(&br, sf_bps, &u))
          return 0;
        ch_s[i] = sign_ext64(u, sf_bps);
      }
    } else if ((sf_type >= 8u && sf_type <= 12u) || sf_type >= 32u) {
      int is_lpc = (sf_type >= 32u);
      unsigned order = is_lpc ? (unsigned)(sf_type - 31u)
                              : (unsigned)(sf_type - 8u);
      if (order > fh.blocksize || order > 32u)
        return 0;
      for (unsigned i = 0; i < order; i++) {
        uint64_t u = 0;
        if (!br_read_bits(&br, sf_bps, &u))
          return 0;
        ch_s[i] = sign_ext64(u, sf_bps);
      }
      int32_t coeffs[32];
      unsigned shift = 0;
      if (is_lpc) {
        uint64_t qprec_raw = 0, qshift_raw = 0;
        if (!br_read_bits(&br, 4u, &qprec_raw) ||
            !br_read_bits(&br, 5u, &qshift_raw))
          return 0;
        if (qprec_raw == 15u)
          return 0;
        unsigned qlp_prec = (unsigned)qprec_raw + 1u;
        int qlp_shift = (int)sign_ext64(qshift_raw, 5u);
        if (qlp_shift < 0)
          return 0; /* non-standard negative shift -> literal fallback */
        shift = (unsigned)qlp_shift;
        if (!bb_push_u8(recipe_out, (uint8_t)qprec_raw) ||
            !bb_push_u8(recipe_out, (uint8_t)shift))
          return 0;
        for (unsigned j = 0; j < order; j++) {
          uint64_t c = 0;
          if (!br_read_bits(&br, qlp_prec, &c))
            return 0;
          coeffs[j] = (int32_t)sign_ext64(c, qlp_prec);
          if (!bb_push_varint(recipe_out, zigzag_enc(coeffs[j])))
            return 0;
        }
      }

      /* Residual coding header */
      uint64_t res_method = 0, porder = 0;
      if (!br_read_bits(&br, 2u, &res_method) ||
          !br_read_bits(&br, 4u, &porder))
        return 0;
      if (res_method > 1u || porder > FLC_MAX_PORDER)
        return 0;
      uint32_t npart = 1u << (unsigned)porder;
      if ((fh.blocksize % npart) != 0u)
        return 0;
      uint32_t part_sz = fh.blocksize >> (unsigned)porder;
      if (part_sz < order)
        return 0;

      unsigned pbits = (res_method == 0u) ? 4u : 5u;
      uint8_t esc_val = (res_method == 0u) ? 15u : 31u;
      if (!bb_push_u8(recipe_out,
                      (uint8_t)((res_method & 3u) | (porder << 2))))
        return 0;

      /* Store Rice params cleanly (packed 4-bit when possible) */
      size_t rp_flag_pos = recipe_out->len;
      if (!bb_push_u8(recipe_out, 0))
        return 0;

      uint8_t rparams[32768];
      uint8_t ebits_arr[32768];
      int can_pack4 = (res_method == 0u);
      uint32_t sample_idx = order;

      for (uint32_t p = 0; p < npart; p++) {
        uint64_t rp = 0;
        if (!br_read_bits(&br, pbits, &rp))
          return 0;
        uint32_t nsamples = (p == 0u) ? (part_sz - order) : part_sz;
        if (rp == esc_val) {
          uint64_t ebits = 0;
          if (!br_read_bits(&br, 5u, &ebits))
            return 0;
          can_pack4 = 0;
          rparams[p] = 0xFFu;
          ebits_arr[p] = (uint8_t)ebits;
          for (uint32_t k = 0; k < nsamples; k++, sample_idx++) {
            int64_t res = 0;
            if (ebits > 0) {
              uint64_t u = 0;
              if (!br_read_bits(&br, (unsigned)ebits, &u))
                return 0;
              res = sign_ext64(u, (unsigned)ebits);
            }
            int64_t pred = is_lpc
                               ? predict_lpc(ch_s, sample_idx, order, coeffs,
                                             shift)
                               : predict_fixed(ch_s, sample_idx, order);
            ch_s[sample_idx] = pred + res;
          }
        } else {
          rparams[p] = (uint8_t)rp;
          ebits_arr[p] = 0;
          for (uint32_t k = 0; k < nsamples; k++, sample_idx++) {
            uint32_t q = 0;
            uint64_t rem = 0;
            if (!br_read_unary(&br, FLC_MAX_RICE_Q, &q) ||
                !br_read_bits(&br, (unsigned)rp, &rem))
              return 0;
            uint64_t u = ((uint64_t)q << (unsigned)rp) | rem;
            int64_t res = zigzag_dec(u);
            int64_t pred = is_lpc
                               ? predict_lpc(ch_s, sample_idx, order, coeffs,
                                             shift)
                               : predict_fixed(ch_s, sample_idx, order);
            ch_s[sample_idx] = pred + res;
          }
        }
      }
      if (can_pack4) {
        recipe_out->data[rp_flag_pos] = 1u;
        for (uint32_t p = 0; p < npart; p += 2u) {
          uint8_t lo = rparams[p];
          uint8_t hi = (p + 1u < npart) ? rparams[p + 1u] : 0u;
          if (!bb_push_u8(recipe_out, (uint8_t)(lo | (hi << 4))))
            return 0;
        }
      } else {
        recipe_out->data[rp_flag_pos] = 0u;
        for (uint32_t p = 0; p < npart; p++) {
          if (!bb_push_u8(recipe_out, rparams[p]))
            return 0;
          if (rparams[p] == 0xFFu && !bb_push_u8(recipe_out, ebits_arr[p]))
            return 0;
        }
      }
    } else {
      return 0; /* reserved subframe type */
    }

    if (wasted > 0) {
      for (uint32_t i = 0; i < fh.blocksize; i++)
        ch_s[i] = (int64_t)((uint64_t)ch_s[i] << wasted);
    }
  }

  if (!br_align_zero(&br))
    return 0;
  if (br.byte_pos + 2u > avail)
    return 0;
  uint16_t got_crc =
      (uint16_t)(((uint16_t)buf[br.byte_pos] << 8) | buf[br.byte_pos + 1u]);
  if (flac_crc16(buf, br.byte_pos) != got_crc)
    return 0;
  size_t total = br.byte_pos + 2u;

  /* Undo stereo decorrelation to true PCM */
  if (fh.ch_assign == 8u) {
    int64_t *l = samples_buf;
    int64_t *s = samples_buf + fh.blocksize;
    for (uint32_t i = 0; i < fh.blocksize; i++)
      s[i] = l[i] - s[i];
  } else if (fh.ch_assign == 9u) {
    int64_t *s = samples_buf;
    int64_t *r = samples_buf + fh.blocksize;
    for (uint32_t i = 0; i < fh.blocksize; i++)
      s[i] = s[i] + r[i];
  } else if (fh.ch_assign == 10u) {
    int64_t *m = samples_buf;
    int64_t *s = samples_buf + fh.blocksize;
    for (uint32_t i = 0; i < fh.blocksize; i++) {
      int64_t mid2 = (int64_t)((uint64_t)m[i] << 1) | (s[i] & 1);
      int64_t side = s[i];
      m[i] = floor_rshift64(mid2 + side, 1u);
      s[i] = floor_rshift64(mid2 - side, 1u);
    }
  }

  *fh_out = fh;
  *consumed_out = total;
  return 1;
}

/* ------------------------------------------------------------------------- */
/* Re-encode one FLAC frame from PCM + recipe (exact RFC 9639 inverse)       */
/* ------------------------------------------------------------------------- */

static int reencode_frame_from_recipe(const uint8_t *recipe, size_t rlen,
                                      size_t *rpos, uint8_t expected_ch,
                                      uint8_t expected_bps,
                                      const int64_t *pcm_planar,
                                      uint32_t expected_bs,
                                      int64_t *work_planar,
                                      BitWriter *bw_out) {
  bw_free(bw_out);
  if (*rpos >= rlen)
    return 0;
  uint8_t hdr_len = recipe[(*rpos)++];
  if (hdr_len < 6u || hdr_len > 16u || hdr_len > rlen - *rpos)
    return 0;
  const uint8_t *hdr = recipe + *rpos;
  *rpos += hdr_len;

  FlacStreamInfo fake_si;
  memset(&fake_si, 0, sizeof(fake_si));
  fake_si.sample_rate = 44100u;
  fake_si.bps = expected_bps;
  fake_si.channels = expected_ch;
  FrameHdr fh;
  if (!parse_frame_header(hdr, hdr_len, &fake_si, &fh))
    return 0;
  if (fh.channels != expected_ch || fh.bps != expected_bps ||
      fh.blocksize != expected_bs)
    return 0;

  if (!bb_push_bytes(&bw_out->buf, hdr, hdr_len))
    return 0;

  /* Copy PCM and re-apply stereo decorrelation */
  memcpy(work_planar, pcm_planar,
         (size_t)fh.channels * (size_t)fh.blocksize * sizeof(int64_t));
  if (fh.ch_assign == 8u) {
    int64_t *l = work_planar;
    int64_t *r = work_planar + fh.blocksize;
    for (uint32_t i = 0; i < fh.blocksize; i++)
      r[i] = l[i] - r[i];
  } else if (fh.ch_assign == 9u) {
    int64_t *l = work_planar;
    int64_t *r = work_planar + fh.blocksize;
    for (uint32_t i = 0; i < fh.blocksize; i++)
      l[i] = l[i] - r[i];
  } else if (fh.ch_assign == 10u) {
    int64_t *l = work_planar;
    int64_t *r = work_planar + fh.blocksize;
    for (uint32_t i = 0; i < fh.blocksize; i++) {
      int64_t lv = l[i], rv = r[i];
      l[i] = floor_rshift64(lv + rv, 1u);
      r[i] = lv - rv;
    }
  }

  for (unsigned ch = 0; ch < fh.channels; ch++) {
    int64_t *ch_s = work_planar + (size_t)ch * fh.blocksize;
    unsigned sf_bps = fh.bps;
    if ((fh.ch_assign == 8u && ch == 1u) ||
        (fh.ch_assign == 9u && ch == 0u) ||
        (fh.ch_assign == 10u && ch == 1u)) {
      sf_bps += 1u;
    }
    if (*rpos >= rlen)
      return 0;
    uint8_t sf_byte = recipe[(*rpos)++];
    if ((sf_byte & 0x80u) != 0u)
      return 0;
    uint8_t sf_type = (uint8_t)((sf_byte >> 1) & 0x3Fu);
    int has_wasted = (int)(sf_byte & 0x01u);
    uint32_t wasted = 0;
    if (has_wasted) {
      uint64_t w64 = 0;
      if (!rd_varint(recipe, rlen, rpos, &w64) || w64 == 0u || w64 >= sf_bps)
        return 0;
      wasted = (uint32_t)w64;
      uint64_t wmask = (1ULL << wasted) - 1ULL;
      for (uint32_t i = 0; i < fh.blocksize; i++) {
        if (((uint64_t)ch_s[i] & wmask) != 0u)
          return 0;
        ch_s[i] = floor_rshift64(ch_s[i], wasted);
      }
      sf_bps -= wasted;
    }

    if (!bw_write_bits(bw_out, sf_byte, 8u))
      return 0;
    if (has_wasted && !bw_write_unary(bw_out, wasted - 1u))
      return 0;

    uint64_t mask_bps = (sf_bps >= 64u) ? ~0ULL : ((1ULL << sf_bps) - 1ULL);

    if (sf_type == 0u) {
      for (uint32_t i = 1; i < fh.blocksize; i++) {
        if (ch_s[i] != ch_s[0])
          return 0;
      }
      if (!bw_write_bits(bw_out, (uint64_t)ch_s[0] & mask_bps, sf_bps))
        return 0;
    } else if (sf_type == 1u) {
      for (uint32_t i = 0; i < fh.blocksize; i++) {
        if (!bw_write_bits(bw_out, (uint64_t)ch_s[i] & mask_bps, sf_bps))
          return 0;
      }
    } else if ((sf_type >= 8u && sf_type <= 12u) || sf_type >= 32u) {
      int is_lpc = (sf_type >= 32u);
      unsigned order = is_lpc ? (unsigned)(sf_type - 31u)
                              : (unsigned)(sf_type - 8u);
      if (order > fh.blocksize || order > 32u)
        return 0;
      for (unsigned i = 0; i < order; i++) {
        if (!bw_write_bits(bw_out, (uint64_t)ch_s[i] & mask_bps, sf_bps))
          return 0;
      }
      int32_t coeffs[32];
      unsigned shift = 0;
      if (is_lpc) {
        if (*rpos + 2u > rlen)
          return 0;
        uint8_t qprec_raw = recipe[(*rpos)++];
        shift = recipe[(*rpos)++];
        if (qprec_raw >= 15u || shift > 15u)
          return 0;
        unsigned qlp_prec = (unsigned)qprec_raw + 1u;
        uint64_t cmask = (1ULL << qlp_prec) - 1ULL;
        if (!bw_write_bits(bw_out, qprec_raw, 4u) ||
            !bw_write_bits(bw_out, shift, 5u))
          return 0;
        for (unsigned j = 0; j < order; j++) {
          uint64_t zu = 0;
          if (!rd_varint(recipe, rlen, rpos, &zu))
            return 0;
          int64_t cv = zigzag_dec(zu);
          coeffs[j] = (int32_t)cv;
          if (!bw_write_bits(bw_out, (uint64_t)cv & cmask, qlp_prec))
            return 0;
        }
      }

      if (*rpos + 2u > rlen)
        return 0;
      uint8_t rm_po = recipe[(*rpos)++];
      uint8_t pack4 = recipe[(*rpos)++];
      unsigned res_method = rm_po & 3u;
      unsigned porder = (rm_po >> 2) & 0x3Fu;
      if (res_method > 1u || porder > FLC_MAX_PORDER || pack4 > 1u)
        return 0;
      uint32_t npart = 1u << porder;
      if ((fh.blocksize % npart) != 0u)
        return 0;
      uint32_t part_sz = fh.blocksize >> porder;
      if (part_sz < order)
        return 0;

      unsigned pbits = (res_method == 0u) ? 4u : 5u;
      uint8_t esc_val = (res_method == 0u) ? 15u : 31u;
      if (!bw_write_bits(bw_out, res_method, 2u) ||
          !bw_write_bits(bw_out, porder, 4u))
        return 0;

      uint8_t rparams[32768];
      uint8_t ebits_arr[32768];
      if (pack4) {
        size_t nb = (npart + 1u) / 2u;
        if (nb > rlen - *rpos)
          return 0;
        for (uint32_t p = 0; p < npart; p += 2u) {
          uint8_t pair = recipe[(*rpos)++];
          rparams[p] = pair & 0x0Fu;
          ebits_arr[p] = 0;
          if (p + 1u < npart) {
            rparams[p + 1u] = (pair >> 4) & 0x0Fu;
            ebits_arr[p + 1u] = 0;
          }
        }
      } else {
        for (uint32_t p = 0; p < npart; p++) {
          if (*rpos >= rlen)
            return 0;
          rparams[p] = recipe[(*rpos)++];
          ebits_arr[p] = 0;
          if (rparams[p] == 0xFFu) {
            if (*rpos >= rlen)
              return 0;
            ebits_arr[p] = recipe[(*rpos)++];
            if (ebits_arr[p] > 31u)
              return 0;
          } else if (rparams[p] >= esc_val) {
            return 0;
          }
        }
      }

      uint32_t sample_idx = order;
      for (uint32_t p = 0; p < npart; p++) {
        uint32_t nsamples = (p == 0u) ? (part_sz - order) : part_sz;
        if (rparams[p] == 0xFFu) {
          unsigned ebits = ebits_arr[p];
          uint64_t emask = (ebits == 0u) ? 0ULL : ((1ULL << ebits) - 1ULL);
          if (!bw_write_bits(bw_out, esc_val, pbits) ||
              !bw_write_bits(bw_out, ebits, 5u))
            return 0;
          for (uint32_t k = 0; k < nsamples; k++, sample_idx++) {
            int64_t pred = is_lpc
                               ? predict_lpc(ch_s, sample_idx, order, coeffs,
                                             shift)
                               : predict_fixed(ch_s, sample_idx, order);
            int64_t res = ch_s[sample_idx] - pred;
            if (ebits > 0u && !bw_write_bits(bw_out, (uint64_t)res & emask, ebits))
              return 0;
          }
        } else {
          unsigned rp = rparams[p];
          uint64_t rmask = (rp == 0u) ? 0ULL : ((1ULL << rp) - 1ULL);
          if (!bw_write_bits(bw_out, rp, pbits))
            return 0;
          for (uint32_t k = 0; k < nsamples; k++, sample_idx++) {
            int64_t pred = is_lpc
                               ? predict_lpc(ch_s, sample_idx, order, coeffs,
                                             shift)
                               : predict_fixed(ch_s, sample_idx, order);
            int64_t res = ch_s[sample_idx] - pred;
            uint64_t u = zigzag_enc(res);
            uint64_t q = u >> rp;
            if (q > FLC_MAX_RICE_Q)
              return 0;
            if (!bw_write_unary(bw_out, (uint32_t)q))
              return 0;
            if (rp > 0u && !bw_write_bits(bw_out, u & rmask, rp))
              return 0;
          }
        }
      }
    } else {
      return 0;
    }
  }

  if (!bw_align_zero(bw_out))
    return 0;
  uint16_t crc = flac_crc16(bw_out->buf.data, bw_out->buf.len);
  uint8_t cb[2] = {(uint8_t)(crc >> 8), (uint8_t)(crc & 0xFFu)};
  return bb_push_bytes(&bw_out->buf, cb, 2u);
}

/* ------------------------------------------------------------------------- */
/* RIFF WAV packing / unpacking                                              */
/* ------------------------------------------------------------------------- */

static void write_wav_header(uint8_t hdr[44], uint8_t channels,
                             uint8_t container_bps, uint32_t sample_rate,
                             uint32_t pcm_bytes) {
  uint16_t block_align = (uint16_t)(channels * (container_bps / 8u));
  uint32_t byte_rate = sample_rate * block_align;
  memcpy(hdr, "RIFF", 4);
  st32_le(hdr + 4, 36u + pcm_bytes);
  memcpy(hdr + 8, "WAVEfmt ", 8);
  st32_le(hdr + 16, 16u);
  st16_le(hdr + 20, 1u); /* WAVE_FORMAT_PCM */
  st16_le(hdr + 22, channels);
  st32_le(hdr + 24, sample_rate);
  st32_le(hdr + 28, byte_rate);
  st16_le(hdr + 32, block_align);
  st16_le(hdr + 34, container_bps);
  memcpy(hdr + 36, "data", 4);
  st32_le(hdr + 40, pcm_bytes);
}

static int append_pcm_interleaved(ByteBuf *wav_buf, const int64_t *planar,
                                  uint32_t bs, uint8_t ch, uint8_t cbps) {
  size_t bpers = cbps / 8u;
  size_t add = (size_t)bs * ch * bpers;
  if (wav_buf->len > SIZE_MAX - add || !bb_reserve(wav_buf, wav_buf->len + add))
    return 0;
  uint8_t *dst = wav_buf->data + wav_buf->len;
  for (uint32_t i = 0; i < bs; i++) {
    for (unsigned c = 0; c < ch; c++) {
      int64_t v = planar[(size_t)c * bs + i];
      if (bpers == 1u) {
        *dst++ = (uint8_t)((uint8_t)v ^ 0x80u); /* signed int8 -> WAV uint8 */
      } else if (bpers == 2u) {
        uint16_t u = (uint16_t)v;
        *dst++ = (uint8_t)(u & 0xFFu);
        *dst++ = (uint8_t)((u >> 8) & 0xFFu);
      } else if (bpers == 3u) {
        uint32_t u = (uint32_t)v;
        *dst++ = (uint8_t)(u & 0xFFu);
        *dst++ = (uint8_t)((u >> 8) & 0xFFu);
        *dst++ = (uint8_t)((u >> 16) & 0xFFu);
      } else {
        uint32_t u = (uint32_t)v;
        st32_le(dst, u);
        dst += 4u;
      }
    }
  }
  wav_buf->len += add;
  return 1;
}

static void unpack_pcm_planar(const uint8_t *pcm, uint32_t bs, uint8_t ch,
                              uint8_t cbps, int64_t *planar) {
  size_t bpers = cbps / 8u;
  const uint8_t *src = pcm;
  for (uint32_t i = 0; i < bs; i++) {
    for (unsigned c = 0; c < ch; c++) {
      int64_t v = 0;
      if (bpers == 1u) {
        v = (int64_t)(int8_t)(*src++ ^ 0x80u);
      } else if (bpers == 2u) {
        uint16_t u = ld16_le(src);
        src += 2u;
        v = (int64_t)(int16_t)u;
      } else if (bpers == 3u) {
        uint32_t u = (uint32_t)src[0] | ((uint32_t)src[1] << 8) |
                     ((uint32_t)src[2] << 16);
        src += 3u;
        v = sign_ext64(u, 24u);
      } else {
        v = (int64_t)(int32_t)ld32_le(src);
        src += 4u;
      }
      planar[(size_t)c * bs + i] = v;
    }
  }
}

/* ------------------------------------------------------------------------- */
/* FLC1 record emission helpers                                              */
/* ------------------------------------------------------------------------- */

static int emit_lit(CLS_CALLBACK cb, void *inst, const uint8_t *data,
                    size_t len) {
  if (len == 0)
    return CLS_OK;
  size_t off = 0;
  while (off < len) {
    size_t chunk = len - off;
    if (chunk > FLC_MAX_LIT)
      chunk = FLC_MAX_LIT;
    uint8_t hdr[5];
    hdr[0] = FLC_TAG_LIT;
    st32_le(hdr + 1, (uint32_t)chunk);
    int rc = cb_write_all(cb, inst, hdr, 5u, NULL);
    if (rc != CLS_OK)
      return rc;
    rc = cb_write_all(cb, inst, data + off, chunk, NULL);
    if (rc != CLS_OK)
      return rc;
    off += chunk;
  }
  return CLS_OK;
}

typedef struct {
  uint32_t frame_count;
  uint8_t channels;
  uint8_t bps;
  uint8_t cbps;
  uint32_t sample_rate;
  ByteBuf wav;
  ByteBuf recipe;
} FrameGroup;

static void fg_reset(FrameGroup *g) {
  g->frame_count = 0;
  g->channels = 0;
  g->bps = 0;
  g->cbps = 0;
  g->sample_rate = 0;
  g->wav.len = 0;
  g->recipe.len = 0;
}

static void fg_free(FrameGroup *g) {
  bb_free(&g->wav);
  bb_free(&g->recipe);
}

static int fg_flush(CLS_CALLBACK cb, void *inst, FrameGroup *g) {
  if (g->frame_count == 0)
    return CLS_OK;
  if (g->wav.len < 44u)
    return CLS_ERROR_GENERAL;
  uint32_t pcm_bytes = (uint32_t)(g->wav.len - 44u);
  write_wav_header(g->wav.data, g->channels, g->cbps, g->sample_rate, pcm_bytes);

  uint8_t hdr[21];
  hdr[0] = FLC_TAG_GROUP;
  st32_le(hdr + 1, g->frame_count);
  hdr[5] = g->channels;
  hdr[6] = g->cbps;
  hdr[7] = g->bps;
  hdr[8] = 0;
  st32_le(hdr + 9, g->sample_rate);
  st32_le(hdr + 13, (uint32_t)g->wav.len);
  st32_le(hdr + 17, (uint32_t)g->recipe.len);

  int rc = cb_write_all(cb, inst, hdr, sizeof(hdr), NULL);
  if (rc != CLS_OK)
    return rc;
  rc = cb_write_all(cb, inst, g->wav.data, g->wav.len, NULL);
  if (rc != CLS_OK)
    return rc;
  rc = cb_write_all(cb, inst, g->recipe.data, g->recipe.len, NULL);
  fg_reset(g);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* CLS_COMPRESS                                                              */
/* ------------------------------------------------------------------------- */

static int cls_flac_compress(CLS_CALLBACK cb, void *inst,
                             const FlacOpts *opts) {
  uint8_t fhdr[12];
  memcpy(fhdr, FLC_MAGIC, 4);
  fhdr[4] = FLC_FMT_VER;
  fhdr[5] = 0;
  st16_le(fhdr + 6, 0);
  st32_le(fhdr + 8, cls_crc32_compute(fhdr, 8u));
  int rc = cb_write_all(cb, inst, fhdr, sizeof(fhdr), NULL);
  if (rc != CLS_OK)
    return rc;

  uint8_t *win = (uint8_t *)malloc(FLC_IN_WIN_SZ);
  uint8_t *lit_buf = (uint8_t *)malloc(FLC_LIT_BUF_SZ);
  int64_t *samples = (int64_t *)malloc((size_t)FLC_MAX_CH * FLC_MAX_BLK * sizeof(int64_t));
  int64_t *work = (int64_t *)malloc((size_t)FLC_MAX_CH * FLC_MAX_BLK * sizeof(int64_t));
  if (!win || !lit_buf || !samples || !work) {
    free(win);
    free(lit_buf);
    free(samples);
    free(work);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  size_t win_cap = FLC_IN_WIN_SZ;
  size_t pos = 0, avail = 0, lit_len = 0;
  int eof = 0;
  uint64_t orig_len = 0;
  uint32_t orig_crc = 0;

  int in_flac = 0;
  FlacStreamInfo si;
  memset(&si, 0, sizeof(si));

  FrameGroup grp;
  memset(&grp, 0, sizeof(grp));
  ByteBuf frame_recipe = {NULL, 0, 0};
  BitWriter check_bw = {{NULL, 0, 0}, 0, 0};

  for (;;) {
    /* Refill window when low */
    if (!eof && (avail - pos) < (in_flac ? (FLC_MAX_FRAME < win_cap / 2u ? FLC_MAX_FRAME : win_cap / 2u) : 64u)) {
      if (pos > 0) {
        size_t rem = avail - pos;
        if (rem > 0)
          memmove(win, win + pos, rem);
        avail = rem;
        pos = 0;
      }
      while (avail < win_cap && !eof) {
        size_t got = 0;
        rc = cb_read_some(cb, inst, win + avail, win_cap - avail, &got);
        if (rc != CLS_OK)
          goto cleanup;
        if (got == 0)
          eof = 1;
        else {
          orig_crc = cls_crc32_update(orig_crc, win + avail, got);
          orig_len += got;
          avail += got;
        }
      }
    }
    if (pos >= avail && eof)
      break;

    size_t rem = avail - pos;

    if (!in_flac) {
      const uint8_t *hit = (const uint8_t *)memchr(win + pos, 'f', rem);
      if (!hit) {
        if (lit_len + rem > FLC_LIT_BUF_SZ) {
          rc = emit_lit(cb, inst, lit_buf, lit_len);
          lit_len = 0;
          if (rc != CLS_OK)
            goto cleanup;
        }
        if (rem > FLC_LIT_BUF_SZ) {
          rc = emit_lit(cb, inst, win + pos, rem);
          if (rc != CLS_OK)
            goto cleanup;
        } else {
          memcpy(lit_buf + lit_len, win + pos, rem);
          lit_len += rem;
        }
        pos = avail;
        continue;
      }
      size_t skip = (size_t)(hit - (win + pos));
      if (skip > 0) {
        if (lit_len + skip > FLC_LIT_BUF_SZ) {
          rc = emit_lit(cb, inst, lit_buf, lit_len);
          lit_len = 0;
          if (rc != CLS_OK)
            goto cleanup;
        }
        if (skip > FLC_LIT_BUF_SZ) {
          rc = emit_lit(cb, inst, win + pos, skip);
          if (rc != CLS_OK)
            goto cleanup;
        } else {
          memcpy(lit_buf + lit_len, win + pos, skip);
          lit_len += skip;
        }
        pos += skip;
        rem = avail - pos;
      }

      /* Need >= 42 bytes to verify fLaC + STREAMINFO */
      if (rem < 42u && !eof) {
        if (pos > 0) {
          memmove(win, win + pos, rem);
          avail = rem;
          pos = 0;
        }
        size_t got = 0;
        rc = cb_read_some(cb, inst, win + avail, win_cap - avail, &got);
        if (rc != CLS_OK)
          goto cleanup;
        if (got == 0)
          eof = 1;
        else {
          orig_crc = cls_crc32_update(orig_crc, win + avail, got);
          orig_len += got;
          avail += got;
        }
        continue;
      }

      if (parse_streaminfo(win + pos, rem, &si)) {
        /* Copy fLaC + all metadata blocks verbatim */
        size_t mpos = 4u;
        int ok_meta = 1;
        for (;;) {
          if (mpos + 4u > rem) {
            if (!eof && win_cap < FLC_MAX_FRAME) {
              if (pos > 0) {
                memmove(win, win + pos, rem);
                avail = rem;
                pos = 0;
              }
              size_t nc = win_cap * 2u;
              if (nc > FLC_MAX_FRAME) nc = FLC_MAX_FRAME;
              uint8_t *nw = (uint8_t *)realloc(win, nc);
              if (!nw) { rc = CLS_ERROR_NOT_ENOUGH_MEMORY; goto cleanup; }
              win = nw; win_cap = nc;
              size_t got = 0;
              rc = cb_read_some(cb, inst, win + avail, win_cap - avail, &got);
              if (rc != CLS_OK) goto cleanup;
              if (got == 0) eof = 1;
              else {
                orig_crc = cls_crc32_update(orig_crc, win + avail, got);
                orig_len += got;
                avail += got;
              }
              rem = avail - pos;
              if (mpos + 4u > rem) { ok_meta = 0; break; }
            } else {
              ok_meta = 0;
              break;
            }
          }
          int is_last = (win[pos + mpos] & 0x80u) != 0;
          uint32_t blen = ((uint32_t)win[pos + mpos + 1] << 16) |
                          ((uint32_t)win[pos + mpos + 2] << 8) |
                          (uint32_t)win[pos + mpos + 3];
          mpos += 4u + blen;
          if (is_last)
            break;
          if (mpos > FLC_MAX_LIT) { ok_meta = 0; break; }
        }

        if (ok_meta) {
          /* Flush metadata bytes verbatim, then enter frame mode */
          if (lit_len > 0) {
            rc = emit_lit(cb, inst, lit_buf, lit_len);
            lit_len = 0;
            if (rc != CLS_OK) goto cleanup;
          }
          size_t emit_now = (mpos <= rem) ? mpos : rem;
          rc = emit_lit(cb, inst, win + pos, emit_now);
          if (rc != CLS_OK) goto cleanup;
          pos += emit_now;
          if (mpos > emit_now) {
            /* Large metadata (e.g. cover art) still coming: stream it verbatim, then enter frame mode */
            size_t left = mpos - emit_now;
            while (left > 0) {
              size_t want = (left < win_cap) ? left : win_cap;
              size_t got = 0;
              rc = cb_read_some(cb, inst, win, want, &got);
              if (rc != CLS_OK) goto cleanup;
              if (got == 0) { eof = 1; left = 0; break; }
              orig_crc = cls_crc32_update(orig_crc, win, got);
              orig_len += got;
              rc = emit_lit(cb, inst, win, got);
              if (rc != CLS_OK) goto cleanup;
              left -= got;
            }
            pos = 0;
            avail = 0;
          }
          in_flac = 1;
          continue;
        }
      }

      /* Not a valid fLaC stream header: emit 1 byte as literal */
      lit_buf[lit_len++] = win[pos++];
      if (lit_len == FLC_LIT_BUF_SZ) {
        rc = emit_lit(cb, inst, lit_buf, lit_len);
        lit_len = 0;
        if (rc != CLS_OK) goto cleanup;
      }
      continue;
    }

    /* Frame mode: try decoding a bit-exact RFC 9639 frame */
    FrameHdr fh;
    size_t consumed = 0;
    int decoded = 0;
    if (rem >= 8u && win[pos] == 0xFFu && (win[pos + 1] & 0xFEu) == 0xF8u) {
      decoded = decode_frame_to_recipe(win + pos, rem, &si, &fh, &consumed,
                                       samples, &frame_recipe);
      if (!decoded && !eof && rem < FLC_MAX_FRAME) {
        /* Grow window if a valid frame may be larger than current avail */
        size_t need_cap = win_cap * 2u;
        if (need_cap > FLC_MAX_FRAME) need_cap = FLC_MAX_FRAME;
        if (pos > 0) {
          memmove(win, win + pos, rem);
          avail = rem;
          pos = 0;
        }
        if (need_cap > win_cap) {
          uint8_t *nw = (uint8_t *)realloc(win, need_cap);
          if (!nw) { rc = CLS_ERROR_NOT_ENOUGH_MEMORY; goto cleanup; }
          win = nw;
          win_cap = need_cap;
        }
        if (avail < win_cap) {
          size_t got = 0;
          rc = cb_read_some(cb, inst, win + avail, win_cap - avail, &got);
          if (rc != CLS_OK) goto cleanup;
          if (got == 0) eof = 1;
          else {
            orig_crc = cls_crc32_update(orig_crc, win + avail, got);
            orig_len += got;
            avail += got;
          }
          continue;
        }
      }
    }

    /* Self-verify 100% byte-exact round-trip before folding frame */
    if (decoded) {
      size_t rpos = 0;
      int exact = reencode_frame_from_recipe(
          frame_recipe.data, frame_recipe.len, &rpos, fh.channels, fh.bps,
          samples, fh.blocksize, work, &check_bw);
      if (!exact || rpos != frame_recipe.len ||
          check_bw.buf.len != consumed ||
          memcmp(check_bw.buf.data, win + pos, consumed) != 0) {
        decoded = 0;
      }
    }

    if (decoded) {
      uint8_t cbps = (uint8_t)container_bps_for(fh.bps);
      size_t frame_pcm_bytes = (size_t)fh.blocksize * fh.channels * (cbps / 8u);
      if (lit_len > 0) {
        rc = emit_lit(cb, inst, lit_buf, lit_len);
        lit_len = 0;
        if (rc != CLS_OK) goto cleanup;
      }
      if (grp.frame_count > 0 &&
          (grp.channels != fh.channels || grp.bps != fh.bps ||
           grp.sample_rate != fh.sample_rate ||
           grp.wav.len + frame_pcm_bytes > opts->chunk_bytes + 44u ||
           grp.recipe.len + frame_recipe.len + 16u > FLC_MAX_RECIPE ||
           grp.frame_count >= FLC_MAX_FRAMES)) {
        rc = fg_flush(cb, inst, &grp);
        if (rc != CLS_OK) goto cleanup;
      }
      if (grp.frame_count == 0) {
        grp.channels = fh.channels;
        grp.bps = fh.bps;
        grp.cbps = cbps;
        grp.sample_rate = fh.sample_rate;
        uint8_t dummy[44];
        memset(dummy, 0, sizeof(dummy));
        if (!bb_push_bytes(&grp.wav, dummy, 44u)) {
          rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
          goto cleanup;
        }
      }
      if (!append_pcm_interleaved(&grp.wav, samples, fh.blocksize, fh.channels,
                                  cbps) ||
          !bb_push_varint(&grp.recipe, fh.blocksize) ||
          !bb_push_bytes(&grp.recipe, frame_recipe.data, frame_recipe.len)) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }
      grp.frame_count++;
      pos += consumed;
      continue;
    }

    /* Frame failed or non-frame byte: flush pending group and fall back to literal */
    rc = fg_flush(cb, inst, &grp);
    if (rc != CLS_OK) goto cleanup;
    in_flac = 0;
    lit_buf[lit_len++] = win[pos++];
    if (lit_len == FLC_LIT_BUF_SZ) {
      rc = emit_lit(cb, inst, lit_buf, lit_len);
      lit_len = 0;
      if (rc != CLS_OK) goto cleanup;
    }
  }

  rc = fg_flush(cb, inst, &grp);
  if (rc != CLS_OK) goto cleanup;
  rc = emit_lit(cb, inst, lit_buf, lit_len);
  if (rc != CLS_OK) goto cleanup;

  uint8_t trl[17];
  trl[0] = FLC_TAG_END;
  st64_le(trl + 1, orig_len);
  st32_le(trl + 9, orig_crc);
  st32_le(trl + 13, cls_crc32_compute(trl, 13u));
  rc = cb_write_all(cb, inst, trl, sizeof(trl), NULL);

cleanup:
  bw_free(&check_bw);
  bb_free(&frame_recipe);
  fg_free(&grp);
  free(work);
  free(samples);
  free(lit_buf);
  free(win);
  return rc;
}

/* ------------------------------------------------------------------------- */
/* CLS_DECOMPRESS                                                            */
/* ------------------------------------------------------------------------- */

static int cls_flac_decompress(CLS_CALLBACK cb, void *inst) {
  uint8_t fhdr[12];
  int rc = cb_read_exact(cb, inst, fhdr, sizeof(fhdr));
  if (rc != CLS_OK)
    return rc;
  if (memcmp(fhdr, FLC_MAGIC, 4) != 0 || fhdr[4] != FLC_FMT_VER ||
      fhdr[5] != 0 || ld16_le(fhdr + 6) != 0 ||
      ld32_le(fhdr + 8) != cls_crc32_compute(fhdr, 8u)) {
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }

  int64_t *samples = (int64_t *)malloc((size_t)FLC_MAX_CH * FLC_MAX_BLK * sizeof(int64_t));
  int64_t *work = (int64_t *)malloc((size_t)FLC_MAX_CH * FLC_MAX_BLK * sizeof(int64_t));
  uint8_t *io_buf = (uint8_t *)malloc(FLC_LIT_BUF_SZ);
  if (!samples || !work || !io_buf) {
    free(samples);
    free(work);
    free(io_buf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  ByteBuf wav = {NULL, 0, 0};
  ByteBuf recipe = {NULL, 0, 0};
  BitWriter bw = {{NULL, 0, 0}, 0, 0};
  uint64_t out_len = 0;
  uint32_t out_crc = 0;
  int saw_end = 0;

  for (;;) {
    uint8_t tag = 0;
    rc = cb_read_exact(cb, inst, &tag, 1u);
    if (rc != CLS_OK)
      goto cleanup;

    if (tag == FLC_TAG_END) {
      uint8_t trl[17];
      trl[0] = tag;
      rc = cb_read_exact(cb, inst, trl + 1, 16u);
      if (rc != CLS_OK)
        goto cleanup;
      if (ld32_le(trl + 13) != cls_crc32_compute(trl, 13u)) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      uint64_t exp_len = ld64_le(trl + 1);
      uint32_t exp_crc = ld32_le(trl + 9);
      if (exp_len != out_len || exp_crc != out_crc) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      /* Reject any trailing garbage byte after TAG_END */
      uint8_t extra = 0;
      size_t got = 0;
      rc = cb_read_some(cb, inst, &extra, 1u, &got);
      if (rc != CLS_OK)
        goto cleanup;
      if (got != 0) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      saw_end = 1;
      break;
    }

    if (tag == FLC_TAG_LIT) {
      uint8_t lb[4];
      rc = cb_read_exact(cb, inst, lb, 4u);
      if (rc != CLS_OK)
        goto cleanup;
      uint32_t len = ld32_le(lb);
      if (len == 0u || len > FLC_MAX_LIT) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      uint32_t rem = len;
      while (rem > 0u) {
        size_t take = rem > FLC_LIT_BUF_SZ ? FLC_LIT_BUF_SZ : (size_t)rem;
        rc = cb_read_exact(cb, inst, io_buf, take);
        if (rc != CLS_OK)
          goto cleanup;
        rc = cb_write_all(cb, inst, io_buf, take, &out_crc);
        if (rc != CLS_OK)
          goto cleanup;
        out_len += take;
        rem -= (uint32_t)take;
      }
      continue;
    }

    if (tag == FLC_TAG_GROUP) {
      uint8_t gh[20];
      rc = cb_read_exact(cb, inst, gh, 20u);
      if (rc != CLS_OK)
        goto cleanup;
      uint32_t fcnt = ld32_le(gh);
      uint8_t ch = gh[4];
      uint8_t cbps = gh[5];
      uint8_t bps = gh[6];
      uint8_t rsv = gh[7];
      uint32_t sr = ld32_le(gh + 8);
      uint32_t wav_len = ld32_le(gh + 12);
      uint32_t rcp_len = ld32_le(gh + 16);
      if (fcnt == 0u || fcnt > FLC_MAX_FRAMES || ch < 1u || ch > FLC_MAX_CH ||
          (cbps != 8u && cbps != 16u && cbps != 24u && cbps != 32u) ||
          bps < 4u || bps > cbps || rsv != 0u || sr == 0u ||
          wav_len < 44u || wav_len > FLC_MAX_CHUNK + 44u ||
          rcp_len == 0u || rcp_len > FLC_MAX_RECIPE) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      if (!bb_reserve(&wav, wav_len) || !bb_reserve(&recipe, rcp_len)) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto cleanup;
      }
      rc = cb_read_exact(cb, inst, wav.data, wav_len);
      if (rc != CLS_OK)
        goto cleanup;
      wav.len = wav_len;
      rc = cb_read_exact(cb, inst, recipe.data, rcp_len);
      if (rc != CLS_OK)
        goto cleanup;
      recipe.len = rcp_len;

      /* Validate minimal RIFF WAVE header */
      if (memcmp(wav.data, "RIFF", 4) != 0 ||
          memcmp(wav.data + 8, "WAVEfmt ", 8) != 0 ||
          memcmp(wav.data + 36, "data", 4) != 0 ||
          ld32_le(wav.data + 40) != wav_len - 44u) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      size_t pcm_off = 44u;
      size_t rpos = 0;
      size_t bpers = (size_t)ch * (cbps / 8u);
      for (uint32_t fi = 0; fi < fcnt; fi++) {
        uint64_t bs64 = 0;
        if (!rd_varint(recipe.data, recipe.len, &rpos, &bs64) ||
            bs64 == 0u || bs64 > FLC_MAX_BLK) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto cleanup;
        }
        uint32_t bs = (uint32_t)bs64;
        size_t need_pcm = (size_t)bs * bpers;
        if (need_pcm > wav.len - pcm_off) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto cleanup;
        }
        unpack_pcm_planar(wav.data + pcm_off, bs, ch, cbps, samples);
        pcm_off += need_pcm;

        if (!reencode_frame_from_recipe(recipe.data, recipe.len, &rpos, ch, bps,
                                        samples, bs, work, &bw)) {
          rc = CLS_ERROR_BAD_COMPRESSED_DATA;
          goto cleanup;
        }
        rc = cb_write_all(cb, inst, bw.buf.data, bw.buf.len, &out_crc);
        if (rc != CLS_OK)
          goto cleanup;
        out_len += bw.buf.len;
      }
      if (pcm_off != wav.len || rpos != recipe.len) {
        rc = CLS_ERROR_BAD_COMPRESSED_DATA;
        goto cleanup;
      }
      continue;
    }

    rc = CLS_ERROR_BAD_COMPRESSED_DATA;
    goto cleanup;
  }

  if (!saw_end)
    rc = CLS_ERROR_BAD_COMPRESSED_DATA;

cleanup:
  bw_free(&bw);
  bb_free(&recipe);
  bb_free(&wav);
  free(io_buf);
  free(work);
  free(samples);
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
    callback(instance, CLS_ID, (void *)"flac", 0);
    callback(instance, CLS_VERSION, (void *)FLC_VERSION_STR, 0);
    (void)callback(instance, CLS_DESC, (void *)"Lossless FLAC -> PCM expander (RFC 9639, self-contained)", 0);
    (void)callback(instance, CLS_HELP, (void *)"Usage: -mflac[:b=64k..64m]  (default b=16m PCM group size)", 0);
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
    FlacOpts opts;
    if (!parse_opts(raw, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    uint64_t blk = opts.chunk_bytes;
    uint64_t mem = blk + (24ULL << 20);
    uint64_t dmem = blk + (16ULL << 20);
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
    FlacOpts opts;
    if (!parse_opts(raw, &opts))
      return CLS_ERROR_INVALID_COMPRESSOR;
    return cls_flac_compress(callback, instance, &opts);
  }

  case CLS_DECOMPRESS:
    return cls_flac_decompress(callback, instance);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
