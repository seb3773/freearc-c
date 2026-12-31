/*
 * BC6H / BC7 reversible precompression.
 *
 * DDSP v1 requires the transformed payload to keep the raw length
 * (num_blocks * 16). The layout is therefore:
 *
 *   [mode encodings in original block order]
 *   [for each mode: remaining bits of every block of that mode]
 *
 * Mode encodings use the format's own prefix (BC7 unary, BC6H 2-or-5 bits),
 * so the decoder can recover the grouping without extra side data.
 *
 * MODE_BYTES  : 16 byte-planes, no bit parsing.
 * MODE_SPLIT  : mode stream + per-mode bit-planes of the remaining bits.
 * MODE_DELTA  : byte-aligned streams. Mode is one byte per block. Endpoints
 *               are folded with p-bits when present, predicted in 2D, then
 *               decorrelated as G, R-G, B-G. Indices are packed to bytes and
 *               XOR-predicted from the same-mode neighbour. The payload may
 *               be longer than the raw blocks; DDSP v2 stores that length.
 *
 * Reserved / invalid modes stay reversible: their leftover bits are stored
 * as bit-planes and the original mode prefix is preserved.
 */

#include "bc6h_bits.h"

#define BC67_MAX_GROUPS 32

typedef struct BitBuf {
  uint8_t *buf;
  size_t cap_bits;
  size_t pos;
  int error;
} BitBuf;

static uint32_t bc67_getbit(const uint8_t *blk, int bit) {
  return (uint32_t)((blk[bit >> 3] >> (bit & 7)) & 1u);
}

static void bc67_setbit(uint8_t *blk, int bit, uint32_t v) {
  uint8_t mask = (uint8_t)(1u << (bit & 7));
  if (v)
    blk[bit >> 3] = (uint8_t)(blk[bit >> 3] | mask);
  else
    blk[bit >> 3] = (uint8_t)(blk[bit >> 3] & (uint8_t)~mask);
}

static uint32_t bc67_getbits(const uint8_t *blk, int start, int n) {
  uint32_t v = 0;
  int i;
  for (i = 0; i < n; i++)
    v |= bc67_getbit(blk, start + i) << i;
  return v;
}

static void bc67_setbits(uint8_t *blk, int start, int n, uint32_t v) {
  int i;
  for (i = 0; i < n; i++)
    bc67_setbit(blk, start + i, (v >> i) & 1u);
}

static void bb_init_w(BitBuf *b, uint8_t *buf, size_t nbytes) {
  b->buf = buf;
  b->cap_bits = nbytes * 8u;
  b->pos = 0;
  b->error = 0;
  memset(buf, 0, nbytes);
}

static void bb_init_r(BitBuf *b, const uint8_t *buf, size_t nbytes) {
  b->buf = (uint8_t *)buf;
  b->cap_bits = nbytes * 8u;
  b->pos = 0;
  b->error = 0;
}

static void bb_put(BitBuf *b, uint32_t v, int n) {
  int i;
  if (n <= 0)
    return;
  if (b->pos + (size_t)n > b->cap_bits) {
    b->error = 1;
    return;
  }
  for (i = 0; i < n; i++) {
    if ((v >> i) & 1u)
      b->buf[b->pos >> 3] |= (uint8_t)(1u << (b->pos & 7u));
    b->pos++;
  }
}

static uint32_t bb_get(BitBuf *b, int n) {
  uint32_t v = 0;
  int i;
  if (n <= 0)
    return 0;
  if (b->pos + (size_t)n > b->cap_bits) {
    b->error = 1;
    return 0;
  }
  for (i = 0; i < n; i++) {
    v |= bc67_getbit(b->buf, (int)b->pos) << i;
    b->pos++;
  }
  return v;
}

static int bc7_decode_mode(const uint8_t *blk, int *mode, int *mlen) {
  int i;
  for (i = 0; i < 8; i++) {
    if (bc67_getbit(blk, i)) {
      *mode = i;
      *mlen = i + 1;
      return 1;
    }
  }
  *mode = 8;
  *mlen = 8;
  return 1;
}

static int bc6h_decode_mode(const uint8_t *blk, int *mode, int *mlen) {
  int m2 = (int)(blk[0] & 3u);
  if (m2 < 2) {
    *mode = m2;
    *mlen = 2;
    return 1;
  }
  *mode = (int)(blk[0] & 31u);
  *mlen = 5;
  return 1;
}

static int bc67_decode_mode(int bc, const uint8_t *blk, int *mode, int *mlen) {
  if (bc == BC_BC7)
    return bc7_decode_mode(blk, mode, mlen);
  return bc6h_decode_mode(blk, mode, mlen);
}

static int bc67_mode_len_known(int bc, int mode) {
  if (bc == BC_BC7) {
    if (mode >= 0 && mode <= 7)
      return mode + 1;
    return 8;
  }
  return (mode == 0 || mode == 1) ? 2 : 5;
}

static void bc67_write_mode_prefix(int bc, int mode, uint8_t *blk) {
  int mlen = bc67_mode_len_known(bc, mode);
  memset(blk, 0, 16);
  if (bc == BC_BC7) {
    if (mode >= 0 && mode <= 7)
      bc67_setbit(blk, mode, 1);
    return;
  }
  bc67_setbits(blk, 0, mlen, (uint32_t)mode);
}

/* ---- BC7 field layout --------------------------------------------------- */

typedef struct Bc7ModeInfo {
  uint8_t mlen, ns, pb, rb, isb, cb, ab, epb, spb, ib, ib2;
} Bc7ModeInfo;

static const Bc7ModeInfo BC7_INFO[8] = {
    {1, 3, 4, 0, 0, 4, 0, 1, 0, 3, 0}, {2, 2, 6, 0, 0, 6, 0, 0, 1, 3, 0},
    {3, 3, 6, 0, 0, 5, 0, 0, 0, 2, 0}, {4, 2, 6, 0, 0, 7, 0, 1, 0, 2, 0},
    {5, 1, 0, 2, 1, 5, 6, 0, 0, 2, 3}, {6, 1, 0, 2, 0, 7, 8, 0, 0, 2, 2},
    {7, 1, 0, 0, 0, 7, 7, 1, 0, 4, 0}, {8, 2, 6, 0, 0, 5, 5, 1, 0, 2, 0},
};

static int bc7_ib_bits(const Bc7ModeInfo *m) { return 16 * (int)m->ib - (int)m->ns; }
static int bc7_ib2_bits(const Bc7ModeInfo *m) {
  return m->ib2 ? (16 * (int)m->ib2 - (int)m->ns) : 0;
}

typedef struct Bc7Fields {
  uint16_t pb, rb, isb;
  uint16_t ep[4][6]; /* [channel RGBA][endpoint] */
  uint16_t epb[6];
  uint16_t spb[3];
  uint8_t idx[8];
  uint8_t idx2[8];
  int idx_bits, idx2_bits;
} Bc7Fields;

static void bc7_extract(int mode, const uint8_t *blk, Bc7Fields *f) {
  const Bc7ModeInfo *m = &BC7_INFO[mode];
  int pos = (int)m->mlen;
  int ch, e, nend, i;
  memset(f, 0, sizeof(*f));
  f->idx_bits = bc7_ib_bits(m);
  f->idx2_bits = bc7_ib2_bits(m);
  if (m->pb)
    f->pb = (uint16_t)bc67_getbits(blk, pos, m->pb), pos += m->pb;
  if (m->rb)
    f->rb = (uint16_t)bc67_getbits(blk, pos, m->rb), pos += m->rb;
  if (m->isb)
    f->isb = (uint16_t)bc67_getbits(blk, pos, m->isb), pos += m->isb;
  nend = 2 * (int)m->ns;
  for (ch = 0; ch < 3; ch++) {
    for (e = 0; e < nend; e++) {
      f->ep[ch][e] = (uint16_t)bc67_getbits(blk, pos, m->cb);
      pos += m->cb;
    }
  }
  if (m->ab) {
    for (e = 0; e < nend; e++) {
      f->ep[3][e] = (uint16_t)bc67_getbits(blk, pos, m->ab);
      pos += m->ab;
    }
  }
  if (m->epb) {
    for (e = 0; e < nend; e++) {
      f->epb[e] = (uint16_t)bc67_getbit(blk, pos);
      pos += 1;
    }
  }
  if (m->spb) {
    for (e = 0; e < (int)m->ns; e++) {
      f->spb[e] = (uint16_t)bc67_getbit(blk, pos);
      pos += 1;
    }
  }
  for (i = 0; i < f->idx_bits; i++)
    bc67_setbit(f->idx, i, bc67_getbit(blk, pos + i));
  pos += f->idx_bits;
  for (i = 0; i < f->idx2_bits; i++)
    bc67_setbit(f->idx2, i, bc67_getbit(blk, pos + i));
}

static void bc7_insert(int mode, const Bc7Fields *f, uint8_t *blk) {
  const Bc7ModeInfo *m = &BC7_INFO[mode];
  int pos = (int)m->mlen;
  int ch, e, nend, i;
  bc67_write_mode_prefix(BC_BC7, mode, blk);
  if (m->pb)
    bc67_setbits(blk, pos, m->pb, f->pb), pos += m->pb;
  if (m->rb)
    bc67_setbits(blk, pos, m->rb, f->rb), pos += m->rb;
  if (m->isb)
    bc67_setbits(blk, pos, m->isb, f->isb), pos += m->isb;
  nend = 2 * (int)m->ns;
  for (ch = 0; ch < 3; ch++) {
    for (e = 0; e < nend; e++) {
      bc67_setbits(blk, pos, m->cb, f->ep[ch][e]);
      pos += m->cb;
    }
  }
  if (m->ab) {
    for (e = 0; e < nend; e++) {
      bc67_setbits(blk, pos, m->ab, f->ep[3][e]);
      pos += m->ab;
    }
  }
  if (m->epb) {
    for (e = 0; e < nend; e++) {
      bc67_setbit(blk, pos, f->epb[e]);
      pos += 1;
    }
  }
  if (m->spb) {
    for (e = 0; e < (int)m->ns; e++) {
      bc67_setbit(blk, pos, f->spb[e]);
      pos += 1;
    }
  }
  for (i = 0; i < f->idx_bits; i++)
    bc67_setbit(blk, pos + i, bc67_getbit(f->idx, i));
  pos += f->idx_bits;
  for (i = 0; i < f->idx2_bits; i++)
    bc67_setbit(blk, pos + i, bc67_getbit(f->idx2, i));
}

/* ---- grouping ----------------------------------------------------------- */

static int bc67_build_groups(int bc, const uint8_t *src, uint32_t n, uint8_t *modes,
                             uint8_t *mlens, uint32_t *counts, uint32_t *order) {
  uint32_t i, cursor[BC67_MAX_GROUPS];
  uint32_t g, base;
  memset(counts, 0, BC67_MAX_GROUPS * sizeof(uint32_t));
  for (i = 0; i < n; i++) {
    int mode = 0, mlen = 0;
    bc67_decode_mode(bc, src + (size_t)i * 16u, &mode, &mlen);
    if (mode < 0 || mode >= BC67_MAX_GROUPS)
      return -1;
    modes[i] = (uint8_t)mode;
    mlens[i] = (uint8_t)mlen;
    counts[mode]++;
  }
  base = 0;
  for (g = 0; g < BC67_MAX_GROUPS; g++) {
    cursor[g] = base;
    base += counts[g];
  }
  for (i = 0; i < n; i++) {
    int mode = modes[i];
    order[cursor[mode]++] = i;
  }
  return 0;
}

static void bc67_write_mode_stream(int bc, BitBuf *w, const uint8_t *modes,
                                  const uint8_t *mlens, uint32_t n) {
  uint32_t i;
  for (i = 0; i < n; i++) {
    int mode = modes[i];
    int mlen = mlens[i];
    if (bc == BC_BC7) {
      if (mode >= 0 && mode <= 7)
        bb_put(w, 1u << mode, mlen);
      else
        bb_put(w, 0, 8);
    } else {
      bb_put(w, (uint32_t)mode, mlen);
    }
  }
}

static int bc67_read_mode_stream(int bc, BitBuf *r, uint8_t *modes, uint8_t *mlens,
                                uint32_t *counts, uint32_t n) {
  uint32_t i;
  memset(counts, 0, BC67_MAX_GROUPS * sizeof(uint32_t));
  for (i = 0; i < n; i++) {
    int mode, mlen;
    if (bc == BC_BC7) {
      int b, found = 0;
      mode = 8;
      mlen = 8;
      for (b = 0; b < 8; b++) {
        if (bb_get(r, 1)) {
          mode = b;
          mlen = b + 1;
          found = 1;
          break;
        }
      }
      (void)found;
    } else {
      uint32_t m2 = bb_get(r, 2);
      if (m2 < 2u) {
        mode = (int)m2;
        mlen = 2;
      } else {
        mode = (int)(m2 | (bb_get(r, 3) << 2));
        mlen = 5;
      }
    }
    if (r->error || mode < 0 || mode >= BC67_MAX_GROUPS)
      return -1;
    modes[i] = (uint8_t)mode;
    mlens[i] = (uint8_t)mlen;
    counts[mode]++;
  }
  return 0;
}

static void bc67_fill_order(const uint8_t *modes, const uint32_t *counts, uint32_t n,
                            uint32_t *order) {
  uint32_t cursor[BC67_MAX_GROUPS];
  uint32_t g, base = 0, i;
  for (g = 0; g < BC67_MAX_GROUPS; g++) {
    cursor[g] = base;
    base += counts[g];
  }
  for (i = 0; i < n; i++)
    order[cursor[modes[i]]++] = i;
}

/* Bit-plane transpose of remaining bits for one mode group. */
static void bc67_put_bitplanes(BitBuf *w, const uint8_t *src, const uint32_t *idx,
                               uint32_t n, int mlen) {
  int k, rem = 128 - mlen;
  uint32_t i;
  for (k = 0; k < rem; k++) {
    for (i = 0; i < n; i++)
      bb_put(w, bc67_getbit(src + (size_t)idx[i] * 16u, mlen + k), 1);
  }
}

static void bc67_get_bitplanes(BitBuf *r, uint8_t *dst, const uint32_t *idx, uint32_t n,
                               int bc, int mode, int mlen) {
  int k, rem = 128 - mlen;
  uint32_t i;
  for (i = 0; i < n; i++)
    bc67_write_mode_prefix(bc, mode, dst + (size_t)idx[i] * 16u);
  for (k = 0; k < rem; k++) {
    for (i = 0; i < n; i++)
      bc67_setbit(dst + (size_t)idx[i] * 16u, mlen + k, bb_get(r, 1));
  }
}

static uint16_t wrap_delta_fwd(uint16_t v, uint16_t prev, int width) {
  uint16_t mask = (uint16_t)((width >= 16) ? 0xFFFFu : ((1u << width) - 1u));
  return (uint16_t)((v - prev) & mask);
}

static uint16_t wrap_delta_inv(uint16_t d, uint16_t prev, int width) {
  uint16_t mask = (uint16_t)((width >= 16) ? 0xFFFFu : ((1u << width) - 1u));
  return (uint16_t)((prev + d) & mask);
}

#if 0
static void put_delta_stream(BitBuf *w, const uint16_t *vals, uint32_t n, int width,
                             int do_delta) {
  uint16_t prev = 0;
  uint32_t i;
  for (i = 0; i < n; i++) {
    uint16_t v = vals[i];
    if (do_delta) {
      uint16_t d = wrap_delta_fwd(v, prev, width);
      prev = v;
      v = d;
    }
    bb_put(w, v, width);
  }
}

static void get_delta_stream(BitBuf *r, uint16_t *vals, uint32_t n, int width,
                             int do_delta) {
  uint16_t prev = 0;
  uint32_t i;
  for (i = 0; i < n; i++) {
    uint16_t v = (uint16_t)bb_get(r, width);
    if (do_delta) {
      v = wrap_delta_inv(v, prev, width);
      prev = v;
    }
    vals[i] = v;
  }
}
#endif

static void put_bitplane_bits(BitBuf *w, const uint8_t *bits, int nbits,
                              const uint32_t *idx, uint32_t n, int stride_bytes) {
  int k;
  uint32_t i;
  (void)stride_bytes;
  for (k = 0; k < nbits; k++) {
    for (i = 0; i < n; i++)
      bb_put(w, bc67_getbit(bits + (size_t)idx[i] * 8u, k), 1);
  }
}

/* ---- BC6H field pack/unpack --------------------------------------------- */

static void bc6h_extract_fields(int slot, const uint8_t *blk, uint16_t *ep, uint16_t *pb,
                                uint8_t *idx) {
  int b;
  memset(ep, 0, 12u * sizeof(uint16_t));
  *pb = 0;
  memset(idx, 0, 8);
  for (b = 0; b < 128; b++) {
    uint16_t map = BC6H_BITMAP[slot][b];
    uint32_t bit;
    int fid, fb;
    if (map == 0xFF00u)
      continue;
    bit = bc67_getbit(blk, b);
    if (!bit)
      continue;
    fid = (int)(map >> 8);
    fb = (int)(map & 255u);
    if (fid == BC6H_F_PB)
      *pb = (uint16_t)(*pb | (uint16_t)(1u << fb));
    else if (fid == BC6H_F_IDX)
      bc67_setbit(idx, fb, 1);
    else if (fid >= 0 && fid < 12)
      ep[fid] = (uint16_t)(ep[fid] | (uint16_t)(1u << fb));
  }
}

static void bc6h_insert_fields(int slot, int mode, const uint16_t *ep, uint16_t pb,
                               const uint8_t *idx, uint8_t *blk) {
  int b;
  bc67_write_mode_prefix(BC_BC6, mode, blk);
  for (b = 0; b < 128; b++) {
    uint16_t map = BC6H_BITMAP[slot][b];
    int fid, fb;
    uint32_t bit = 0;
    if (map == 0xFF00u)
      continue;
    fid = (int)(map >> 8);
    fb = (int)(map & 255u);
    if (fid == BC6H_F_PB)
      bit = (pb >> fb) & 1u;
    else if (fid == BC6H_F_IDX)
      bit = bc67_getbit(idx, fb);
    else if (fid >= 0 && fid < 12)
      bit = (ep[fid] >> fb) & 1u;
    bc67_setbit(blk, b, bit);
  }
}

/* ---- 2D endpoint prediction --------------------------------------------- */

static uint32_t bc67_pred_index(uint32_t i, uint32_t bw, uint32_t n,
                                const uint8_t *modes, int mode) {
  uint32_t x, y;
  if (bw == 0u || bw > n)
    bw = n;
  x = i % bw;
  y = i / bw;
  if (x > 0u && modes[i - 1u] == (uint8_t)mode)
    return i - 1u;
  if (y > 0u && modes[i - bw] == (uint8_t)mode)
    return i - bw;
  return 0xFFFFFFFFu;
}

static uint16_t bc67_pred_u16(const uint16_t *vals, uint32_t i, uint32_t bw, uint32_t n,
                              const uint8_t *modes, int mode) {
  uint32_t p = bc67_pred_index(i, bw, n, modes, mode);
  return (p == 0xFFFFFFFFu) ? 0 : vals[p];
}

static int bc7_delta2d_forward(BitBuf *w, const uint8_t *src, uint32_t n, uint32_t bw,
                               const uint8_t *modes, const uint32_t *counts,
                               const uint32_t *order) {
  Bc7Fields *fld = NULL;
  uint16_t *vals = NULL, *resid = NULL;
  uint8_t *idxbits = NULL, *idx2bits = NULL;
  uint32_t i, base, g;
  int rc = -1;

  fld = (Bc7Fields *)calloc(n, sizeof(Bc7Fields));
  vals = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
  resid = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
  if (!fld || !vals || !resid) {
    rc = -1;
    goto done;
  }
  for (i = 0; i < n; i++) {
    if (modes[i] <= 7u)
      bc7_extract((int)modes[i], src + (size_t)i * 16u, &fld[i]);
  }

  base = 0;
  for (g = 0; g < BC67_MAX_GROUPS; g++) {
    uint32_t ng = counts[g];
    const Bc7ModeInfo *m;
    int ch, e, nend;
    if (ng == 0)
      continue;
    if (g > 7u) {
      bc67_put_bitplanes(w, src, order + base, ng, 8);
      base += ng;
      continue;
    }
    m = &BC7_INFO[g];
    nend = 2 * (int)m->ns;
    idxbits = (uint8_t *)calloc(ng, 8u);
    idx2bits = (uint8_t *)calloc(ng, 8u);
    if (!idxbits || !idx2bits) {
      rc = -1;
      goto done;
    }

    if (m->pb) {
      for (i = 0; i < n; i++)
        vals[i] = fld[i].pb;
      for (i = 0; i < n; i++) {
        uint16_t pred = (modes[i] == (uint8_t)g)
                            ? bc67_pred_u16(vals, i, bw, n, modes, (int)g)
                            : 0;
        resid[i] = wrap_delta_fwd(vals[i], pred, m->pb);
      }
      for (i = 0; i < ng; i++)
        bb_put(w, resid[order[base + i]], m->pb);
    }
    if (m->rb) {
      for (i = 0; i < ng; i++)
        bb_put(w, fld[order[base + i]].rb, m->rb);
    }
    if (m->isb) {
      for (i = 0; i < ng; i++)
        bb_put(w, fld[order[base + i]].isb, m->isb);
    }
    for (ch = 0; ch < 3; ch++) {
      for (e = 0; e < nend; e++) {
        for (i = 0; i < n; i++)
          vals[i] = fld[i].ep[ch][e];
        for (i = 0; i < n; i++) {
          uint16_t pred = (modes[i] == (uint8_t)g)
                              ? bc67_pred_u16(vals, i, bw, n, modes, (int)g)
                              : 0;
          resid[i] = wrap_delta_fwd(vals[i], pred, m->cb);
        }
        for (i = 0; i < ng; i++)
          bb_put(w, resid[order[base + i]], m->cb);
      }
    }
    if (m->ab) {
      for (e = 0; e < nend; e++) {
        for (i = 0; i < n; i++)
          vals[i] = fld[i].ep[3][e];
        for (i = 0; i < n; i++) {
          uint16_t pred = (modes[i] == (uint8_t)g)
                              ? bc67_pred_u16(vals, i, bw, n, modes, (int)g)
                              : 0;
          resid[i] = wrap_delta_fwd(vals[i], pred, m->ab);
        }
        for (i = 0; i < ng; i++)
          bb_put(w, resid[order[base + i]], m->ab);
      }
    }
    if (m->epb) {
      for (e = 0; e < nend; e++) {
        for (i = 0; i < ng; i++)
          bb_put(w, fld[order[base + i]].epb[e], 1);
      }
    }
    if (m->spb) {
      for (e = 0; e < (int)m->ns; e++) {
        for (i = 0; i < ng; i++)
          bb_put(w, fld[order[base + i]].spb[e], 1);
      }
    }
    for (i = 0; i < ng; i++) {
      memcpy(idxbits + (size_t)i * 8u, fld[order[base + i]].idx, 8);
      memcpy(idx2bits + (size_t)i * 8u, fld[order[base + i]].idx2, 8);
    }
    {
      uint32_t *map = (uint32_t *)malloc((size_t)ng * sizeof(uint32_t));
      if (!map) {
        rc = -1;
        goto done;
      }
      for (i = 0; i < ng; i++)
        map[i] = i;
      put_bitplane_bits(w, idxbits, bc7_ib_bits(m), map, ng, 8);
      if (m->ib2)
        put_bitplane_bits(w, idx2bits, bc7_ib2_bits(m), map, ng, 8);
      free(map);
    }
    free(idxbits);
    free(idx2bits);
    idxbits = NULL;
    idx2bits = NULL;
    base += ng;
  }
  rc = w->error ? -2 : 0;
done:
  free(fld);
  free(vals);
  free(resid);
  free(idxbits);
  free(idx2bits);
  return rc;
}

static int bc7_delta2d_inverse(BitBuf *r, uint8_t *dst, uint32_t n, uint32_t bw,
                               const uint8_t *modes, const uint32_t *counts,
                               const uint32_t *order) {
  Bc7Fields *fld = NULL;
  uint32_t i, base, g;
  int rc = -1;

  fld = (Bc7Fields *)calloc(n, sizeof(Bc7Fields));
  if (!fld)
    return -1;

  base = 0;
  for (g = 0; g < BC67_MAX_GROUPS; g++) {
    uint32_t ng = counts[g];
    const Bc7ModeInfo *m;
    int ch, e, nend, k;
    if (ng == 0)
      continue;
    if (g > 7u) {
      bc67_get_bitplanes(r, dst, order + base, ng, BC_BC7, (int)g, 8);
      base += ng;
      continue;
    }
    m = &BC7_INFO[g];
    nend = 2 * (int)m->ns;
    if (m->pb) {
      for (i = 0; i < ng; i++)
        fld[order[base + i]].pb = (uint16_t)bb_get(r, m->pb);
    }
    if (m->rb) {
      for (i = 0; i < ng; i++)
        fld[order[base + i]].rb = (uint16_t)bb_get(r, m->rb);
    }
    if (m->isb) {
      for (i = 0; i < ng; i++)
        fld[order[base + i]].isb = (uint16_t)bb_get(r, m->isb);
    }
    for (ch = 0; ch < 3; ch++) {
      for (e = 0; e < nend; e++) {
        for (i = 0; i < ng; i++)
          fld[order[base + i]].ep[ch][e] = (uint16_t)bb_get(r, m->cb);
      }
    }
    if (m->ab) {
      for (e = 0; e < nend; e++) {
        for (i = 0; i < ng; i++)
          fld[order[base + i]].ep[3][e] = (uint16_t)bb_get(r, m->ab);
      }
    }
    if (m->epb) {
      for (e = 0; e < nend; e++) {
        for (i = 0; i < ng; i++)
          fld[order[base + i]].epb[e] = (uint16_t)bb_get(r, 1);
      }
    }
    if (m->spb) {
      for (e = 0; e < (int)m->ns; e++) {
        for (i = 0; i < ng; i++)
          fld[order[base + i]].spb[e] = (uint16_t)bb_get(r, 1);
      }
    }
    for (k = 0; k < bc7_ib_bits(m); k++) {
      for (i = 0; i < ng; i++)
        bc67_setbit(fld[order[base + i]].idx, k, bb_get(r, 1));
    }
    if (m->ib2) {
      for (k = 0; k < bc7_ib2_bits(m); k++) {
        for (i = 0; i < ng; i++)
          bc67_setbit(fld[order[base + i]].idx2, k, bb_get(r, 1));
      }
    }
    for (i = 0; i < ng; i++) {
      fld[order[base + i]].idx_bits = bc7_ib_bits(m);
      fld[order[base + i]].idx2_bits = bc7_ib2_bits(m);
    }
    base += ng;
  }
  if (r->error) {
    rc = -2;
    goto done;
  }

  /* Residuals are undone in raster order so each predictor is already final. */
  for (i = 0; i < n; i++) {
    int mode = modes[i];
    const Bc7ModeInfo *m;
    int ch, e, nend;
    uint32_t p;
    if (mode > 7)
      continue;
    m = &BC7_INFO[mode];
    nend = 2 * (int)m->ns;
    p = bc67_pred_index(i, bw, n, modes, mode);
    if (m->pb) {
      uint16_t pred = (p == 0xFFFFFFFFu) ? 0 : fld[p].pb;
      fld[i].pb = wrap_delta_inv(fld[i].pb, pred, m->pb);
    }
    for (ch = 0; ch < 3; ch++) {
      for (e = 0; e < nend; e++) {
        uint16_t pred = (p == 0xFFFFFFFFu) ? 0 : fld[p].ep[ch][e];
        fld[i].ep[ch][e] = wrap_delta_inv(fld[i].ep[ch][e], pred, m->cb);
      }
    }
    if (m->ab) {
      for (e = 0; e < nend; e++) {
        uint16_t pred = (p == 0xFFFFFFFFu) ? 0 : fld[p].ep[3][e];
        fld[i].ep[3][e] = wrap_delta_inv(fld[i].ep[3][e], pred, m->ab);
      }
    }
    bc7_insert(mode, &fld[i], dst + (size_t)i * 16u);
  }
  rc = 0;
done:
  free(fld);
  return rc;
}

static int bc6h_delta2d_forward(BitBuf *w, const uint8_t *src, uint32_t n, uint32_t bw,
                                const uint8_t *modes, const uint32_t *counts,
                                const uint32_t *order) {
  uint16_t *ep = NULL, *pb = NULL, *vals = NULL, *resid = NULL;
  uint8_t *idxbits = NULL;
  uint32_t i, base, g;
  int f, rc = -1;

  ep = (uint16_t *)calloc((size_t)n * 12u, sizeof(uint16_t));
  pb = (uint16_t *)calloc(n, sizeof(uint16_t));
  vals = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
  resid = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
  idxbits = (uint8_t *)calloc(n, 8u);
  if (!ep || !pb || !vals || !resid || !idxbits) {
    rc = -1;
    goto done;
  }
  for (i = 0; i < n; i++) {
    int slot = bc6h_mode_slot((int)modes[i]);
    if (slot >= 0)
      bc6h_extract_fields(slot, src + (size_t)i * 16u, ep + (size_t)i * 12u, &pb[i],
                          idxbits + (size_t)i * 8u);
  }

  base = 0;
  for (g = 0; g < BC67_MAX_GROUPS; g++) {
    uint32_t ng = counts[g];
    int slot, mlen;
    if (ng == 0)
      continue;
    slot = bc6h_mode_slot((int)g);
    mlen = bc67_mode_len_known(BC_BC6, (int)g);
    if (slot < 0) {
      bc67_put_bitplanes(w, src, order + base, ng, mlen);
      base += ng;
      continue;
    }
    if (BC6H_FIELD_WIDTH[slot][BC6H_F_PB]) {
      int width = BC6H_FIELD_WIDTH[slot][BC6H_F_PB];
      for (i = 0; i < n; i++)
        vals[i] = pb[i];
      for (i = 0; i < n; i++) {
        uint16_t pred = (modes[i] == (uint8_t)g)
                            ? bc67_pred_u16(vals, i, bw, n, modes, (int)g)
                            : 0;
        resid[i] = wrap_delta_fwd(vals[i], pred, width);
      }
      for (i = 0; i < ng; i++)
        bb_put(w, resid[order[base + i]], width);
    }
    for (f = 0; f < 12; f++) {
      int width = BC6H_FIELD_WIDTH[slot][f];
      if (width <= 0)
        continue;
      for (i = 0; i < n; i++)
        vals[i] = ep[(size_t)i * 12u + (size_t)f];
      for (i = 0; i < n; i++) {
        uint16_t pred = (modes[i] == (uint8_t)g)
                            ? bc67_pred_u16(vals, i, bw, n, modes, (int)g)
                            : 0;
        resid[i] = wrap_delta_fwd(vals[i], pred, width);
      }
      for (i = 0; i < ng; i++)
        bb_put(w, resid[order[base + i]], width);
    }
    {
      uint8_t *gidx = (uint8_t *)calloc(ng, 8u);
      uint32_t *map = (uint32_t *)malloc((size_t)ng * sizeof(uint32_t));
      if (!gidx || !map) {
        free(gidx);
        free(map);
        rc = -1;
        goto done;
      }
      for (i = 0; i < ng; i++) {
        memcpy(gidx + (size_t)i * 8u, idxbits + (size_t)order[base + i] * 8u, 8);
        map[i] = i;
      }
      put_bitplane_bits(w, gidx, BC6H_FIELD_WIDTH[slot][BC6H_F_IDX], map, ng, 8);
      free(gidx);
      free(map);
    }
    base += ng;
  }
  rc = w->error ? -2 : 0;
done:
  free(ep);
  free(pb);
  free(vals);
  free(resid);
  free(idxbits);
  return rc;
}

static int bc6h_delta2d_inverse(BitBuf *r, uint8_t *dst, uint32_t n, uint32_t bw,
                                const uint8_t *modes, const uint32_t *counts,
                                const uint32_t *order) {
  uint16_t *ep = NULL, *pb = NULL;
  uint8_t *idxbits = NULL;
  uint32_t i, base, g;
  int f, rc = -1;

  ep = (uint16_t *)calloc((size_t)n * 12u, sizeof(uint16_t));
  pb = (uint16_t *)calloc(n, sizeof(uint16_t));
  idxbits = (uint8_t *)calloc(n, 8u);
  if (!ep || !pb || !idxbits) {
    rc = -1;
    goto done;
  }

  base = 0;
  for (g = 0; g < BC67_MAX_GROUPS; g++) {
    uint32_t ng = counts[g];
    int slot, mlen, k, nbits;
    if (ng == 0)
      continue;
    slot = bc6h_mode_slot((int)g);
    mlen = bc67_mode_len_known(BC_BC6, (int)g);
    if (slot < 0) {
      bc67_get_bitplanes(r, dst, order + base, ng, BC_BC6, (int)g, mlen);
      base += ng;
      continue;
    }
    if (BC6H_FIELD_WIDTH[slot][BC6H_F_PB]) {
      int width = BC6H_FIELD_WIDTH[slot][BC6H_F_PB];
      for (i = 0; i < ng; i++)
        pb[order[base + i]] = (uint16_t)bb_get(r, width);
    }
    for (f = 0; f < 12; f++) {
      int width = BC6H_FIELD_WIDTH[slot][f];
      if (width <= 0)
        continue;
      for (i = 0; i < ng; i++)
        ep[(size_t)order[base + i] * 12u + (size_t)f] = (uint16_t)bb_get(r, width);
    }
    nbits = BC6H_FIELD_WIDTH[slot][BC6H_F_IDX];
    for (k = 0; k < nbits; k++) {
      for (i = 0; i < ng; i++)
        bc67_setbit(idxbits + (size_t)order[base + i] * 8u, k, bb_get(r, 1));
    }
    base += ng;
  }
  if (r->error) {
    rc = -2;
    goto done;
  }

  for (i = 0; i < n; i++) {
    int slot = bc6h_mode_slot((int)modes[i]);
    uint32_t p;
    uint16_t eploc[12];
    if (slot < 0)
      continue;
    p = bc67_pred_index(i, bw, n, modes, (int)modes[i]);
    if (BC6H_FIELD_WIDTH[slot][BC6H_F_PB]) {
      uint16_t pred = (p == 0xFFFFFFFFu) ? 0 : pb[p];
      pb[i] = wrap_delta_inv(pb[i], pred, BC6H_FIELD_WIDTH[slot][BC6H_F_PB]);
    }
    for (f = 0; f < 12; f++) {
      int width = BC6H_FIELD_WIDTH[slot][f];
      uint16_t pred;
      if (width <= 0) {
        eploc[f] = 0;
        continue;
      }
      pred = (p == 0xFFFFFFFFu) ? 0 : ep[(size_t)p * 12u + (size_t)f];
      ep[(size_t)i * 12u + (size_t)f] =
          wrap_delta_inv(ep[(size_t)i * 12u + (size_t)f], pred, width);
      eploc[f] = ep[(size_t)i * 12u + (size_t)f];
    }
    bc6h_insert_fields(slot, (int)modes[i], eploc, pb[i], idxbits + (size_t)i * 8u,
                       dst + (size_t)i * 16u);
  }
  rc = 0;
done:
  free(ep);
  free(pb);
  free(idxbits);
  return rc;
}

/* ---- byte-aligned delta streams ----------------------------------------- */

#define BC67_BYTE_CAP_PER_BLOCK 48u

typedef struct ByteBuf {
  uint8_t *buf;
  size_t cap;
  size_t pos;
  int error;
} ByteBuf;

static void yb_init_w(ByteBuf *b, uint8_t *buf, size_t cap) {
  b->buf = buf;
  b->cap = cap;
  b->pos = 0;
  b->error = 0;
}

static void yb_init_r(ByteBuf *b, const uint8_t *buf, size_t cap) {
  b->buf = (uint8_t *)buf;
  b->cap = cap;
  b->pos = 0;
  b->error = 0;
}

static void yb_put(ByteBuf *b, uint8_t v) {
  if (b->pos >= b->cap) {
    b->error = 1;
    return;
  }
  b->buf[b->pos++] = v;
}

static uint8_t yb_get(ByteBuf *b) {
  if (b->pos >= b->cap) {
    b->error = 1;
    return 0;
  }
  return b->buf[b->pos++];
}

static void yb_put16(ByteBuf *b, uint16_t v) {
  yb_put(b, (uint8_t)(v & 0xFFu));
  yb_put(b, (uint8_t)(v >> 8));
}

static uint16_t yb_get16(ByteBuf *b) {
  uint16_t lo = yb_get(b);
  uint16_t hi = yb_get(b);
  return (uint16_t)(lo | (uint16_t)(hi << 8));
}

static int bc67_idx_bytes(int nbits) { return (nbits + 7) / 8; }

static uint8_t bc7_pbit_for(const Bc7Fields *f, const Bc7ModeInfo *m, int ch, int e) {
  if (m->epb && (ch < 3 || m->ab))
    return (uint8_t)(f->epb[e] & 1u);
  if (m->spb && ch < 3)
    return (uint8_t)(f->spb[e / 2] & 1u);
  return 0;
}

static uint8_t bc7_fold_channel(const Bc7Fields *f, const Bc7ModeInfo *m, int ch, int e) {
  uint8_t p = bc7_pbit_for(f, m, ch, e);
  if (m->epb && (ch < 3 || m->ab))
    return (uint8_t)(((f->ep[ch][e] << 1) | p) & 0xFFu);
  if (m->spb && ch < 3)
    return (uint8_t)(((f->ep[ch][e] << 1) | p) & 0xFFu);
  return (uint8_t)(f->ep[ch][e] & 0xFFu);
}

static void bc7_unfold_channel(Bc7Fields *f, const Bc7ModeInfo *m, int ch, int e, uint8_t v) {
  if ((m->epb && (ch < 3 || m->ab)) || (m->spb && ch < 3))
    f->ep[ch][e] = (uint16_t)(v >> 1);
  else
    f->ep[ch][e] = v;
}

static void bc7_unfold_pbits(Bc7Fields *f, const Bc7ModeInfo *m, int e, uint8_t folded_r) {
  if (m->epb)
    f->epb[e] = (uint16_t)(folded_r & 1u);
  else if (m->spb)
    f->spb[e / 2] = (uint16_t)(folded_r & 1u);
}

static void bc67_xor_idx(uint8_t *dst, const uint8_t *a, const uint8_t *b, int n) {
  int i;
  if (n > 8) n = 8;
  for (i = 0; i < n; i++)
    dst[i] = (uint8_t)(a[i] ^ (b ? b[i] : 0));
}

static int bc7_delta_bytes_forward(ByteBuf *w, const uint8_t *src, uint32_t n, uint32_t bw,
                                   const uint8_t *modes) {
  Bc7Fields *fld = NULL;
  uint8_t *chan = NULL;
  uint32_t i;
  int rc = -1;

  fld = (Bc7Fields *)calloc(n, sizeof(Bc7Fields));
  chan = (uint8_t *)malloc(n);
  if (!fld || !chan) {
    rc = -1;
    goto done;
  }
  for (i = 0; i < n; i++) {
    yb_put(w, modes[i]);
    if (modes[i] <= 7u)
      bc7_extract((int)modes[i], src + (size_t)i * 16u, &fld[i]);
  }

  for (i = 0; i < n; i++) {
    int mode = modes[i];
    const Bc7ModeInfo *m;
    int ch, e, nend, nb, nb2;
    uint32_t p;
    uint8_t pred_bytes[8];
    uint8_t out_bytes[8];
    if (mode > 7) {
      int b;
      for (b = 0; b < 16; b++)
        yb_put(w, src[(size_t)i * 16u + (size_t)b]);
      continue;
    }
    m = &BC7_INFO[mode];
    nend = 2 * (int)m->ns;
    p = bc67_pred_index(i, bw, n, modes, mode);

    if (m->pb) {
      uint8_t pred = (p == 0xFFFFFFFFu) ? 0 : (uint8_t)fld[p].pb;
      yb_put(w, (uint8_t)wrap_delta_fwd(fld[i].pb, pred, m->pb));
    }
    if (m->rb)
      yb_put(w, (uint8_t)fld[i].rb);
    if (m->isb)
      yb_put(w, (uint8_t)fld[i].isb);

    for (e = 0; e < nend; e++) {
      uint8_t rawc[4], predc[4], resc[4];
      for (ch = 0; ch < 4; ch++) {
        rawc[ch] = bc7_fold_channel(&fld[i], m, ch, e);
        predc[ch] = (p == 0xFFFFFFFFu) ? 0 : bc7_fold_channel(&fld[p], m, ch, e);
        resc[ch] = (uint8_t)(rawc[ch] - predc[ch]);
      }
      /* Channel decorrelation on the spatial residual: G, R-G, B-G, A. */
      yb_put(w, resc[1]);
      yb_put(w, (uint8_t)(resc[0] - resc[1]));
      yb_put(w, (uint8_t)(resc[2] - resc[1]));
      if (m->ab)
        yb_put(w, resc[3]);
    }

    nb = bc67_idx_bytes(bc7_ib_bits(m));
    if (p == 0xFFFFFFFFu)
      memset(pred_bytes, 0, sizeof(pred_bytes));
    else
      memcpy(pred_bytes, fld[p].idx, 8);
    bc67_xor_idx(out_bytes, fld[i].idx, pred_bytes, nb);
    for (ch = 0; ch < nb; ch++)
      yb_put(w, out_bytes[ch]);
    nb2 = bc67_idx_bytes(bc7_ib2_bits(m));
    if (nb2) {
      if (p == 0xFFFFFFFFu)
        memset(pred_bytes, 0, sizeof(pred_bytes));
      else
        memcpy(pred_bytes, fld[p].idx2, 8);
      bc67_xor_idx(out_bytes, fld[i].idx2, pred_bytes, nb2);
      for (ch = 0; ch < nb2; ch++)
        yb_put(w, out_bytes[ch]);
    }
  }
  rc = w->error ? -2 : 0;
done:
  free(fld);
  free(chan);
  return rc;
}

static int bc7_delta_bytes_inverse(ByteBuf *r, uint8_t *dst, uint32_t n, uint32_t bw,
                                   uint8_t *modes) {
  Bc7Fields *fld = NULL;
  uint32_t i;
  int rc = -1;

  fld = (Bc7Fields *)calloc(n, sizeof(Bc7Fields));
  if (!fld)
    return -1;

  for (i = 0; i < n; i++)
    modes[i] = yb_get(r);

  for (i = 0; i < n; i++) {
    int mode = modes[i];
    const Bc7ModeInfo *m;
    int ch, e, nend, nb, nb2;
    uint32_t p;
    uint8_t pred_bytes[8];
    uint8_t in_bytes[8];
    if (r->error || mode >= BC67_MAX_GROUPS) {
      rc = -2;
      goto done;
    }
    if (mode > 7) {
      int b;
      for (b = 0; b < 16; b++)
        dst[(size_t)i * 16u + (size_t)b] = yb_get(r);
      continue;
    }
    m = &BC7_INFO[mode];
    nend = 2 * (int)m->ns;
    p = bc67_pred_index(i, bw, n, modes, mode);
    fld[i].idx_bits = bc7_ib_bits(m);
    fld[i].idx2_bits = bc7_ib2_bits(m);

    if (m->pb) {
      uint8_t pred = (p == 0xFFFFFFFFu) ? 0 : (uint8_t)fld[p].pb;
      fld[i].pb = wrap_delta_inv(yb_get(r), pred, m->pb);
    }
    if (m->rb)
      fld[i].rb = yb_get(r);
    if (m->isb)
      fld[i].isb = yb_get(r);

    for (e = 0; e < nend; e++) {
      uint8_t resc[4], predc[4], rawc[4];
      resc[1] = yb_get(r);
      resc[0] = (uint8_t)(yb_get(r) + resc[1]);
      resc[2] = (uint8_t)(yb_get(r) + resc[1]);
      resc[3] = 0;
      if (m->ab)
        resc[3] = yb_get(r);
      for (ch = 0; ch < 4; ch++) {
        predc[ch] = (p == 0xFFFFFFFFu) ? 0 : bc7_fold_channel(&fld[p], m, ch, e);
        rawc[ch] = (uint8_t)(resc[ch] + predc[ch]);
        bc7_unfold_channel(&fld[i], m, ch, e, rawc[ch]);
      }
      bc7_unfold_pbits(&fld[i], m, e, rawc[0]);
    }

    nb = bc67_idx_bytes(bc7_ib_bits(m));
    for (ch = 0; ch < nb; ch++)
      in_bytes[ch] = yb_get(r);
    if (p == 0xFFFFFFFFu)
      memset(pred_bytes, 0, sizeof(pred_bytes));
    else
      memcpy(pred_bytes, fld[p].idx, 8);
    bc67_xor_idx(fld[i].idx, in_bytes, pred_bytes, nb);
    nb2 = bc67_idx_bytes(bc7_ib2_bits(m));
    if (nb2) {
      for (ch = 0; ch < nb2; ch++)
        in_bytes[ch] = yb_get(r);
      if (p == 0xFFFFFFFFu)
        memset(pred_bytes, 0, sizeof(pred_bytes));
      else
        memcpy(pred_bytes, fld[p].idx2, 8);
      bc67_xor_idx(fld[i].idx2, in_bytes, pred_bytes, nb2);
    }
    bc7_insert(mode, &fld[i], dst + (size_t)i * 16u);
  }
  rc = r->error ? -2 : 0;
done:
  free(fld);
  return rc;
}

static int bc6h_delta_bytes_forward(ByteBuf *w, const uint8_t *src, uint32_t n, uint32_t bw,
                                    const uint8_t *modes) {
  uint16_t *ep = NULL, *pb = NULL;
  uint8_t *idxbits = NULL;
  uint32_t i;
  int rc = -1;

  ep = (uint16_t *)calloc((size_t)n * 12u, sizeof(uint16_t));
  pb = (uint16_t *)calloc(n, sizeof(uint16_t));
  idxbits = (uint8_t *)calloc(n, 8u);
  if (!ep || !pb || !idxbits) {
    rc = -1;
    goto done;
  }
  for (i = 0; i < n; i++) {
    int slot = bc6h_mode_slot((int)modes[i]);
    yb_put(w, modes[i]);
    if (slot >= 0)
      bc6h_extract_fields(slot, src + (size_t)i * 16u, ep + (size_t)i * 12u, &pb[i],
                          idxbits + (size_t)i * 8u);
  }

  for (i = 0; i < n; i++) {
    int mode = modes[i];
    int slot = bc6h_mode_slot(mode);
    uint32_t p = bc67_pred_index(i, bw, n, modes, mode);
    int e, nb;
    uint8_t pred_bytes[8], out_bytes[8];
    if (slot < 0) {
      int b;
      for (b = 0; b < 16; b++)
        yb_put(w, src[(size_t)i * 16u + (size_t)b]);
      continue;
    }
    if (BC6H_FIELD_WIDTH[slot][BC6H_F_PB]) {
      int width = BC6H_FIELD_WIDTH[slot][BC6H_F_PB];
      uint16_t pred = (p == 0xFFFFFFFFu) ? 0 : pb[p];
      yb_put(w, (uint8_t)wrap_delta_fwd(pb[i], pred, width));
    }
    for (e = 0; e < 4; e++) {
      int wr = BC6H_FIELD_WIDTH[slot][e * 3 + 0];
      int wg = BC6H_FIELD_WIDTH[slot][e * 3 + 1];
      int wb = BC6H_FIELD_WIDTH[slot][e * 3 + 2];
      uint16_t rr, gg, bb, pr, pg, pbv;
      if (wr <= 0 && wg <= 0 && wb <= 0)
        continue;
      rr = ep[(size_t)i * 12u + (size_t)(e * 3 + 0)];
      gg = ep[(size_t)i * 12u + (size_t)(e * 3 + 1)];
      bb = ep[(size_t)i * 12u + (size_t)(e * 3 + 2)];
      pr = (p == 0xFFFFFFFFu) ? 0 : ep[(size_t)p * 12u + (size_t)(e * 3 + 0)];
      pg = (p == 0xFFFFFFFFu) ? 0 : ep[(size_t)p * 12u + (size_t)(e * 3 + 1)];
      pbv = (p == 0xFFFFFFFFu) ? 0 : ep[(size_t)p * 12u + (size_t)(e * 3 + 2)];
      rr = wrap_delta_fwd(rr, pr, wr > 0 ? wr : 1);
      gg = wrap_delta_fwd(gg, pg, wg > 0 ? wg : 1);
      bb = wrap_delta_fwd(bb, pbv, wb > 0 ? wb : 1);
      if (wr > 0 && wr == wg && wb == wg) {
        uint16_t mask = (uint16_t)((wg >= 16) ? 0xFFFFu : ((1u << wg) - 1u));
        rr = (uint16_t)((rr - gg) & mask);
        bb = (uint16_t)((bb - gg) & mask);
      }
      if (wg > 0)
        yb_put16(w, gg);
      if (wr > 0)
        yb_put16(w, rr);
      if (wb > 0)
        yb_put16(w, bb);
    }
    nb = bc67_idx_bytes(BC6H_FIELD_WIDTH[slot][BC6H_F_IDX]);
    if (p == 0xFFFFFFFFu)
      memset(pred_bytes, 0, sizeof(pred_bytes));
    else
      memcpy(pred_bytes, idxbits + (size_t)p * 8u, 8);
    bc67_xor_idx(out_bytes, idxbits + (size_t)i * 8u, pred_bytes, nb);
    for (e = 0; e < nb; e++)
      yb_put(w, out_bytes[e]);
  }
  rc = w->error ? -2 : 0;
done:
  free(ep);
  free(pb);
  free(idxbits);
  return rc;
}

static int bc6h_delta_bytes_inverse(ByteBuf *r, uint8_t *dst, uint32_t n, uint32_t bw,
                                    uint8_t *modes) {
  uint16_t *ep = NULL, *pb = NULL;
  uint8_t *idxbits = NULL;
  uint32_t i;
  int rc = -1;

  ep = (uint16_t *)calloc((size_t)n * 12u, sizeof(uint16_t));
  pb = (uint16_t *)calloc(n, sizeof(uint16_t));
  idxbits = (uint8_t *)calloc(n, 8u);
  if (!ep || !pb || !idxbits) {
    rc = -1;
    goto done;
  }
  for (i = 0; i < n; i++)
    modes[i] = yb_get(r);

  for (i = 0; i < n; i++) {
    int mode = modes[i];
    int slot = bc6h_mode_slot(mode);
    uint32_t p;
    int e, nb;
    uint16_t eploc[12];
    uint8_t pred_bytes[8], in_bytes[8];
    if (r->error || mode >= BC67_MAX_GROUPS) {
      rc = -2;
      goto done;
    }
    if (slot < 0) {
      int b;
      for (b = 0; b < 16; b++)
        dst[(size_t)i * 16u + (size_t)b] = yb_get(r);
      continue;
    }
    p = bc67_pred_index(i, bw, n, modes, mode);
    if (BC6H_FIELD_WIDTH[slot][BC6H_F_PB]) {
      int width = BC6H_FIELD_WIDTH[slot][BC6H_F_PB];
      uint16_t pred = (p == 0xFFFFFFFFu) ? 0 : pb[p];
      pb[i] = wrap_delta_inv(yb_get(r), pred, width);
    }
    for (e = 0; e < 4; e++) {
      int wr = BC6H_FIELD_WIDTH[slot][e * 3 + 0];
      int wg = BC6H_FIELD_WIDTH[slot][e * 3 + 1];
      int wb = BC6H_FIELD_WIDTH[slot][e * 3 + 2];
      uint16_t rr = 0, gg = 0, bb = 0, pr, pg, pbv;
      uint16_t mask;
      if (wr <= 0 && wg <= 0 && wb <= 0)
        continue;
      if (wg > 0)
        gg = yb_get16(r);
      if (wr > 0)
        rr = yb_get16(r);
      if (wb > 0)
        bb = yb_get16(r);
      if (wr > 0 && wr == wg && wb == wg) {
        mask = (uint16_t)((wg >= 16) ? 0xFFFFu : ((1u << wg) - 1u));
        rr = (uint16_t)((rr + gg) & mask);
        bb = (uint16_t)((bb + gg) & mask);
      }
      pg = (p == 0xFFFFFFFFu) ? 0 : ep[(size_t)p * 12u + (size_t)(e * 3 + 1)];
      pr = (p == 0xFFFFFFFFu) ? 0 : ep[(size_t)p * 12u + (size_t)(e * 3 + 0)];
      pbv = (p == 0xFFFFFFFFu) ? 0 : ep[(size_t)p * 12u + (size_t)(e * 3 + 2)];
      if (wg > 0)
        ep[(size_t)i * 12u + (size_t)(e * 3 + 1)] = wrap_delta_inv(gg, pg, wg);
      if (wr > 0)
        ep[(size_t)i * 12u + (size_t)(e * 3 + 0)] = wrap_delta_inv(rr, pr, wr);
      if (wb > 0)
        ep[(size_t)i * 12u + (size_t)(e * 3 + 2)] = wrap_delta_inv(bb, pbv, wb);
    }
    nb = bc67_idx_bytes(BC6H_FIELD_WIDTH[slot][BC6H_F_IDX]);
    for (e = 0; e < nb; e++)
      in_bytes[e] = yb_get(r);
    if (p == 0xFFFFFFFFu)
      memset(pred_bytes, 0, sizeof(pred_bytes));
    else
      memcpy(pred_bytes, idxbits + (size_t)p * 8u, 8);
    memset(idxbits + (size_t)i * 8u, 0, 8);
    bc67_xor_idx(idxbits + (size_t)i * 8u, in_bytes, pred_bytes, nb);
    for (e = 0; e < 12; e++)
      eploc[e] = ep[(size_t)i * 12u + (size_t)e];
    bc6h_insert_fields(slot, mode, eploc, pb[i], idxbits + (size_t)i * 8u,
                       dst + (size_t)i * 16u);
  }
  rc = r->error ? -2 : 0;
done:
  free(ep);
  free(pb);
  free(idxbits);
  return rc;
}

static int xform_bc67_delta_bytes(int bc, int inverse, const uint8_t *src, size_t src_len,
                                  uint8_t *dst, size_t dst_cap, size_t *out_len, uint32_t n,
                                  uint32_t blocks_wide) {
  uint8_t *modes = NULL, *mlens = NULL;
  uint32_t *counts = NULL;
  ByteBuf yb;
  int rc = -2;

  if ((bc != BC_BC6 && bc != BC_BC7) || n == 0 || !out_len)
    return -2;
  modes = (uint8_t *)malloc(n);
  mlens = (uint8_t *)malloc(n);
  counts = (uint32_t *)malloc(BC67_MAX_GROUPS * sizeof(uint32_t));
  if (!modes || !mlens || !counts) {
    rc = -1;
    goto done;
  }
  if (!inverse) {
    uint32_t i;
    if (src_len != (size_t)n * 16u)
      goto done;
    for (i = 0; i < n; i++) {
      int mode = 0, mlen = 0;
      bc67_decode_mode(bc, src + (size_t)i * 16u, &mode, &mlen);
      modes[i] = (uint8_t)mode;
    }
    yb_init_w(&yb, dst, dst_cap);
    if (bc == BC_BC7)
      rc = bc7_delta_bytes_forward(&yb, src, n, blocks_wide, modes);
    else
      rc = bc6h_delta_bytes_forward(&yb, src, n, blocks_wide, modes);
    if (rc == 0)
      *out_len = yb.pos;
  } else {
    yb_init_r(&yb, src, src_len);
    memset(dst, 0, (size_t)n * 16u);
    if (bc == BC_BC7)
      rc = bc7_delta_bytes_inverse(&yb, dst, n, blocks_wide, modes);
    else
      rc = bc6h_delta_bytes_inverse(&yb, dst, n, blocks_wide, modes);
    if (rc == 0 && yb.pos != src_len)
      rc = -2;
    if (rc == 0)
      *out_len = (size_t)n * 16u;
  }
done:
  free(modes);
  free(mlens);
  free(counts);
  return rc;
}

/* ---- top-level BC6H/BC7 transform --------------------------------------- */

static int xform_bc67(int bc, int mode, int inverse, const uint8_t *src, uint8_t *dst,
                      uint32_t n, uint32_t blocks_wide) {
  size_t nbytes;
  uint8_t *modes = NULL, *mlens = NULL;
  uint32_t *counts = NULL, *order = NULL;
  uint32_t g, base;
  BitBuf bb;
  int rc = -2;

  if ((bc != BC_BC6 && bc != BC_BC7) || n == 0)
    return -2;
  nbytes = (size_t)n * 16u;

  if (mode == MODE_BYTES) {
    if (inverse)
      join_byte_planes(src, dst, n, 16u);
    else
      split_byte_planes(src, dst, n, 16u);
    return 0;
  }

  modes = (uint8_t *)malloc(n);
  mlens = (uint8_t *)malloc(n);
  counts = (uint32_t *)malloc(BC67_MAX_GROUPS * sizeof(uint32_t));
  order = (uint32_t *)malloc((size_t)n * sizeof(uint32_t));
  if (!modes || !mlens || !counts || !order) {
    rc = -1;
    goto done;
  }

  if (!inverse) {
    if (bc67_build_groups(bc, src, n, modes, mlens, counts, order) != 0)
      goto done;
    bb_init_w(&bb, dst, nbytes);
    bc67_write_mode_stream(bc, &bb, modes, mlens, n);
    base = 0;
    for (g = 0; g < BC67_MAX_GROUPS; g++) {
      uint32_t ng = counts[g];
      int mlen;
      if (ng == 0)
        continue;
      mlen = bc67_mode_len_known(bc, (int)g);
      if (mode != MODE_DELTA) {
        bc67_put_bitplanes(&bb, src, order + base, ng, mlen);
        base += ng;
      } else {
        base += ng;
      }
    }
    if (mode == MODE_DELTA) {
      int grc;
      if (bc == BC_BC7)
        grc = bc7_delta2d_forward(&bb, src, n, blocks_wide, modes, counts, order);
      else
        grc = bc6h_delta2d_forward(&bb, src, n, blocks_wide, modes, counts, order);
      if (grc != 0) {
        rc = grc;
        goto done;
      }
    }
    if (bb.error || bb.pos != nbytes * 8u)
      goto done;
    rc = 0;
  } else {
    bb_init_r(&bb, src, nbytes);
    if (bc67_read_mode_stream(bc, &bb, modes, mlens, counts, n) != 0)
      goto done;
    bc67_fill_order(modes, counts, n, order);
    memset(dst, 0, nbytes);
    if (mode == MODE_DELTA) {
      int grc;
      if (bc == BC_BC7)
        grc = bc7_delta2d_inverse(&bb, dst, n, blocks_wide, modes, counts, order);
      else
        grc = bc6h_delta2d_inverse(&bb, dst, n, blocks_wide, modes, counts, order);
      if (grc != 0) {
        rc = grc;
        goto done;
      }
    } else {
      base = 0;
      for (g = 0; g < BC67_MAX_GROUPS; g++) {
        uint32_t ng = counts[g];
        int mlen;
        if (ng == 0)
          continue;
        mlen = bc67_mode_len_known(bc, (int)g);
        bc67_get_bitplanes(&bb, dst, order + base, ng, bc, (int)g, mlen);
        base += ng;
      }
    }
    if (bb.error || bb.pos != nbytes * 8u)
      goto done;
    rc = 0;
  }

done:
  free(modes);
  free(mlens);
  free(counts);
  free(order);
  return rc;
}
