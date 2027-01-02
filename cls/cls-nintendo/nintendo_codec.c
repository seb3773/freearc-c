/*
 * nintendo_codec.c - Bit-exact Nintendo Yaz0 / Yay0 / MIO0 precompressor
 * codec, with optional explicit-only LZ10/LZ11 support (pure C11).
 *
 * No global mutable state, no stdio, no libc allocation (all memory comes
 * from the NtMem callbacks supplied by the host adapter).
 */
#include "nintendo_codec.h"

#include <string.h>

#define NT_WINDOW 4096u
#define NT_MAX_MATCH 273u
#define NT_MAX_MATCH_LZ11 65808u
#define NT_HASH_BITS 16u
#define NT_HASH_SIZE (1u << NT_HASH_BITS)
#define NT_PEND_MAX 512u

/* ------------------------------------------------------------------------- */
/* Small helpers                                                             */
/* ------------------------------------------------------------------------- */

static uint32_t nt_get_be32(const uint8_t *p)
{
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint32_t nt_get_le32(const uint8_t *p)
{
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void nt_put_le32(uint8_t *p, uint32_t v)
{
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

/* ------------------------------------------------------------------------- */
/* Format descriptors                                                        */
/* ------------------------------------------------------------------------- */

enum {
  NT_KIND_YAZ0 = 0,  /* flag 1 = literal, interleaved flags */ 
  NT_KIND_TABLE = 1, /* Yay0/MIO0: flag 1 = literal, separate streams */
  NT_KIND_LZ = 2     /* LZ10/LZ11: flag 0 = literal, interleaved flags */
};

static const uint8_t nt_magic_yaz0[4] = { 'Y', 'a', 'z', '0' };
static const uint8_t nt_magic_yay0[4] = { 'Y', 'a', 'y', '0' };
static const uint8_t nt_magic_mio0[4] = { 'M', 'I', 'O', '0' };

typedef struct {
  int valid;
  uint8_t kind;
  const uint8_t *magic; /* 4-byte magic for Yaz0/Yay0/MIO0, NULL for LZ */
  uint32_t pred_max;    /* predictor match cap */
  uint32_t token_max;   /* maximum match length accepted by the rebuilder */
  uint32_t recipe_min;
} NtFmtDesc;

static NtFmtDesc nt_fmt_desc(uint8_t fmt)
{
  NtFmtDesc d = { 0, 0, NULL, 0, 0, 0 };
  switch (fmt) {
  case NT_FMT_YAZ0:
    d.valid = 1;
    d.kind = NT_KIND_YAZ0;
    d.magic = nt_magic_yaz0;
    d.pred_max = NT_MAX_MATCH;
    d.token_max = NT_MAX_MATCH;
    d.recipe_min = NT_RECIPE_MIN_YAZ0;
    break;
  case NT_FMT_YAY0:
  case NT_FMT_MIO0:
    d.valid = 1;
    d.kind = NT_KIND_TABLE;
    d.magic = (fmt == NT_FMT_YAY0) ? nt_magic_yay0 : nt_magic_mio0;
    d.pred_max = NT_MAX_MATCH;
    d.token_max = NT_MAX_MATCH;
    d.recipe_min = NT_RECIPE_MIN_YAY0;
    break;
  case NT_FMT_LZ10:
    d.valid = 1;
    d.kind = NT_KIND_LZ;
    d.pred_max = 18u;
    d.token_max = 18u;
    d.recipe_min = NT_RECIPE_MIN_LZ;
    break;
  case NT_FMT_LZ11:
    d.valid = 1;
    d.kind = NT_KIND_LZ;
    d.pred_max = NT_MAX_MATCH;
    d.token_max = NT_MAX_MATCH_LZ11;
    d.recipe_min = NT_RECIPE_MIN_LZ;
    break;
  default:
    break;
  }
  return d;
}

int nt_fmt_valid(uint8_t fmt)
{
  return nt_fmt_desc(fmt).valid;
}

uint32_t nt_fmt_recipe_min(uint8_t fmt)
{
  return nt_fmt_desc(fmt).recipe_min;
}

const uint8_t *nt_fmt_magic(uint8_t fmt)
{
  return nt_fmt_desc(fmt).magic;
}

uint8_t nt_fmt_type_byte(uint8_t fmt)
{
  if (fmt == NT_FMT_LZ10) return 0x10u;
  if (fmt == NT_FMT_LZ11) return 0x11u;
  return 0;
}

uint8_t nt_fmt_detect(const uint8_t *p)
{
  if (memcmp(p, nt_magic_yaz0, 4) == 0) return NT_FMT_YAZ0;
  if (memcmp(p, nt_magic_yay0, 4) == 0) return NT_FMT_YAY0;
  if (memcmp(p, nt_magic_mio0, 4) == 0) return NT_FMT_MIO0;
  return 0;
}

int nt_fmt_magic_lead(uint8_t ch)
{
  return ch == nt_magic_yaz0[0] || ch == nt_magic_yay0[0] ||
         ch == nt_magic_mio0[0];
}

/* ------------------------------------------------------------------------- */
/* Growable buffer                                                           */
/* ------------------------------------------------------------------------- */

int nt_buf_reserve(NtBuf *b, const NtMem *m, size_t need)
{
  if (need <= b->cap) return 0;
  size_t cap = b->cap ? b->cap : 64u;
  while (cap < need) {
    if (cap > (size_t)-1 / 2u) { cap = need; break; }
    cap *= 2u;
  }
  uint8_t *np = (uint8_t *)m->alloc(m->ud, cap);
  if (!np) return -1;
  if (b->len) memcpy(np, b->data, b->len);
  if (b->data) m->freep(m->ud, b->data);
  b->data = np;
  b->cap = cap;
  return 0;
}

int nt_buf_append(NtBuf *b, const NtMem *m, const void *src, size_t n)
{
  if (n == 0) return 0;
  if (n > (size_t)-1 - b->len) return -1;
  if (nt_buf_reserve(b, m, b->len + n)) return -1;
  memcpy(b->data + b->len, src, n);
  b->len += n;
  return 0;
}

void nt_buf_free(NtBuf *b, const NtMem *m)
{
  if (b->data) {
    m->freep(m->ud, b->data);
    b->data = NULL;
  }
  b->len = 0;
  b->cap = 0;
}

/* ------------------------------------------------------------------------- */
/* Deterministic predictor (earliest matching 3-byte prefix in the window)   */
/* ------------------------------------------------------------------------- */

typedef struct {
  uint32_t dist;
  uint32_t len; /* 0 = literal */
} NtPredTok;

typedef struct {
  const uint8_t *raw;
  uint32_t len;
  uint32_t max_match;
  int32_t *head;   /* [NT_HASH_SIZE] earliest position or -1 */
  int32_t *tail;   /* [NT_HASH_SIZE] latest position or -1 */
  int32_t *qprev;  /* [NT_WINDOW] indexed by pos & (NT_WINDOW-1) */
  int32_t *qnext;
  int32_t *bucket; /* [NT_WINDOW] hash of position */
  uint32_t inserted;
  uint32_t evict;
  uint8_t *mem;
} NtPred;

static uint32_t nt_hash3(const uint8_t *p)
{
  uint32_t v = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
  v *= 2654435761u;
  return v >> (32u - NT_HASH_BITS);
}

static NtPred *nt_pred_alloc(const NtMem *m, const uint8_t *raw, uint32_t len,
                             uint32_t max_match)
{
  size_t bytes = (size_t)NT_HASH_SIZE * 2u * sizeof(int32_t) +
                 (size_t)NT_WINDOW * 3u * sizeof(int32_t);
  uint8_t *mem = (uint8_t *)m->alloc(m->ud, bytes);
  if (!mem) return NULL;
  NtPred *pr = (NtPred *)m->alloc(m->ud, sizeof(NtPred));
  if (!pr) { m->freep(m->ud, mem); return NULL; }
  pr->raw = raw;
  pr->len = len;
  pr->max_match = max_match;
  pr->mem = mem;
  pr->head = (int32_t *)(void *)mem;
  pr->tail = pr->head + NT_HASH_SIZE;
  pr->qprev = pr->tail + NT_HASH_SIZE;
  pr->qnext = pr->qprev + NT_WINDOW;
  pr->bucket = pr->qnext + NT_WINDOW;
  for (uint32_t i = 0; i < NT_HASH_SIZE; i++) {
    pr->head[i] = -1;
    pr->tail[i] = -1;
  }
  pr->inserted = 0;
  pr->evict = 0;
  return pr;
}

static void nt_pred_free(NtPred *pr, const NtMem *m)
{
  if (!pr) return;
  if (pr->mem) m->freep(m->ud, pr->mem);
  m->freep(m->ud, pr);
}

static void nt_pred_evict(NtPred *pr, uint32_t pos)
{
  uint32_t slot = pos & (NT_WINDOW - 1u);
  int32_t b = pr->bucket[slot];
  int32_t prev = pr->qprev[slot];
  int32_t next = pr->qnext[slot];
  if (prev >= 0) pr->qnext[(uint32_t)prev & (NT_WINDOW - 1u)] = next;
  else pr->head[b] = next;
  if (next >= 0) pr->qprev[(uint32_t)next & (NT_WINDOW - 1u)] = prev;
  else pr->tail[b] = prev;
}

static void nt_pred_insert(NtPred *pr, uint32_t pos)
{
  uint32_t slot = pos & (NT_WINDOW - 1u);
  int32_t b = (int32_t)nt_hash3(pr->raw + pos);
  int32_t t = pr->tail[b];
  pr->bucket[slot] = b;
  pr->qprev[slot] = t;
  pr->qnext[slot] = -1;
  if (t >= 0) pr->qnext[(uint32_t)t & (NT_WINDOW - 1u)] = (int32_t)pos;
  else pr->head[b] = (int32_t)pos;
  pr->tail[b] = (int32_t)pos;
}

static void nt_pred_query(NtPred *pr, uint32_t pos, NtPredTok *out)
{
  out->dist = 0;
  out->len = 0;
  if (pr->len < 3u) return;
  uint32_t win_start = (pos > NT_WINDOW) ? pos - NT_WINDOW : 0u;
  while (pr->evict < win_start && pr->evict < pr->inserted) {
    nt_pred_evict(pr, pr->evict);
    pr->evict++;
  }
  if (pos >= 3u) {
    uint32_t target = pos - 3u;
    uint32_t max_target = pr->len - 3u;
    if (target > max_target) target = max_target;
    while (pr->inserted <= target) {
      nt_pred_insert(pr, pr->inserted);
      pr->inserted++;
    }
  }
  if (pos + 3u > pr->len) return;
  uint32_t max_len = pr->len - pos;
  if (max_len > pr->max_match) max_len = pr->max_match;
  int32_t b = (int32_t)nt_hash3(pr->raw + pos);
  int32_t cand = pr->head[b];
  while (cand >= 0) {
    uint32_t c = (uint32_t)cand;
    if (pr->raw[c] == pr->raw[pos] &&
        pr->raw[c + 1u] == pr->raw[pos + 1u] &&
        pr->raw[c + 2u] == pr->raw[pos + 2u]) {
      uint32_t ml = 3u;
      while (ml < max_len && pr->raw[c + ml] == pr->raw[pos + ml]) ml++;
      out->dist = pos - c;
      out->len = ml;
      return;
    }
    cand = pr->qnext[c & (NT_WINDOW - 1u)];
  }
}

/* ------------------------------------------------------------------------- */
/* Parser state                                                              */
/* ------------------------------------------------------------------------- */

struct NtParse {
  NtMem mem;
  uint8_t fmt;
  uint8_t kind;
  uint32_t max_raw;
  int state;      /* 0 = active, 1 = done, 2 = failed */
  int got_header;
  uint8_t hdr[16];
  uint32_t hdr_len;
  uint32_t pred_max;
  uint32_t raw_size;
  uint32_t link_off;
  uint32_t chunk_off;
  uint64_t limit;
  uint8_t *raw;
  uint32_t out_len;
  uint32_t in_pos;
  uint32_t code_pos;
  uint32_t link_pos;
  uint32_t chunk_pos;
  int bits_left;
  uint8_t cur_flags;
  uint64_t tokens;
  /* pending token ring for look-ahead recipe generation */
  uint32_t pend_pos[NT_PEND_MAX];
  uint32_t pend_dist[NT_PEND_MAX];
  uint32_t pend_len[NT_PEND_MAX];
  uint8_t pend_kind[NT_PEND_MAX];
  uint32_t pend_head;
  uint32_t pend_cnt;
  NtPred *pred;
  NtBuf bits;
  uint8_t bit_cur;
  int bit_cnt;
  int any_diff;
  uint8_t *recipe;
  uint32_t recipe_len;
  uint32_t orig_len;
};

int nt_orig_size_bounds(uint8_t fmt, uint32_t raw_len, uint64_t *min_len,
                        uint64_t *max_len)
{
  NtFmtDesc d = nt_fmt_desc(fmt);
  uint64_t raw = raw_len;
  uint64_t flags = (raw + 7u) / 8u;
  if (!d.valid) return 0;
  if (d.kind == NT_KIND_YAZ0) {
    *min_len = 16u;
    *max_len = 16u + raw + flags;
    return 1;
  }
  if (d.kind == NT_KIND_TABLE) {
    *min_len = 16u;
    *max_len = 16u + raw + flags + 2u * (raw / 3u + 1u) +
               (uint64_t)NT_PAD_LIMIT + 16u;
    return 1;
  }
  *min_len = 4u;
  *max_len = 8u + raw + flags;
  return 1;
}

static int ntp_put_bit(NtParse *p, unsigned bit)
{
  p->bit_cur = (uint8_t)((p->bit_cur << 1) | (bit & 1u));
  p->bit_cnt++;
  if (p->bit_cnt == 8) {
    uint8_t b = p->bit_cur;
    if (nt_buf_append(&p->bits, &p->mem, &b, 1)) return -1;
    p->bit_cur = 0;
    p->bit_cnt = 0;
  }
  return 0;
}

static int ntp_put_bits(NtParse *p, uint32_t v, int n)
{
  for (int i = n - 1; i >= 0; i--) {
    if (ntp_put_bit(p, (v >> (unsigned)i) & 1u)) return -1;
  }
  return 0;
}

static int ntp_bits_finalize(NtParse *p)
{
  if (p->bit_cnt > 0) {
    uint8_t b = (uint8_t)(p->bit_cur << (8 - p->bit_cnt));
    if (nt_buf_append(&p->bits, &p->mem, &b, 1)) return -1;
    p->bit_cur = 0;
    p->bit_cnt = 0;
  }
  return 0;
}

static int ntp_put_len(NtParse *p, uint32_t len)
{
  if (len <= 17u) return ntp_put_bits(p, len - 2u, 4);
  if (ntp_put_bits(p, 0u, 4)) return -1;
  if (len <= 272u) return ntp_put_bits(p, len - 18u, 8);
  if (ntp_put_bits(p, 0xFFu, 8)) return -1;
  return ntp_put_bits(p, len - 273u, 16);
}

static int ntp_pump(NtParse *p)
{
  while (p->pend_cnt > 0) {
    uint32_t idx = p->pend_head;
    uint32_t pos = p->pend_pos[idx];
    int ready = (p->out_len == p->raw_size) ||
                ((uint64_t)pos + p->pred_max <= (uint64_t)p->out_len);
    if (!ready) break;
    if (!p->pred) {
      p->pred = nt_pred_alloc(&p->mem, p->raw, p->raw_size, p->pred_max);
      if (!p->pred) return 1;
    }
    NtPredTok pt;
    nt_pred_query(p->pred, pos, &pt);
    uint8_t okind = p->pend_kind[idx];
    uint32_t odist = p->pend_dist[idx];
    uint32_t olen = p->pend_len[idx];
    int same;
    if (okind == 0) same = (pt.len == 0);
    else same = (pt.len == olen && pt.dist == odist);
    if (same) {
      if (ntp_put_bit(p, 0)) return 1;
    } else {
      p->any_diff = 1;
      if (ntp_put_bit(p, 1)) return 1;
      if (okind == 0) {
        /* 10: explicit literal */
        if (ntp_put_bit(p, 0)) return 1;
      } else {
        if (ntp_put_bit(p, 1)) return 1;
        int same_dist = (pt.len > 0 && pt.dist == odist);
        int same_len = (pt.len > 0 && pt.len == olen);
        if (same_dist) {
          /* 110: match, distance identical to prediction, new length */
          if (ntp_put_bit(p, 0)) return 1;
          if (ntp_put_len(p, olen)) return 1;
        } else if (same_len) {
          /* 1110: match, length identical to prediction, new distance */
          if (ntp_put_bit(p, 1)) return 1;
          if (ntp_put_bit(p, 0)) return 1;
          if (ntp_put_bits(p, odist - 1u, 12)) return 1;
        } else {
          /* 1111: full match (distance and length) */
          if (ntp_put_bit(p, 1)) return 1;
          if (ntp_put_bit(p, 1)) return 1;
          if (ntp_put_bits(p, odist - 1u, 12)) return 1;
          if (ntp_put_len(p, olen)) return 1;
        }
      }
    }
    p->pend_head = (p->pend_head + 1u) % NT_PEND_MAX;
    p->pend_cnt--;
  }
  return 0;
}

static void ntp_push_pending(NtParse *p, uint32_t pos, uint8_t kind,
                             uint32_t dist, uint32_t len)
{
  uint32_t idx = (p->pend_head + p->pend_cnt) % NT_PEND_MAX;
  p->pend_pos[idx] = pos;
  p->pend_kind[idx] = kind;
  p->pend_dist[idx] = dist;
  p->pend_len[idx] = len;
  p->pend_cnt++;
}

int nt_parse_new(NtParse **out, uint8_t fmt, uint32_t max_raw, const NtMem *mem)
{
  *out = NULL;
  NtFmtDesc d = nt_fmt_desc(fmt);
  if (!d.valid) return -1;
  NtParse *p = (NtParse *)mem->alloc(mem->ud, sizeof(NtParse));
  if (!p) return -1;
  memset(p, 0, sizeof(*p));
  p->mem = *mem;
  p->fmt = fmt;
  p->kind = d.kind;
  p->max_raw = max_raw;
  p->pred_max = d.pred_max;
  *out = p;
  return 0;
}

void nt_parse_free(NtParse *p, const NtMem *mem)
{
  if (!p) return;
  if (p->raw) mem->freep(mem->ud, p->raw);
  if (p->recipe) mem->freep(mem->ud, p->recipe);
  nt_buf_free(&p->bits, mem);
  nt_pred_free(p->pred, mem);
  mem->freep(mem->ud, p);
}

int nt_parse_take(NtParse *p, NtBlock *out)
{
  if (p->state != 1) return -1;
  out->raw = p->raw;
  out->raw_len = p->raw_size;
  out->recipe = p->recipe;
  out->recipe_len = p->recipe_len;
  out->orig_len = p->orig_len;
  p->raw = NULL;
  p->recipe = NULL;
  return 0;
}

static int ntp_recipe_bits(NtParse *p, uint8_t *tail, size_t *bits_len)
{
  *tail = 0;
  *bits_len = 0;
  if (p->any_diff && ntp_bits_finalize(p)) return -1;
  if (p->bits_left > 0) {
    uint32_t mask = (1u << (unsigned)p->bits_left) - 1u;
    *tail = (uint8_t)(p->cur_flags & mask);
  }
  if (p->any_diff) *bits_len = p->bits.len;
  return 0;
}

static int ntp_build_recipe(NtParse *p, const uint8_t *src, size_t avail)
{
  uint8_t tail = 0;
  size_t bits_copy = 0;
  if (ntp_recipe_bits(p, &tail, &bits_copy)) return NT_STEP_OOM;

  uint32_t hlen = 0;
  uint32_t cgap = 0, lgap = 0;
  const uint8_t *cgap_ptr = NULL, *lgap_ptr = NULL;
  uint64_t total;
  if (p->kind == NT_KIND_LZ) {
    hlen = p->hdr_len;
    if (hlen != 4u && hlen != 8u) return NT_STEP_INVALID;
    total = (uint64_t)hlen + 6u + (uint64_t)bits_copy;
  } else {
    total = 13u + 1u + (uint64_t)bits_copy;
    if (p->kind == NT_KIND_TABLE) {
      uint64_t code_bytes = (p->tokens + 7u) / 8u;
      if (16u + code_bytes != (uint64_t)p->code_pos) return NT_STEP_INVALID;
      if (p->code_pos > p->link_off || p->link_pos > p->chunk_off)
        return NT_STEP_INVALID;
      cgap = p->link_off - p->code_pos;
      lgap = p->chunk_off - p->link_pos;
      if ((uint64_t)p->chunk_pos < (uint64_t)p->chunk_off) return NT_STEP_INVALID;
      if ((uint64_t)p->chunk_off > (uint64_t)avail) return NT_STEP_INVALID;
      cgap_ptr = src + p->code_pos;
      lgap_ptr = src + p->link_pos;
      total += 8u + (uint64_t)cgap + (uint64_t)lgap;
    }
  }
  if (total > 0xFFFFFFFFu) return NT_STEP_INVALID;

  uint8_t *rec = (uint8_t *)p->mem.alloc(p->mem.ud, (size_t)total);
  if (!rec) return NT_STEP_OOM;
  size_t w;
  if (p->kind == NT_KIND_LZ) {
    nt_put_le32(rec, p->raw_size);
    rec[4] = (uint8_t)hlen;
    memcpy(rec + 5, p->hdr + 1, hlen - 1u);
    w = 5u + (size_t)(hlen - 1u);
  } else {
    memcpy(rec, p->hdr + 4, 12);
    w = 12u;
  }
  rec[w++] = tail;
  if (p->kind == NT_KIND_TABLE) {
    nt_put_le32(rec + w, cgap);
    w += 4;
    if (cgap) { memcpy(rec + w, cgap_ptr, cgap); w += cgap; }
    nt_put_le32(rec + w, lgap);
    w += 4;
    if (lgap) { memcpy(rec + w, lgap_ptr, lgap); w += lgap; }
  }
  rec[w++] = p->any_diff ? 1u : 0u;
  if (bits_copy) {
    memcpy(rec + w, p->bits.data, bits_copy);
    w += bits_copy;
  }
  p->recipe = rec;
  p->recipe_len = (uint32_t)w;
  return NT_STEP_DONE;
}

int nt_parse_step(NtParse *p, const uint8_t *src, size_t avail, size_t *need_abs)
{
  *need_abs = 0;
  if (p->state == 1) return NT_STEP_DONE;
  if (p->state == 2) return NT_STEP_INVALID;

  if (!p->got_header) {
    uint32_t raw_size;
    uint32_t hlen = 16;
    if (p->kind == NT_KIND_LZ) {
      if (avail < 4u) { *need_abs = 4u; return NT_STEP_NEED; }
      uint8_t expb = nt_fmt_type_byte(p->fmt);
      if (!expb || src[0] != expb) { p->state = 2; return NT_STEP_INVALID; }
      uint32_t size24 = (uint32_t)src[1] | ((uint32_t)src[2] << 8) |
                        ((uint32_t)src[3] << 16);
      hlen = 4;
      raw_size = size24;
      if (p->fmt == NT_FMT_LZ11 && size24 == 0) {
        if (avail < 8u) { *need_abs = 8u; return NT_STEP_NEED; }
        raw_size = nt_get_le32(src + 4);
        hlen = 8;
      }
      if (raw_size > p->max_raw) { p->state = 2; return NT_STEP_INVALID; }
      memcpy(p->hdr, src, hlen);
      p->hdr_len = hlen;
    } else {
      if (avail < 16u) { *need_abs = 16u; return NT_STEP_NEED; }
      const uint8_t *exp = nt_fmt_magic(p->fmt);
      if (!exp || memcmp(src, exp, 4) != 0) { p->state = 2; return NT_STEP_INVALID; }
      memcpy(p->hdr, src, 16);
      raw_size = nt_get_be32(src + 4);
      if (raw_size > p->max_raw) { p->state = 2; return NT_STEP_INVALID; }
    }
    p->raw_size = raw_size;
    uint64_t minl = 0, maxl = 0;
    if (!nt_orig_size_bounds(p->fmt, raw_size, &minl, &maxl)) {
      p->state = 2;
      return NT_STEP_INVALID;
    }
    p->limit = maxl;
    if (p->kind == NT_KIND_TABLE) {
      uint32_t link_off = nt_get_be32(src + 8);
      uint32_t chunk_off = nt_get_be32(src + 12);
      if (link_off < 16u || chunk_off < link_off) {
        p->state = 2;
        return NT_STEP_INVALID;
      }
      if ((uint64_t)link_off > p->limit || (uint64_t)chunk_off > p->limit) {
        p->state = 2;
        return NT_STEP_INVALID;
      }
      p->link_off = link_off;
      p->chunk_off = chunk_off;
      p->in_pos = 16;
      p->code_pos = 16;
      p->link_pos = link_off;
      p->chunk_pos = chunk_off;
    } else {
      uint32_t start = (p->kind == NT_KIND_LZ) ? hlen : 16u;
      p->in_pos = start;
      p->code_pos = start;
    }
    if (raw_size > 0) {
      p->raw = (uint8_t *)p->mem.alloc(p->mem.ud, raw_size);
      if (!p->raw) return NT_STEP_OOM;
    }
    p->got_header = 1;
  }

  for (;;) {
    if (p->out_len == p->raw_size) {
      if (p->pend_cnt > 0 && ntp_pump(p)) return NT_STEP_OOM;
      size_t orig_end = (p->kind == NT_KIND_TABLE) ? (size_t)p->chunk_pos
                                                   : (size_t)p->in_pos;
      if ((uint64_t)orig_end > p->limit) { p->state = 2; return NT_STEP_INVALID; }
      if (avail < orig_end) { *need_abs = orig_end; return NT_STEP_NEED; }
      if (!p->recipe) {
        int st = ntp_build_recipe(p, src, avail);
        if (st != NT_STEP_DONE) {
          if (st == NT_STEP_INVALID) p->state = 2;
          return st;
        }
        p->orig_len = (uint32_t)orig_end;
      }
      p->state = 1;
      return NT_STEP_DONE;
    }

    int is_table = (p->kind == NT_KIND_TABLE);
    if (p->bits_left == 0) {
      uint32_t fp = is_table ? p->code_pos : p->in_pos;
      if (is_table && fp >= p->link_off) { p->state = 2; return NT_STEP_INVALID; }
      if (avail < (size_t)fp + 1u) { *need_abs = (size_t)fp + 1u; return NT_STEP_NEED; }
      p->cur_flags = src[fp];
      if (is_table) p->code_pos++;
      else p->in_pos++;
      p->bits_left = 8;
    }
    unsigned bit = (p->cur_flags >> (unsigned)(p->bits_left - 1)) & 1u;
    uint32_t remaining = p->raw_size - p->out_len;
    int is_lit = (p->kind == NT_KIND_LZ) ? (bit == 0u) : (bit != 0u);

    if (is_lit) {
      uint32_t bp = is_table ? p->chunk_pos : p->in_pos;
      if (avail < (size_t)bp + 1u) { *need_abs = (size_t)bp + 1u; return NT_STEP_NEED; }
      uint32_t old = p->out_len;
      p->raw[old] = src[bp];
      p->out_len = old + 1u;
      if (is_table) p->chunk_pos++;
      else p->in_pos++;
      p->bits_left--;
      p->tokens++;
      if (p->pend_cnt < NT_PEND_MAX)
        ntp_push_pending(p, old, 0, 0, 0);
      if (ntp_pump(p)) return NT_STEP_OOM;
      continue;
    }

    uint32_t dist = 0, len = 0;
    uint32_t np_in = p->in_pos, np_link = p->link_pos, np_chunk = p->chunk_pos;
    if (p->kind == NT_KIND_LZ) {
      if (avail < (size_t)p->in_pos + 2u) {
        *need_abs = (size_t)p->in_pos + 2u;
        return NT_STEP_NEED;
      }
      uint8_t b0 = src[p->in_pos];
      uint8_t b1 = src[p->in_pos + 1u];
      if (p->fmt == NT_FMT_LZ10) {
        len = (uint32_t)(b0 >> 4) + 3u;
        dist = ((((uint32_t)b0 & 0x0Fu) << 8) | (uint32_t)b1) + 1u;
        np_in = p->in_pos + 2u;
      } else {
        uint32_t top = b0 >> 4;
        uint32_t total = (top == 0) ? 3u : (top == 1) ? 4u : 2u;
        if (avail < (size_t)p->in_pos + total) {
          *need_abs = (size_t)p->in_pos + total;
          return NT_STEP_NEED;
        }
        if (total == 2u) {
          len = top + 1u;
          dist = ((((uint32_t)b0 & 0x0Fu) << 8) | (uint32_t)b1) + 1u;
        } else if (total == 3u) {
          uint8_t b2 = src[p->in_pos + 2u];
          len = ((((uint32_t)b0 & 0x0Fu) << 4) | (uint32_t)(b1 >> 4)) + 0x11u;
          dist = ((((uint32_t)b1 & 0x0Fu) << 8) | (uint32_t)b2) + 1u;
        } else {
          uint8_t b2 = src[p->in_pos + 2u];
          uint8_t b3 = src[p->in_pos + 3u];
          len = ((((uint32_t)b0 & 0x0Fu) << 12) | ((uint32_t)b1 << 4) |
                 ((uint32_t)b2 >> 4)) + 0x111u;
          dist = ((((uint32_t)b2 & 0x0Fu) << 8) | (uint32_t)b3) + 1u;
        }
        np_in = p->in_pos + total;
      }
    } else if (p->kind == NT_KIND_YAZ0) {
      if (avail < (size_t)p->in_pos + 2u) {
        *need_abs = (size_t)p->in_pos + 2u;
        return NT_STEP_NEED;
      }
      uint8_t b0 = src[p->in_pos];
      uint8_t b1 = src[p->in_pos + 1u];
      uint32_t nib = b0 >> 4;
      uint32_t total = nib ? 2u : 3u;
      if (avail < (size_t)p->in_pos + total) {
        *need_abs = (size_t)p->in_pos + total;
        return NT_STEP_NEED;
      }
      dist = ((((uint32_t)b0 & 0x0Fu) << 8) | (uint32_t)b1) + 1u;
      len = nib ? (nib + 2u) : ((uint32_t)src[p->in_pos + 2u] + 18u);
      np_in = p->in_pos + total;
    } else {
      if (p->link_pos + 2u > p->chunk_off) { p->state = 2; return NT_STEP_INVALID; }
      if (avail < (size_t)p->link_pos + 2u) {
        *need_abs = (size_t)p->link_pos + 2u;
        return NT_STEP_NEED;
      }
      uint16_t word = (uint16_t)(((uint16_t)src[p->link_pos] << 8) |
                                 (uint16_t)src[p->link_pos + 1u]);
      uint32_t nib = (uint32_t)word >> 12;
      size_t need2 = (size_t)p->link_pos + 2u;
      if (nib == 0 && need2 < (size_t)p->chunk_pos + 1u)
        need2 = (size_t)p->chunk_pos + 1u;
      if (avail < need2) { *need_abs = need2; return NT_STEP_NEED; }
      dist = ((uint32_t)word & 0x0FFFu) + 1u;
      len = nib ? (nib + 2u) : ((uint32_t)src[p->chunk_pos] + 18u);
      np_link = p->link_pos + 2u;
      if (nib == 0) np_chunk = p->chunk_pos + 1u;
    }
    if (dist > p->out_len || len > remaining) { p->state = 2; return NT_STEP_INVALID; }
    uint32_t old = p->out_len;
    uint32_t from = old - dist;
    for (uint32_t k = 0; k < len; k++) p->raw[old + k] = p->raw[from + k];
    p->out_len = old + len;
    p->in_pos = np_in;
    p->link_pos = np_link;
    p->chunk_pos = np_chunk;
    p->bits_left--;
    p->tokens++;
    if (p->pend_cnt < NT_PEND_MAX)
      ntp_push_pending(p, old, 1, dist, len);
    if (ntp_pump(p)) return NT_STEP_OOM;
  }
}

/* ------------------------------------------------------------------------- */
/* Rebuild original compressed block from raw + recipe                       */
/* ------------------------------------------------------------------------- */

typedef struct {
  const uint8_t *p;
  size_t nbits;
  size_t pos;
} NtBitReader;

static int ntb_bit(NtBitReader *b, unsigned *out)
{
  if (b->pos >= b->nbits) return 0;
  *out = (unsigned)((b->p[b->pos >> 3] >> (7u - (unsigned)(b->pos & 7u))) & 1u);
  b->pos++;
  return 1;
}

static int ntb_bits(NtBitReader *b, int n, uint32_t *out)
{
  uint32_t v = 0;
  for (int i = 0; i < n; i++) {
    unsigned bit;
    if (!ntb_bit(b, &bit)) return 0;
    v = (v << 1) | bit;
  }
  *out = v;
  return 1;
}

static int ntb_read_len(NtBitReader *b, uint32_t *len)
{
  uint32_t nib, extra;
  if (!ntb_bits(b, 4, &nib)) return 0;
  if (nib == 0) {
    if (!ntb_bits(b, 8, &extra)) return 0;
    if (extra == 0xFFu) {
      uint32_t hi;
      if (!ntb_bits(b, 16, &hi)) return 0;
      *len = hi + 273u;
    } else {
      *len = extra + 18u;
    }
  } else {
    *len = nib + 2u;
  }
  return 1;
}

static int ntb_check_tail(const NtBitReader *b)
{
  size_t need_bytes = (b->pos + 7u) / 8u;
  if (b->nbits != need_bytes * 8u) return 0;
  for (size_t i = b->pos; i < b->nbits; i++) {
    if ((b->p[i >> 3] >> (7u - (unsigned)(i & 7u))) & 1u) return 0;
  }
  return 1;
}

static int ntr_next_token(NtBitReader *br, uint8_t mode, const NtPredTok *pt,
                          int *kind, uint32_t *dist, uint32_t *len)
{
  *kind = 0;
  *dist = 0;
  *len = 0;
  if (mode == 0u) {
    if (pt->len > 0) { *kind = 1; *dist = pt->dist; *len = pt->len; }
    return 1;
  }
  unsigned b0;
  if (!ntb_bit(br, &b0)) return 0;
  if (b0 == 0) {
    if (pt->len > 0) { *kind = 1; *dist = pt->dist; *len = pt->len; }
    return 1;
  }
  unsigned b1;
  if (!ntb_bit(br, &b1)) return 0;
  if (b1 == 0) {
    *kind = 0; /* 10: explicit literal */
    return 1;
  }
  unsigned b2;
  if (!ntb_bit(br, &b2)) return 0;
  if (b2 == 0) {
    /* 110: same distance as prediction, explicit length */
    if (pt->len == 0) return 0;
    *dist = pt->dist;
    if (!ntb_read_len(br, len)) return 0;
  } else {
    unsigned b3;
    if (!ntb_bit(br, &b3)) return 0;
    if (b3 == 0) {
      /* 1110: same length as prediction, explicit distance */
      if (pt->len == 0) return 0;
      uint32_t v;
      if (!ntb_bits(br, 12, &v)) return 0;
      *dist = v + 1u;
      *len = pt->len;
    } else {
      /* 1111: explicit distance and length */
      uint32_t v;
      if (!ntb_bits(br, 12, &v)) return 0;
      *dist = v + 1u;
      if (!ntb_read_len(br, len)) return 0;
    }
  }
  *kind = 1;
  return 1;
}

static int ntr_match_ok(const uint8_t *raw, size_t raw_len, uint32_t pos,
                        uint32_t dist, uint32_t len, uint32_t max_len)
{
  if (dist == 0 || (uint64_t)dist > pos || len < 3u || len > max_len ||
      (uint64_t)len > (uint64_t)(raw_len - pos))
    return 0;
  for (uint32_t k = 0; k < len; k++) {
    if (raw[pos + k] != raw[pos - dist + k]) return 0;
  }
  return 1;
}

typedef struct {
  uint8_t fmt;
  uint8_t kind;
  int lit_flag; /* 1 when a literal sets its flag bit (Yaz0/Yay0/MIO0) */
  const NtMem *mem;
  NtBuf *out;
  NtBuf *codes;
  NtBuf *links;
  NtBuf *chunks;
  uint8_t tail_bits;
  uint8_t flags;
  int fbits;
  size_t flag_pos;
  uint64_t tokens;
} NtReb;

static NtBuf *ntr_flag_buf(NtReb *r)
{
  return (r->kind == NT_KIND_TABLE) ? r->codes : r->out;
}

static int ntr_begin_flag(NtReb *r)
{
  if (r->fbits == 0) {
    NtBuf *fb = ntr_flag_buf(r);
    uint8_t zero = 0;
    if (nt_buf_append(fb, r->mem, &zero, 1)) return -1;
    r->flag_pos = fb->len - 1u;
    r->flags = 0;
  }
  return 0;
}

static void ntr_store_flag(NtReb *r)
{
  NtBuf *fb = ntr_flag_buf(r);
  fb->data[r->flag_pos] = r->flags;
}

static int ntr_emit_lit(NtReb *r, uint8_t byte)
{
  if (ntr_begin_flag(r)) return -1;
  if (r->lit_flag) r->flags |= (uint8_t)(0x80u >> (unsigned)r->fbits);
  NtBuf *dst = (r->kind == NT_KIND_TABLE) ? r->chunks : r->out;
  if (nt_buf_append(dst, r->mem, &byte, 1)) return -1;
  r->fbits++;
  if (r->fbits == 8) {
    ntr_store_flag(r);
    r->fbits = 0;
  }
  return 0;
}

static int ntr_emit_match(NtReb *r, uint32_t dist, uint32_t len)
{
  if (ntr_begin_flag(r)) return -1;
  if (!r->lit_flag) r->flags |= (uint8_t)(0x80u >> (unsigned)r->fbits);
  uint32_t dm = dist - 1u;
  if (r->kind == NT_KIND_LZ) {
    uint8_t mb[4];
    size_t mlen;
    if (r->fmt == NT_FMT_LZ10) {
      mb[0] = (uint8_t)(((len - 3u) << 4) | ((dm >> 8) & 0x0Fu));
      mb[1] = (uint8_t)(dm & 0xFFu);
      mlen = 2;
    } else if (len <= 16u) {
      mb[0] = (uint8_t)(((len - 1u) << 4) | ((dm >> 8) & 0x0Fu));
      mb[1] = (uint8_t)(dm & 0xFFu);
      mlen = 2;
    } else if (len <= 272u) {
      uint32_t x = len - 0x11u;
      mb[0] = (uint8_t)(x >> 4);
      mb[1] = (uint8_t)(((x & 0x0Fu) << 4) | ((dm >> 8) & 0x0Fu));
      mb[2] = (uint8_t)(dm & 0xFFu);
      mlen = 3;
    } else {
      uint32_t y = len - 0x111u;
      mb[0] = (uint8_t)(0x10u | ((y >> 12) & 0x0Fu));
      mb[1] = (uint8_t)((y >> 4) & 0xFFu);
      mb[2] = (uint8_t)(((y & 0x0Fu) << 4) | ((dm >> 8) & 0x0Fu));
      mb[3] = (uint8_t)(dm & 0xFFu);
      mlen = 4;
    }
    if (nt_buf_append(r->out, r->mem, mb, mlen)) return -1;
  } else if (r->kind == NT_KIND_YAZ0) {
    uint8_t mb[3];
    size_t mlen;
    if (len >= 18u) {
      mb[0] = (uint8_t)((dm >> 8) & 0x0Fu);
      mb[1] = (uint8_t)(dm & 0xFFu);
      mb[2] = (uint8_t)(len - 18u);
      mlen = 3;
    } else {
      mb[0] = (uint8_t)(((len - 2u) << 4) | ((dm >> 8) & 0x0Fu));
      mb[1] = (uint8_t)(dm & 0xFFu);
      mlen = 2;
    }
    if (nt_buf_append(r->out, r->mem, mb, mlen)) return -1;
  } else {
    uint8_t lb[2];
    uint16_t word;
    if (len >= 18u) {
      word = (uint16_t)(dm & 0x0FFFu);
      lb[0] = (uint8_t)(word >> 8);
      lb[1] = (uint8_t)(word & 0xFFu);
      if (nt_buf_append(r->links, r->mem, lb, 2)) return -1;
      uint8_t eb = (uint8_t)(len - 18u);
      if (nt_buf_append(r->chunks, r->mem, &eb, 1)) return -1;
    } else {
      word = (uint16_t)(((len - 2u) << 12) | (dm & 0x0FFFu));
      lb[0] = (uint8_t)(word >> 8);
      lb[1] = (uint8_t)(word & 0xFFu);
      if (nt_buf_append(r->links, r->mem, lb, 2)) return -1;
    }
  }
  r->fbits++;
  if (r->fbits == 8) {
    ntr_store_flag(r);
    r->fbits = 0;
  }
  return 0;
}

static int ntr_finish_flags(NtReb *r)
{
  if (r->fbits > 0) {
    uint32_t mask = (1u << (unsigned)(8 - r->fbits)) - 1u;
    if (((uint32_t)r->tail_bits & ~mask) != 0) return 0;
    NtBuf *fb = ntr_flag_buf(r);
    fb->data[r->flag_pos] = (uint8_t)(r->flags | r->tail_bits);
  } else if (r->tail_bits != 0) {
    return 0;
  }
  return 1;
}

int nt_rebuild(uint8_t fmt, const uint8_t *raw, size_t raw_len,
               const uint8_t *recipe, size_t recipe_len,
               uint32_t expected_orig_len, const NtMem *mem, NtBuf *out)
{
  NtFmtDesc d = nt_fmt_desc(fmt);
  if (!d.valid) return NT_REBUILD_BAD;
  if (raw_len > 0xFFFFFFFFu) return NT_REBUILD_BAD;
  if ((raw_len > 0 && !raw) || !recipe || recipe_len < d.recipe_min)
    return NT_REBUILD_BAD;

  uint32_t raw_size;
  uint8_t tail_bits;
  uint8_t mode;
  uint8_t hlen = 0;
  uint32_t link_off = 0, chunk_off = 0;
  uint32_t code_gap_len = 0, link_gap_len = 0;
  const uint8_t *code_gap = NULL;
  const uint8_t *link_gap = NULL;
  const uint8_t *bits;
  size_t bits_len;
  size_t idx = 0;

  if (d.kind == NT_KIND_LZ) {
    raw_size = nt_get_le32(recipe);
    if ((uint64_t)raw_size != (uint64_t)raw_len) return NT_REBUILD_BAD;
    hlen = recipe[4];
    if (fmt == NT_FMT_LZ10) {
      if (hlen != 4u) return NT_REBUILD_BAD;
    } else {
      if (hlen != 4u && hlen != 8u) return NT_REBUILD_BAD;
    }
    if ((size_t)hlen + 6u > recipe_len) return NT_REBUILD_BAD;
    if (hlen == 4u) {
      if (raw_size > 0xFFFFFFu) return NT_REBUILD_BAD;
      uint32_t hsz = (uint32_t)recipe[5] | ((uint32_t)recipe[6] << 8) |
                     ((uint32_t)recipe[7] << 16);
      if (hsz != raw_size) return NT_REBUILD_BAD;
    } else {
      if (recipe[5] != 0 || recipe[6] != 0 || recipe[7] != 0)
        return NT_REBUILD_BAD;
      if (nt_get_le32(recipe + 8) != raw_size) return NT_REBUILD_BAD;
    }
    tail_bits = recipe[hlen + 4u];
    mode = recipe[hlen + 5u];
    if (mode > 1u) return NT_REBUILD_BAD;
    bits = recipe + (size_t)hlen + 6u;
    bits_len = recipe_len - ((size_t)hlen + 6u);
    if (mode == 0u && bits_len != 0u) return NT_REBUILD_BAD;
  } else {
    raw_size = nt_get_be32(recipe);
    if ((uint64_t)raw_size != (uint64_t)raw_len) return NT_REBUILD_BAD;
    tail_bits = recipe[12];
    idx = 13;
    if (d.kind == NT_KIND_TABLE) {
      link_off = nt_get_be32(recipe + 4);
      chunk_off = nt_get_be32(recipe + 8);
      if (link_off < 16u || chunk_off < link_off) return NT_REBUILD_BAD;
      if (idx + 4u > recipe_len) return NT_REBUILD_BAD;
      code_gap_len = nt_get_le32(recipe + idx);
      idx += 4;
      if ((uint64_t)code_gap_len > (uint64_t)(recipe_len - idx))
        return NT_REBUILD_BAD;
      code_gap = recipe + idx;
      idx += code_gap_len;
      if (idx + 4u > recipe_len) return NT_REBUILD_BAD;
      link_gap_len = nt_get_le32(recipe + idx);
      idx += 4;
      if ((uint64_t)link_gap_len > (uint64_t)(recipe_len - idx))
        return NT_REBUILD_BAD;
      link_gap = recipe + idx;
      idx += link_gap_len;
    }
    if (idx >= recipe_len) return NT_REBUILD_BAD;
    mode = recipe[idx++];
    if (mode > 1u) return NT_REBUILD_BAD;
    bits = recipe + idx;
    bits_len = recipe_len - idx;
    if (mode == 0u && bits_len != 0u) return NT_REBUILD_BAD;
  }

  uint64_t minl = 0, maxl = 0;
  if (!nt_orig_size_bounds(fmt, (uint32_t)raw_len, &minl, &maxl))
    return NT_REBUILD_BAD;
  if ((uint64_t)expected_orig_len < minl || (uint64_t)expected_orig_len > maxl)
    return NT_REBUILD_BAD;
  if (d.kind == NT_KIND_LZ && expected_orig_len < (uint32_t)hlen)
    return NT_REBUILD_BAD;

  NtBitReader br;
  br.p = bits;
  br.nbits = bits_len * 8u;
  br.pos = 0;

  out->len = 0;
  if (nt_buf_reserve(out, mem, expected_orig_len)) {
    nt_buf_free(out, mem);
    return NT_REBUILD_OOM;
  }

  NtPred *pr = NULL;
  NtBuf codes = {0}, links = {0}, chunks = {0};
  int rc = NT_REBUILD_BAD;
  if (raw_len > 0) {
    pr = nt_pred_alloc(mem, raw, (uint32_t)raw_len, d.pred_max);
    if (!pr) { rc = NT_REBUILD_OOM; goto done; }
  }

  if (d.kind == NT_KIND_LZ) {
    uint8_t typeb = nt_fmt_type_byte(fmt);
    if (!typeb || nt_buf_append(out, mem, &typeb, 1) ||
        nt_buf_append(out, mem, recipe + 5, hlen - 1u)) {
      rc = (!typeb) ? NT_REBUILD_BAD : NT_REBUILD_OOM;
      goto done;
    }
  } else {
    const uint8_t *magic = nt_fmt_magic(fmt);
    if (!magic || nt_buf_append(out, mem, magic, 4) ||
        nt_buf_append(out, mem, recipe, 12)) {
      rc = (!magic) ? NT_REBUILD_BAD : NT_REBUILD_OOM;
      goto done;
    }
  }

  NtReb r;
  memset(&r, 0, sizeof(r));
  r.fmt = fmt;
  r.kind = d.kind;
  r.lit_flag = (d.kind != NT_KIND_LZ);
  r.mem = mem;
  r.out = out;
  r.codes = &codes;
  r.links = &links;
  r.chunks = &chunks;
  r.tail_bits = tail_bits;

  uint32_t pos = 0;
  while (pos < raw_len) {
    NtPredTok pt;
    pt.dist = 0;
    pt.len = 0;
    if (pr) nt_pred_query(pr, pos, &pt);
    int kind = 0;
    uint32_t dist = 0, len = 0;
    if (!ntr_next_token(&br, mode, &pt, &kind, &dist, &len)) goto done;
    if (kind) {
      if (!ntr_match_ok(raw, raw_len, pos, dist, len, d.token_max)) goto done;
      if (ntr_emit_match(&r, dist, len)) { rc = NT_REBUILD_OOM; goto done; }
      pos += len;
    } else {
      if (ntr_emit_lit(&r, raw[pos])) { rc = NT_REBUILD_OOM; goto done; }
      pos++;
    }
    r.tokens++;
  }
  if (!ntr_finish_flags(&r)) goto done;
  if (mode == 1u && !ntb_check_tail(&br)) goto done;

  if (d.kind == NT_KIND_TABLE) {
    uint64_t code_bytes = (r.tokens + 7u) / 8u;
    if (codes.len != (size_t)code_bytes) goto done;
    if ((uint64_t)16u + codes.len + code_gap_len != (uint64_t)link_off)
      goto done;
    if ((uint64_t)link_off + links.len + link_gap_len != (uint64_t)chunk_off)
      goto done;
    if (nt_buf_append(out, mem, codes.data, codes.len) ||
        nt_buf_append(out, mem, code_gap, code_gap_len) ||
        nt_buf_append(out, mem, links.data, links.len) ||
        nt_buf_append(out, mem, link_gap, link_gap_len) ||
        nt_buf_append(out, mem, chunks.data, chunks.len)) {
      rc = NT_REBUILD_OOM;
      goto done;
    }
  }
  if (out->len != (size_t)expected_orig_len) goto done;
  rc = NT_REBUILD_OK;

done:
  nt_pred_free(pr, mem);
  nt_buf_free(&codes, mem);
  nt_buf_free(&links, mem);
  nt_buf_free(&chunks, mem);
  if (rc != NT_REBUILD_OK) nt_buf_free(out, mem);
  return rc;
}
