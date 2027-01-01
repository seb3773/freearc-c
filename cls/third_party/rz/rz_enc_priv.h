#ifndef RZ_ENC_PRIV_H
#define RZ_ENC_PRIV_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "rz_encode.h"
#include "rz_common.h"
#include "rz_model.h"
#include "rz_h9.h"
#include "rz_match.h"

/* Shared encoder internals: state structures, lookup tables, inline model
 * primitives and the interfaces between the encoder modules:
 *   rz_encode.c       DP engine, compression loop, table initialization
 *   rz_enc_emit.c     range-coded token/record emitters, ROLZ tree, step_encode
 *   rz_enc_handlers.c jump-handler emitters 0-9, 14 and 15
 *   rz_enc_lms.c      predictive jump-handler emitters 10-13
 *   rz_enc_cost.c     pricing models used by the DP parser
 *   rz_enc_filter.c   executable filter encoder, command stream, repeat finder
 *   rz_enc_archive.c  archive assembly
 */

extern const uint8_t *const STATE;
extern const uint8_t *const LITCLASS;
extern const uint8_t *const LITBIT;
extern const uint8_t *const RZ_NEXT_PTR;
extern const uint8_t *const RZ_H14_PTR;
extern const uint8_t *const RZ_INIT_PTR;
extern const uint8_t *const RZ_CMD_TBL;

static const int RGB_COUNTS_A[17] = {7, 6, 5, 4, 3, 2, 1, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7};
static const int RGB_BASES_A[17] = {0, 128, 192, 224, 240, 248, 252, 254, 255, 256, 257, 259, 263, 271, 287, 319, 383};
static const int RGB_COUNTS_B[17] = {8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6, 7, 8};
static const int RGB_BASES_B[17] = {0, 256, 384, 448, 480, 496, 504, 508, 510, 511, 513, 517, 525, 541, 573, 637, 765};
static const int PAIR_COUNTS_C[16] = {0, 0, 1, 2, 3, 4, 5, 6, 6, 5, 4, 3, 2, 1, 0, 0};
static const int PAIR_BASES_C[16] = {0, 1, 2, 4, 8, 16, 32, 64, 128, 192, 224, 240, 248, 252, 254, 255};
static const int SHORT_B100[16] = {0, 0, 0, 0, -1, 1, -2, 2, -3, 3, -1, 1, -2, 2, -3, 3};
static const int SHORT_B120[16] = {0, 1, 2, 3, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1};
static const int SHORT_B130[16] = {0, 1, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3};
static const int SHORT_BASES[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 11, 15, 23, 39, 71, 135};
static const int SHORT_EXTRA[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 0};
static const int LONG_BASES[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 12, 16, 24, 40, 72};
static const int LONG_EXTRA[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6};

/* Precomputed O(1) lookup tables */

/* Runtime tables filled by init_enc_tables() */
extern uint8_t g_rolz_len_sym[272], g_rolz_len_extra[272];
extern uint8_t g_short_len_sym[138], g_long_len_sym[138];
extern uint8_t g_byte_sym[256], g_byte_extra[256];
extern uint8_t g_range_a_sym[512], g_range_b_sym[1024], g_range_c_sym[256];
extern uint16_t g_range_a_extra[512], g_range_b_extra[1024];
extern uint8_t g_range_c_extra[256];
extern uint32_t g_dword_raw[32], g_dword_base[32], g_dword_sub;
extern int g_tables_ready;

void init_enc_tables(void);

typedef struct {
    uint32_t head;
    uint32_t src;
    uint32_t len;
} RepeatRec;

typedef struct {
    size_t pos;
    uint8_t len;
    uint8_t pred_len;
} RolzEntry;

typedef struct {
    RolzEntry *data;
    size_t count;
    size_t cap;
    uint32_t *ht;   /* open-addressing pos -> slot+1 map */
    size_t ht_cap;  /* power of two, 0 when empty */
} RolzHist;

typedef struct {
    uint32_t left, right, seq, pos;
    uint8_t len, pred;
} RNode;

typedef struct {
    RNode *node;
    uint32_t *h2, *h3, *h4;
    uint32_t ctx[256];
    uint32_t counter, base;
    uint32_t cap, age, dist, shift, h4n;
} RTree;

typedef struct {
    uint16_t a, b;
} Rec;

typedef struct {
    int16_t h0[16], h1[16], h2[2][16];
    int16_t w0[2][16], w1[2][16], w2[2][16];
    int bank0, bank1, toggle;
    int marker;
    int mstate[2];
    uint32_t macc[2];
} GzipState;

typedef struct {
    int16_t h0[16], h1[16], h2[16];
    int16_t w0[16], w1[16], w2[16];
    size_t marker;
    int mstate;
    uint32_t macc;
} H12State;

typedef struct {
    int16_t h0[16], h1[16];
    int16_t w0[16], w1[16];
    size_t marker;
    int mstate;
    uint32_t macc;
} H10State;

typedef struct {
    _Alignas(16) uint8_t m[90112];
    uint8_t *win;
    size_t win_cap;
    size_t bias;
    size_t pos;
    int state;
    const uint8_t *pending;
    size_t in_n;
    Rec *recs;
    size_t nrec, crec;
    GzipState gz;
    uint32_t h9_stride;
    const H9Ctx *h9;
    H12State h12;
    H10State h10;
    RolzHist rolz[256];
    RTree rtree;
} Enc;

enum { PK_L = 1, PK_S = 2, PK_J = 3, PK_M = 4, PK_C = 5, PK_R = 6 };
typedef struct {
    int32_t a;
    uint16_t b;
    uint8_t kind;
    uint8_t c;
    uint8_t d;
    uint8_t e;
    uint32_t f;
} Step;


typedef struct {
    uint32_t lit;
    uint32_t sh;
    uint32_t lg;
    uint32_t jump;
    uint32_t rz;
} DecPrices;
typedef struct {
    _Alignas(16) uint8_t state[0x220];
    size_t next_blk;
    size_t cached_blk;
    uint32_t cached_cost;
} H14Pricer;
typedef struct {
    uint8_t models[0x310];
    H10State st;
    size_t next_blk;
} H10Pricer;
typedef struct {
    int16_t h[16], w[16];
    int16_t h2[16], w2[16];
    int16_t h3[16], w3[16];
    uint8_t model[0x310];
    size_t next_blk;
    int phase;
} H12Pricer;
typedef struct {
    int16_t h0[16], h1[16], h2[2][16];
    int16_t w0[2][16], w1[2][16], w2[2][16];
    int bank0, bank1, toggle;
    uint8_t model[2][0x310];
    size_t next_blk;
    int phase;
} H13Pricer;
typedef struct {
    int16_t h0[16], h1[16];
    int16_t w0[2][16], w1[2][16];
    int bank0, bank1;
    int ch;
    uint8_t model[2][0x310];
    size_t next_blk;
} H11Pricer;

static const uint8_t RZ_IDX_EXTRA[27] = {
    0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
    14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26
};
static const uint32_t RZ_IDX_BASE[27] = {
    0, 1, 3, 7, 15, 31, 63, 127, 255, 511, 1023, 2047, 4095, 8191,
    16383, 32767, 65535, 131071, 262143, 524287, 1048575, 2097151,
    4194303, 8388607, 16777215, 33554431, 67108863
};
static const uint8_t RZ_LEN_EXTRA[22] = {
    6, 5, 4, 3, 2, 2, 2, 1, 0, 0, 0,
    0, 0, 0, 1, 1, 2, 2, 3, 4, 5, 6
};
static const uint32_t RZ_LEN_BASE[22] = {
    0, 64, 96, 112, 120, 124, 128, 132, 134, 135, 136,
    137, 138, 139, 140, 142, 144, 148, 152, 160, 176, 208
};


/* Emit module (rz_enc_emit.c) */
int step_encode(Enc *e, const Step *st);
uint8_t *flush_recs(const Rec *recs, size_t nrec, size_t *out_n);
int rt_init(RTree *t, uint32_t window);
void rt_free(RTree *t);
int rt_insert(RTree *t, const uint8_t *data, size_t n, size_t start, uint8_t len);
void rolz_clear(RolzHist *rolz);
int rolz_committed_find(const RolzHist *committed, size_t target,
                        RolzEntry *out, uint32_t *rev_idx);
extern int allow_rolz, allow_rolz_comb;
int rolz_index_sym(uint32_t delta, int *sym, int *extra);
int rolz_len_sym(int lval, int *sym, int *extra);

/* Handler modules (rz_enc_handlers.c, rz_enc_lms.c) */
int encode_nibble32(Enc *e);
int encode_raw32(Enc *e);
int encode_wordpred_handler(Enc *e);
int encode_byte_handler(Enc *e, int kind);
int encode_stride_handler(Enc *e, int kind);
int encode_pair_handler(Enc *e);
int encode_word_handler(Enc *e);
int encode_dword_handler(Enc *e);
int encode_rgb_handler(Enc *e);
int encode_rgb2d_handler(Enc *e, uint32_t stride);
int encode_lms8m_handler(Enc *e);
int encode_lms8s_handler(Enc *e);
int encode_lms16_handler(Enc *e);
int encode_gzip_handler(Enc *e);
int h10_block(H10State *s, uint8_t *m, int mbase, const uint8_t *data, size_t n, size_t pos, Enc *e, uint32_t *cost);

/* Filter/command module (rz_enc_filter.c) */
int filter_encode(const uint8_t *lit, size_t lit_n,
                  uint8_t **a_out, size_t *a_n,
                  uint8_t **b_out, size_t *b_n,
                  uint8_t **c_out, size_t *c_n,
                  uint32_t **chunk_a, uint32_t **chunk_b, size_t *chunk_n);
uint8_t *encode_commands(uint32_t literal_count, const RepeatRec *reps, size_t nrep,
                         size_t *out_n);
int find_repeats(const uint8_t *data, size_t n, RepeatRec **out, size_t *out_n);

typedef struct {
    uint32_t dirty; /* bit sym set when models for filter sym 0..8 need rebuild */
    uint8_t jdirty; /* set when 0x9AC0 jump symbol table changed */
    uint16_t jprice[16];
    uint16_t s0[2][256];
    uint16_t s1[4][256];
    uint16_t s2[6][256];
    uint16_t s3[8][256];
    uint16_t w4[2][32];
    uint16_t w5[4][32];
    uint16_t dw6[2][32];
    uint16_t rgb7[3][17];
    uint16_t pair8[3][17];
    uint16_t pair8c[16];
} FilterCostCache;

/* Cost module (rz_enc_cost.c) */
void h14_init(H14Pricer *h);
void h10p_init(H10Pricer *p);
void h12p_init(H12Pricer *p, int phase, size_t model_off);
void h13p_init(H13Pricer *p, int phase, size_t m0_off, size_t m1_off);
void h11p_init(H11Pricer *p);
void fcc_init(FilterCostCache *fc);
void compute_decision_prices(const uint8_t *m, const uint8_t *data, size_t pos, int state, DecPrices *dp);
uint32_t literal_cost_dp(const uint8_t *m, const uint8_t *data, size_t pos, int state, uint32_t dist, uint32_t lit_p);
uint32_t literal_cost_full(const uint8_t *m, const uint8_t *data, size_t pos, int state, uint32_t dist);
int short_cost_dp(const uint8_t *m, int state, int dist_sym, int length, uint32_t sh_p, uint32_t *out);
int long_cost_dp(const uint8_t *m, int state, uint32_t dist, int length, uint32_t lg_p, uint32_t *out);
int rolz_cost_dp(const uint8_t *m, uint8_t prev, uint32_t delta, int lctx, int lval, uint32_t rz_p, uint32_t *out);
void init_len_symbol_tables(void);
void eval_filter_08_masked(const uint8_t *p, const FilterCostCache *fc, uint32_t mask, uint32_t out[9]);
int filter_cost_dp(const uint8_t *m, const uint8_t *data, size_t n, size_t pos, int sym, uint32_t jump_p,
                   H9Ctx *h9, H14Pricer *h14, H12Pricer *h12p, H13Pricer *h13p, H11Pricer *h11p, H10Pricer *h10p,
                   FilterCostCache *fc, uint64_t limit, uint32_t *out);

/* Engine (rz_encode.c) */
int compress_bytes(const uint8_t *data, size_t n, uint32_t window, RzEncBlock **out, size_t *out_n,
                   size_t **flush_pos, size_t *flush_n);

static inline uint16_t u16(const Enc *e, int off) {
    uint16_t v;
    memcpy(&v, e->m + off, 2);
    return v;
}

static inline void set16(Enc *e, int off, uint16_t v) {
    memcpy(e->m + off, &v, 2);
}

static inline uint16_t bit_price(const uint8_t *m, int off, int bit) {
    uint32_t idx = (u16_p(m, off) >> 6) & 1023u;
    return bit ? RZ_PRICE_B[idx] : RZ_PRICE_A[idx];
}

static inline void add_rec(Enc *e, uint16_t a, uint16_t b) {
    if (e->nrec == e->crec) {
        size_t ncap = e->crec ? e->crec * 2 : 1024;
        Rec *nr = realloc(e->recs, ncap * sizeof(Rec));
        if (!nr)
            return;
        e->recs = nr;
        e->crec = ncap;
    }
    e->recs[e->nrec].a = a;
    e->recs[e->nrec].b = b;
    e->nrec++;
}

static inline void enc_bit(Enc *e, int off, int value) {
    uint16_t p = u16(e, off);
    uint16_t thresh = (uint16_t)(p >> 4);
    if (value) {
        add_rec(e, (uint16_t)(thresh | 0x1000u), 0);
        set16(e, off, (uint16_t)(p + (((uint16_t)-p) >> 7)));
    } else {
        add_rec(e, (uint16_t)(0x2000u - thresh), thresh);
        set16(e, off, (uint16_t)(p - (p >> 7)));
    }
}

static inline void enc_symbol24(Enc *e, int model, int sym, int base) {
    uint16_t lo = u16(e, model + sym * 2);
    uint16_t hi = sym < 23 ? u16(e, model + (sym + 1) * 2) : 0x4000;
    uint16_t freq = (uint16_t)((hi - lo) & 0x3FFFu);
    add_rec(e, (uint16_t)(freq | 0x4000u), lo);
    adapt_model_buf(e->m, model, sym, 24, base);
}

static inline void enc_raw(Enc *e, int n, uint32_t value) {
    if (n > 16) {
        enc_raw(e, n - 16, value >> 16);
        enc_raw(e, 16, value & 0xFFFFu);
        return;
    }
    if (n)
        add_rec(e, (uint16_t)n, (uint16_t)(value & ((1u << n) - 1u)));
}

static inline void enc_symbol(Enc *e, int model, int sym, int width, int base) {
    uint16_t lo = u16(e, model + sym * 2);
    uint16_t hi = (sym == width - 1) ? 0x4000 : u16(e, model + (sym + 1) * 2);
    uint16_t freq = (uint16_t)((hi - lo) & 0x3FFFu);
    add_rec(e, (uint16_t)(freq | 0x4000u), lo);
    adapt_model_buf(e->m, model, sym, width, base);
}

static inline int prob_off(int ca, int cb) {
    int m0 = RZ_NEXT_PTR[0x200 + ca];
    int m1 = RZ_NEXT_PTR[0x200 + cb];
    return 0x9560 + (m1 + m0 * 8 + 0x270) * 2;
}

static inline void putb(Enc *e, uint8_t b) {
    e->win[e->bias + e->pos] = b;
    e->pos++;
}

static inline uint32_t crc32_update(uint32_t c, const uint8_t *p, size_t n) {
    return rz_crc32_update(c, p, n);
}

static inline uint32_t crc32_of(const uint8_t *p, size_t n) {
    return crc32_update(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

static inline int rolz_index_sym_fast(uint32_t delta, int *sym, int *extra) {
    if (delta >= 134217727u)
        return -1;
    int s = 31 - __builtin_clz(delta + 1u);
    *sym = s;
    *extra = (int)(delta - ((1u << s) - 1u));
    return 0;
}

static inline int rolz_len_sym_fast(int lval, int *sym, int *extra) {
    unsigned t = (unsigned)(lval + 136);
    if (t >= 272u)
        return -1;
    *sym = g_rolz_len_sym[t];
    *extra = g_rolz_len_extra[t];
    return 0;
}

static inline int split_byte_fast(int val, int *extra) {
    int v = val & 0xFF;
    *extra = g_byte_extra[v];
    return g_byte_sym[v];
}

static inline int split_word_fast(int val, int *extra) {
    uint32_t v = (uint32_t)val & 0xFFFFu;
    if (v == 0) {
        *extra = 0;
        return 0;
    }
    if (v < 0x8000u) {
        int s = 32 - __builtin_clz(v);
        *extra = (int)(v - (1u << (s - 1)));
        return s;
    }
    if (v >= 0xFFFEu) {
        *extra = 0;
        return (int)(v - 0xFFFEu + 30u);
    }
    uint32_t inv = 0xFFFFu - v;
    int k = 31 - __builtin_clz(inv);
    int s = 30 - k;
    *extra = (int)(v - (uint32_t)BASE_WORD[s]);
    return s;
}

static inline int split_dword_fast(uint32_t val, uint32_t *extra) {
    uint32_t r = val + g_dword_sub;
    if (r < 0x80000000u) {
        *extra = r;
        return 0;
    }
    if (r >= 0xAAAAAAA9u) {
        *extra = r - 0xAAAAAAA9u;
        return 30;
    }
    if (r == 0x95555554u) {
        *extra = 0;
        return 15;
    }
    int s;
    if (r < 0x95555554u) {
        uint32_t d = 0x95555554u - r;
        int k = (31 - __builtin_clz(d * 3u + 1u)) >> 1;
        s = 15 - k;
    } else {
        uint32_t d = r - 0x95555554u;
        int k = (31 - __builtin_clz(d * 3u + 1u)) >> 1;
        s = 15 + k;
    }
    *extra = r - g_dword_raw[s];
    return s;
}

static inline int split_range_a(int v, int *extra) {
    if ((unsigned)v >= 511u)
        return -1;
    *extra = g_range_a_extra[v];
    return g_range_a_sym[v];
}

static inline int split_range_b(int v, int *extra) {
    if ((unsigned)v >= 1021u)
        return -1;
    *extra = g_range_b_extra[v];
    return g_range_b_sym[v];
}

static inline int split_range_c(int v, int *extra) {
    if ((unsigned)v >= 256u)
        return -1;
    *extra = g_range_c_extra[v];
    return g_range_c_sym[v];
}

static inline int gz_sample(const uint8_t *data, ptrdiff_t pos) {
    if (pos < 0)
        return 0;
    uint16_t v;
    memcpy(&v, data + pos, 2);
    return gz_s16(v);
}

static inline int h12_s16(uint32_t v) {
    return (int)(int16_t)(uint16_t)v;
}

static inline int h12_sample(const uint8_t *data, ptrdiff_t pos) {
    if (pos < 0)
        return 0;
    uint16_t v;
    memcpy(&v, data + pos, 2);
    return h12_s16(v);
}

static inline void h12_shift(int16_t *h, int sample) {
    gz_shift(h, sample, 14);
}

static inline uint8_t data_at(const uint8_t *data, ptrdiff_t pos) {
    return pos < 0 ? 0 : data[pos];
}

static inline int filter_len(int sym) {
    if (sym == 2 || sym == 7) return 9;
    if (sym == 9) return 12;
    if (sym == 10 || sym == 11 || sym == 12 || sym == 13 || sym == 14 || sym == 15) return 32;
    return 8;
}

static inline int h10_s8(uint32_t v) {
    return (int)(int8_t)(uint8_t)v;
}

static inline void h10_shift(int16_t h0[8], int16_t h1[8], int v) {
    int16_t sv = (int16_t)(int16_t)v;
    int16_t old = h1[0];
    for (int i = 0; i < 7; i++) {
        h0[i] = h0[i + 1];
        h1[i] = h1[i + 1];
    }
    h0[7] = old;
    h1[6] = (int16_t)(h1[6] - sv);
    h1[7] = sv;
}

static inline int h10_sample(const uint8_t *data, ptrdiff_t pos) {
    return h10_s8((uint32_t)data_at(data, pos) - 128u);
}

static inline void h11_shift_pair_enc(int16_t ha[8], int16_t hb[8], int v) {
    int16_t old_b0 = hb[0];
    for (int i = 0; i < 7; i++) {
        ha[i] = ha[i + 1];
        hb[i] = hb[i + 1];
    }
    int16_t sv = (int16_t)h10_s8((uint32_t)v);
    ha[7] = old_b0;
    hb[5] = (int16_t)(hb[5] - sv);
    hb[7] = sv;
}


static inline void h14_update_model(uint8_t *m, int model_off, int sym) {
    const uint8_t *tgt_p = RZ_H14_PTR + sym * 64;
#if defined(__SSE2__)
    for (int g = 0; g < 32; g += 16) {
        __m128i cur = _mm_loadu_si128((const __m128i *)(m + model_off + g));
        __m128i tgt = _mm_loadu_si128((const __m128i *)(tgt_p + g));
        cur = _mm_add_epi16(cur, _mm_srai_epi16(_mm_sub_epi16(tgt, cur), 7));
        _mm_storeu_si128((__m128i *)(m + model_off + g), cur);
    }
#else
    for (int k = 0; k < 16; k++) {
        uint16_t cur = u16_p(m, model_off + k * 2);
        uint16_t tgt;
        memcpy(&tgt, tgt_p + k * 2, 2);
        int diff = (int)(int16_t)(uint16_t)((int)tgt - (int)cur);
        uint16_t nv = (uint16_t)(cur + (diff >> 7));
        memcpy(m + model_off + k * 2, &nv, 2);
    }
#endif
}


enum {
    RT_DEPTH = 99,
    RT_H2 = 65536,
    RT_H3 = 1 << 20,
    RT_EMPTY = 0xA0000000u
};

static inline uint32_t rt_mix(uint32_t h) {
    h = h + h * 8u;
    h = (h ^ (h >> 4)) * 0x27d4eb2du;
    return (h >> 15) ^ h;
}


static inline uint8_t rt_at(const uint8_t *data, size_t n, ptrdiff_t pos) {
    return (pos >= 0 && (size_t)pos < n) ? data[pos] : 0;
}


static inline void rt_bytes(const uint8_t *data, size_t n, ptrdiff_t pos, uint8_t out[8]) {
    if (pos >= 0 && (size_t)pos + 8 <= n) {
        memcpy(out, data + pos, 8);
        return;
    }
    for (int k = 0; k < 8; k++)
        out[k] = rt_at(data, n, pos + k);
}


static inline size_t rt_common(const uint8_t *data, size_t n, ptrdiff_t a, ptrdiff_t b, size_t start) {
    size_t m = start;
    if (a >= 0 && b >= 0 && (size_t)a + 0x89 <= n && (size_t)b + 0x89 <= n) {
#if defined(__SSE2__)
        while (m + 16 <= 0x89) {
            __m128i va = _mm_loadu_si128((const __m128i *)(data + a + m));
            __m128i vb = _mm_loadu_si128((const __m128i *)(data + b + m));
            unsigned mask = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(va, vb));
            if (mask != 0xFFFFu)
                return m + (size_t)__builtin_ctz((~mask) & 0xFFFFu);
            m += 16;
        }
#endif
        while (m + 8 <= 0x89) {
            uint64_t va, vb;
            memcpy(&va, data + a + m, 8);
            memcpy(&vb, data + b + m, 8);
            if (va != vb)
                return m + (size_t)(__builtin_ctzll(va ^ vb) >> 3);
            m += 8;
        }
    }
    while (m < 0x89 && rt_at(data, n, a + (ptrdiff_t)m) == rt_at(data, n, b + (ptrdiff_t)m))
        m++;
    return m;
}


static inline uint32_t rt_slot(const RTree *t, uint32_t idx) {
    uint32_t d = idx - t->base;
    if ((int32_t)d < 0)
        d += t->cap;
    return d;
}


static inline int rolz_lctx(uint32_t delta, int base_len, int pred_len, int *use_base) {
    if (pred_len == 0) {
        *use_base = base_len;
        return ((31 - __builtin_clz(delta + 1)) & ~7) | (base_len ? 31 - __builtin_clz((uint32_t)base_len) : 0);
    }
    if (pred_len < base_len) {
        *use_base = base_len;
        int d = base_len - pred_len;
        return 0x20 | (d ? 31 - __builtin_clz((uint32_t)d) : 0);
    }
    *use_base = pred_len;
    int d = pred_len - base_len + 1;
    return 0x28 | (d ? 31 - __builtin_clz((uint32_t)d) : 0);
}


static inline void queue_long(uint32_t *queue, uint32_t dist) {
    queue[3] = queue[2];
    queue[2] = queue[1];
    queue[1] = queue[0];
    queue[0] = dist;
}


static inline void queue_short(uint32_t *queue, uint32_t dist, int dist_sym) {
    int rot = SHORT_B130[dist_sym] ^ 1;
    if (rot > 1) {
        uint32_t saved = queue[rot];
        queue[3] = saved;
        queue[2] = queue[1];
        queue[1] = queue[0];
        queue[0] = dist;
    } else {
        queue[1] = queue[rot];
        queue[0] = dist;
    }
}


#endif
