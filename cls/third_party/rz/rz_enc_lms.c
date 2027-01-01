#include "rz_enc_priv.h"

/* Predictive jump-handler model emitters 10-13:
 * LMS 8-bit word, LMS 8-bit sample, LMS 16-bit stereo, and gzip-style LMS. */

static void gz_train(GzipState *g, const uint8_t *data, size_t pos) {
    if ((size_t)g->marker == pos)
        return;
    for (int i = 0; i < 16; i++) {
        int sample = gz_sample(data, (ptrdiff_t)pos - 32 + i * 2);
        int pred = (gz_dot(g->h0, g->w0[g->bank0]) + 0x800) >> 12;
        int err0 = gz_s16((uint32_t)(sample - pred));
        gz_adapt(g->h0, g->w0[g->bank0], err0);
        gz_shift(g->h0, sample, 13);
        g->bank0 ^= 1;
        pred = (gz_dot(g->h1, g->w1[g->bank1]) + 0x200) >> 10;
        int err1 = gz_s16((uint32_t)(err0 - pred));
        gz_adapt(g->h1, g->w1[g->bank1], err1);
        gz_shift(g->h1, err0, 13);
        g->bank1 ^= 1;
        g->toggle ^= 1;
        int t = g->toggle;
        pred = (gz_dot(g->h2[t], g->w2[t]) + 0x200) >> 10;
        gz_adapt(g->h2[t], g->w2[t], gz_s16((uint32_t)(err1 - pred)));
        gz_shift(g->h2[t], err1, 14);
    }
}

static int gz_emit_sample(GzipState *g, const uint8_t *m, const uint8_t *data, size_t pos, int n,
                          Enc *e, uint32_t *cost) {
    g->toggle ^= 1;
    int t = g->toggle;
    int out = gz_sample(data, (ptrdiff_t)pos + n * 2);
    int pred2 = (gz_dot(g->h2[t], g->w2[t]) + 0x200) >> 10;
    int pred1 = (gz_dot(g->h1, g->w1[g->bank1]) + 0x200) >> 10;
    int pred0 = (gz_dot(g->h0, g->w0[g->bank0]) + 0x800) >> 12;
    int mid2 = gz_s16((uint32_t)(out - pred0));
    int mid = gz_s16((uint32_t)(mid2 - pred1));
    int delta = gz_s16((uint32_t)(mid - pred2));
    uint32_t val = delta >= 0 ? (uint32_t)delta * 2u : (uint32_t)(-delta) * 2u - 1u;
    int ms = g->mstate[t], extra;
    if (ms < 0 || ms >= 32)
        return -1;
    uint32_t high = ms > 0 ? val >> ms : val;
    uint32_t low = ms > 0 ? val & ((1u << ms) - 1u) : 0;
    int sym = gz_split_fast(high, &extra);
    if (sym < 0)
        return -1;
    int model = 0x14480 + t * 0x310 + ms * 0x30;
    if (cost)
        *cost += sym_price(m, model, sym, 24) + ((uint32_t)GZ_EXTRA_N[sym] << 9) + ((uint32_t)ms << 9);
    if (e) {
        enc_symbol(e, model, sym, 24, 0x406B);
        if (GZ_EXTRA_N[sym]) enc_raw(e, GZ_EXTRA_N[sym], (uint32_t)extra);
        if (ms) enc_raw(e, ms, low);
    }
    uint32_t acc = g->macc[t];
    acc = acc - (acc >> 3) + val;
    g->macc[t] = acc;
    uint32_t scaled = acc >> ms;
    if (scaled > 16)
        g->mstate[t] = ms + 1;
    else if (scaled <= 7)
        g->mstate[t] = ms - ((ms + 31) >> 5);
    gz_adapt(g->h2[t], g->w2[t], delta);
    gz_shift(g->h2[t], mid, 14);
    gz_adapt(g->h1, g->w1[g->bank1], mid);
    gz_shift(g->h1, mid2, 13);
    g->bank1 ^= 1;
    gz_adapt(g->h0, g->w0[g->bank0], mid2);
    gz_shift(g->h0, out, 13);
    g->bank0 ^= 1;
    return 0;
}

static int gz_block(GzipState *g, const uint8_t *m, const uint8_t *data, size_t pos, Enc *e, uint32_t *cost) {
    gz_train(g, data, pos);
    for (int n = 0; n < 16; n++) {
        if (gz_emit_sample(g, m, data, pos, n, e, cost))
            return -1;
    }
    g->marker = (int)(pos + 32);
    return 0;
}

static void h12_train(H12State *s, const uint8_t *data, size_t pos) {
    if (s->marker == pos)
        return;
    for (int i = 0; i < 16; i++) {
        int sample = h12_sample(data, (ptrdiff_t)pos - 32 + i * 2);
        int pred = (gz_dot(s->h0, s->w0) + 0x800) >> 12;
        int err0 = h12_s16((uint32_t)(sample - pred));
        gz_adapt(s->h0, s->w0, err0);
        h12_shift(s->h0, sample);
        pred = (gz_dot(s->h1, s->w1) + 0x200) >> 10;
        int err1 = h12_s16((uint32_t)(err0 - pred));
        gz_adapt(s->h1, s->w1, err1);
        h12_shift(s->h1, err0);
        pred = (gz_dot(s->h2, s->w2) + 0x200) >> 10;
        gz_adapt(s->h2, s->w2, h12_s16((uint32_t)(err1 - pred)));
        h12_shift(s->h2, err1);
    }
}

static int h12_block(H12State *s, uint8_t *m, const uint8_t *data, size_t n, size_t pos,
                     Enc *e, uint32_t *cost) {
    if (pos + 32 > n)
        return -1;
    h12_train(s, data, pos);
    for (int nsm = 0; nsm < 16; nsm++) {
        int out = h12_sample(data, (ptrdiff_t)pos + nsm * 2);
        int pred2 = (gz_dot(s->h2, s->w2) + 0x200) >> 10;
        int pred1 = (gz_dot(s->h1, s->w1) + 0x200) >> 10;
        int pred0 = (gz_dot(s->h0, s->w0) + 0x800) >> 12;
        int mid2 = h12_s16((uint32_t)(out - pred0));
        int mid = h12_s16((uint32_t)(mid2 - pred1));
        int delta = h12_s16((uint32_t)(mid - pred2));
        uint32_t val = delta >= 0 ? (uint32_t)delta * 2u : (uint32_t)(-delta) * 2u - 1u;
        int ms = s->mstate, extra;
        if (ms < 0 || ms >= 32)
            return -1;
        uint32_t high = ms > 0 ? val >> ms : val;
        uint32_t low = ms > 0 ? val & ((1u << ms) - 1u) : 0;
        int sym = gz_split_fast(high, &extra);
        if (sym < 0)
            return -1;
        int model = 0x13070 + ms * 0x30;
        if (cost)
            *cost += sym_price(m, model, sym, 24) + ((uint32_t)GZ_EXTRA_N[sym] << 9) + ((uint32_t)ms << 9);
        if (e) {
            enc_symbol(e, model, sym, 24, 0x406B);
            if (GZ_EXTRA_N[sym])
                enc_raw(e, GZ_EXTRA_N[sym], (uint32_t)extra);
            if (ms)
                enc_raw(e, ms, low);
        } else {
            adapt_model_buf(m, model, sym, 24, 0x406B);
        }
        uint32_t acc = s->macc;
        acc = acc - (acc >> 3) + val;
        s->macc = acc;
        uint32_t scaled = acc >> ms;
        if (scaled > 16)
            s->mstate = ms + 1;
        else if (scaled <= 7)
            s->mstate = ms - ((ms + 31) >> 5);
        gz_adapt(s->h2, s->w2, delta);
        h12_shift(s->h2, mid);
        gz_adapt(s->h1, s->w1, mid);
        h12_shift(s->h1, mid2);
        gz_adapt(s->h0, s->w0, mid2);
        h12_shift(s->h0, out);
    }
    s->marker = pos + 32;
    return 0;
}

/* h10 state layout: ha[8] at 0x11fa0 is immediately followed by hb[8] at
 * 0x11fb0, and s2[8] at 0x12010 by s3[8] at 0x12020, so the shared 16-tap
 * gz_dot/gz_adapt helpers read the contiguous pair (ha,hb) or (s2,s3). */
int encode_lms8s_handler(Enc *e) {
    uint8_t *m = e->m;
    int16_t *ha = (int16_t *)(m + 0x11fa0);
    int16_t *hb = (int16_t *)(m + 0x11fb0);
    int16_t *s2 = (int16_t *)(m + 0x12010);
    int16_t *s3 = (int16_t *)(m + 0x12020);
    int *chp = (int *)(m + 0x12740);
    uint32_t *markerp = (uint32_t *)(m + 0x12750);
    int bank0 = 0, bank1 = 0;
    if (e->pos >= 16 && *markerp != (uint32_t)e->pos) {
        size_t base_wi = e->bias + e->pos - 16;
        for (int i = 0; i < 16; i++) {
            int sample = h10_s8((uint32_t)e->win[base_wi + (size_t)i] - 128u);
            int16_t *w0 = (int16_t *)(m + (bank0 ? 0x11fe0 : 0x11fc0));
            int pred = (gz_dot(ha, w0) + 0x800) >> 12;
            int err0 = h10_s8((uint32_t)(sample - pred));
            gz_adapt(ha, w0, err0);
            h11_shift_pair_enc(ha, hb, sample);
            bank0 ^= 1;
            int16_t *w1 = (int16_t *)(m + (bank1 ? 0x12050 : 0x12030));
            pred = (gz_dot(s2, w1) + 0x200) >> 10;
            gz_adapt(s2, w1, h10_s8((uint32_t)(err0 - pred)));
            h11_shift_pair_enc(s2, s3, err0);
            bank1 ^= 1;
            *chp ^= 1;
        }
    } else if (e->pos < 16 && *markerp != (uint32_t)e->pos) {
        for (int i = 0; i < 16; i++) {
            int sample = h10_s8((uint32_t)e->win[e->bias + e->pos - 16 + (size_t)i] - 128u);
            int16_t *w0 = (int16_t *)(m + (bank0 ? 0x11fe0 : 0x11fc0));
            int pred = (gz_dot(ha, w0) + 0x800) >> 12;
            int err0 = h10_s8((uint32_t)(sample - pred));
            gz_adapt(ha, w0, err0);
            h11_shift_pair_enc(ha, hb, sample);
            bank0 ^= 1;
            int16_t *w1 = (int16_t *)(m + (bank1 ? 0x12050 : 0x12030));
            pred = (gz_dot(s2, w1) + 0x200) >> 10;
            gz_adapt(s2, w1, h10_s8((uint32_t)(err0 - pred)));
            h11_shift_pair_enc(s2, s3, err0);
            bank1 ^= 1;
            *chp ^= 1;
        }
    }
    size_t pos = e->pos;
    if (pos + 32 > (size_t)-1)
        return -1;
    for (int n = 0; n < 32; n++) {
        *chp ^= 1;
        int ch = *chp;
        uint8_t *blk = m + 0x12120 + (size_t)ch * 0x310;
        int32_t *mst = (int32_t *)(m + 0x12420 + (size_t)ch * 0x310);
        uint32_t *macc = (uint32_t *)(m + 0x12424 + (size_t)ch * 0x310);
        int16_t *w1 = (int16_t *)(m + (bank1 ? 0x12050 : 0x12030));
        int pred1 = (gz_dot(s2, w1) + 0x200) >> 10;
        int16_t *w0 = (int16_t *)(m + (bank0 ? 0x11fe0 : 0x11fc0));
        int pred0 = (gz_dot(ha, w0) + 0x800) >> 12;
        int out = h10_s8((uint32_t)e->pending[pos + (size_t)n] - 128u);
        int mid = h10_s8((uint32_t)(out - pred0));
        int delta = h10_s8((uint32_t)(mid - pred1));
        uint32_t val = delta >= 0 ? (uint32_t)delta * 2u : (uint32_t)(-delta) * 2u - 1u;
        int st = *mst;
        if (st < 0 || st >= 32)
            return -1;
        uint32_t high = st > 0 ? val >> st : val;
        uint32_t low = st > 0 ? val & ((1u << st) - 1u) : 0;
        int extra;
        int sym = gz_split_fast(high, &extra);
        if (sym < 0)
            return -1;
        enc_symbol(e, (int)(blk - m) + st * 0x30, sym, 24, 0x406B);
        if (GZ_EXTRA_N[sym])
            enc_raw(e, GZ_EXTRA_N[sym], (uint32_t)extra);
        if (st)
            enc_raw(e, st, low);
        uint32_t acc = *macc;
        acc = acc - (acc >> 3) + val;
        *macc = acc;
        uint32_t scaled = acc >> st;
        if (scaled > 16)
            *mst = st + 1;
        else if (scaled <= 7)
            *mst = st - ((st + 31) >> 5);
        gz_adapt(s2, w1, delta);
        h11_shift_pair_enc(s2, s3, mid);
        bank1 ^= 1;
        gz_adapt(ha, w0, mid);
        h11_shift_pair_enc(ha, hb, out);
        bank0 ^= 1;
    }
    memcpy(e->win + e->bias + pos, e->pending + pos, 32);
    e->pos += 32;
    *markerp = (uint32_t)e->pos;
    return 0;
}

int encode_lms16_handler(Enc *e) {
    if (h12_block(&e->h12, e->m, e->pending, e->pos + 32, e->pos, e, NULL))
        return -1;
    memcpy(e->win + e->bias + e->pos, e->pending + e->pos, 32);
    e->pos += 32;
    return 0;
}

int encode_gzip_handler(Enc *e) {
    if (gz_block(&e->gz, e->m, e->pending, e->pos, e, NULL))
        return -1;
    memcpy(e->win + e->bias + e->pos, e->pending + e->pos, 32);
    e->pos += 32;
    return 0;
}

static void h10_train(H10State *s, const uint8_t *data, size_t pos) {
    if (s->marker == pos)
        return;
    for (int i = 0; i < 16; i++) {
        int sample = h10_sample(data, (ptrdiff_t)pos - 16 + i);
        int pred = (gz_dot(s->h0, s->w0) + 0x800) >> 12;
        int err0 = h10_s8((uint32_t)(sample - pred));
        gz_adapt(s->h0, s->w0, err0);
        gz_shift(s->h0, sample, 14);
        pred = (gz_dot(s->h1, s->w1) + 0x200) >> 10;
        int err1 = h10_s8((uint32_t)(err0 - pred));
        gz_adapt(s->h1, s->w1, err1);
        gz_shift(s->h1, err0, 14);
    }
}

int h10_block(H10State *s, uint8_t *m, int mbase, const uint8_t *data, size_t n, size_t pos,
                     Enc *e, uint32_t *cost) {
    if (pos + 32 > n)
        return -1;
    h10_train(s, data, pos);
    for (int nsm = 0; nsm < 32; nsm++) {
        int out = h10_sample(data, (ptrdiff_t)pos + nsm);
        int pred1 = (gz_dot(s->h1, s->w1) + 0x200) >> 10;
        int pred0 = (gz_dot(s->h0, s->w0) + 0x800) >> 12;
        int mid = h10_s8((uint32_t)(out - pred0));
        int delta = h10_s8((uint32_t)(mid - pred1));
        uint32_t val = delta >= 0 ? (uint32_t)delta * 2u : (uint32_t)(-delta) * 2u - 1u;
        int ms = s->mstate, extra;
        if (ms < 0 || ms >= 32)
            return -1;
        uint32_t high = ms > 0 ? val >> ms : val;
        uint32_t low = ms > 0 ? val & ((1u << ms) - 1u) : 0;
        int sym = gz_split_fast(high, &extra);
        if (sym < 0)
            return -1;
        int model = mbase + ms * 0x30;
        if (cost)
            *cost += sym_price(m, model, sym, 24) + ((uint32_t)GZ_EXTRA_N[sym] << 9) + ((uint32_t)ms << 9);
        if (e) {
            enc_symbol(e, model, sym, 24, 0x406B);
            if (GZ_EXTRA_N[sym])
                enc_raw(e, GZ_EXTRA_N[sym], (uint32_t)extra);
            if (ms)
                enc_raw(e, ms, low);
        } else {
            adapt_model_buf(m, model, sym, 24, 0x406B);
        }
        uint32_t acc = s->macc;
        acc = acc - (acc >> 3) + val;
        s->macc = acc;
        uint32_t scaled = acc >> ms;
        if (scaled > 16)
            s->mstate = ms + 1;
        else if (scaled <= 7)
            s->mstate = ms - ((ms + 31) >> 5);
        gz_adapt(s->h1, s->w1, delta);
        gz_shift(s->h1, mid, 14);
        gz_adapt(s->h0, s->w0, mid);
        gz_shift(s->h0, out, 14);
    }
    s->marker = pos + 32;
    return 0;
}

int encode_lms8m_handler(Enc *e) {
    if (h10_block(&e->h10, e->m, 0x114C0, e->pending, e->pos + 32, e->pos, e, NULL))
        return -1;
    memcpy(e->win + e->bias + e->pos, e->pending + e->pos, 32);
    e->pos += 32;
    return 0;
}
