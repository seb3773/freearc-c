/*
 * cls-nintendo.c - FreeArc-c CLS v0.11 plugin for bit-exact Nintendo
 * asset precompression (Yaz0, Yay0, MIO0).
 *
 * Pure C11, zero global mutable state, single exported symbol (ClsMain).
 *
 * Stream container "NTD1":
 *   header  : "NTD1", version=1, flags=0, reserved=0x0000
 *   records : REC_END(0), REC_RAW(1), REC_BLOCK(2), REC_BUNDLE(3)
 */
#include "cls.h"
#include "cls_crc32.h"
#include "nintendo_codec.h"

#include <limits.h>
#include <stdint.h>

#ifdef _WIN32
#define NT_EXPORT __declspec(dllexport)
#else
#define NT_EXPORT __attribute__((visibility("default")))
#endif

#define NT_ID_STR "nintendo"
#define NT_VERSION_STR "1.0.0"
#define NT_STREAM_MODE_VAL 13 /* STREAMING(1) | BLOCK_SAFE(4) | DETERMINISTIC(8) */

#define NT_RAW_RECORD_MAX (1024u * 1024u)
#define NT_HARD_MAX_RAW (256u * 1024u * 1024u)
#define NT_BUNDLE_MAX_COUNT 65536u
#define NT_READ_CHUNK 65536u
#define NT_COMPACT_THRESHOLD 262144u

#define REC_END 0u
#define REC_RAW 1u
#define REC_BLOCK 2u
#define REC_BUNDLE 3u

/* ------------------------------------------------------------------------- */
/* Options                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct {
  int yaz0, yay0, mio0;
  uint8_t fmt; /* 0 = auto, otherwise NT_FMT_* */
  uint32_t b;
  uint32_t max_raw;
  int verify;
} NtOpts;

static const struct {
  uint8_t fmt;
  const char *name;
} nt_fmt_names[] = {
  { NT_FMT_YAZ0, "yaz0" }, { NT_FMT_YAY0, "yay0" },
  { NT_FMT_MIO0, "mio0" }, { NT_FMT_LZ10, "lz10" },
  { NT_FMT_LZ11, "lz11" },
};

static void opts_default(NtOpts *o)
{
  o->yaz0 = 1;
  o->yay0 = 1;
  o->mio0 = 1;
  o->fmt = 0;
  o->b = 16u * 1024u * 1024u;
  o->max_raw = 64u * 1024u * 1024u;
  o->verify = 1;
}

static int parse_u32_suffix(const char *s, uint32_t *out)
{
  if (!s || !*s) return 0;
  uint64_t v = 0;
  int digits = 0;
  while (*s >= '0' && *s <= '9') {
    digits++;
    v = v * 10u + (uint64_t)(*s - '0');
    if (v > (uint64_t)UINT32_MAX) return 0;
    s++;
  }
  if (!digits) return 0;
  uint64_t mul = 1;
  if (*s) {
    char c = *s++;
    if (c == 'k' || c == 'K') mul = 1024u;
    else if (c == 'm' || c == 'M') mul = 1024u * 1024u;
    else if (c == 'g' || c == 'G') mul = 1024u * 1024u * 1024u;
    else return 0;
    if (*s) return 0;
    if (v > (uint64_t)UINT32_MAX / mul) return 0;
    v *= mul;
  }
  if (v > (uint64_t)UINT32_MAX) return 0;
  *out = (uint32_t)v;
  return 1;
}

static int parse_bool01(const char *s, int *out)
{
  if (s[0] == '0' && s[1] == 0) { *out = 0; return 1; }
  if (s[0] == '1' && s[1] == 0) { *out = 1; return 1; }
  return 0;
}

static int opts_parse(const char *s, NtOpts *o)
{
  opts_default(o);
  if (!s || !*s) return 1;
  const char *p = s;
  for (;;) {
    const char *colon = strchr(p, ':');
    size_t plen = colon ? (size_t)(colon - p) : strlen(p);
    if (plen == 0 || plen > 64u) return 0;
    const char *eq = (const char *)memchr(p, '=', plen);
    if (!eq) return 0;
    size_t klen = (size_t)(eq - p);
    size_t vlen = plen - klen - 1u;
    if (klen == 0 || vlen == 0 || klen > 16u || vlen > 32u) return 0;
    char key[20], val[40];
    memcpy(key, p, klen);
    key[klen] = 0;
    memcpy(val, eq + 1, vlen);
    val[vlen] = 0;

    if (strcmp(key, "yaz0") == 0) {
      if (!parse_bool01(val, &o->yaz0)) return 0;
    } else if (strcmp(key, "yay0") == 0) {
      if (!parse_bool01(val, &o->yay0)) return 0;
    } else if (strcmp(key, "mio0") == 0) {
      if (!parse_bool01(val, &o->mio0)) return 0;
    } else if (strcmp(key, "verify") == 0) {
      if (!parse_bool01(val, &o->verify)) return 0;
    } else if (strcmp(key, "fmt") == 0) {
      if (strcmp(val, "auto") == 0) {
        o->fmt = 0;
      } else {
        o->fmt = 0;
        for (size_t i = 0; i < sizeof(nt_fmt_names) / sizeof(nt_fmt_names[0]); i++) {
          if (strcmp(val, nt_fmt_names[i].name) == 0) {
            o->fmt = nt_fmt_names[i].fmt;
            break;
          }
        }
        if (o->fmt == 0) return 0;
      }
    } else if (strcmp(key, "b") == 0) {
      if (!parse_u32_suffix(val, &o->b)) return 0;
      if (o->b < 1024u * 1024u || o->b > 64u * 1024u * 1024u) return 0;
    } else if (strcmp(key, "max") == 0) {
      if (!parse_u32_suffix(val, &o->max_raw)) return 0;
      if (o->max_raw < 1024u * 1024u || o->max_raw > NT_HARD_MAX_RAW) return 0;
    } else {
      return 0;
    }

    if (!colon) break;
    p = colon + 1;
    if (*p == 0) return 0;
  }
  return 1;
}

static int put_str(char *buf, size_t cap, size_t *pos, const char *s)
{
  while (*s) {
    if (*pos + 1u >= cap) return 0;
    buf[(*pos)++] = *s++;
  }
  buf[*pos] = 0;
  return 1;
}

static int put_u32(char *buf, size_t cap, size_t *pos, uint32_t v)
{
  char tmp[12];
  int n = 0;
  do {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  } while (v);
  while (n > 0) {
    if (*pos + 1u >= cap) return 0;
    buf[(*pos)++] = tmp[--n];
  }
  buf[*pos] = 0;
  return 1;
}

static int put_size(char *buf, size_t cap, size_t *pos, uint32_t v)
{
  if (v % (1024u * 1024u) == 0) {
    if (!put_u32(buf, cap, pos, v / (1024u * 1024u))) return 0;
    return put_str(buf, cap, pos, "m");
  }
  if (v % 1024u == 0) {
    if (!put_u32(buf, cap, pos, v / 1024u)) return 0;
    return put_str(buf, cap, pos, "k");
  }
  return put_u32(buf, cap, pos, v);
}

/* Canonical form: only non-default options, in a fixed order.  The default
 * method therefore stores as plain "nintendo" (no long parameter string in
 * archive headers). */
static int opts_format(const NtOpts *o, char *buf, size_t cap)
{
  size_t pos = 0;
  int first = 1;
  if (cap == 0) return 0;
  buf[0] = 0;
#define NT_SEP() do { if (!first && !put_str(buf, cap, &pos, ":")) return 0; first = 0; } while (0)
  if (!o->yaz0) {
    NT_SEP();
    if (!put_str(buf, cap, &pos, "yaz0=0")) return 0;
  }
  if (!o->yay0) {
    NT_SEP();
    if (!put_str(buf, cap, &pos, "yay0=0")) return 0;
  }
  if (!o->mio0) {
    NT_SEP();
    if (!put_str(buf, cap, &pos, "mio0=0")) return 0;
  }
  if (o->fmt != 0) {
    NT_SEP();
    if (!put_str(buf, cap, &pos, "fmt=")) return 0;
    const char *fs = "";
    for (size_t i = 0; i < sizeof(nt_fmt_names) / sizeof(nt_fmt_names[0]); i++) {
      if (nt_fmt_names[i].fmt == o->fmt) { fs = nt_fmt_names[i].name; break; }
    }
    if (!put_str(buf, cap, &pos, fs)) return 0;
  }
  if (o->b != 16u * 1024u * 1024u) {
    NT_SEP();
    if (!put_str(buf, cap, &pos, "b=") ||
        !put_size(buf, cap, &pos, o->b)) return 0;
  }
  if (o->max_raw != 64u * 1024u * 1024u) {
    NT_SEP();
    if (!put_str(buf, cap, &pos, "max=") ||
        !put_size(buf, cap, &pos, o->max_raw)) return 0;
  }
  if (!o->verify) {
    NT_SEP();
    if (!put_str(buf, cap, &pos, "verify=0")) return 0;
  }
#undef NT_SEP
  return 1;
}

static int opts_fmt_enabled(const NtOpts *o, uint8_t fmt)
{
  if (o->fmt != 0) return o->fmt == fmt;
  if (fmt == NT_FMT_YAZ0) return o->yaz0;
  if (fmt == NT_FMT_YAY0) return o->yay0;
  if (fmt == NT_FMT_MIO0) return o->mio0;
  return 0;
}

/* ------------------------------------------------------------------------- */
/* Execution context and CLS helpers                                         */
/* ------------------------------------------------------------------------- */

typedef struct {
  CLS_CALLBACK *cb;
  void *inst;
  NtOpts o;
  NtMem mem;
  int read_mode_full;
  int write_mode_partial;
  int eof;
  uint8_t *io;
} NtCtx;

static void *ctx_alloc(void *ud, size_t n)
{
  NtCtx *c = (NtCtx *)ud;
  void *p = NULL;
  if (n == 0) n = 1;
  if (n > (size_t)INT_MAX) return NULL;
  int r = c->cb(c->inst, CLS_MALLOC, &p, (int)n);
  if (r != 0 || !p) return NULL;
  return p;
}

static void ctx_free(void *ud, void *p)
{
  NtCtx *c = (NtCtx *)ud;
  if (p) c->cb(c->inst, CLS_FREE, p, 0);
}

static void ctx_init(NtCtx *c, CLS_CALLBACK *cb, void *inst)
{
  memset(c, 0, sizeof(*c));
  c->cb = cb;
  c->inst = inst;
  c->mem.alloc = ctx_alloc;
  c->mem.freep = ctx_free;
  c->mem.ud = c;
  opts_default(&c->o);
}

static int cls_get_params(NtCtx *c, char *buf)
{
  memset(buf, 0, (size_t)CLS_MAX_PARAMSTR_SIZE);
  int r = c->cb(c->inst, CLS_GET_PARAMSTR, buf, CLS_MAX_PARAMSTR_SIZE);
  if (r == CLS_ERROR_NO_MORE_DATA_REQUIRED) return r;
  if (r == CLS_ERROR_NOT_IMPLEMENTED || r < 0) {
    buf[0] = 0;
    return 0;
  }
  buf[CLS_MAX_PARAMSTR_SIZE - 1] = 0;
  return 0;
}

static int cls_read_some(NtCtx *c, void *buf, int n)
{
  int op = c->read_mode_full ? CLS_FULL_READ : CLS_PARTIAL_READ;
  int r = c->cb(c->inst, op, buf, n);
  if (r == CLS_ERROR_NOT_IMPLEMENTED && !c->read_mode_full) {
    c->read_mode_full = 1;
    r = c->cb(c->inst, CLS_FULL_READ, buf, n);
  }
  return r;
}

static int cls_write_all(NtCtx *c, const uint8_t *data, size_t n)
{
  size_t off = 0;
  while (off < n) {
    size_t chunk = n - off;
    if (chunk > (size_t)INT_MAX) chunk = (size_t)INT_MAX;
    if (!c->write_mode_partial) {
      int r = c->cb(c->inst, CLS_FULL_WRITE, (void *)(data + off), (int)chunk);
      if (r == CLS_ERROR_NO_MORE_DATA_REQUIRED) return CLS_ERROR_NO_MORE_DATA_REQUIRED;
      if (r == CLS_ERROR_NOT_IMPLEMENTED) { c->write_mode_partial = 1; continue; }
      if (r < 0 || (size_t)r != chunk) return CLS_ERROR_WRITE;
      off += chunk;
    } else {
      int r = c->cb(c->inst, CLS_PARTIAL_WRITE, (void *)(data + off), (int)chunk);
      if (r == CLS_ERROR_NO_MORE_DATA_REQUIRED) return CLS_ERROR_NO_MORE_DATA_REQUIRED;
      if (r <= 0 || (size_t)r > chunk) return CLS_ERROR_WRITE;
      off += (size_t)r;
    }
  }
  return CLS_OK;
}

static uint32_t nt_crc(const uint8_t *p, size_t n)
{
  return cls_crc32_ieee(0u, p, n);
}

static void put_le32(uint8_t *p, uint32_t v)
{
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static uint32_t get_le32(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ------------------------------------------------------------------------- */
/* Encoder                                                                   */
/* ------------------------------------------------------------------------- */

typedef struct {
  uint8_t fmt;
  uint32_t orig_len;
  uint32_t raw_len;
  uint32_t recipe_len;
  uint32_t orig_crc;
  uint32_t raw_crc;
  uint32_t recipe_crc;
} NtEnt;

typedef struct {
  NtCtx *c;
  NtBuf pend_raw;
  NtBuf bundle_raw;
  NtBuf bundle_rec;
  NtEnt *ents;
  size_t nents;
  size_t cap_ents;
} NtEnc;

static void put_ent_fields(uint8_t *p, const NtEnt *en)
{
  p[0] = en->fmt;
  put_le32(p + 1, en->orig_len);
  put_le32(p + 5, en->raw_len);
  put_le32(p + 9, en->recipe_len);
  put_le32(p + 13, en->orig_crc);
  put_le32(p + 17, en->raw_crc);
  put_le32(p + 21, en->recipe_crc);
}

static void get_ent_fields(const uint8_t *p, NtEnt *en)
{
  en->fmt = p[0];
  en->orig_len = get_le32(p + 1);
  en->raw_len = get_le32(p + 5);
  en->recipe_len = get_le32(p + 9);
  en->orig_crc = get_le32(p + 13);
  en->raw_crc = get_le32(p + 17);
  en->recipe_crc = get_le32(p + 21);
}

static void ent_from_blk(NtEnt *en, uint8_t fmt, const NtBlock *blk)
{
  en->fmt = fmt;
  en->orig_len = blk->orig_len;
  en->raw_len = blk->raw_len;
  en->recipe_len = blk->recipe_len;
  en->orig_crc = blk->orig_crc;
  en->raw_crc = blk->raw_crc;
  en->recipe_crc = blk->recipe_crc;
}

static void block_release(NtCtx *c, NtBlock *b)
{
  if (b->raw) { c->mem.freep(c->mem.ud, b->raw); b->raw = NULL; }
  if (b->recipe) { c->mem.freep(c->mem.ud, b->recipe); b->recipe = NULL; }
  b->raw_len = b->recipe_len = 0;
}

static int enc_write_record_raw(NtEnc *e, const uint8_t *data, uint32_t len)
{
  uint8_t hdr[9];
  hdr[0] = (uint8_t)REC_RAW;
  put_le32(hdr + 1, len);
  put_le32(hdr + 5, nt_crc(data, len));
  int r = cls_write_all(e->c, hdr, sizeof(hdr));
  if (r) return r;
  if (len) return cls_write_all(e->c, data, len);
  return CLS_OK;
}

static int enc_flush_raw(NtEnc *e, int all)
{
  while (e->pend_raw.len > 0 &&
         (all || e->pend_raw.len >= NT_RAW_RECORD_MAX)) {
    size_t take = e->pend_raw.len;
    if (take > NT_RAW_RECORD_MAX) take = NT_RAW_RECORD_MAX;
    int r = enc_write_record_raw(e, e->pend_raw.data, (uint32_t)take);
    if (r) return r;
    if (take < e->pend_raw.len) {
      memmove(e->pend_raw.data, e->pend_raw.data + take, e->pend_raw.len - take);
    }
    e->pend_raw.len -= take;
  }
  return CLS_OK;
}

static int enc_flush_bundle(NtEnc *e);

static int enc_add_raw(NtEnc *e, const uint8_t *data, size_t n)
{
  /* Raw bytes must be emitted in stream order, before any later block. */
  if (e->nents > 0) {
    int br = enc_flush_bundle(e);
    if (br) return br;
  }
  while (n > 0) {
    size_t room = (size_t)NT_RAW_RECORD_MAX - e->pend_raw.len;
    if (room == 0) {
      int r = enc_flush_raw(e, 0);
      if (r) return r;
      continue;
    }
    size_t take = n < room ? n : room;
    if (nt_buf_append(&e->pend_raw, &e->c->mem, data, take))
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    data += take;
    n -= take;
    if (e->pend_raw.len == NT_RAW_RECORD_MAX) {
      int r = enc_flush_raw(e, 0);
      if (r) return r;
    }
  }
  return CLS_OK;
}

static int enc_write_block_record(NtEnc *e, const NtEnt *ent,
                                  const uint8_t *raw, const uint8_t *rec)
{
  uint8_t hdr[26];
  hdr[0] = (uint8_t)REC_BLOCK;
  put_ent_fields(hdr + 1, ent);
  int r = cls_write_all(e->c, hdr, sizeof(hdr));
  if (r) return r;
  if (ent->raw_len) {
    r = cls_write_all(e->c, raw, ent->raw_len);
    if (r) return r;
  }
  if (ent->recipe_len) {
    r = cls_write_all(e->c, rec, ent->recipe_len);
    if (r) return r;
  }
  return CLS_OK;
}

static int enc_flush_bundle(NtEnc *e)
{
  int r = CLS_OK;
  if (e->nents == 0) return CLS_OK;
  if (e->bundle_raw.len > 0xFFFFFFFFu || e->bundle_rec.len > 0xFFFFFFFFu) {
    return CLS_ERROR_GENERAL;
  }
  if (e->nents == 1) {
    if (e->bundle_raw.len != e->ents[0].raw_len ||
        e->bundle_rec.len != e->ents[0].recipe_len)
      return CLS_ERROR_GENERAL;
    r = enc_write_block_record(e, &e->ents[0], e->bundle_raw.data,
                               e->bundle_rec.data);
  } else {
    uint8_t hdr[13];
    hdr[0] = (uint8_t)REC_BUNDLE;
    put_le32(hdr + 1, (uint32_t)e->nents);
    put_le32(hdr + 5, (uint32_t)e->bundle_raw.len);
    put_le32(hdr + 9, (uint32_t)e->bundle_rec.len);
    r = cls_write_all(e->c, hdr, sizeof(hdr));
    if (r) return r;
    for (size_t i = 0; i < e->nents; i++) {
      uint8_t eh[25];
      put_ent_fields(eh, &e->ents[i]);
      r = cls_write_all(e->c, eh, sizeof(eh));
      if (r) return r;
    }
    if (e->bundle_raw.len) {
      r = cls_write_all(e->c, e->bundle_raw.data, e->bundle_raw.len);
      if (r) return r;
    }
    if (e->bundle_rec.len) {
      r = cls_write_all(e->c, e->bundle_rec.data, e->bundle_rec.len);
      if (r) return r;
    }
  }
  e->nents = 0;
  nt_buf_free(&e->bundle_raw, &e->c->mem);
  nt_buf_free(&e->bundle_rec, &e->c->mem);
  return CLS_OK;
}

static int enc_emit_block(NtEnc *e, uint8_t fmt, NtBlock *blk)
{
  NtCtx *c = e->c;
  int ret = CLS_OK;
  ret = enc_flush_raw(e, 1);
  if (ret) { block_release(c, blk); return ret; }

  uint32_t b = c->o.b;
  if (blk->raw_len > b || blk->recipe_len > b) {
    ret = enc_flush_bundle(e);
    if (ret) { block_release(c, blk); return ret; }
    NtEnt ent;
    ent_from_blk(&ent, fmt, blk);
    ret = enc_write_block_record(e, &ent, blk->raw, blk->recipe);
    block_release(c, blk);
    return ret;
  }

  if (e->nents > 0 &&
      ((uint64_t)e->bundle_raw.len + blk->raw_len > (uint64_t)b ||
       (uint64_t)e->bundle_rec.len + blk->recipe_len > (uint64_t)b ||
       e->nents >= NT_BUNDLE_MAX_COUNT)) {
    ret = enc_flush_bundle(e);
    if (ret) { block_release(c, blk); return ret; }
  }

  if (e->nents == e->cap_ents) {
    size_t ncap = e->cap_ents ? e->cap_ents * 2u : 16u;
    if (ncap > NT_BUNDLE_MAX_COUNT) ncap = NT_BUNDLE_MAX_COUNT;
    if (ncap <= e->nents) { block_release(c, blk); return CLS_ERROR_NOT_ENOUGH_MEMORY; }
    NtEnt *ne = (NtEnt *)c->mem.alloc(c->mem.ud, ncap * sizeof(NtEnt));
    if (!ne) { block_release(c, blk); return CLS_ERROR_NOT_ENOUGH_MEMORY; }
    if (e->nents) memcpy(ne, e->ents, e->nents * sizeof(NtEnt));
    if (e->ents) c->mem.freep(c->mem.ud, e->ents);
    e->ents = ne;
    e->cap_ents = ncap;
  }

  int adopted = 0;
  if (e->nents == 0 && e->bundle_raw.len == 0 && e->bundle_rec.len == 0) {
    e->bundle_raw.data = blk->raw;
    e->bundle_raw.len = blk->raw_len;
    e->bundle_raw.cap = blk->raw_len;
    blk->raw = NULL;
    e->bundle_rec.data = blk->recipe;
    e->bundle_rec.len = blk->recipe_len;
    e->bundle_rec.cap = blk->recipe_len;
    blk->recipe = NULL;
    adopted = 1;
  }
  if (!adopted) {
    if (nt_buf_append(&e->bundle_raw, &c->mem, blk->raw, blk->raw_len) ||
        nt_buf_append(&e->bundle_rec, &c->mem, blk->recipe, blk->recipe_len)) {
      block_release(c, blk);
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }
  }
  NtEnt *en = &e->ents[e->nents++];
  ent_from_blk(en, fmt, blk);
  block_release(c, blk);

  if (e->bundle_raw.len >= b || e->bundle_rec.len >= b ||
      e->nents >= NT_BUNDLE_MAX_COUNT) {
    ret = enc_flush_bundle(e);
  }
  return ret;
}

static int ensure_input(NtCtx *c, NtBuf *b, size_t need)
{
  while (b->len < need) {
    if (c->eof) return 0;
    int r = cls_read_some(c, c->io, (int)NT_READ_CHUNK);
    if (r == CLS_ERROR_NO_MORE_DATA_REQUIRED) return r;
    if (r < 0) return r;
    if (r == 0) { c->eof = 1; break; }
    if ((size_t)r > NT_READ_CHUNK) return CLS_ERROR_READ;
    if (nt_buf_append(b, &c->mem, c->io, (size_t)r))
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }
  return b->len >= need ? 1 : 0;
}

static int enc_run(NtEnc *e)
{
  NtCtx *c = e->c;
  NtBuf inbuf = {0};
  int ret = CLS_OK;
  size_t scan = 0;

  uint8_t shdr[8] = { 'N', 'T', 'D', '1', 1, 0, 0, 0 };
  ret = cls_write_all(c, shdr, sizeof(shdr));
  if (ret) goto done;

  uint64_t minl = 0, maxl = 0;
  nt_orig_size_bounds(NT_FMT_YAY0, c->o.max_raw, &minl, &maxl);
  size_t need_cap = (size_t)maxl + 16u;

  for (;;) {
    if (scan > NT_COMPACT_THRESHOLD) {
      size_t rem = inbuf.len - scan;
      if (rem) memmove(inbuf.data, inbuf.data + scan, rem);
      inbuf.len = rem;
      scan = 0;
    }
    if (scan >= inbuf.len) {
      if (c->eof) break;
      int r = ensure_input(c, &inbuf, scan + 1u);
      if (r == CLS_ERROR_NO_MORE_DATA_REQUIRED) { ret = r; goto done; }
      if (r < 0) { ret = r; goto done; }
      if (r == 0) break;
      if (scan >= inbuf.len) break;
      continue;
    }

    uint8_t ch = inbuf.data[scan];
    uint8_t fmt = 0;
    int lzscan = (c->o.fmt == NT_FMT_LZ10 || c->o.fmt == NT_FMT_LZ11);
    if (lzscan) {
      uint8_t tb = nt_fmt_type_byte(c->o.fmt);
      if (ch != tb) {
        size_t start = scan;
        scan++;
        while (scan < inbuf.len && inbuf.data[scan] != tb) scan++;
        ret = enc_add_raw(e, inbuf.data + start, scan - start);
        if (ret) goto done;
        continue;
      }
      fmt = c->o.fmt;
    } else {
      if (!nt_fmt_magic_lead(ch)) {
        size_t start = scan;
        scan++;
        while (scan < inbuf.len && !nt_fmt_magic_lead(inbuf.data[scan]))
          scan++;
        ret = enc_add_raw(e, inbuf.data + start, scan - start);
        if (ret) goto done;
        continue;
      }

      if (inbuf.len - scan < 4u) {
        if (!c->eof) {
          int r = ensure_input(c, &inbuf, scan + 4u);
          if (r == CLS_ERROR_NO_MORE_DATA_REQUIRED) { ret = r; goto done; }
          if (r < 0) { ret = r; goto done; }
          if (r == 1) continue;
        }
        ret = enc_add_raw(e, inbuf.data + scan, 1);
        scan++;
        if (ret) goto done;
        continue;
      }

      fmt = nt_fmt_detect(inbuf.data + scan);
    }

    if (fmt == 0 || !opts_fmt_enabled(&c->o, fmt)) {
      ret = enc_add_raw(e, inbuf.data + scan, 1);
      scan++;
      if (ret) goto done;
      continue;
    }

    NtParse *p = NULL;
    if (nt_parse_new(&p, fmt, c->o.max_raw, &c->mem)) {
      ret = CLS_ERROR_NOT_ENOUGH_MEMORY;
      goto done;
    }
    int accepted = 0;
    for (;;) {
      size_t avail = inbuf.len - scan;
      size_t need = 0;
      int st = nt_parse_step(p, inbuf.data + scan, avail, &need);
      if (st == NT_STEP_OOM) {
        nt_parse_free(p, &c->mem);
        ret = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto done;
      }
      if (st == NT_STEP_INVALID) {
        nt_parse_free(p, &c->mem);
        break;
      }
      if (st == NT_STEP_DONE) {
        accepted = 1;
        break;
      }
      if (need <= avail || need > need_cap) {
        nt_parse_free(p, &c->mem);
        break;
      }
      if (c->eof) {
        nt_parse_free(p, &c->mem);
        break;
      }
      int r = ensure_input(c, &inbuf, scan + need);
      if (r == CLS_ERROR_NO_MORE_DATA_REQUIRED) {
        nt_parse_free(p, &c->mem);
        ret = r;
        goto done;
      }
      if (r < 0) {
        nt_parse_free(p, &c->mem);
        ret = r;
        goto done;
      }
      if (r == 0) {
        nt_parse_free(p, &c->mem);
        break;
      }
    }

    if (!accepted) {
      ret = enc_add_raw(e, inbuf.data + scan, 1);
      scan++;
      if (ret) goto done;
      continue;
    }

    NtBlock blk;
    memset(&blk, 0, sizeof(blk));
    nt_parse_take(p, &blk);
    nt_parse_free(p, &c->mem);
    uint32_t orig_len = blk.orig_len;
    uint32_t raw_len = blk.raw_len;
    uint32_t recipe_len = blk.recipe_len;

    if (recipe_len >= orig_len) {
      block_release(c, &blk);
      ret = enc_add_raw(e, inbuf.data + scan, 1);
      scan++;
      if (ret) goto done;
      continue;
    }

    if (c->o.verify) {
      NtBuf rb = {0};
      int rv = nt_rebuild(fmt, blk.raw, blk.raw_len, blk.recipe,
                          blk.recipe_len, blk.orig_len, &c->mem, &rb);
      if (rv == NT_REBUILD_OOM) {
        nt_buf_free(&rb, &c->mem);
        block_release(c, &blk);
        ret = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto done;
      }
      int ok = (rv == NT_REBUILD_OK && rb.len == (size_t)orig_len &&
                (orig_len == 0 ||
                 memcmp(rb.data, inbuf.data + scan, (size_t)orig_len) == 0));
      nt_buf_free(&rb, &c->mem);
      if (!ok) {
        block_release(c, &blk);
        ret = enc_add_raw(e, inbuf.data + scan, 1);
        scan++;
        if (ret) goto done;
        continue;
      }
    }

    blk.orig_crc = nt_crc(inbuf.data + scan, (size_t)orig_len);
    blk.raw_crc = nt_crc(blk.raw, (size_t)raw_len);
    blk.recipe_crc = nt_crc(blk.recipe, (size_t)recipe_len);

    ret = enc_emit_block(e, fmt, &blk);
    if (ret) goto done;
    scan += (size_t)orig_len;
  }

  ret = enc_flush_raw(e, 1);
  if (ret) goto done;
  ret = enc_flush_bundle(e);
  if (ret) goto done;
  uint8_t endb = (uint8_t)REC_END;
  ret = cls_write_all(c, &endb, 1);

done:
  nt_buf_free(&inbuf, &c->mem);
  return ret;
}

/* ------------------------------------------------------------------------- */
/* Decoder                                                                   */
/* ------------------------------------------------------------------------- */

#define NT_DEC_EOF 1

static int dec_read(NtCtx *c, uint8_t *dst, size_t n)
{
  size_t got = 0;
  while (got < n) {
    size_t chunk = n - got;
    if (chunk > NT_READ_CHUNK) chunk = NT_READ_CHUNK;
    int r = cls_read_some(c, dst + got, (int)chunk);
    if (r == CLS_ERROR_NO_MORE_DATA_REQUIRED) return r;
    if (r < 0) return r;
    if (r == 0) return NT_DEC_EOF;
    if ((size_t)r > chunk) return CLS_ERROR_READ;
    got += (size_t)r;
  }
  return CLS_OK;
}

static int valid_block_fields(uint8_t fmt, uint32_t orig_len, uint32_t raw_len,
                              uint32_t recipe_len, uint32_t max_raw)
{
  if (!nt_fmt_valid(fmt)) return 0;
  if (raw_len > NT_HARD_MAX_RAW || raw_len > max_raw) return 0;
  uint64_t minl, maxl;
  if (!nt_orig_size_bounds(fmt, raw_len, &minl, &maxl)) return 0;
  if ((uint64_t)orig_len < minl || (uint64_t)orig_len > maxl) return 0;
  if (recipe_len < nt_fmt_recipe_min(fmt)) return 0;
  if (recipe_len >= orig_len) return 0;
  return 1;
}

static int dec_rebuild_write(NtCtx *c, const NtEnt *en, const uint8_t *raw,
                             const uint8_t *rec)
{
  NtBuf out = {0};
  int rv = nt_rebuild(en->fmt, raw, en->raw_len, rec, en->recipe_len,
                      en->orig_len, &c->mem, &out);
  if (rv == NT_REBUILD_OOM) return CLS_ERROR_NOT_ENOUGH_MEMORY;
  if (rv != NT_REBUILD_OK) return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (out.len != (size_t)en->orig_len ||
      nt_crc(out.data, out.len) != en->orig_crc) {
    nt_buf_free(&out, &c->mem);
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
  int r = cls_write_all(c, out.data, out.len);
  nt_buf_free(&out, &c->mem);
  return r;
}

static int dec_record_raw(NtCtx *c)
{
  uint8_t hdr[8];
  int r = dec_read(c, hdr, sizeof(hdr));
  if (r == NT_DEC_EOF) return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (r) return r;
  uint32_t len = get_le32(hdr);
  uint32_t crc = get_le32(hdr + 4);
  if (len > NT_RAW_RECORD_MAX) return CLS_ERROR_BAD_COMPRESSED_DATA;
  uint8_t *buf = NULL;
  if (len) {
    buf = (uint8_t *)c->mem.alloc(c->mem.ud, len);
    if (!buf) return CLS_ERROR_NOT_ENOUGH_MEMORY;
    r = dec_read(c, buf, len);
    if (r == NT_DEC_EOF) { c->mem.freep(c->mem.ud, buf); return CLS_ERROR_BAD_COMPRESSED_DATA; }
    if (r) { c->mem.freep(c->mem.ud, buf); return r; }
  }
  if (nt_crc(buf, len) != crc) {
    if (buf) c->mem.freep(c->mem.ud, buf);
    return CLS_ERROR_BAD_COMPRESSED_DATA;
  }
  if (len) r = cls_write_all(c, buf, len);
  if (buf) c->mem.freep(c->mem.ud, buf);
  return r;
}

static int dec_record_block(NtCtx *c)
{
  uint8_t hd[25];
  int r = dec_read(c, hd, sizeof(hd));
  if (r == NT_DEC_EOF) return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (r) return r;
  NtEnt en;
  get_ent_fields(hd, &en);
  if (!valid_block_fields(en.fmt, en.orig_len, en.raw_len, en.recipe_len,
                          c->o.max_raw))
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  uint8_t *raw = NULL, *rec = NULL;
  if (en.raw_len) {
    raw = (uint8_t *)c->mem.alloc(c->mem.ud, en.raw_len);
    if (!raw) return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }
  if (en.recipe_len) {
    rec = (uint8_t *)c->mem.alloc(c->mem.ud, en.recipe_len);
    if (!rec) {
      if (raw) c->mem.freep(c->mem.ud, raw);
      return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }
  }
  r = dec_read(c, raw, en.raw_len);
  if (r == 0) r = dec_read(c, rec, en.recipe_len);
  if (r == NT_DEC_EOF) r = CLS_ERROR_BAD_COMPRESSED_DATA;
  if (r == 0) {
    if (nt_crc(raw, en.raw_len) != en.raw_crc ||
        nt_crc(rec, en.recipe_len) != en.recipe_crc) {
      r = CLS_ERROR_BAD_COMPRESSED_DATA;
    } else {
      r = dec_rebuild_write(c, &en, raw, rec);
    }
  }
  if (raw) c->mem.freep(c->mem.ud, raw);
  if (rec) c->mem.freep(c->mem.ud, rec);
  return r;
}

static int dec_record_bundle(NtCtx *c)
{
  uint8_t hd[12];
  int r = dec_read(c, hd, sizeof(hd));
  if (r == NT_DEC_EOF) return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (r) return r;
  uint32_t count = get_le32(hd);
  uint32_t total_raw = get_le32(hd + 4);
  uint32_t total_rec = get_le32(hd + 8);
  if (count == 0 || count > NT_BUNDLE_MAX_COUNT ||
      total_raw > c->o.b || total_rec > c->o.b)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  NtEnt *ents = (NtEnt *)c->mem.alloc(c->mem.ud, (size_t)count * sizeof(NtEnt));
  if (!ents) return CLS_ERROR_NOT_ENOUGH_MEMORY;
  uint8_t *raws = NULL, *recs = NULL;
  int ret = CLS_ERROR_BAD_COMPRESSED_DATA;

  uint64_t sum_raw = 0, sum_rec = 0;
  for (uint32_t i = 0; i < count; i++) {
    uint8_t eh[25];
    r = dec_read(c, eh, sizeof(eh));
    if (r == NT_DEC_EOF) { ret = CLS_ERROR_BAD_COMPRESSED_DATA; goto out; }
    if (r) { ret = r; goto out; }
    NtEnt *en = &ents[i];
    get_ent_fields(eh, en);
    if (!valid_block_fields(en->fmt, en->orig_len, en->raw_len, en->recipe_len,
                            c->o.max_raw)) {
      ret = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto out;
    }
    sum_raw += en->raw_len;
    sum_rec += en->recipe_len;
    if (sum_raw > total_raw || sum_rec > total_rec) {
      ret = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto out;
    }
  }
  if (sum_raw != total_raw || sum_rec != total_rec) {
    ret = CLS_ERROR_BAD_COMPRESSED_DATA;
    goto out;
  }
  if (total_raw) {
    raws = (uint8_t *)c->mem.alloc(c->mem.ud, total_raw);
    if (!raws) { ret = CLS_ERROR_NOT_ENOUGH_MEMORY; goto out; }
  }
  if (total_rec) {
    recs = (uint8_t *)c->mem.alloc(c->mem.ud, total_rec);
    if (!recs) { ret = CLS_ERROR_NOT_ENOUGH_MEMORY; goto out; }
  }
  r = dec_read(c, raws, total_raw);
  if (r == 0) r = dec_read(c, recs, total_rec);
  if (r == NT_DEC_EOF) { ret = CLS_ERROR_BAD_COMPRESSED_DATA; goto out; }
  if (r) { ret = r; goto out; }

  size_t roff = 0, coff = 0;
  for (uint32_t i = 0; i < count; i++) {
    NtEnt *en = &ents[i];
    const uint8_t *rp = raws ? raws + roff : NULL;
    const uint8_t *cp = recs ? recs + coff : NULL;
    if (nt_crc(rp, en->raw_len) != en->raw_crc ||
        nt_crc(cp, en->recipe_len) != en->recipe_crc) {
      ret = CLS_ERROR_BAD_COMPRESSED_DATA;
      goto out;
    }
    r = dec_rebuild_write(c, en, rp, cp);
    if (r) { ret = r; goto out; }
    roff += en->raw_len;
    coff += en->recipe_len;
  }
  ret = CLS_OK;

out:
  if (raws) c->mem.freep(c->mem.ud, raws);
  if (recs) c->mem.freep(c->mem.ud, recs);
  c->mem.freep(c->mem.ud, ents);
  return ret;
}

static int dec_run(NtCtx *c)
{
  uint8_t hdr[8];
  int r = dec_read(c, hdr, sizeof(hdr));
  if (r == NT_DEC_EOF) return CLS_ERROR_BAD_COMPRESSED_DATA;
  if (r) return r;
  if (memcmp(hdr, "NTD1", 4) != 0 || hdr[4] != 1 || hdr[5] != 0 ||
      hdr[6] != 0 || hdr[7] != 0)
    return CLS_ERROR_BAD_COMPRESSED_DATA;

  for (;;) {
    uint8_t kind;
    r = dec_read(c, &kind, 1);
    if (r == NT_DEC_EOF) return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (r) return r;
    if (kind == (uint8_t)REC_END) {
      uint8_t extra;
      int rr = cls_read_some(c, &extra, 1);
      if (rr == CLS_ERROR_NO_MORE_DATA_REQUIRED) return rr;
      if (rr < 0) return rr;
      if (rr == 0) return CLS_OK;
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    } else if (kind == (uint8_t)REC_RAW) {
      r = dec_record_raw(c);
      if (r) return r;
    } else if (kind == (uint8_t)REC_BLOCK) {
      r = dec_record_block(c);
      if (r) return r;
    } else if (kind == (uint8_t)REC_BUNDLE) {
      r = dec_record_bundle(c);
      if (r) return r;
    } else {
      return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
  }
}

/* ------------------------------------------------------------------------- */
/* CLS operations                                                            */
/* ------------------------------------------------------------------------- */

static int nt_init(CLS_CALLBACK *cb, void *inst)
{
  (void)cb(inst, CLS_ID, (void *)NT_ID_STR, 0);
  (void)cb(inst, CLS_VERSION, (void *)NT_VERSION_STR, 0);
  (void)cb(inst, CLS_THREAD_SAFE, NULL, 1);
  (void)cb(inst, CLS_STREAM_MODE, NULL, NT_STREAM_MODE_VAL);
  (void)cb(inst, CLS_DESC, (void *)"Bit-exact Nintendo Yaz0/Yay0/MIO0 precompressor", 0);
  (void)cb(inst, CLS_HELP,
           (void *)"-mnintendo[:yaz0=0|1][:yay0=0|1][:mio0=0|1]\n"
                   "          [:fmt=auto|yaz0|yay0|mio0|lz10|lz11]\n"
                   "          [:b=1m..64m][:max=1m..256m][:verify=0|1]\n"
                   "Unfolds Yaz0/Yay0/MIO0 blocks into NTD1 (raw payload + bit-exact recipe).\n"
                   "Optional: fmt=lz10 or fmt=lz11 explicitly enables Nintendo LZ10/LZ11.",
           0);
  return CLS_OK;
}

static int nt_prepare(CLS_CALLBACK *cb, void *inst)
{
  NtCtx c;
  ctx_init(&c, cb, inst);
  char params[CLS_MAX_PARAMSTR_SIZE];
  int r = cls_get_params(&c, params);
  if (r) return r;
  if (!opts_parse(params, &c.o)) return CLS_ERROR_INVALID_COMPRESSOR;

  char canon[CLS_MAX_PARAMSTR_SIZE];
  if (!opts_format(&c.o, canon, sizeof(canon))) return CLS_ERROR_INVALID_COMPRESSOR;
  int sr = cb(inst, CLS_SET_PARAMSTR, canon, CLS_MAX_PARAMSTR_SIZE);
  if (sr == CLS_ERROR_NO_MORE_DATA_REQUIRED) return sr;

  /* Conservative worst-case simultaneous buffers:
   * encode: input lookahead (up to 2*max compressed block bound), raw block,
   *         recipe/delta/verify scratch (4*max raw), segment bundles (2*b),
   *         small state/allocator slack.
   * decode: raw + recipe + rebuilt block, or bundle raw+recipe (2*b) plus
   *         one rebuilt block, plus small state/allocator slack. */
  uint64_t minl = 0, maxl = 0;
  nt_orig_size_bounds(NT_FMT_YAY0, c.o.max_raw, &minl, &maxl);
  const uint64_t slack = 8u * 1024u * 1024u;
  uint64_t mem = 2u * maxl + 4u * (uint64_t)c.o.max_raw +
                 2u * (uint64_t)c.o.b + slack;
  if (mem > (uint64_t)INT_MAX) mem = (uint64_t)INT_MAX;
  uint64_t dblock = (uint64_t)c.o.max_raw + 2u * maxl + 4u * 1024u * 1024u;
  uint64_t dbundle = 2u * (uint64_t)c.o.b + maxl + slack;
  uint64_t dmem = dblock > dbundle ? dblock : dbundle;
  if (dmem > (uint64_t)INT_MAX) dmem = (uint64_t)INT_MAX;

  (void)cb(inst, CLS_BLOCK, NULL, (int)c.o.b);
  (void)cb(inst, CLS_MEMORY, NULL, (int)mem);
  (void)cb(inst, CLS_DECOMPRESSION_MEMORY, NULL, (int)dmem);
  (void)cb(inst, CLS_EXPAND_DATA, NULL, 1);
  return CLS_OK;
}

static int nt_compress(CLS_CALLBACK *cb, void *inst)
{
  NtCtx c;
  ctx_init(&c, cb, inst);
  char params[CLS_MAX_PARAMSTR_SIZE];
  int r = cls_get_params(&c, params);
  if (r) return r;
  if (!opts_parse(params, &c.o)) return CLS_ERROR_INVALID_COMPRESSOR;

  c.io = (uint8_t *)ctx_alloc(&c, NT_READ_CHUNK);
  if (!c.io) return CLS_ERROR_NOT_ENOUGH_MEMORY;

  NtEnc e;
  memset(&e, 0, sizeof(e));
  e.c = &c;
  r = enc_run(&e);

  nt_buf_free(&e.pend_raw, &c.mem);
  nt_buf_free(&e.bundle_raw, &c.mem);
  nt_buf_free(&e.bundle_rec, &c.mem);
  if (e.ents) c.mem.freep(c.mem.ud, e.ents);
  c.mem.freep(c.mem.ud, c.io);
  return r;
}

static int nt_decompress(CLS_CALLBACK *cb, void *inst)
{
  NtCtx c;
  ctx_init(&c, cb, inst);
  char params[CLS_MAX_PARAMSTR_SIZE];
  int r = cls_get_params(&c, params);
  if (r) return r;
  if (!opts_parse(params, &c.o)) return CLS_ERROR_INVALID_COMPRESSOR;
  return dec_run(&c);
}

NT_EXPORT int __cdecl ClsMain(int operation, CLS_CALLBACK callback, void *instance)
{
  if (operation == CLS_DONE) return CLS_OK;
  if (operation == CLS_PROBE) return CLS_ERROR_NOT_IMPLEMENTED;
  if (callback == NULL) return CLS_ERROR_GENERAL;
  switch (operation) {
  case CLS_INIT: return nt_init(callback, instance);
  case CLS_FLUSH: return CLS_OK;
  case CLS_PREPARE_METHOD: return nt_prepare(callback, instance);
  case CLS_COMPRESS: return nt_compress(callback, instance);
  case CLS_DECOMPRESS: return nt_decompress(callback, instance);
  default: return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
