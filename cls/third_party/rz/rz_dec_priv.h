#ifndef RZ_DEC_PRIV_H
#define RZ_DEC_PRIV_H

#include "rz_decode.h"
#include "rz_common.h"
#include "rz_model.h"

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

extern _Alignas(64) uint16_t dec_adapt_tgt[7][32][32];
extern const uint8_t *const DEC_STATE;
extern const uint8_t *const DEC_LITCLASS;
extern const uint8_t *const DEC_LITBIT;
extern const uint8_t *const DEC_RZ_NEXT;
extern const uint8_t *const DEC_RZ_H14;
extern const uint8_t *const DEC_RZ_CMD;
extern uint32_t dec_base_dword[32], dec_dword_sub;

/* Decode engine (rz_decode.c): Dec state, range decoder primitives, token
 * decoders and handler dispatch.  Jump-handler decoders live in
 * rz_dec_handlers.c; literal/command stream readers live in rz_dec_streams.c. */


#define ADAPT_W16_BASE 0x406F
#define ADAPT_W24A_BASE 0x406E
#define ADAPT_W24B_BASE 0x406B
#define ADAPT_W32_BASE 0x405F

/* Per-context ROLZ/LZP history entry used by token class ebx == 2 */
typedef struct {
    size_t pos;
    uint8_t len;
    uint8_t pred_len;
} RolzEntry;

typedef struct {
    RolzEntry *data;
    size_t count;
    size_t cap;
} RolzHist;

typedef struct {
    _Alignas(16) uint8_t m[90112];
    uint8_t *win;
    size_t win_cap;
    size_t bias;       /* window zero offset inside d->win (0xFF0) */
    const uint8_t *p;
    size_t plen;
    const RzPayload *blocks;
    size_t nblocks, iblock;
    uint32_t r34, r38;
    int idx, nwords, loaded;
    size_t pos;
    int state;
    int16_t h0[16], h1[16], h2[2][16];
    int16_t w0[2][16], w1[2][16], w2[2][16];
    int bank0, bank1, toggle;
    size_t marker;
    int mstate[2];
    uint32_t macc[2];
    int16_t h9_w[3][16];
    int h9_state[3];
    uint32_t h9_macc[3];
    uint32_t h9_stride;
    int16_t h10_h[16], h10_s[16];
    size_t h10_marker;
    int h10_mstate;
    uint32_t h10_macc;
    int h10_bank;
    int16_t *h10_heap;
    int16_t h11_w0[2][16], h11_w1[2][16];
    int h11_w0_bank, h11_w1_bank;
    size_t h11_marker;
    /* h12: 16-bit stereo 3-stage LMS */
    int16_t h12_h0[16], h12_h1[16], h12_h2[2][16];
    int16_t h12_w0[2][16], h12_w1[2][16], h12_w2[2][16];
    int h12_bank0, h12_bank1, h12_toggle;
    size_t h12_marker;
    int h12_mstate[2];
    uint32_t h12_macc[2];
    RolzHist rolz[256];
} Dec;

void dec_init(Dec *d, const RzPayload *blocks, size_t nblocks, size_t init_want);
int step(Dec *d);

void handler_block(Dec *d, int kind);
void handler_stride(Dec *d, int kind);
void handler_wordpred(Dec *d);
void handler_dword(Dec *d);
void handler_nibble32(Dec *d);
void handler_raw(Dec *d);
void handler_rgb(Dec *d);
void handler_pair(Dec *d);
void handler_rgb2d(Dec *d);
void handler_lms8m(Dec *d);
void handler_lms8s(Dec *d);
void handler_lms16(Dec *d);
void handler_gzip(Dec *d);

static inline void rolz_free(Dec *d) {
    for (int i = 0; i < 256; i++) {
        free(d->rolz[i].data);
        d->rolz[i].data = NULL;
        d->rolz[i].count = 0;
        d->rolz[i].cap = 0;
    }
    free(d->h10_heap);
    d->h10_heap = NULL;
}

/* Oracle h10 layout: histories in m[], weight blocks on heap at m[0x11410/0x11460]. */
static inline void h10_init_heap(Dec *d) {
    if (d->h10_heap)
        return;
    enum { kOffW1 = 0x50 }; /* matches init pointer spacing 0x1e5e90 - 0x1e5e40 */
    int16_t *heap = malloc((size_t)(kOffW1 + 16 * sizeof(int16_t)));
    if (!heap)
        return;
    memset(heap, 0, (size_t)(kOffW1 + 16 * sizeof(int16_t)));
    d->h10_heap = heap;
}

/* Oracle h11 keeps two 32-byte weight banks in m[] and toggles the active slot. */
static inline void h11_init_banks(Dec *d) {
    memset(d->m + 0x11fc0, 0, 64);
    memset(d->m + 0x12030, 0, 64);
}

static inline int16_t *h10_w0(const Dec *d) {
    return d->h10_heap;
}

static inline int16_t *h10_w1(const Dec *d) {
    enum { kOffW1 = 0x50 };
    return d->h10_heap ? d->h10_heap + (kOffW1 / (int)sizeof(int16_t)) : NULL;
}

static inline int rolz_push(Dec *d, uint8_t ctx, size_t pos, uint8_t len) {
    RolzHist *h = &d->rolz[ctx];
    if (h->count == h->cap) {
        size_t ncap = h->cap ? h->cap * 2 : 512;
        RolzEntry *nd = realloc(h->data, ncap * sizeof *nd);
        if (!nd)
            return -1;
        h->data = nd;
        h->cap = ncap;
    }
    h->data[h->count].pos = pos;
    h->data[h->count].len = len;
    h->data[h->count].pred_len = 0;
    h->count++;
    return 0;
}

static inline uint16_t u16(const Dec *d, int off) {
    uint16_t v;
    memcpy(&v, d->m + off, 2);
    return v;
}

static inline void set16(Dec *d, int off, uint32_t v) {
    uint16_t x = (uint16_t)v;
    memcpy(d->m + off, &x, 2);
}

static inline uint32_t dist_get(const Dec *d, int i) {
    uint32_t v;
    memcpy(&v, d->m + 0x98 + i * 4, 4);
    return v;
}

static inline void dist_set(Dec *d, int i, uint32_t v) {
    memcpy(d->m + 0x98 + i * 4, &v, 4);
}

static inline uint16_t word_at(const uint8_t *p, size_t n, int i) {
    if (i < 0 || (size_t)i >= n / 2)
        return 0;
    uint16_t v;
    memcpy(&v, p + (size_t)i * 2, 2);
    return v;
}

static inline void load_block(Dec *d) {
    int n = d->nwords;
    d->r34 = ((uint32_t)word_at(d->p, d->plen, n - 1) << 16) | word_at(d->p, d->plen, n - 2);
    d->r38 = ((uint32_t)word_at(d->p, d->plen, n - 3) << 16) | word_at(d->p, d->plen, n - 4);
    d->idx = n - 4;
    d->loaded = 1;
}

static inline void refill(Dec *d) {
    if (!d->loaded) {
        load_block(d);
        return;
    }
    if (d->idx <= 0) {
        if (d->iblock < d->nblocks) {
            d->p = d->blocks[d->iblock].payload;
            d->plen = d->blocks[d->iblock].len;
            d->nwords = (int)(d->plen / 2);
            d->iblock++;
            d->loaded = 0;
            load_block(d);
            return;
        }
        d->r34 <<= 16;
        return;
    }
    d->idx -= 1;
    d->r34 = (d->r34 << 16) | word_at(d->p, d->plen, d->idx);
}

static inline uint32_t norm(Dec *d) {
    uint32_t t = d->r34;
    d->r34 = d->r38;
    d->r38 = t;
    if (d->r34 <= 0xFFFFu)
        refill(d);
    return d->r34;
}

static inline uint32_t getbits(Dec *d, int n) {
    if (n > 16) {
        uint32_t hi = getbits(d, n - 16);
        uint32_t lo = getbits(d, 16);
        return (hi << 16) | lo;
    }
    uint32_t code = norm(d);
    uint32_t val = code & ((1u << n) - 1u);
    d->r34 = code >> n;
    return val;
}

static inline int dec_bit(Dec *d, int off) {
    uint32_t code = norm(d);
    uint16_t p = u16(d, off);
    uint32_t low = code & 0xFFFu;
    uint32_t split = code >> 12;
    uint32_t thresh = p >> 4;
    if (thresh > low) {
        d->r34 = thresh * split + low;
        set16(d, off, p + (((uint16_t)(-(int)p)) >> 7));
        return 1;
    }
    d->r34 = code - thresh * (split + 1u);
    set16(d, off, p - (p >> 7));
    return 0;
}

static inline int cum16(const Dec *d, int off, uint32_t code) {
    uint32_t thresh = (code & 0x3FFFu) + 1u;
#if defined(__SSE2__)
    __m128i vt = _mm_set1_epi16((short)thresh);
    __m128i v0 = _mm_loadu_si128((const __m128i *)(d->m + off));
    __m128i v1 = _mm_loadu_si128((const __m128i *)(d->m + off + 16));
    /* Signed compare is exact because both values are in [0, 0x4001]. */
    uint32_t m0 = (uint32_t)_mm_movemask_epi8(_mm_cmplt_epi16(v0, vt));
    uint32_t m1 = (uint32_t)_mm_movemask_epi8(_mm_cmplt_epi16(v1, vt));
    uint32_t mask = m0 | (m1 << 16);
    if (!mask)
        return 0;
    return (31 - __builtin_clz(mask)) >> 1;
#else
    uint32_t mask = 0;
    for (int i = 0; i < 16; i++) {
        if ((uint32_t)u16(d, off + i * 2) < thresh)
            mask |= 1u << i;
    }
    return mask ? (31 - __builtin_clz(mask)) : 0;
#endif
}

static inline int cum_n(const Dec *d, int off, int n, uint32_t code) {
    uint32_t thresh = (code & 0x3FFFu) + 1u;
#if defined(__SSE2__)
    if (n == 16)
        return cum16(d, off, code);
    if (n == 32) {
        __m128i vt = _mm_set1_epi16((short)thresh);
        uint32_t m0 = (uint32_t)_mm_movemask_epi8(_mm_cmplt_epi16(_mm_loadu_si128((const __m128i *)(d->m + off)), vt));
        uint32_t m1 = (uint32_t)_mm_movemask_epi8(_mm_cmplt_epi16(_mm_loadu_si128((const __m128i *)(d->m + off + 16)), vt));
        uint32_t m2 = (uint32_t)_mm_movemask_epi8(_mm_cmplt_epi16(_mm_loadu_si128((const __m128i *)(d->m + off + 32)), vt));
        uint32_t m3 = (uint32_t)_mm_movemask_epi8(_mm_cmplt_epi16(_mm_loadu_si128((const __m128i *)(d->m + off + 48)), vt));
        uint64_t mask = (uint64_t)m0 | ((uint64_t)m1 << 16) | ((uint64_t)m2 << 32) | ((uint64_t)m3 << 48);
        return mask ? (63 - __builtin_clzll(mask)) >> 1 : 0;
    }
    if (n == 24) {
        __m128i vt = _mm_set1_epi16((short)thresh);
        uint32_t m0 = (uint32_t)_mm_movemask_epi8(_mm_cmplt_epi16(_mm_loadu_si128((const __m128i *)(d->m + off)), vt));
        uint32_t m1 = (uint32_t)_mm_movemask_epi8(_mm_cmplt_epi16(_mm_loadu_si128((const __m128i *)(d->m + off + 16)), vt));
        uint32_t m2 = (uint32_t)_mm_movemask_epi8(_mm_cmplt_epi16(_mm_loadu_si128((const __m128i *)(d->m + off + 32)), vt));
        uint64_t mask = (uint64_t)m0 | ((uint64_t)m1 << 16) | ((uint64_t)m2 << 32);
        return mask ? (63 - __builtin_clzll(mask)) >> 1 : 0;
    }
#endif
    int sym = 0;
    for (int i = 0; i < n; i++) {
        if ((uint32_t)u16(d, off + i * 2) < thresh)
            sym = i;
    }
    return sym;
}

static inline int adapt_tbl_idx(int width, int base) {
    switch (base) {
    case 0x406F: return width == 16 ? 0 : -1;
    case 0x406E: return width == 24 ? 1 : -1;
    case 0x406B: return width == 24 ? 2 : -1;
    case 0x4069: return width == 24 ? 3 : -1;
    case 0x405F: return width == 32 ? 4 : -1;
    case 0x4060: return width == 32 ? 5 : -1;
    case 0x4064: return width == 32 ? 6 : -1;
    default: return -1;
    }
}

static inline void adapt(Dec *d, int off, int sym, int width, int base) {
    int ti = adapt_tbl_idx(width, base);
    if (ti >= 0) {
        const uint16_t *tgt = &dec_adapt_tgt[ti][sym][0];
        uint8_t *p = d->m + off;
#if defined(__SSE2__)
        if (width == 16) {
            __m128i c0 = _mm_loadu_si128((const __m128i *)(p));
            __m128i c1 = _mm_loadu_si128((const __m128i *)(p + 16));
            __m128i t0 = _mm_load_si128((const __m128i *)(tgt));
            __m128i t1 = _mm_load_si128((const __m128i *)(tgt + 8));
            c0 = _mm_add_epi16(c0, _mm_srai_epi16(_mm_sub_epi16(t0, c0), 7));
            c1 = _mm_add_epi16(c1, _mm_srai_epi16(_mm_sub_epi16(t1, c1), 7));
            _mm_storeu_si128((__m128i *)(p), c0);
            _mm_storeu_si128((__m128i *)(p + 16), c1);
            return;
        }
        if (width == 24) {
            __m128i c0 = _mm_loadu_si128((const __m128i *)(p));
            __m128i c1 = _mm_loadu_si128((const __m128i *)(p + 16));
            __m128i c2 = _mm_loadu_si128((const __m128i *)(p + 32));
            __m128i t0 = _mm_load_si128((const __m128i *)(tgt));
            __m128i t1 = _mm_load_si128((const __m128i *)(tgt + 8));
            __m128i t2 = _mm_load_si128((const __m128i *)(tgt + 16));
            c0 = _mm_add_epi16(c0, _mm_srai_epi16(_mm_sub_epi16(t0, c0), 7));
            c1 = _mm_add_epi16(c1, _mm_srai_epi16(_mm_sub_epi16(t1, c1), 7));
            c2 = _mm_add_epi16(c2, _mm_srai_epi16(_mm_sub_epi16(t2, c2), 7));
            _mm_storeu_si128((__m128i *)(p), c0);
            _mm_storeu_si128((__m128i *)(p + 16), c1);
            _mm_storeu_si128((__m128i *)(p + 32), c2);
            return;
        }
        __m128i c0 = _mm_loadu_si128((const __m128i *)(p));
        __m128i c1 = _mm_loadu_si128((const __m128i *)(p + 16));
        __m128i c2 = _mm_loadu_si128((const __m128i *)(p + 32));
        __m128i c3 = _mm_loadu_si128((const __m128i *)(p + 48));
        __m128i t0 = _mm_load_si128((const __m128i *)(tgt));
        __m128i t1 = _mm_load_si128((const __m128i *)(tgt + 8));
        __m128i t2 = _mm_load_si128((const __m128i *)(tgt + 16));
        __m128i t3 = _mm_load_si128((const __m128i *)(tgt + 24));
        c0 = _mm_add_epi16(c0, _mm_srai_epi16(_mm_sub_epi16(t0, c0), 7));
        c1 = _mm_add_epi16(c1, _mm_srai_epi16(_mm_sub_epi16(t1, c1), 7));
        c2 = _mm_add_epi16(c2, _mm_srai_epi16(_mm_sub_epi16(t2, c2), 7));
        c3 = _mm_add_epi16(c3, _mm_srai_epi16(_mm_sub_epi16(t3, c3), 7));
        _mm_storeu_si128((__m128i *)(p), c0);
        _mm_storeu_si128((__m128i *)(p + 16), c1);
        _mm_storeu_si128((__m128i *)(p + 32), c2);
        _mm_storeu_si128((__m128i *)(p + 48), c3);
        return;
#else
        for (int i = 0; i < width; i++) {
            uint16_t cur, nv;
            memcpy(&cur, p + i * 2, 2);
            int diff = (int)(int16_t)(uint16_t)(tgt[i] - cur);
            nv = (uint16_t)(cur + (diff >> 7));
            memcpy(p + i * 2, &nv, 2);
        }
        return;
#endif
    }
    int nsym = 0x407F - base;
    for (int i = 0; i < width; i++) {
        int cur = u16(d, off + i * 2);
        int row = i <= sym ? i : (i < nsym ? ((base + i) & 0xFFFF) : 0x4000);
        int diff = (int)(int16_t)(uint16_t)(row - cur);
        set16(d, off + i * 2, (uint32_t)(cur + (diff >> 7)));
    }
}

static inline void emit_byte(Dec *d, int b) {
    d->win[d->bias + d->pos] = (uint8_t)b;
    d->pos++;
}

static inline int ensure_win(Dec *d, size_t extra) {
    size_t need = d->bias + d->pos + extra + 64;
    if (need <= d->win_cap)
        return 0;
    size_t ncap = d->win_cap ? d->win_cap : 0x40000;
    while (ncap < need) {
        if (ncap > ((size_t)-1) / 2)
            return -1;
        ncap *= 2;
    }
    uint8_t *nw = realloc(d->win, ncap);
    if (!nw)
        return -1;
    memset(nw + d->win_cap, 0, ncap - d->win_cap);
    d->win = nw;
    d->win_cap = ncap;
    return 0;
}

static inline int nibble(Dec *d, int model, int normalize) {
    uint32_t code;
    if (normalize)
        code = norm(d);
    else {
        if (d->r34 <= 0xFFFFu)
            refill(d);
        code = d->r34;
    }
    int sym = cum16(d, model, code);
    uint16_t lo_c = u16(d, model + sym * 2);
    uint16_t hi_c = u16(d, model + (((sym + 1) & 0xF) * 2));
    d->r34 = (code >> 14) * ((hi_c - lo_c) & 0x3FFFu) + ((code - lo_c) & 0x3FFFu);
    adapt(d, model, sym, 16, 0x406F);
    return sym;
}

static inline void literal(Dec *d) {
    int prev = d->win[d->bias + d->pos - 1];
    int cls = DEC_LITBIT[prev];
    int model = 0x11C0 + cls * 0xA20;
    int hi = nibble(d, model, 1);
    int lo = nibble(d, model + 0x20 + hi * 0x20, 1);
    emit_byte(d, (hi << 4) | lo);
}

static inline void matched_literal(Dec *d) {
    int prev = d->win[d->bias + d->pos - 1];
    int litbit = DEC_LITBIT[prev];
    int cls = DEC_LITCLASS[d->state];
    uint32_t dist = dist_get(d, 0);
    size_t wi = d->bias + d->pos;
    int match = (dist <= wi) ? d->win[wi - dist] : 0;
    int model = ((cls - 1) * 16 + litbit * 81 + 0x9F + (match >> 4)) * 32;
    int hi = nibble(d, model, 0);
    int model2;
    if ((((match ^ (hi << 4)) & 0xFF) > 0x0F))
        model2 = (litbit * 81 + hi + 0x8F) * 32;
    else
        model2 = ((cls - 1) * 16 + litbit * 81 + 0xBF + (match & 0x0F)) * 32;
    int lo = nibble(d, model2, 1);
    emit_byte(d, (hi << 4) | lo);
}

static inline int decode_cum(Dec *d, int model, int width, int normalize) {
    uint32_t code;
    if (normalize)
        code = norm(d);
    else {
        if (d->r34 <= 0xFFFFu)
            refill(d);
        code = d->r34;
    }
    int sym = cum_n(d, model, width, code);
    uint16_t lo_c = u16(d, model + sym * 2);
    uint16_t hi_c = u16(d, model + ((sym + 1 == width) ? 0 : (sym + 1) * 2));
    d->r34 = (code >> 14) * ((hi_c - lo_c) & 0x3FFFu) + ((code - lo_c) & 0x3FFFu);
    adapt(d, model, sym, width, width > 16 ? 0x4069 : 0x406F);
    return sym;
}

static inline int decode_model(Dec *d, int model, int normalize) {
    uint32_t code = normalize ? norm(d) : d->r34;
    int sym = cum16(d, model, code);
    uint16_t lo = u16(d, model + sym * 2);
    uint16_t hi = u16(d, model + (((sym + 1) & 0xF) * 2));
    d->r34 = (code >> 14) * ((hi - lo) & 0x3FFFu) + ((code - lo) & 0x3FFFu);
    adapt(d, model, sym, 16, 0x406F);
    return sym;
}

static inline int copy_match(Dec *d, uint32_t dist, int length) {
    if (ensure_win(d, (size_t)length))
        return -1;
    size_t wi = d->bias + d->pos;
    if (dist == 0 || dist > wi) {
        for (int i = 0; i < length; i++) {
            size_t src = wi - dist;
            d->win[wi] = (dist > 0 && src < d->win_cap) ? d->win[src] : 0;
            wi++;
        }
    } else if (dist == 1) {
        memset(d->win + wi, d->win[wi - 1], (size_t)length);
    } else if (dist >= (uint32_t)length) {
        memcpy(d->win + wi, d->win + wi - dist, (size_t)length);
    } else {
        uint8_t *dst = d->win + wi;
        const uint8_t *src = dst - dist;
        for (int i = 0; i < length; i++)
            dst[i] = src[i];
    }
    d->pos += (size_t)length;
    return 0;
}

static inline int match_short(Dec *d) {
    int dist_sym = decode_model(d, 0xA790 + d->state * 32, 0);
    static const int b100[16] = {0, 0, 0, 0, -1, 1, -2, 2, -3, 3, -1, 1, -2, 2, -3, 3};
    static const int b120[16] = {0, 1, 2, 3, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1};
    static const int b130[16] = {0, 1, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3};
    uint32_t dists[4];
    for (int i = 0; i < 4; i++)
        dists[i] = dist_get(d, i);
    uint32_t dist = (uint32_t)(b100[dist_sym] + (int)dists[b120[dist_sym]]);
    int rot = b130[dist_sym] ^ 1;
    if (rot > 1) {
        uint32_t saved = dists[rot];
        dists[3] = saved;
        dists[2] = dists[1];
        dists[1] = dists[0];
        dists[0] = dist;
    } else {
        dists[1] = dists[rot];
        dists[0] = dist;
    }
    for (int i = 0; i < 4; i++)
        dist_set(d, i, dists[i]);
    int len_index = (dist_sym == 0 ? 0 : 1) + d->state * 2;
    int len_sym = decode_model(d, 0xA950 + len_index * 32, 1);
    static const int bases[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 15, 23, 39, 71, 135};
    static const int extra_tab[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 0};
    int extra = extra_tab[len_sym] ? (int)getbits(d, extra_tab[len_sym]) : 0;
    int mlen = 1 + bases[len_sym] + extra;
    return copy_match(d, dist, mlen);
}

static inline int match_long(Dec *d) {
    size_t start_pos = d->pos;
    int len_slot = decode_cum(d, 0x9AE0, 24, 0);
    int hi = decode_cum(d, 0x9DD0 + len_slot * 32, 16, 1);
    int lo = decode_cum(d, 0x9B10 + len_slot * 32, 16, 1);
    if (len_slot)
        lo = (lo << len_slot) | (int)getbits(d, len_slot);
    int slot = hi | (lo << 4);
    uint32_t base = 256u * ((1u << len_slot) - 1u);
    uint32_t dist = base + (uint32_t)slot + 1u;
    dist_set(d, 3, dist_get(d, 2));
    dist_set(d, 2, dist_get(d, 1));
    dist_set(d, 1, dist_get(d, 0));
    dist_set(d, 0, dist);
    int mag = dist ? (31 - __builtin_clz(dist)) : 0;
    int len_ctx = mag >> 3;
    int len_sym = decode_cum(d, 0xA090 + (len_ctx + d->state * 4) * 32, 16, 1);
    static const int extra_tab[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6};
    static const int base_tab[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 16, 24, 40, 72};
    int extra = extra_tab[len_sym] ? (int)getbits(d, extra_tab[len_sym]) : 0;
    int mlen = 2 + base_tab[len_sym] + extra;
    if (copy_match(d, dist, mlen))
        return -1;
    if (start_pos > 0) {
        uint8_t c0 = d->win[d->bias + start_pos - 1];
        uint8_t c1 = d->win[d->bias + start_pos];
        if (rolz_push(d, c0, start_pos, (uint8_t)mlen))
            return -1;
        if (rolz_push(d, c1, start_pos + 1, (uint8_t)(mlen - 1)))
            return -1;
    }
    return 0;
}

static inline int bsr32(uint32_t v) {
    return v ? (31 - __builtin_clz(v)) : 0;
}

static inline int match_rolz(Dec *d) {
    /* 0x431880 (0x42cea0): extra = 0x42c4c0, sub = bases[0] = 0 */
    static const uint8_t IDX_EXTRA[27] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
        14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26
    };
    static const uint32_t IDX_BASE[27] = {
        0, 1, 3, 7, 15, 31, 63, 127, 255, 511, 1023, 2047, 4095, 8191,
        16383, 32767, 65535, 131071, 262143, 524287, 1048575, 2097151,
        4194303, 8388607, 16777215, 33554431, 67108863
    };
    /* 0x431b40 (0x42ce60): extra = 0x42c540, sub = bases[10] = 136 */
    static const uint8_t LEN_EXTRA[22] = {
        6, 5, 4, 3, 2, 2, 2, 1, 0, 0, 0,
        0, 0, 0, 1, 1, 2, 2, 3, 4, 5, 6
    };
    static const uint32_t LEN_BASE[22] = {
        0, 64, 96, 112, 120, 124, 128, 132, 134, 135, 136,
        137, 138, 139, 140, 142, 144, 148, 152, 160, 176, 208
    };

    size_t start_pos = d->pos;
    uint8_t prev = d->win[d->bias + start_pos - 1];
    int imodel = 0xB5D0 + (int)prev * 64;
    uint32_t code = d->r34;
    int isym = cum_n(d, imodel, 32, code);
    if (isym >= 27)
        return -1;
    uint16_t lo_c = u16(d, imodel + isym * 2);
    uint16_t hi_c = u16(d, imodel + (((isym + 1) & 0x1F) * 2));
    d->r34 = (code >> 14) * ((hi_c - lo_c) & 0x3FFFu) + ((code - lo_c) & 0x3FFFu);
    adapt(d, imodel, isym, 32, 0x4064);

    uint32_t delta = IDX_BASE[isym];
    if (IDX_EXTRA[isym])
        delta += getbits(d, IDX_EXTRA[isym]);

    RolzHist *h = &d->rolz[prev];
    if (delta >= h->count)
        return -1;
    RolzEntry *ent = &h->data[h->count - 1 - delta];
    size_t ref_pos = ent->pos;
    if (ref_pos >= start_pos)
        return -1;
    uint32_t dist = (uint32_t)(start_pos - ref_pos);
    dist_set(d, 3, dist_get(d, 2));
    dist_set(d, 2, dist_get(d, 1));
    dist_set(d, 1, dist_get(d, 0));
    dist_set(d, 0, dist);

    int base_len = ent->len;
    int pred_len = ent->pred_len;
    int lctx;
    if (pred_len == 0) {
        lctx = (bsr32(delta + 1) & ~7) | bsr32((uint32_t)base_len);
    } else if (pred_len < base_len) {
        lctx = 0x20 | bsr32((uint32_t)(base_len - pred_len));
    } else {
        lctx = 0x28 | bsr32((uint32_t)(pred_len - base_len + 1));
        base_len = pred_len;
    }

    int lmodel = 0xACD0 + lctx * 48;
    code = norm(d);
    int lsym = cum_n(d, lmodel, 24, code);
    if (lsym >= 22)
        return -1;
    lo_c = u16(d, lmodel + lsym * 2);
    hi_c = (lsym < 23) ? u16(d, lmodel + (lsym + 1) * 2) : 0x4000;
    d->r34 = (code >> 14) * ((hi_c - lo_c) & 0x3FFFu) + ((code - lo_c) & 0x3FFFu);
    adapt(d, lmodel, lsym, 24, 0x4069);

    int lval = (int)LEN_BASE[lsym] - 136;
    if (LEN_EXTRA[lsym])
        lval += (int)getbits(d, LEN_EXTRA[lsym]);
    int mlen = base_len + lval;
    if (mlen < 0 || mlen > 65536)
        return -1;
    ent->pred_len = (uint8_t)(mlen + 1);

    if (ensure_win(d, (size_t)mlen))
        return -3;
    if (dist >= (uint32_t)mlen) {
        memcpy(d->win + d->bias + start_pos, d->win + d->bias + ref_pos, (size_t)mlen);
    } else {
        uint8_t *dst = d->win + d->bias + start_pos;
        const uint8_t *src = d->win + d->bias + ref_pos;
        for (int i = 0; i < mlen; i++)
            dst[i] = src[i];
    }
    d->pos += (size_t)mlen;
    if (rolz_push(d, prev, start_pos, (uint8_t)mlen))
        return -3;
    return 0;
}

static inline int pred_symbol(Dec *d, int model, int width, int base) {
    uint32_t code = norm(d);
    int sym = cum_n(d, model, width, code);
    int mask = (width == 16) ? 0xF : 0x1F;
    uint16_t lo_c = u16(d, model + sym * 2);
    uint16_t hi_c = u16(d, model + (((sym + 1) & mask) * 2));
    d->r34 = (code >> 14) * ((hi_c - lo_c) & 0x3FFFu) + ((code - lo_c) & 0x3FFFu);
    adapt(d, model, sym, width, base);
    return sym;
}

static inline int prob_off(int ca, int cb) {
    int m0 = DEC_RZ_NEXT[0x200 + ca];
    int m1 = DEC_RZ_NEXT[0x200 + cb];
    return 0x9560 + (m1 + m0 * 8 + 0x270) * 2;
}

#if defined(__SSE2__) && (defined(__x86_64__) || defined(__i386__)) && (defined(__GNUC__) || defined(__clang__))
#define RZ_DEC_X86_AVX2 1
#endif
extern int dec_use_avx2;

/* Split cold refill state from the two hot range-coder words. */
typedef struct {
    const uint8_t *p;
    size_t plen;
    const RzPayload *blocks;
    size_t nblocks, iblock;
    int idx, nwords, loaded;
} RSlow;

static inline void rs_init_slow(RSlow *s, const Dec *d) {
    s->p = d->p;
    s->plen = d->plen;
    s->blocks = d->blocks;
    s->nblocks = d->nblocks;
    s->iblock = d->iblock;
    s->idx = d->idx;
    s->nwords = d->nwords;
    s->loaded = d->loaded;
}

static inline void rs_save(uint32_t r34, uint32_t r38, const RSlow *s, Dec *d) {
    d->r34 = r34;
    d->r38 = r38;
    d->p = s->p;
    d->plen = s->plen;
    d->iblock = s->iblock;
    d->idx = s->idx;
    d->nwords = s->nwords;
    d->loaded = s->loaded;
}

static inline uint16_t rs_word(const uint8_t *p, size_t plen, int i) {
    if (i < 0 || (size_t)i >= plen / 2)
        return 0;
    uint16_t v;
    memcpy(&v, p + (size_t)i * 2, 2);
    return v;
}

static __attribute__((noinline)) uint64_t rs_refill_slow(RSlow *s, uint32_t a, uint32_t b) {
    uint32_t na = a, nb = b;
    if (!s->loaded) {
        int n = s->nwords;
        na = ((uint32_t)rs_word(s->p, s->plen, n - 1) << 16) | rs_word(s->p, s->plen, n - 2);
        nb = ((uint32_t)rs_word(s->p, s->plen, n - 3) << 16) | rs_word(s->p, s->plen, n - 4);
        s->idx = n - 4;
        s->loaded = 1;
    } else if (s->idx <= 0) {
        if (s->iblock < s->nblocks) {
            const RzPayload *bl = &s->blocks[s->iblock++];
            s->p = bl->payload;
            s->plen = bl->len;
            s->nwords = (int)(bl->len / 2);
            int n = s->nwords;
            na = ((uint32_t)rs_word(s->p, s->plen, n - 1) << 16) | rs_word(s->p, s->plen, n - 2);
            nb = ((uint32_t)rs_word(s->p, s->plen, n - 3) << 16) | rs_word(s->p, s->plen, n - 4);
            s->idx = n - 4;
            s->loaded = 1;
        } else {
            na <<= 16;
        }
    } else {
        s->idx -= 1;
        uint16_t w;
        memcpy(&w, s->p + (size_t)s->idx * 2, 2);
        na = (a << 16) | w;
    }
    return ((uint64_t)na << 32) | nb;
}

static inline __attribute__((always_inline)) uint32_t rs_norm(uint32_t *pr34, uint32_t *pr38, RSlow *s) {
    uint32_t na = *pr38;
    uint32_t nb = *pr34;
    *pr34 = na;
    *pr38 = nb;
    if (__builtin_expect(na <= 0xFFFFu, 0)) {
        if (__builtin_expect(s->loaded && s->idx > 0, 1)) {
            s->idx -= 1;
            uint16_t w;
            memcpy(&w, s->p + (size_t)s->idx * 2, 2);
            *pr34 = (na << 16) | w;
            return *pr34;
        }
        uint64_t p = rs_refill_slow(s, na, nb);
        *pr34 = (uint32_t)(p >> 32);
        *pr38 = (uint32_t)p;
        return *pr34;
    }
    return na;
}

static inline __attribute__((always_inline)) uint32_t rs_getbits16(uint32_t *pr34, uint32_t *pr38, RSlow *s, int n) {
    uint32_t code = rs_norm(pr34, pr38, s);
    uint32_t val = code & ((1u << n) - 1u);
    *pr34 = code >> n;
    return val;
}

static inline __attribute__((always_inline)) uint32_t rs_getbits32(uint32_t *pr34, uint32_t *pr38, RSlow *s, int n) {
    int hn = n - 16;
    uint32_t code = rs_norm(pr34, pr38, s);
    uint32_t hi = code & ((1u << hn) - 1u);
    *pr34 = code >> hn;
    uint32_t lo = rs_getbits16(pr34, pr38, s, 16);
    return (hi << 16) | lo;
}

static inline uint32_t rs_getbits_slow(uint32_t *pr34, uint32_t *pr38, RSlow *s, int n) {
    if (n <= 16)
        return rs_getbits16(pr34, pr38, s, n);
    uint32_t hi = rs_getbits_slow(pr34, pr38, s, n - 16);
    uint32_t lo = rs_getbits16(pr34, pr38, s, 16);
    return (hi << 16) | lo;
}

static inline __attribute__((always_inline)) uint32_t rs_getbits(uint32_t *pr34, uint32_t *pr38, RSlow *s, int n) {
    if (__builtin_expect(n > 16, 0)) {
        if (__builtin_expect(n > 32, 0)) {
            uint32_t hi = rs_getbits_slow(pr34, pr38, s, n - 16);
            uint32_t lo = rs_getbits16(pr34, pr38, s, 16);
            return (hi << 16) | lo;
        }
        return rs_getbits32(pr34, pr38, s, n);
    }
    return rs_getbits16(pr34, pr38, s, n);
}
#endif
