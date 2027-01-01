#include "rz_enc_priv.h"

#include <string.h>

/* Pricing models and filter cost estimation used by the DP parser. */

void compute_decision_prices(const uint8_t *m, const uint8_t *data,
                                           size_t pos, int state, DecPrices *dp) {
    int prev = pos ? data[pos - 1] : 0;
    int c_a = 0x9560 + prev * 4;
    int c_b = 0x9960 + state * 16 + (int)(pos & 3) * 4;
    int p0 = prob_off(m[c_a], m[c_b]);
    dp->lit = bit_price(m, p0, 1);
    uint32_t match = bit_price(m, p0, 0);
    int p1 = prob_off(m[c_a + 1], m[c_b + 1]);
    uint32_t m0 = match + bit_price(m, p1, 0);
    uint32_t m1 = match + bit_price(m, p1, 1);
    int p2 = prob_off(m[c_a + 2], m[c_b + 2]);
    int p3 = prob_off(m[c_a + 3], m[c_b + 3]);
    dp->sh = m0 + bit_price(m, p2, 1);
    dp->jump = m0 + bit_price(m, p2, 0);
    dp->lg = m1 + bit_price(m, p3, 1);
    dp->rz = m1 + bit_price(m, p3, 0);
}

uint32_t literal_cost_dp(const uint8_t *m, const uint8_t *data,
                                       size_t pos, int state, uint32_t dist, uint32_t lit_p) {
    int prev = pos ? data[pos - 1] : 0;
    int litbit = LITBIT[prev];
    int hi = data[pos] >> 4, lo = data[pos] & 0xF;
    if (LITCLASS[state]) {
        int cls = LITCLASS[state];
        int match = (dist <= pos) ? data[pos - dist] : 0;
        int model = ((cls - 1) * 16 + litbit * 81 + 0x9F + (match >> 4)) * 32;
        int model2 = (((match ^ (hi << 4)) & 0xFF) > 0x0F)
                   ? (litbit * 81 + hi + 0x8F) * 32
                   : ((cls - 1) * 16 + litbit * 81 + 0xBF + (match & 0x0F)) * 32;
        return lit_p + sym_price(m, model, hi, 16) + sym_price(m, model2, lo, 16);
    }
    int model = 0x11C0 + litbit * 0xA20;
    return lit_p + sym_price(m, model, hi, 16) + sym_price(m, model + 0x20 + hi * 0x20, lo, 16);
}

uint32_t literal_cost_full(const uint8_t *m, const uint8_t *data,
                                         size_t pos, int state, uint32_t dist) {
    DecPrices dp;
    compute_decision_prices(m, data, pos, state, &dp);
    return literal_cost_dp(m, data, pos, state, dist, dp.lit);
}

static inline int short_len_sym(int length) {
    if (length < 1 || length > 199)
        return -1;
    if (length <= 9)
        return length - 1;
    if (length <= 11) return 9;
    if (length <= 15) return 10;
    if (length <= 23) return 11;
    if (length <= 39) return 12;
    if (length <= 71) return 13;
    if (length <= 135) return 14;
    if (length == 136) return 15;
    return -1;
}

static inline int long_len_sym(int length) {
    if (length < 2 || length > 137)
        return -1;
    if (length <= 11)
        return length - 2;
    if (length <= 13) return 10;
    if (length <= 17) return 11;
    if (length <= 25) return 12;
    if (length <= 41) return 13;
    if (length <= 73) return 14;
    return 15;
}

uint8_t g_short_len_sym[138], g_long_len_sym[138];

void init_len_symbol_tables(void) {
    for (int l = 0; l < 138; l++) {
        int ss = short_len_sym(l);
        int ls = long_len_sym(l);
        g_short_len_sym[l] = ss < 0 ? 0xFFu : (uint8_t)ss;
        g_long_len_sym[l] = ls < 0 ? 0xFFu : (uint8_t)ls;
    }
}

int short_cost_dp(const uint8_t *m, int state, int dist_sym, int length,
                                uint32_t sh_p, uint32_t *out) {
    int len_sym = short_len_sym(length);
    if (len_sym < 0)
        return -1;
    int len_index = (dist_sym == 0 ? 0 : 1) + state * 2;
    *out = sh_p + sym_price(m, 0xA790 + state * 32, dist_sym, 16)
         + sym_price(m, 0xA950 + len_index * 32, len_sym, 16)
         + ((uint32_t)SHORT_EXTRA[len_sym] << 9);
    return 0;
}

int long_cost_dp(const uint8_t *m, int state, uint32_t dist, int length,
                               uint32_t lg_p, uint32_t *out) {
    int len_sym = long_len_sym(length);
    if (len_sym < 0)
        return -1;
    uint32_t slot = dist - 1u;
    int len_slot = (31 - __builtin_clz(slot + 256u)) - 8;
    if (len_slot < 0)
        len_slot = 0;
    uint32_t local = slot - 256u * ((1u << len_slot) - 1u);
    int mag = dist ? (31 - __builtin_clz(dist)) : 0;
    *out = lg_p
         + sym_price(m, 0x9AE0, len_slot, 24)
         + sym_price(m, 0x9DD0 + len_slot * 32, (int)(local & 0xFu), 16)
         + sym_price(m, 0x9B10 + len_slot * 32, (int)((local >> 4) >> len_slot), 16)
         + ((uint32_t)len_slot << 9)
         + sym_price(m, 0xA090 + ((mag >> 3) + state * 4) * 32, len_sym, 16)
         + ((uint32_t)LONG_EXTRA[len_sym] << 9);
    return 0;
}

void h14_init(H14Pricer *h) {
    memcpy(h->state, RZ_INIT_PTR + 0x14AC0, sizeof h->state);
    h->next_blk = 0;
    h->cached_blk = (size_t)-1;
    h->cached_cost = 0;
}

static uint32_t h14_cost_at(H14Pricer *h, const uint8_t *data, size_t blk) {
    if (h->cached_blk == blk)
        return h->cached_cost;
    while (h->next_blk <= blk) {
        const uint8_t *p = data + h->next_blk * 32;
        uint32_t cost = 0;
        for (int i = 0; i < 32; i++) {
            int b = p[i];
            int hi = b >> 4, lo = b & 0xF;
            int m1 = 0x20 + hi * 32;
            cost += sym_price(h->state, 0, hi, 16);
            cost += sym_price(h->state, m1, lo, 16);
            h14_update_model(h->state, 0, hi);
            h14_update_model(h->state, m1, lo);
        }
        h->cached_blk = h->next_blk;
        h->cached_cost = cost;
        h->next_blk++;
    }
    return h->cached_cost;
}

void h10p_init(H10Pricer *p) {
    memcpy(p->models, RZ_INIT_PTR + 0x114C0, sizeof p->models);
    memset(&p->st, 0, sizeof p->st);
    p->next_blk = 0;
}

static int h10p_cost(H10Pricer *p, const uint8_t *data, size_t n, size_t blk, uint32_t *out) {
    while (p->next_blk <= blk) {
        size_t pos = p->next_blk * 32;
        if (pos + 32 > n)
            return -1;
        int want = (p->next_blk == blk);
        uint32_t hc = 0;
        p->st.marker = pos;
        if (h10_block(&p->st, p->models, 0, data, n, pos, NULL, want ? &hc : NULL))
            return -1;
        p->next_blk++;
        if (want) {
            *out = hc;
            return 0;
        }
    }
    return -1;
}

static inline int lms_model_step_pub(uint8_t *blk, uint32_t val, uint32_t *out) {
    int32_t ms;
    uint32_t acc;
    memcpy(&ms, blk + 0x300, 4);
    memcpy(&acc, blk + 0x304, 4);
    if (ms < 0 || ms >= 32)
        return -1;
    uint32_t high = ms > 0 ? val >> ms : val;
    int extra;
    int sym = gz_split_fast(high, &extra);
    if (sym < 0)
        return -1;
    if (out)
        *out = sym_price(blk, ms * 0x30, sym, 24) + ((uint32_t)GZ_EXTRA_N[sym] << 9) + ((uint32_t)ms << 9);
    adapt_model_buf(blk, ms * 0x30, sym, 24, 0x406B);
    int ms_before = ms;
    acc = acc - (acc >> 3) + val;
    uint32_t scaled = acc >> ms_before;
    if (scaled > 16)
        ms = ms_before + 1;
    else if (scaled <= 7)
        ms = ms_before - ((ms_before + 31) >> 5);
    memcpy(blk + 0x300, &ms, 4);
    memcpy(blk + 0x304, &acc, 4);
    return 0;
}

void h12p_init(H12Pricer *p, int phase, size_t model_off) {
    memset(p, 0, sizeof *p);
    memcpy(p->model, RZ_INIT_PTR + model_off, sizeof p->model);
    p->next_blk = 0;
    p->phase = phase;
}

static int h12p_cost(H12Pricer *p, const uint8_t *data, size_t n, size_t blk, uint32_t *out) {
    while (p->next_blk <= blk) {
        size_t pos = (size_t)p->phase + p->next_blk * 32;
        if (pos + 32 > n)
            return -1;
        int want = (p->next_blk == blk);
        uint32_t cost = 0;
        for (int nsm = 0; nsm < 16; nsm++) {
            int out_s = h12_sample(data, (ptrdiff_t)pos + nsm * 2);
            int pred2 = (gz_dot(p->h3, p->w3) + 0x200) >> 10;
            int pred1 = (gz_dot(p->h2, p->w2) + 0x200) >> 10;
            int pred0 = (gz_dot(p->h, p->w) + 0x800) >> 12;
            int mid2 = h12_s16((uint32_t)(out_s - pred0));
            int mid = h12_s16((uint32_t)(mid2 - pred1));
            int delta = h12_s16((uint32_t)(mid - pred2));
            uint32_t val = delta >= 0 ? (uint32_t)delta * 2u : (uint32_t)(-delta) * 2u - 1u;
            uint32_t sc = 0;
            if (lms_model_step_pub(p->model, val, want ? &sc : NULL))
                return -1;
            cost += sc;
            gz_adapt(p->h3, p->w3, delta);
            gz_shift(p->h3, mid, 14);
            gz_adapt(p->h2, p->w2, mid);
            gz_shift(p->h2, mid2, 14);
            gz_adapt(p->h, p->w, mid2);
            gz_shift(p->h, out_s, 14);
        }
        p->next_blk++;
        if (want) {
            *out = cost;
            return 0;
        }
    }
    return -1;
}

void h13p_init(H13Pricer *p, int phase, size_t m0_off, size_t m1_off) {
    memset(p, 0, sizeof *p);
    memcpy(p->model[0], RZ_INIT_PTR + m0_off, 0x310);
    memcpy(p->model[1], RZ_INIT_PTR + m1_off, 0x310);
    p->next_blk = 0;
    p->phase = phase;
}

static int h13p_cost(H13Pricer *p, const uint8_t *data, size_t n, size_t blk, uint32_t *out) {
    while (p->next_blk <= blk) {
        size_t pos = 2 + (size_t)p->phase + p->next_blk * 32;
        if (pos + 32 > n)
            return -1;
        int want = (p->next_blk == blk);
        uint32_t cost = 0;
        for (int nsm = 0; nsm < 16; nsm++) {
            int sample = h12_sample(data, (ptrdiff_t)pos + nsm * 2);
            int old = p->toggle;
            int pred = (gz_dot(p->h0, p->w0[p->bank0]) + 0x800) >> 12;
            int err0 = h12_s16((uint32_t)(sample - pred));
            gz_adapt(p->h0, p->w0[p->bank0], err0);
            gz_shift(p->h0, sample, 13);
            p->bank0 ^= 1;
            pred = (gz_dot(p->h1, p->w1[p->bank1]) + 0x200) >> 10;
            int err1 = h12_s16((uint32_t)(err0 - pred));
            gz_adapt(p->h1, p->w1[p->bank1], err1);
            gz_shift(p->h1, err0, 13);
            p->bank1 ^= 1;
            int t = old ^ 1;
            p->toggle = t;
            pred = (gz_dot(p->h2[t], p->w2[t]) + 0x200) >> 10;
            int err2 = h12_s16((uint32_t)(err1 - pred));
            gz_adapt(p->h2[t], p->w2[t], err2);
            gz_shift(p->h2[t], err1, 14);
            uint32_t val = err2 >= 0 ? (uint32_t)err2 * 2u : (uint32_t)(-err2) * 2u - 1u;
            uint32_t sc = 0;
            if (lms_model_step_pub(p->model[old], val, want ? &sc : NULL))
                return -1;
            cost += sc;
        }
        p->next_blk++;
        if (want) {
            *out = cost;
            return 0;
        }
    }
    return -1;
}

void h11p_init(H11Pricer *p) {
    memset(p, 0, sizeof *p);
    memcpy(p->model[0], RZ_INIT_PTR + 0x11970, 0x310);
    memcpy(p->model[1], RZ_INIT_PTR + 0x11c80, 0x310);
    p->next_blk = 0;
}

static int h11p_cost(H11Pricer *p, const uint8_t *data, size_t n, size_t blk, uint32_t *out) {
    while (p->next_blk <= blk) {
        size_t pos = 2 + p->next_blk * 32;
        if (pos + 32 > n)
            return -1;
        int want = (p->next_blk == blk);
        uint32_t cost = 0;
        for (int nsm = 0; nsm < 32; nsm++) {
            int sample = h10_sample(data, (ptrdiff_t)pos + nsm);
            int pred1 = (gz_dot(p->h1, p->w1[p->bank1]) + 0x200) >> 10;
            int pred0 = (gz_dot(p->h0, p->w0[p->bank0]) + 0x800) >> 12;
            int mid = h10_s8((uint32_t)(sample - pred0));
            int delta = h10_s8((uint32_t)(mid - pred1));
            uint32_t val = delta >= 0 ? (uint32_t)delta * 2u : (uint32_t)(-delta) * 2u - 1u;
            uint32_t sc = 0;
            if (lms_model_step_pub(p->model[p->ch], val, want ? &sc : NULL))
                return -1;
            cost += sc;
            p->ch ^= 1;
            gz_adapt(p->h1, p->w1[p->bank1], delta);
            gz_shift(p->h1, h10_s8((uint32_t)mid), 13);
            p->bank1 ^= 1;
            gz_adapt(p->h0, p->w0[p->bank0], mid);
            gz_shift(p->h0, h10_s8((uint32_t)sample), 13);
            p->bank0 ^= 1;
        }
        p->next_blk++;
        if (want) {
            *out = cost;
            return 0;
        }
    }
    return -1;
}

void fcc_init(FilterCostCache *fc) {
    fc->dirty = 0x1FFu;
    fc->jdirty = 1;
}

static void fcc_rebuild(FilterCostCache *fc, const uint8_t *m, int sym) {
    switch (sym) {
    case 0:
        for (int sl = 0; sl < 2; sl++) {
            int model = 0xF5D0 + (sl << 5);
            uint16_t sp[16];
            for (int r = 0; r < 16; r++)
                sp[r] = (uint16_t)(sym_price(m, model, r, 16) + ((uint32_t)TAB_BYTE[r] << 9));
            for (int v = 0; v < 256; v++)
                fc->s0[sl][v] = sp[g_byte_sym[v]];
        }
        break;
    case 1:
        for (int sl = 0; sl < 4; sl++) {
            int model = 0xF620 + (sl << 5);
            uint16_t sp[16];
            for (int r = 0; r < 16; r++)
                sp[r] = (uint16_t)(sym_price(m, model, r, 16) + ((uint32_t)TAB_BYTE[r] << 9));
            for (int v = 0; v < 256; v++)
                fc->s1[sl][v] = sp[g_byte_sym[v]];
        }
        break;
    case 2:
        for (int sl = 0; sl < 6; sl++) {
            int model = 0xF6B0 + (sl << 5);
            uint16_t sp[16];
            for (int r = 0; r < 16; r++)
                sp[r] = (uint16_t)(sym_price(m, model, r, 16) + ((uint32_t)TAB_BYTE[r] << 9));
            for (int v = 0; v < 256; v++)
                fc->s2[sl][v] = sp[g_byte_sym[v]];
        }
        break;
    case 3:
        for (int sl = 0; sl < 8; sl++) {
            int model = 0xF790 + (sl << 5);
            uint16_t sp[16];
            for (int r = 0; r < 16; r++)
                sp[r] = (uint16_t)(sym_price(m, model, r, 16) + ((uint32_t)TAB_BYTE[r] << 9));
            for (int v = 0; v < 256; v++)
                fc->s3[sl][v] = sp[g_byte_sym[v]];
        }
        break;
    case 4:
        for (int sl = 0; sl < 2; sl++) {
            int model = 0xF8A0 + (sl << 6);
            for (int r = 0; r < 32; r++)
                fc->w4[sl][r] = (uint16_t)(sym_price(m, model, r, 32) + ((uint32_t)TAB_WORD[r] << 9));
        }
        break;
    case 5:
        for (int sl = 0; sl < 4; sl++) {
            int model = 0xF930 + (sl << 6);
            for (int r = 0; r < 32; r++)
                fc->w5[sl][r] = (uint16_t)(sym_price(m, model, r, 32) + ((uint32_t)TAB_WORD[r] << 9));
        }
        break;
    case 6:
        for (int sl = 0; sl < 2; sl++) {
            int model = 0xFA40 + (sl << 6);
            for (int r = 0; r < 32; r++)
                fc->dw6[sl][r] = (uint16_t)(sym_price(m, model, r, 32) + ((uint32_t)EXTRA_DWORD[r] << 9));
        }
        break;
    case 7: {
        static const int models[3] = {0xFAE0, 0xFB10, 0xFB40};
        for (int r = 0; r < 17; r++)
            fc->rgb7[0][r] = (uint16_t)(sym_price(m, models[0], r, 24) + ((uint32_t)RGB_COUNTS_A[r] << 9));
        for (int k = 1; k < 3; k++)
            for (int r = 0; r < 17; r++)
                fc->rgb7[k][r] = (uint16_t)(sym_price(m, models[k], r, 24) + ((uint32_t)RGB_COUNTS_B[r] << 9));
        break;
    }
    case 8: {
        static const int models[3] = {0xFB90, 0xFBC0, 0xFBF0};
        for (int r = 0; r < 17; r++)
            fc->pair8[0][r] = (uint16_t)(sym_price(m, models[0], r, 24) + ((uint32_t)RGB_COUNTS_A[r] << 9));
        for (int k = 1; k < 3; k++)
            for (int r = 0; r < 17; r++)
                fc->pair8[k][r] = (uint16_t)(sym_price(m, models[k], r, 24) + ((uint32_t)RGB_COUNTS_B[r] << 9));
        for (int r = 0; r < 16; r++)
            fc->pair8c[r] = (uint16_t)(sym_price(m, 0xFC20, r, 16) + ((uint32_t)PAIR_COUNTS_C[r] << 9));
        break;
    }
    default:
        break;
    }
    fc->dirty &= ~(1u << sym);
}


/* Shared raw predictor-cost helpers for filter symbols 0..8.  The caller
 * supplies the per-sample context base (NULL for the stateless modes or the
 * corresponding model-state byte pointer with stride -1 for filter_cost_dp);
 * eval_filter_08_masked passes the fixed context pattern valid at positions
 * where these tables are clean.  Keeping one implementation guarantees the
 * batched and per-symbol paths cannot drift. */

static inline uint32_t filter_byte_raw(const uint8_t *p, const uint16_t *tab,
                                       int nsamp, int d1, int d2,
                                       const uint8_t *ctx, int ctx_step) {
    uint32_t c = 0;
    for (int k = 0; k < nsamp; k++) {
        int a = p[k - d1], b = p[k - d2];
        int sl = (((a - b) & 0x80) >> 7) + (ctx ? (int)ctx[k * ctx_step] * 2 : 0);
        c += tab[(size_t)sl * 256 + ((uint32_t)(p[k] - a) & 0xFF)];
    }
    return c;
}

static inline uint32_t filter_word4_raw(const uint8_t *p, const FilterCostCache *fc,
                                        const uint8_t *ctx, int ctx_step) {
    uint16_t w[6];
    memcpy(w, p - 4, 12);
    uint32_t c = 0;
    for (int j = 1; j <= 4; j++) {
        int sl = (((w[j] - w[j - 1]) & 0x8000u) != 0) +
                 (ctx ? (int)ctx[(j - 1) * ctx_step] * 2 : 0);
        int extra;
        c += fc->w4[sl][split_word_fast((uint16_t)(w[j + 1] - w[j]), &extra)];
    }
    return c;
}

static inline uint32_t filter_word5_raw(const uint8_t *p, const FilterCostCache *fc,
                                        const uint8_t *ctx, int ctx_step) {
    uint16_t w[10];
    memcpy(w, p - 12, 20);
    uint32_t c = 0;
    for (int i = 0; i < 4; i++) {
        uint16_t w12 = w[i], w8 = w[i + 2], w4 = w[i + 4], want = w[i + 6];
        int pred = (w4 + w4 - w8) & 0xFFFF;
        int delta = (w4 - (w8 + w8 - w12)) & 0xFFFF;
        int sl = ((delta & 0x8000) ? 1 : 0) +
                 (ctx ? (int)ctx[i * ctx_step] * 2 : 0);
        int extra;
        c += fc->w5[sl][split_word_fast((uint16_t)(want - pred), &extra)];
    }
    return c;
}

static inline uint32_t filter_dword6_raw(const uint8_t *p, const FilterCostCache *fc,
                                         const uint8_t *ctx, int ctx_step) {
    uint32_t d[4];
    memcpy(d, p - 8, 16);
    uint32_t c = 0;
    for (int j = 1; j <= 2; j++) {
        int sl = (((d[j] - d[j - 1]) & 0x80000000u) != 0) +
                 (ctx ? (int)ctx[(j - 1) * ctx_step] * 2 : 0);
        uint32_t extra;
        c += fc->dw6[sl][split_dword_fast(d[j + 1] - d[j], &extra)];
    }
    return c;
}

static inline uint32_t filter_rgb7_raw(const uint8_t *p, const FilterCostCache *fc) {
    uint32_t c = 0;
    for (int it = 0; it < 3; it++) {
        const uint8_t *q = p + it * 3;
        int b = (int)q[0] - q[-3], a = (int)q[1] - q[-2], c2v = (int)q[2] - q[-1];
        int vb = b - c2v;
        int sv = c2v + (vb >> 1);
        int va = a - sv;
        int vs = sv + (va >> 1);
        c += fc->rgb7[0][g_range_a_sym[vs + 255]]
           + fc->rgb7[1][g_range_b_sym[vb + 510]]
           + fc->rgb7[2][g_range_b_sym[va + 510]];
    }
    return c;
}

static inline uint32_t filter_rgb8_raw(const uint8_t *p, const FilterCostCache *fc) {
    uint32_t c = 0;
    for (int it = 0; it < 2; it++) {
        const uint8_t *q = p + it * 4;
        int b = (int)q[0] - q[-4], a = (int)q[1] - q[-3];
        int c2v = (int)q[2] - q[-2], v4 = ((int)q[3] - q[-1]) & 0xFF;
        int v2 = b - c2v;
        int sv = c2v + (v2 >> 1);
        int v3 = a - sv;
        int v1 = sv + (v3 >> 1);
        c += fc->pair8[0][g_range_a_sym[v1 + 255]]
           + fc->pair8[1][g_range_b_sym[v2 + 510]]
           + fc->pair8[2][g_range_b_sym[v3 + 510]]
           + fc->pair8c[g_range_c_sym[v4]];
    }
    return c;
}

/* Compute the raw byte-predictor costs of filter symbols 0..8 at p in one
 * pass (no per-symbol call/switch).  Result entries are the sum of table
 * costs including each symbol's extra bits; the caller adds the jump price.
 * Kept separate from filter_cost_dp's per-symbol limit early-exit path: on
 * real3 this batched masked path measured 3-6% faster overall than calling
 * filter_cost_dp per symbol (isolated A/B on real3: 1.79 s vs 1.91 s median). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void eval_filter_08_masked(const uint8_t *p, const FilterCostCache *fc,
                           uint32_t mask, uint32_t out[9]) {
    static const uint8_t ctx1[8] = {1, 0, 1, 0, 1, 0, 1, 0};
    static const uint8_t ctx2[9] = {2, 1, 0, 2, 1, 0, 2, 1, 0};
    static const uint8_t ctx3[8] = {3, 2, 1, 0, 3, 2, 1, 0};
    static const uint8_t ctx5[4] = {1, 0, 1, 0};
    if (mask & (1u << 0))
        out[0] = filter_byte_raw(p, &fc->s0[0][0], 8, 1, 2, NULL, 0);
    if (mask & (1u << 1))
        out[1] = filter_byte_raw(p, &fc->s1[0][0], 8, 2, 4, ctx1, 1);
    if (mask & (1u << 2))
        out[2] = filter_byte_raw(p, &fc->s2[0][0], 9, 3, 6, ctx2, 1);
    if (mask & (1u << 3))
        out[3] = filter_byte_raw(p, &fc->s3[0][0], 8, 4, 8, ctx3, 1);
    if (mask & (1u << 4))
        out[4] = filter_word4_raw(p, fc, NULL, 0);
    if (mask & (1u << 5))
        out[5] = filter_word5_raw(p, fc, ctx5, 1);
    if (mask & (1u << 6))
        out[6] = filter_dword6_raw(p, fc, NULL, 0);
    if (mask & (1u << 7))
        out[7] = filter_rgb7_raw(p, fc);
    if (mask & (1u << 8))
        out[8] = filter_rgb8_raw(p, fc);
}

int filter_cost_dp(const uint8_t *m, const uint8_t *data, size_t n, size_t pos,
                          int sym, uint32_t jump_p, H9Ctx *h9, H14Pricer *h14,
                          H12Pricer *h12p, H13Pricer *h13p, H11Pricer *h11p, H10Pricer *h10p,
                          FilterCostCache *fc, uint64_t limit, uint32_t *out) {
    int need = filter_len(sym);
    if (sym == 9) {
        if (pos + (size_t)need > n)
            return -1;
    } else if (pos + (size_t)need > n + 64) {
        return -1;
    }
    uint32_t cost = jump_p + sym_price(m, 0x9AC0, sym, 16);
    if (cost >= limit)
        return -1;
    if (sym <= 8 && (fc->dirty & (1u << sym)))
        fcc_rebuild(fc, m, sym);
    switch (sym) {
    case 15:
        if (pos & 31u) return -1;
        *out = cost + 32u * 8u * 512u;
        return 0;
    case 14:
        if (pos & 31u) return -1;
        *out = cost + h14_cost_at(h14, data, pos / 32);
        return 0;
    case 2: {
        if (pos >= 6) {
            cost += filter_byte_raw(data + pos, &fc->s2[0][0], 9, 3, 6, m + 0xF778, -1);
            if (cost >= limit) return -1;
            *out = cost;
            return 0;
        }
        for (int i = 0; i < 9; i++) {
            ptrdiff_t p = (ptrdiff_t)pos + i;
            int pa = data_at(data, p - 3), pb = data_at(data, p - 6);
            int sl = (((pa - pb) & 0x80) >> 7) + m[0xF778 - i] * 2;
            cost += fc->s2[sl][(data[p] - pa) & 0xFF];
            if (cost >= limit) return -1;
        }
        *out = cost;
        return 0;
    }
    case 3: {
        if (pos >= 8) {
            cost += filter_byte_raw(data + pos, &fc->s3[0][0], 8, 4, 8, m + 0xF897, -1);
            if (cost >= limit) return -1;
            *out = cost;
            return 0;
        }
        for (int i = 0; i < 8; i++) {
            ptrdiff_t p = (ptrdiff_t)pos + i;
            int pa = data_at(data, p - 4), pb = data_at(data, p - 8);
            int sl = (((pa - pb) & 0x80) >> 7) + m[0xF897 - i] * 2;
            cost += fc->s3[sl][(data[p] - pa) & 0xFF];
            if (cost >= limit) return -1;
        }
        *out = cost;
        return 0;
    }
    case 0: {
        if (pos >= 2) {
            cost += filter_byte_raw(data + pos, &fc->s0[0][0], 8, 1, 2, NULL, 0);
            if (cost >= limit) return -1;
            *out = cost;
            return 0;
        }
        for (int i = 0; i < 8; i++) {
            ptrdiff_t p = (ptrdiff_t)pos + i;
            int pa = data_at(data, p - 1), pb = data_at(data, p - 2);
            int sl = ((pa - pb) & 0x80) >> 7;
            cost += fc->s0[sl][(data[p] - pa) & 0xFF];
            if (cost >= limit) return -1;
        }
        *out = cost;
        return 0;
    }
    case 1: {
        if (pos >= 4) {
            cost += filter_byte_raw(data + pos, &fc->s1[0][0], 8, 2, 4, m + 0xF6A7, -1);
            if (cost >= limit) return -1;
            *out = cost;
            return 0;
        }
        for (int i = 0; i < 8; i++) {
            ptrdiff_t p = (ptrdiff_t)pos + i;
            int pa = data_at(data, p - 2), pb = data_at(data, p - 4);
            int sl = (((pa - pb) & 0x80) >> 7) + m[0xF6A7 - i] * 2;
            cost += fc->s1[sl][(data[p] - pa) & 0xFF];
            if (cost >= limit) return -1;
        }
        *out = cost;
        return 0;
    }
    case 4:
        if (pos >= 12) {
            cost += filter_word4_raw(data + pos, fc, m + 0xF923, -1);
            if (cost >= limit) return -1;
            *out = cost;
            return 0;
        }
        for (int i = 0; i < 4; i++) {
            size_t p = pos + (size_t)i * 2;
            uint16_t prev = 0, prev2 = 0, want;
            if (p >= 2) memcpy(&prev, data + p - 2, 2);
            if (p >= 4) memcpy(&prev2, data + p - 4, 2);
            memcpy(&want, data + p, 2);
            int sl = (((prev - prev2) & 0x8000u) ? 1 : 0) + m[0xF923 - i] * 2;
            int extra;
            cost += fc->w4[sl][split_word_fast((want - prev) & 0xFFFF, &extra)];
            if (cost >= limit) return -1;
        }
        *out = cost;
        return 0;
    case 5:
        if (pos >= 12) {
            cost += filter_word5_raw(data + pos, fc, m + 0xFA33, -1);
            if (cost >= limit) return -1;
            *out = cost;
            return 0;
        }
        for (int i = 0; i < 4; i++) {
            size_t p = pos + (size_t)i * 2;
            uint16_t w4 = 0, w8 = 0, w12 = 0, want;
            if (p >= 4) memcpy(&w4, data + p - 4, 2);
            if (p >= 8) memcpy(&w8, data + p - 8, 2);
            if (p >= 12) memcpy(&w12, data + p - 12, 2);
            memcpy(&want, data + p, 2);
            int pred = (w4 + w4 - w8) & 0xFFFF;
            int delta = (w4 - (w8 + w8 - w12)) & 0xFFFF;
            int sl = ((delta & 0x8000) ? 1 : 0) + m[0xFA33 - i] * 2;
            int extra;
            cost += fc->w5[sl][split_word_fast((want - pred) & 0xFFFF, &extra)];
            if (cost >= limit) return -1;
        }
        *out = cost;
        return 0;
    case 6: {
        static const int ctxs[2] = {0xFAC1, 0xFAC0};
        if (pos >= 8) {
            cost += filter_dword6_raw(data + pos, fc, m + 0xFAC1, -1);
            if (cost >= limit) return -1;
            *out = cost;
            return 0;
        }
        for (int k = 0; k < 2; k++) {
            size_t p = pos + (size_t)k * 4;
            uint32_t prev = 0, prev2 = 0, want;
            if (p >= 4) {
                memcpy(&prev, data + p - 4, 4);
            } else {
                for (size_t i = 0; i < 4; i++)
                    prev |= (uint32_t)data_at(data, (ptrdiff_t)p - 4 + (ptrdiff_t)i) << (8 * i);
            }
            if (p >= 8) {
                memcpy(&prev2, data + p - 8, 4);
            } else {
                for (size_t i = 0; i < 4; i++)
                    prev2 |= (uint32_t)data_at(data, (ptrdiff_t)p - 8 + (ptrdiff_t)i) << (8 * i);
            }
            memcpy(&want, data + p, 4);
            int sl = (((prev - prev2) & 0x80000000u) ? 1 : 0) + m[ctxs[k]] * 2;
            uint32_t extra;
            cost += fc->dw6[sl][split_dword_fast(want - prev, &extra)];
            if (cost >= limit) return -1;
        }
        *out = cost;
        return 0;
    }
    case 7: {
        if (pos >= 3) {
            cost += filter_rgb7_raw(data + pos, fc);
            if (cost >= limit) return -1;
            *out = cost;
            return 0;
        }
        for (int it = 0; it < 3; it++) {
            ptrdiff_t p = (ptrdiff_t)pos + it * 3;
            int p0 = data_at(data, p - 3), p1 = data_at(data, p - 2), p2 = data_at(data, p - 1);
            int b = (int)data[p] - p0, a = (int)data[p + 1] - p1, c = (int)data[p + 2] - p2;
            int vb = b - c;
            int s = c + (vb >> 1);
            int va = a - s;
            int vs = s + (va >> 1);
            int rsym, extra;
            if ((rsym = split_range_a(vs + 255, &extra)) < 0) return -1;
            cost += fc->rgb7[0][rsym];
            if ((rsym = split_range_b(vb + 510, &extra)) < 0) return -1;
            cost += fc->rgb7[1][rsym];
            if ((rsym = split_range_b(va + 510, &extra)) < 0) return -1;
            cost += fc->rgb7[2][rsym];
            if (cost >= limit) return -1;
        }
        *out = cost;
        return 0;
    }
    case 8: {
        if (pos >= 4) {
            cost += filter_rgb8_raw(data + pos, fc);
            if (cost >= limit) return -1;
            *out = cost;
            return 0;
        }
        for (int it = 0; it < 2; it++) {
            ptrdiff_t p = (ptrdiff_t)pos + it * 4;
            int p0 = data_at(data, p - 4), p1 = data_at(data, p - 3);
            int p2 = data_at(data, p - 2), p3 = data_at(data, p - 1);
            int b = (int)data[p] - p0, a = (int)data[p + 1] - p1;
            int c = (int)data[p + 2] - p2, v4 = ((int)data[p + 3] - p3) & 0xFF;
            int v2 = b - c;
            int s = c + (v2 >> 1);
            int v3 = a - s;
            int v1 = s + (v3 >> 1);
            int rsym, extra;
            if ((rsym = split_range_a(v1 + 255, &extra)) < 0) return -1;
            cost += fc->pair8[0][rsym];
            if ((rsym = split_range_b(v2 + 510, &extra)) < 0) return -1;
            cost += fc->pair8[1][rsym];
            if ((rsym = split_range_b(v3 + 510, &extra)) < 0) return -1;
            cost += fc->pair8[2][rsym];
            if ((rsym = split_range_c(v4, &extra)) < 0) return -1;
            cost += fc->pair8c[rsym];
            if (cost >= limit) return -1;
        }
        *out = cost;
        return 0;
    }
    case 9: {
        uint32_t hc = 0;
        /* Eligibility at pos was decided by the caller via h9_bmp24_stride(). */
        uint32_t stride = h9->stride;
        if (!stride)
            return -1;
        memcpy(h9->price_m + 0x10FB0, m + 0x10FB0, 8);
        if (h9_block(h9->price_m, data, n, pos, stride, NULL, h9->signed_err, &hc))
            return -1;
        *out = cost + hc;
        return 0;
    }
    case 10: {
        uint32_t hc = 0;
        if (h10p_cost(h10p, data, n + 64, pos / 32, &hc))
            return -1;
        *out = cost + hc;
        return 0;
    }
    case 11: {
        if ((pos & 31u) != 2)
            return -1;
        uint32_t hc = 0;
        if (h11p_cost(h11p, data, n + 64, (pos - 2) / 32, &hc))
            return -1;
        *out = cost + hc;
        return 0;
    }
    case 12: {
        if ((pos & 31u) > 1)
            return -1;
        uint32_t hc = 0;
        if (h12p_cost(&h12p[pos & 1u], data, n + 64, pos / 32, &hc))
            return -1;
        *out = cost + hc;
        return 0;
    }
    case 13: {
        if ((pos & 31u) != 2 && (pos & 31u) != 3)
            return -1;
        uint32_t hc = 0;
        if (h13p_cost(&h13p[pos & 1u], data, n + 64, (pos - 2) / 32, &hc))
            return -1;
        *out = cost + hc;
        return 0;
    }
    default:
        return -1;
    }
}

int rolz_cost_dp(const uint8_t *m, uint8_t prev, uint32_t delta, int lctx, int lval,
                        uint32_t rz_p, uint32_t *out) {
    int isym, iextra, lsym, lextra;
    if (rolz_index_sym_fast(delta, &isym, &iextra) || rolz_len_sym_fast(lval, &lsym, &lextra))
        return -1;
    *out = rz_p
         + sym_price(m, 0xB5D0 + (int)prev * 64, isym, 32)
         + ((uint32_t)RZ_IDX_EXTRA[isym] << 9)
         + sym_price(m, 0xACD0 + lctx * 48, lsym, 24)
         + ((uint32_t)RZ_LEN_EXTRA[lsym] << 9);
    return 0;
}

