#include "rz_dec_priv.h"

/* Jump-handler 0..15 decoders. */

#if defined(RZ_DEC_X86_AVX2)
static void handler_lms8m_avx2(Dec *d);
static void handler_lms8s_avx2(Dec *d);
static void handler_lms16_avx2(Dec *d);
static void handler_gzip_avx2(Dec *d);
#endif

void handler_block(Dec *d, int kind) {
    if (kind == 4) {
        uint16_t prev = 0, prev2 = 0;
        if (d->pos) {
            size_t wi = d->bias + d->pos;
            memcpy(&prev, d->win + wi - 2, 2);
            memcpy(&prev2, d->win + wi - 4, 2);
        }
        for (int i = 0; i < 4; i++) {
            uint16_t delta = (uint16_t)(prev - prev2);
            int sign = (delta & 0x8000u) ? 1 : 0;
            int ctx = d->m[0xF923 - i];
            int model = 0xF8A0 + ((sign + ctx * 2) << 6);
            int sym = pred_symbol(d, model, 32, 0x405F);
            int extra = TAB_WORD[sym];
            int val = BASE_WORD[sym];
            if (extra)
                val += (int)getbits(d, extra);
            uint16_t out = (uint16_t)(prev + val);
            memcpy(d->win + d->bias + d->pos, &out, 2);
            d->pos += 2;
            prev2 = prev;
            prev = out;
        }
        return;
    }
    int ctx_base = kind == 0 ? 0xF617 : 0xF6A7;
    int model_base = kind == 0 ? 0xF5D0 : 0xF620;
    for (int i = 0; i < 8; i++) {
        size_t wi = d->bias + d->pos;
        int base, delta;
        if (kind == 0) {
            int prev = d->win[wi - 1];
            int prev2 = d->win[wi - 2];
            delta = (prev - prev2) & 0xFF;
            base = prev;
        } else {
            int prev2 = d->win[wi - 2];
            int prev4 = d->win[wi - 4];
            delta = (prev2 - prev4) & 0xFF;
            base = prev2;
        }
        int sign = (delta & 0x80) ? 1 : 0;
        int ctx = d->m[ctx_base - i];
        int model = model_base + ((sign + ctx * 2) << 5);
        int sym = pred_symbol(d, model, 16, 0x406F);
        int extra = TAB_BYTE[sym];
        int val = BASE_BYTE[sym];
        if (extra)
            val = (val + (int)getbits(d, extra)) & 0xFF;
        emit_byte(d, (base + val) & 0xFF);
    }
}

void handler_stride(Dec *d, int kind) {
    int count = kind == 2 ? 9 : 8;
    size_t back_a = kind == 2 ? 3 : 4;
    size_t back_b = kind == 2 ? 6 : 8;
    int ctx_base = kind == 2 ? 0xF778 : 0xF897;
    int model_base = kind == 2 ? 0xF6B0 : 0xF790;
    for (int i = 0; i < count; i++) {
        size_t wi = d->bias + d->pos;
        int prev_a = d->win[wi - back_a];
        int prev_b = d->win[wi - back_b];
        int delta = (prev_a - prev_b) & 0xFF;
        int sign = (delta & 0x80) ? 1 : 0;
        int ctx = d->m[ctx_base - i];
        int model = model_base + ((sign + ctx * 2) << 5);
        int sym = pred_symbol(d, model, 16, 0x406F);
        int extra = TAB_BYTE[sym];
        int val = BASE_BYTE[sym];
        if (extra)
            val = (val + (int)getbits(d, extra)) & 0xFF;
        emit_byte(d, (prev_a + val) & 0xFF);
    }
}

void handler_wordpred(Dec *d) {
    for (int i = 0; i < 4; i++) {
        size_t wi = d->bias + d->pos;
        uint16_t w4, w8, w12;
        memcpy(&w4, d->win + wi - 4, 2);
        memcpy(&w8, d->win + wi - 8, 2);
        memcpy(&w12, d->win + wi - 12, 2);
        uint16_t pred = (uint16_t)(w4 + w4 - w8);
        uint16_t delta = (uint16_t)(w4 - (w8 + w8 - w12));
        int sign = (delta & 0x8000u) ? 1 : 0;
        int ctx = d->m[0xFA33 - i];
        int model = 0xF930 + ((sign + ctx * 2) << 6);
        int sym = pred_symbol(d, model, 32, 0x405F);
        int extra = TAB_WORD[sym];
        int val = BASE_WORD[sym];
        if (extra)
            val += (int)getbits(d, extra);
        uint16_t out = (uint16_t)(pred + val);
        memcpy(d->win + wi, &out, 2);
        d->pos += 2;
    }
}

void handler_dword(Dec *d) {
    static const int ctxs[2] = {0xFAC1, 0xFAC0};
    for (int i = 0; i < 2; i++) {
        size_t wi = d->bias + d->pos;
        uint32_t prev, prev2;
        memcpy(&prev, d->win + wi - 4, 4);
        memcpy(&prev2, d->win + wi - 8, 4);
        uint32_t delta = prev - prev2;
        int sign = (delta & 0x80000000u) ? 1 : 0;
        int model = 0xFA40 + ((sign + d->m[ctxs[i]] * 2) << 6);
        int sym = pred_symbol(d, model, 32, 0x4060);
        int extra = EXTRA_DWORD[sym];
        uint32_t val = dec_base_dword[sym] - dec_dword_sub;
        if (extra)
            val += getbits(d, extra);
        uint32_t out = prev + val;
        memcpy(d->win + wi, &out, 4);
        d->pos += 4;
    }
}

static inline void h14_update_model(Dec *d, int model_off, int sym) {
    const uint8_t *tgt_p = DEC_RZ_H14 + sym * 64;
#if defined(__SSE2__)
    for (int g = 0; g < 32; g += 16) {
        __m128i cur = _mm_loadu_si128((const __m128i *)(d->m + model_off + g));
        __m128i tgt = _mm_loadu_si128((const __m128i *)(tgt_p + g));
        cur = _mm_add_epi16(cur, _mm_srai_epi16(_mm_sub_epi16(tgt, cur), 7));
        _mm_storeu_si128((__m128i *)(d->m + model_off + g), cur);
    }
#else
    for (int k = 0; k < 16; k++) {
        int cur = u16(d, model_off + k * 2);
        uint16_t tgt;
        memcpy(&tgt, tgt_p + k * 2, 2);
        int diff = (int)(int16_t)(uint16_t)((int)tgt - cur);
        set16(d, model_off + k * 2, (uint32_t)(cur + (diff >> 7)));
    }
#endif
}

void handler_nibble32(Dec *d) {
    uint32_t marker;
    memcpy(&marker, d->m + 0x14F00, 4);
    if ((size_t)marker != d->pos) {
        size_t count = d->pos - (size_t)marker;
        if (count > 256)
            count = 256;
        size_t start = d->bias + d->pos - count;
        for (size_t i = 0; i < count; i++) {
            int b = d->win[start + i];
            int hi = b >> 4, lo = b & 0xF;
            h14_update_model(d, 0x14AC0, hi);
            h14_update_model(d, 0x14AE0 + hi * 32, lo);
        }
    }
    for (int i = 0; i < 32; i++) {
        int hi = nibble(d, 0x14AC0, 1);
        int lo = nibble(d, 0x14AC0 + (hi + 1) * 32, 1);
        emit_byte(d, (hi << 4) | lo);
    }
    uint32_t new_marker = (uint32_t)d->pos;
    memcpy(d->m + 0x14F00, &new_marker, 4);
}

void handler_raw(Dec *d) {
    size_t wi = d->bias + d->pos;
    for (int i = 0; i < 16; i++) {
        uint16_t word = (uint16_t)getbits(d, 16);
        memcpy(d->win + wi + (size_t)i * 2, &word, 2);
    }
    d->pos += 32;
}

static inline int s16(uint32_t v) {
    return (int)(int16_t)(uint16_t)v;
}

#define hdot(h, w) gz_dot((h), (w))
#define hadapt(h, w, err) gz_adapt((h), (w), (err))
#define hshift(h, sample, adj) gz_shift((h), (sample), (adj))

static int model_symbol(Dec *d, int model_off, int base, int keep_companion) {
    uint32_t code = norm(d);
    uint32_t thresh = (code & 0x3FFFu) + 1u;
    int sym = 0;
    if (keep_companion) {
        while (sym < 23 && u16(d, model_off + (sym + 1) * 2) < thresh)
            sym++;
    } else {
        sym = cum_n(d, model_off, 24, code);
    }
    uint16_t lowv = u16(d, model_off + sym * 2);
    uint16_t high = sym < 23 ? u16(d, model_off + (sym + 1) * 2) : 0x4000;
    uint32_t freq = (uint32_t)(high - lowv) & 0x3FFFu;
    uint32_t split = code >> 14;
    uint32_t low = (code - lowv) & 0x3FFFu;
    if (!keep_companion)
        d->r34 = split * freq + low;
    else
        d->r34 = split * freq + ((code & 0x3FFFu) - lowv);
    adapt(d, model_off, sym, 24, base);
    return sym;
}

void handler_rgb(Dec *d) {
    static const int counts_a[17] = {7, 6, 5, 4, 3, 2, 1, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7};
    static const int bases_a[17] = {0, 128, 192, 224, 240, 248, 252, 254, 255, 256, 257, 259, 263, 271, 287, 319, 383};
    static const int counts_b[17] = {8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6, 7, 8};
    static const int bases_b[17] = {0, 256, 384, 448, 480, 496, 504, 508, 510, 511, 513, 517, 525, 541, 573, 637, 765};
    static const int models[3] = {0xFAE0, 0xFB10, 0xFB40};
    for (int it = 0; it < 3; it++) {
        int vals[3];
        for (int mi = 0; mi < 3; mi++) {
            int sym = model_symbol(d, models[mi], 0x406E, 1);
            if (mi == 0) {
                uint32_t extra = counts_a[sym] ? getbits(d, counts_a[sym]) : 0;
                vals[mi] = bases_a[sym] + (int)extra - 255;
            } else {
                uint32_t extra = counts_b[sym] ? getbits(d, counts_b[sym]) : 0;
                vals[mi] = bases_b[sym] + (int)extra - 510;
            }
        }
        int s = vals[0], b = vals[1], a = vals[2];
        s -= a >> 1;
        int c = s;
        a += s;
        c -= b >> 1;
        b += c;
        size_t wi = d->bias + d->pos;
        d->win[wi] = (uint8_t)(b + d->win[wi - 3]);
        d->win[wi + 1] = (uint8_t)(a + d->win[wi - 2]);
        d->win[wi + 2] = (uint8_t)(c + d->win[wi - 1]);
        d->pos += 3;
    }
}

void handler_pair(Dec *d) {
    static const int counts_a[17] = {7, 6, 5, 4, 3, 2, 1, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7};
    static const int bases_a[17] = {0, 128, 192, 224, 240, 248, 252, 254, 255, 256, 257, 259, 263, 271, 287, 319, 383};
    static const int counts_b[17] = {8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6, 7, 8};
    static const int bases_b[17] = {0, 256, 384, 448, 480, 496, 504, 508, 510, 511, 513, 517, 525, 541, 573, 637, 765};
    static const int counts_c[17] = {0, 0, 1, 2, 3, 4, 5, 6, 6, 5, 4, 3, 2, 1, 0, 0, 0};
    static const int bases_c[17] = {0, 1, 2, 4, 8, 16, 32, 64, 128, 192, 224, 240, 248, 252, 254, 255, 0};
    static const int models[3] = {0xFB90, 0xFBC0, 0xFBF0};
    for (int it = 0; it < 2; it++) {
        int vals[3];
        for (int mi = 0; mi < 3; mi++) {
            int sym = model_symbol(d, models[mi], 0x406E, 1);
            if (mi == 0) {
                uint32_t extra = counts_a[sym] ? getbits(d, counts_a[sym]) : 0;
                vals[mi] = bases_a[sym] + (int)extra - 255;
            } else {
                uint32_t extra = counts_b[sym] ? getbits(d, counts_b[sym]) : 0;
                vals[mi] = bases_b[sym] + (int)extra - 510;
            }
        }
        int s = vals[0], b = vals[1], a = vals[2];
        s -= a >> 1;
        int c = s;
        a += s;
        c -= b >> 1;
        b += c;
        size_t wi = d->bias + d->pos;
        d->win[wi] = (uint8_t)(b + d->win[wi - 4]);
        d->win[wi + 1] = (uint8_t)(a + d->win[wi - 3]);
        d->win[wi + 2] = (uint8_t)(c + d->win[wi - 2]);
        int sym = decode_model(d, 0xFC20, 1);
        uint32_t extra = counts_c[sym] ? getbits(d, counts_c[sym]) : 0;
        int v = bases_c[sym] + (int)extra;
        d->win[wi + 3] = (uint8_t)(v + d->win[wi - 1]);
        d->pos += 4;
    }
}

static void h9_build_hist(Dec *d, size_t cur, uint32_t stride) {
    /* Oracle: rsi=above, rbx=two rows above, rdi=current (left = rdi-3). */
    ptrdiff_t rsi = (ptrdiff_t)cur - (ptrdiff_t)stride;
    ptrdiff_t rbx = (ptrdiff_t)cur - 2 * (ptrdiff_t)stride;
    ptrdiff_t rdi = (ptrdiff_t)cur;
    int16_t *t = (int16_t *)(d->m + 0xfc50);
#define H9B(i) ((i) >= 0 ? (int)d->win[(size_t)(i)] : 0)
    t[0] = (int16_t)(H9B(rsi) - H9B(rbx));
    t[1] = (int16_t)(H9B(rsi + 1) - H9B(rbx + 1));
    t[2] = (int16_t)(H9B(rsi + 2) - H9B(rbx + 2));
    t[3] = (int16_t)(H9B(rsi) - H9B(rsi - 3));
    t[4] = (int16_t)(H9B(rsi + 1) - H9B(rsi - 2));
    t[5] = (int16_t)(H9B(rsi + 2) - H9B(rsi - 1));
    t[6] = (int16_t)(H9B(rsi) - H9B(rsi + 3));
    t[7] = (int16_t)(H9B(rsi + 1) - H9B(rsi + 4));
    t[8] = (int16_t)(H9B(rsi + 2) - H9B(rsi + 5));
    t[9] = (int16_t)(H9B(rsi - 3) - H9B(rdi - 3));
    t[10] = (int16_t)(H9B(rsi - 2) - H9B(rdi - 2));
    t[11] = (int16_t)(H9B(rsi - 1) - H9B(rdi - 1));
    t[12] = (int16_t)(H9B(rdi - 6) - H9B(rdi - 3));
    t[13] = (int16_t)(H9B(rdi - 5) - H9B(rdi - 2));
    t[14] = (int16_t)(H9B(rdi - 4) - H9B(rdi - 1));
    t[15] = 0;
#undef H9B
}

void handler_rgb2d(Dec *d) {
    static const int extra_n[24] = {0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 0, 0, 0};
    static const int bases[24] = {0, 1, 2, 3, 4, 5, 7, 11, 19, 35, 67, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 0, 0, 0, 0};
    static const int model_bases[3] = {0xFCD0, 0xFFE0, 0x102F0};
    static const int byte_offs[3] = {1, 0, 2};
    static const int h9_w_off[3] = {0xfc70, 0xfc90, 0xfcb0};
    static const int h9_st_off[3] = {0xffd0, 0x102e0, 0x105f0};

    uint32_t code = norm(d);
    uint16_t p = u16(d, 0x10FB0);
    uint32_t low = code & 0xFFFu;
    uint32_t split = code >> 12;
    uint32_t thresh = p >> 4;
    int bit;
    if (thresh > low) {
        bit = 1;
        d->r34 = thresh * split + low;
        set16(d, 0x10FB0, p + (((uint16_t)(-(int)p)) >> 5));
    } else {
        bit = 0;
        d->r34 = code - thresh * (split + 1u);
        set16(d, 0x10FB0, p - (p >> 5));
    }
    if (bit) {
        d->h9_stride = getbits(d, 16);
        memcpy(d->m + 0x10fb4, &d->h9_stride, sizeof d->h9_stride);
    } else {
        uint32_t sm = 0;
        memcpy(&sm, d->m + 0x10fb4, sizeof sm);
        if (sm)
            d->h9_stride = sm;
    }

    uint32_t stride = d->h9_stride;
    for (int px = 0; px < 4; px++) {
        size_t cur = d->bias + d->pos;
        h9_build_hist(d, cur, stride);
        int16_t *h9h = (int16_t *)(d->m + 0xfc50);

        for (int ci = 0; ci < 3; ci++) {
            int16_t *w = (int16_t *)(d->m + h9_w_off[ci]);
            int bo = byte_offs[ci];
            int pred = (gz_dot(h9h, w) + 0x200) >> 10;
            int subctx = ((uint32_t)(pred + 4) > 8u) ? 1 : 0;
            int st;
            memcpy(&st, d->m + h9_st_off[ci], sizeof st);
            int model = model_bases[ci] + (st * 6 + subctx * 3) * 16;
            int sym = model_symbol(d, model, 0x406B, 0);
            uint32_t val = (uint32_t)bases[sym] + (extra_n[sym] ? getbits(d, extra_n[sym]) : 0);
            if (st)
                val = (val << st) | getbits(d, st);
            if ((2u << st) < val)
                st = st + 1;
            else if (val < (1u << st))
                st = st - ((st + 31) >> 5);
            memcpy(d->m + h9_st_off[ci], &st, sizeof st);
            int err = (val & 1) == 0 ? (int)(val >> 1) : -((int)(val >> 1) + 1);
            gz_adapt(h9h, w, s16((uint32_t)err));
            int lft = (cur >= (size_t)(3 - bo)) ? d->win[cur - 3 + bo] : 0;
            uint8_t out = (uint8_t)(err + pred + lft);
            d->win[cur + (size_t)bo] = out;
            if (ci == 0)
                h9h[15] = (int16_t)((int)out - lft);
            else
                h9h[0] = (int16_t)((int)out - lft);
        }
        d->pos += 3;
    }
}

static inline int s8(uint32_t v) {
    return (int)(int8_t)(uint8_t)v;
}

/* Oracle h11 stage-2: mid = pred + adj(val), parity from raw val LSB (not signed residual). */
static inline int lms_mid_from_val(int pred, uint32_t val) {
    uint32_t half = val >> 1;
    uint32_t adj = (val & 1u) ? ~half : half;
    return s8((uint32_t)(pred + (int32_t)adj));
}

static int lms_decode_val_u(Dec *d, int model_base, int ch, int *mstate, uint32_t *macc, uint32_t *uval_out) {
    static const int extra_n[24] = {0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 0, 0, 0};
    static const int bases[24] = {0, 1, 2, 3, 4, 5, 7, 11, 19, 35, 67, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 0, 0, 0, 0};
    int st = *mstate;
    int model = model_base + ch * 0x310 + st * 0x30;
    int sym = model_symbol(d, model, 0x406B, 0);
    uint32_t val = (uint32_t)bases[sym] + (extra_n[sym] ? getbits(d, extra_n[sym]) : 0);
    if (st)
        val = (val << st) | getbits(d, st);
    if (uval_out)
        *uval_out = val;
    uint32_t acc = *macc;
    acc = acc - (acc >> 3) + val;
    *macc = acc;
    uint32_t scaled = acc >> st;
    if (scaled > 16)
        *mstate = st + 1;
    else if (scaled <= 7)
        *mstate = st - ((st + 31) >> 5);
    return (val & 1) == 0 ? (int)(val >> 1) : -((int)(val >> 1) + 1);
}

static inline int lms_decode_val(Dec *d, int model_base, int ch, int *mstate, uint32_t *macc) {
    uint32_t uval = 0;
    return lms_decode_val_u(d, model_base, ch, mstate, macc, &uval);
}

void handler_lms8m(Dec *d) {
#if defined(RZ_DEC_X86_AVX2)
    if (dec_use_avx2) { handler_lms8m_avx2(d); return; }
#endif
    h10_init_heap(d);
    int16_t *w0 = h10_w0(d);
    int16_t *w1 = h10_w1(d);
    if (!w0 || !w1) {
        d->pos += 32;
        return;
    }
    int16_t *h = d->h10_h;
    int16_t *s = d->h10_s;
    if (d->h10_marker != d->pos) {
        size_t base_wi = d->bias + d->pos - 16;
        for (int i = 0; i < 16; i++) {
            int sample = s8((uint32_t)d->win[base_wi + (size_t)i] - 128u);
            int pred = (gz_dot(h, w0) + 0x800) >> 12;
            int err0 = s8((uint32_t)(sample - pred));
            gz_adapt(h, w0, err0);
            gz_shift(h, sample, 14);
            pred = (gz_dot(s, w1) + 0x200) >> 10;
            int err1 = s8((uint32_t)(err0 - pred));
            gz_adapt(s, w1, err1);
            gz_shift(s, err0, 14);
        }
    }
    size_t out_base = d->bias + d->pos;
    d->pos += 32;
    for (int n = 0; n < 32; n++) {
        int delta = lms_decode_val(d, 0x114C0, d->h10_bank, &d->h10_mstate, &d->h10_macc);
        int pred = (gz_dot(s, w1) + 0x200) >> 10;
        int mid = s8((uint32_t)(delta + pred));
        gz_adapt(s, w1, delta);
        gz_shift(s, mid, 14);
        pred = (gz_dot(h, w0) + 0x800) >> 12;
        int out = s8((uint32_t)(mid + pred));
        gz_adapt(h, w0, mid);
        gz_shift(h, out, 14);
        d->win[out_base + (size_t)n] = (uint8_t)(out + 128);
    }
    d->h10_marker = d->pos;
}

static inline int *h11_mstate_off(Dec *d, int ch) {
    return (int *)(d->m + 0x12420 + (size_t)ch * 0x310u);
}

static inline uint32_t *h11_macc_off(Dec *d, int ch) {
    return (uint32_t *)(d->m + 0x12424 + (size_t)ch * 0x310u);
}

void handler_lms8s(Dec *d) {
#if defined(RZ_DEC_X86_AVX2)
    if (dec_use_avx2) { handler_lms8s_avx2(d); return; }
#endif
    int16_t *h0 = (int16_t *)(d->m + 0x11fa0); /* ha|hb contiguous */
    int16_t *h1 = (int16_t *)(d->m + 0x12010); /* s2|s3 contiguous */
    int *chp = (int *)(d->m + 0x12740);
    uint32_t *markerp = (uint32_t *)(d->m + 0x12750);
    if (*markerp != (uint32_t)d->pos) {
        size_t base_wi = d->bias + d->pos - 16;
        for (int i = 0; i < 16; i++) {
            int sample = s8((uint32_t)d->win[base_wi + (size_t)i] - 128u);
            int16_t *w0 = (int16_t *)(d->m + (d->h11_w0_bank ? 0x11fe0 : 0x11fc0));
            int pred = (gz_dot(h0, w0) + 0x800) >> 12;
            int err0 = s8((uint32_t)(sample - pred));
            gz_adapt(h0, w0, err0);
            gz_shift(h0, sample, 13);
            d->h11_w0_bank ^= 1;
            int16_t *w1 = (int16_t *)(d->m + (d->h11_w1_bank ? 0x12050 : 0x12030));
            pred = (gz_dot(h1, w1) + 0x200) >> 10;
            gz_adapt(h1, w1, s8((uint32_t)(err0 - pred)));
            gz_shift(h1, err0, 13);
            d->h11_w1_bank ^= 1;
            *chp ^= 1;
        }
    }
    size_t out_base = d->bias + d->pos;
    d->pos += 32;
    for (int n = 0; n < 32; n++) {
        *chp ^= 1;
        int ch = *chp;
        int *mst = h11_mstate_off(d, ch);
        uint32_t *macc = h11_macc_off(d, ch);
        uint32_t uval = 0;
        (void)lms_decode_val_u(d, 0x12120, ch, mst, macc, &uval);
        int16_t *w1 = (int16_t *)(d->m + (d->h11_w1_bank ? 0x12050 : 0x12030));
        int pred = (gz_dot(h1, w1) + 0x200) >> 10;
        int mid = lms_mid_from_val(pred, uval);
        uint32_t half = uval >> 1;
        uint32_t adjw = (uval & 1u) ? ~half : half;
        gz_adapt(h1, w1, (int)(int8_t)(uint8_t)adjw);
        gz_shift(h1, mid, 13);
        d->h11_w1_bank ^= 1;
        int16_t *w0 = (int16_t *)(d->m + (d->h11_w0_bank ? 0x11fe0 : 0x11fc0));
        pred = (gz_dot(h0, w0) + 0x800) >> 12;
        int out = s8((uint32_t)(mid + pred));
        gz_adapt(h0, w0, mid);
        gz_shift(h0, out, 13);
        d->h11_w0_bank ^= 1;
        d->win[out_base + (size_t)n] = (uint8_t)(out + 128);
    }
    *markerp = (uint32_t)d->pos;
}

void handler_lms16(Dec *d) {
#if defined(RZ_DEC_X86_AVX2)
    if (dec_use_avx2) { handler_lms16_avx2(d); return; }
#endif
    if (d->h12_marker != d->pos) {
        size_t base_wi = d->bias + d->pos - 32;
        for (int i = 0; i < 16; i++) {
            size_t wi = base_wi + (size_t)i * 2;
            uint16_t raw = 0;
            if (wi + 1 < d->win_cap)
                memcpy(&raw, d->win + wi, 2);
            int sample = s16(raw);
            int pred = (hdot(d->h12_h0, d->h12_w0[0]) + 0x800) >> 12;
            int err0 = s16((uint32_t)(sample - pred));
            hadapt(d->h12_h0, d->h12_w0[0], err0);
            hshift(d->h12_h0, sample, 14);
            pred = (hdot(d->h12_h1, d->h12_w1[0]) + 0x200) >> 10;
            int err1 = s16((uint32_t)(err0 - pred));
            hadapt(d->h12_h1, d->h12_w1[0], err1);
            hshift(d->h12_h1, err0, 14);
            pred = (hdot(d->h12_h2[0], d->h12_w2[0]) + 0x200) >> 10;
            hadapt(d->h12_h2[0], d->h12_w2[0], s16((uint32_t)(err1 - pred)));
            hshift(d->h12_h2[0], err1, 14);
        }
    }
    size_t out_base = d->bias + d->pos;
    d->pos += 32;
    for (int n = 0; n < 16; n++) {
        int delta = lms_decode_val(d, 0x13070, 0, &d->h12_mstate[0], &d->h12_macc[0]);
        int pred = (hdot(d->h12_h2[0], d->h12_w2[0]) + 0x200) >> 10;
        int mid = s16((uint32_t)(delta + pred));
        hadapt(d->h12_h2[0], d->h12_w2[0], delta);
        hshift(d->h12_h2[0], mid, 14);
        pred = (hdot(d->h12_h1, d->h12_w1[0]) + 0x200) >> 10;
        int mid2 = s16((uint32_t)(mid + pred));
        hadapt(d->h12_h1, d->h12_w1[0], mid);
        hshift(d->h12_h1, mid2, 14);
        pred = (hdot(d->h12_h0, d->h12_w0[0]) + 0x800) >> 12;
        int out = s16((uint32_t)(mid2 + pred));
        hadapt(d->h12_h0, d->h12_w0[0], mid2);
        hshift(d->h12_h0, out, 14);
        uint16_t ov = (uint16_t)out;
        memcpy(d->win + out_base + (size_t)n * 2, &ov, 2);
    }
    d->h12_marker = d->pos;
}

void handler_gzip(Dec *d) {
#if defined(RZ_DEC_X86_AVX2)
    if (dec_use_avx2) { handler_gzip_avx2(d); return; }
#endif
    static const int extra_n[24] = {0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 0, 0, 0};
    static const int bases[24] = {0, 1, 2, 3, 4, 5, 7, 11, 19, 35, 67, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 0, 0, 0, 0};
    if (d->marker != d->pos) {
        size_t base_wi = d->bias + d->pos - 32;
        for (int i = 0; i < 16; i++) {
            size_t wi = base_wi + (size_t)i * 2;
            uint16_t raw = 0;
            if (wi + 1 < d->win_cap)
                memcpy(&raw, d->win + wi, 2);
            int sample = s16(raw);
            int pred = (hdot(d->h0, d->w0[d->bank0]) + 0x800) >> 12;
            int err0 = s16((uint32_t)(sample - pred));
            hadapt(d->h0, d->w0[d->bank0], err0);
            hshift(d->h0, sample, 13);
            d->bank0 ^= 1;
            pred = (hdot(d->h1, d->w1[d->bank1]) + 0x200) >> 10;
            int err1 = s16((uint32_t)(err0 - pred));
            hadapt(d->h1, d->w1[d->bank1], err1);
            hshift(d->h1, err0, 13);
            d->bank1 ^= 1;
            d->toggle ^= 1;
            int t = d->toggle;
            pred = (hdot(d->h2[t], d->w2[t]) + 0x200) >> 10;
            hadapt(d->h2[t], d->w2[t], s16((uint32_t)(err1 - pred)));
            hshift(d->h2[t], err1, 14);
        }
    }
    size_t out_base = d->bias + d->pos;
    d->pos += 32;
    for (int n = 0; n < 16; n++) {
        d->toggle ^= 1;
        int t = d->toggle;
        int state = d->mstate[t];
        int model = 0x14480 + t * 0x310 + state * 0x30;
        int sym = model_symbol(d, model, 0x406B, 0);
        uint32_t val = (uint32_t)bases[sym] + (extra_n[sym] ? getbits(d, extra_n[sym]) : 0);
        if (d->mstate[t])
            val = (val << d->mstate[t]) | getbits(d, d->mstate[t]);
        uint32_t acc = d->macc[t];
        acc = acc - (acc >> 3) + val;
        d->macc[t] = acc;
        uint32_t scaled = acc >> d->mstate[t];
        if (scaled > 16)
            d->mstate[t] += 1;
        else if (scaled <= 7)
            d->mstate[t] -= (d->mstate[t] + 31) >> 5;
        int delta = (val & 1) == 0 ? (int)(val >> 1) : -((int)(val >> 1) + 1);
        int pred = (hdot(d->h2[t], d->w2[t]) + 0x200) >> 10;
        int mid = s16((uint32_t)(delta + pred));
        hadapt(d->h2[t], d->w2[t], delta);
        hshift(d->h2[t], mid, 14);
        pred = (hdot(d->h1, d->w1[d->bank1]) + 0x200) >> 10;
        int mid2 = s16((uint32_t)(mid + pred));
        hadapt(d->h1, d->w1[d->bank1], mid);
        hshift(d->h1, mid2, 13);
        d->bank1 ^= 1;
        pred = (hdot(d->h0, d->w0[d->bank0]) + 0x800) >> 12;
        int out = s16((uint32_t)(mid2 + pred));
        hadapt(d->h0, d->w0[d->bank0], mid2);
        hshift(d->h0, out, 13);
        d->bank0 ^= 1;
        uint16_t ov = (uint16_t)out;
        memcpy(d->win + out_base + (size_t)n * 2, &ov, 2);
    }
    d->marker = d->pos;
}

#if defined(RZ_DEC_X86_AVX2)
#include <immintrin.h>
#define AVX2_INLINE static inline __attribute__((always_inline, target("avx2")))

static const uint32_t DEC_LMS_BASES[24] = {
    0, 1, 2, 3, 4, 5, 7, 11, 19, 35, 67, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771,
    0, 0, 0, 0
};
static const uint8_t DEC_LMS_EXTRA[24] = {
    0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 0, 0, 0
};
static const int16_t AVX_MASK14[16] __attribute__((aligned(32))) = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 1
};
static const int16_t AVX_MASK13[16] __attribute__((aligned(32))) = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, -1, 0, 1
};

AVX2_INLINE int avx_dot16(__m256i h, __m256i w) {
    __m256i p = _mm256_madd_epi16(h, w);
    __m128i s = _mm_add_epi32(_mm256_castsi256_si128(p), _mm256_extracti128_si256(p, 1));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(2, 3, 0, 1)));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(1, 0, 3, 2)));
    return _mm_cvtsi128_si32(s);
}

AVX2_INLINE __m256i avx_adapt16_fit(__m256i h, __m256i w, int err) {
    __m256i z = _mm256_setzero_si256();
    __m256i e = _mm256_set1_epi16((short)err);
    __m256i s = _mm256_sub_epi16(_mm256_cmpgt_epi16(z, e), _mm256_cmpgt_epi16(e, z));
    return _mm256_add_epi16(w, _mm256_sign_epi16(s, h));
}

static __attribute__((target("avx2"))) __m256i avx_adapt16_slow(__m256i h, __m256i w, int err) {
    int s = (err > 0) - (err < 0);
    return _mm256_add_epi16(w, _mm256_sign_epi16(_mm256_set1_epi16((short)s), h));
}

AVX2_INLINE __m256i avx_adapt16(__m256i h, __m256i w, int err) {
    if (__builtin_expect(((unsigned)err + 32768u) > 65535u, 0))
        return avx_adapt16_slow(h, w, err);
    return avx_adapt16_fit(h, w, err);
}

AVX2_INLINE __m256i avx_shift14(__m256i v, int sample) {
    __m256i z = _mm256_setzero_si256();
    __m256i a = _mm256_permute2x128_si256(v, z, 0x81);
    __m256i nv = _mm256_alignr_epi8(a, v, 2);
    __m256i m = _mm256_load_si256((const __m256i *)AVX_MASK14);
    __m256i sv = _mm256_set1_epi16((short)sample);
    return _mm256_add_epi16(nv, _mm256_sign_epi16(sv, m));
}

AVX2_INLINE __m256i avx_shift13(__m256i v, int sample) {
    __m256i z = _mm256_setzero_si256();
    __m256i a = _mm256_permute2x128_si256(v, z, 0x81);
    __m256i nv = _mm256_alignr_epi8(a, v, 2);
    __m256i m = _mm256_load_si256((const __m256i *)AVX_MASK13);
    __m256i sv = _mm256_set1_epi16((short)sample);
    return _mm256_add_epi16(nv, _mm256_sign_epi16(sv, m));
}

AVX2_INLINE int avx_sym24(uint32_t *pr34, uint32_t *pr38, RSlow *s, uint8_t *m, int model_off) {
    uint32_t code = rs_norm(pr34, pr38, s);
    uint32_t thresh = (code & 0x3FFFu) + 1u;
    uint8_t *mp = m + model_off;
    __m256i vt = _mm256_set1_epi16((short)thresh);
    __m256i v01 = _mm256_loadu_si256((const __m256i *)mp);
    __m128i v2 = _mm_loadu_si128((const __m128i *)(mp + 32));
    uint32_t m0 = (uint32_t)_mm256_movemask_epi8(_mm256_cmpgt_epi16(vt, v01));
    uint32_t m1 = (uint32_t)_mm_movemask_epi8(_mm_cmpgt_epi16(_mm256_castsi256_si128(vt), v2));
    uint64_t mask = (uint64_t)m0 | ((uint64_t)m1 << 32);
    int sym = mask ? (63 - __builtin_clzll(mask)) >> 1 : 0;
    uint32_t lo_c, hi_c;
    if (__builtin_expect(sym < 23, 1)) {
        uint32_t pair;
        memcpy(&pair, mp + (size_t)sym * 2, 4);
        lo_c = pair & 0xFFFFu;
        hi_c = pair >> 16;
    } else {
        uint16_t lo16;
        memcpy(&lo16, mp + 46, 2);
        lo_c = lo16;
        hi_c = 0x4000u;
    }
    uint32_t freq = (hi_c - lo_c) & 0x3FFFu;
    uint32_t split = code >> 14;
    uint32_t low = (code - lo_c) & 0x3FFFu;
    *pr34 = split * freq + low;
    const uint16_t *tgt = &dec_adapt_tgt[2][sym][0];
    __m256i t01 = _mm256_load_si256((const __m256i *)tgt);
    __m128i t2 = _mm_load_si128((const __m128i *)(tgt + 16));
    v01 = _mm256_add_epi16(v01, _mm256_srai_epi16(_mm256_sub_epi16(t01, v01), 7));
    v2 = _mm_add_epi16(v2, _mm_srai_epi16(_mm_sub_epi16(t2, v2), 7));
    _mm256_storeu_si256((__m256i *)mp, v01);
    _mm_storeu_si128((__m128i *)(mp + 32), v2);
    return sym;
}

AVX2_INLINE int avx_lms_val(uint32_t *pr34, uint32_t *pr38, RSlow *s, uint8_t *m, int model_base, int ch,
                            int *mstate, uint32_t *macc) {
    int st = *mstate;
    int model = model_base + ch * 0x310 + st * 0x30;
    int sym = avx_sym24(pr34, pr38, s, m, model);
    uint32_t val = DEC_LMS_BASES[sym] + (DEC_LMS_EXTRA[sym] ? rs_getbits(pr34, pr38, s, DEC_LMS_EXTRA[sym]) : 0);
    if (st)
        val = (val << st) | rs_getbits(pr34, pr38, s, st);
    uint32_t acc = *macc;
    acc = acc - (acc >> 3) + val;
    *macc = acc;
    uint32_t scaled = acc >> st;
    *mstate = st + (int)(scaled > 16) - (scaled <= 7 ? ((st + 31) >> 5) : 0);
    uint32_t zz = (val >> 1) ^ (0u - (val & 1u));
    return (int)zz;
}

static __attribute__((target("avx2"))) void handler_lms8m_avx2(Dec *d) {
    h10_init_heap(d);
    int16_t *w0 = h10_w0(d);
    int16_t *w1 = h10_w1(d);
    if (!w0 || !w1) {
        d->pos += 32;
        return;
    }
    int16_t *hp = d->h10_h;
    int16_t *sp = d->h10_s;
    if (d->h10_marker != d->pos) {
        size_t base_wi = d->bias + d->pos - 16;
        for (int i = 0; i < 16; i++) {
            int sample = s8((uint32_t)d->win[base_wi + (size_t)i] - 128u);
            int pred = (gz_dot(hp, w0) + 0x800) >> 12;
            int err0 = s8((uint32_t)(sample - pred));
            gz_adapt(hp, w0, err0);
            gz_shift(hp, sample, 14);
            pred = (gz_dot(sp, w1) + 0x200) >> 10;
            int err1 = s8((uint32_t)(err0 - pred));
            gz_adapt(sp, w1, err1);
            gz_shift(sp, err0, 14);
        }
    }
    size_t out_base = d->bias + d->pos;
    d->pos += 32;
    __m256i w0v = _mm256_loadu_si256((const __m256i *)w0);
    __m256i w1v = _mm256_loadu_si256((const __m256i *)w1);
    __m256i hv = _mm256_loadu_si256((const __m256i *)hp);
    __m256i sv = _mm256_loadu_si256((const __m256i *)sp);
    uint8_t *m = d->m;
    uint8_t *win = d->win + out_base;
    uint32_t r34v = d->r34, r38v = d->r38;
    RSlow rsl;
    rs_init_slow(&rsl, d);
    int mst = d->h10_mstate;
    uint32_t macc = d->h10_macc;
    int model_base = 0x114C0 + d->h10_bank * 0x310;
    for (int n = 0; n < 32; n++) {
        int delta = avx_lms_val(&r34v, &r38v, &rsl, m, model_base, 0, &mst, &macc);
        int pred = (avx_dot16(sv, w1v) + 0x200) >> 10;
        int mid = s8((uint32_t)(delta + pred));
        w1v = avx_adapt16(sv, w1v, delta);
        sv = avx_shift14(sv, mid);
        pred = (avx_dot16(hv, w0v) + 0x800) >> 12;
        int out = s8((uint32_t)(mid + pred));
        w0v = avx_adapt16_fit(hv, w0v, mid);
        hv = avx_shift14(hv, out);
        win[n] = (uint8_t)(out + 128);
    }
    _mm256_storeu_si256((__m256i *)w0, w0v);
    _mm256_storeu_si256((__m256i *)w1, w1v);
    _mm256_storeu_si256((__m256i *)hp, hv);
    _mm256_storeu_si256((__m256i *)sp, sv);
    rs_save(r34v, r38v, &rsl, d);
    d->h10_mstate = mst;
    d->h10_macc = macc;
    d->h10_marker = d->pos;
}

static __attribute__((target("avx2"))) void handler_lms8s_avx2(Dec *d) {
    int16_t *h0p = (int16_t *)(d->m + 0x11fa0);
    int16_t *h1p = (int16_t *)(d->m + 0x12010);
    int *chp = (int *)(d->m + 0x12740);
    uint32_t *markerp = (uint32_t *)(d->m + 0x12750);
    if (*markerp != (uint32_t)d->pos) {
        size_t base_wi = d->bias + d->pos - 16;
        for (int i = 0; i < 16; i++) {
            int sample = s8((uint32_t)d->win[base_wi + (size_t)i] - 128u);
            int16_t *w0 = (int16_t *)(d->m + (d->h11_w0_bank ? 0x11fe0 : 0x11fc0));
            int pred = (gz_dot(h0p, w0) + 0x800) >> 12;
            int err0 = s8((uint32_t)(sample - pred));
            gz_adapt(h0p, w0, err0);
            gz_shift(h0p, sample, 13);
            d->h11_w0_bank ^= 1;
            int16_t *w1 = (int16_t *)(d->m + (d->h11_w1_bank ? 0x12050 : 0x12030));
            pred = (gz_dot(h1p, w1) + 0x200) >> 10;
            gz_adapt(h1p, w1, s8((uint32_t)(err0 - pred)));
            gz_shift(h1p, err0, 13);
            d->h11_w1_bank ^= 1;
            *chp ^= 1;
        }
    }
    size_t out_base = d->bias + d->pos;
    d->pos += 32;
    uint8_t *m = d->m;
    uint8_t *win = d->win + out_base;
    int b0 = d->h11_w0_bank;
    int b1 = d->h11_w1_bank;
    int c0 = *chp;
    int chA = c0 ^ 1, chB = c0;
    __m256i w0A = _mm256_loadu_si256((const __m256i *)(m + (b0 ? 0x11fe0 : 0x11fc0)));
    __m256i w0B = _mm256_loadu_si256((const __m256i *)(m + (b0 ? 0x11fc0 : 0x11fe0)));
    __m256i w1A = _mm256_loadu_si256((const __m256i *)(m + (b1 ? 0x12050 : 0x12030)));
    __m256i w1B = _mm256_loadu_si256((const __m256i *)(m + (b1 ? 0x12030 : 0x12050)));
    __m256i h0v = _mm256_loadu_si256((const __m256i *)h0p);
    __m256i h1v = _mm256_loadu_si256((const __m256i *)h1p);
    int mstA = *(int *)(m + 0x12420 + (size_t)chA * 0x310);
    uint32_t maccA = *(uint32_t *)(m + 0x12424 + (size_t)chA * 0x310);
    int mstB = *(int *)(m + 0x12420 + (size_t)chB * 0x310);
    uint32_t maccB = *(uint32_t *)(m + 0x12424 + (size_t)chB * 0x310);
    uint32_t r34v = d->r34, r38v = d->r38;
    RSlow rsl;
    rs_init_slow(&rsl, d);
    for (int n = 0; n < 32; n += 2) {
        int delta = avx_lms_val(&r34v, &r38v, &rsl, m, 0x12120, chA, &mstA, &maccA);
        int pred = (avx_dot16(h1v, w1A) + 0x200) >> 10;
        int mid = s8((uint32_t)(pred + delta));
        int adjw = s8((uint32_t)delta);
        w1A = avx_adapt16_fit(h1v, w1A, adjw);
        h1v = avx_shift13(h1v, mid);
        pred = (avx_dot16(h0v, w0A) + 0x800) >> 12;
        int out = s8((uint32_t)(mid + pred));
        w0A = avx_adapt16_fit(h0v, w0A, mid);
        h0v = avx_shift13(h0v, out);
        win[n] = (uint8_t)(out + 128);

        delta = avx_lms_val(&r34v, &r38v, &rsl, m, 0x12120, chB, &mstB, &maccB);
        pred = (avx_dot16(h1v, w1B) + 0x200) >> 10;
        mid = s8((uint32_t)(pred + delta));
        adjw = s8((uint32_t)delta);
        w1B = avx_adapt16_fit(h1v, w1B, adjw);
        h1v = avx_shift13(h1v, mid);
        pred = (avx_dot16(h0v, w0B) + 0x800) >> 12;
        out = s8((uint32_t)(mid + pred));
        w0B = avx_adapt16_fit(h0v, w0B, mid);
        h0v = avx_shift13(h0v, out);
        win[n + 1] = (uint8_t)(out + 128);
    }
    _mm256_storeu_si256((__m256i *)(m + (b0 ? 0x11fe0 : 0x11fc0)), w0A);
    _mm256_storeu_si256((__m256i *)(m + (b0 ? 0x11fc0 : 0x11fe0)), w0B);
    _mm256_storeu_si256((__m256i *)(m + (b1 ? 0x12050 : 0x12030)), w1A);
    _mm256_storeu_si256((__m256i *)(m + (b1 ? 0x12030 : 0x12050)), w1B);
    _mm256_storeu_si256((__m256i *)h0p, h0v);
    _mm256_storeu_si256((__m256i *)h1p, h1v);
    *(int *)(m + 0x12420 + (size_t)chA * 0x310) = mstA;
    *(uint32_t *)(m + 0x12424 + (size_t)chA * 0x310) = maccA;
    *(int *)(m + 0x12420 + (size_t)chB * 0x310) = mstB;
    *(uint32_t *)(m + 0x12424 + (size_t)chB * 0x310) = maccB;
    rs_save(r34v, r38v, &rsl, d);
    *markerp = (uint32_t)d->pos;
}

static __attribute__((target("avx2"))) void handler_lms16_avx2(Dec *d) {
    int16_t *h0p = d->h12_h0, *h1p = d->h12_h1, *h2p = d->h12_h2[0];
    int16_t *w0p = d->h12_w0[0], *w1p = d->h12_w1[0], *w2p = d->h12_w2[0];
    if (d->h12_marker != d->pos) {
        size_t base_wi = d->bias + d->pos - 32;
        for (int i = 0; i < 16; i++) {
            size_t wi = base_wi + (size_t)i * 2;
            uint16_t raw = 0;
            if (wi + 1 < d->win_cap)
                memcpy(&raw, d->win + wi, 2);
            int sample = s16(raw);
            int pred = (gz_dot(h0p, w0p) + 0x800) >> 12;
            int err0 = s16((uint32_t)(sample - pred));
            gz_adapt(h0p, w0p, err0);
            gz_shift(h0p, sample, 14);
            pred = (gz_dot(h1p, w1p) + 0x200) >> 10;
            int err1 = s16((uint32_t)(err0 - pred));
            gz_adapt(h1p, w1p, err1);
            gz_shift(h1p, err0, 14);
            pred = (gz_dot(h2p, w2p) + 0x200) >> 10;
            gz_adapt(h2p, w2p, s16((uint32_t)(err1 - pred)));
            gz_shift(h2p, err1, 14);
        }
    }
    size_t out_base = d->bias + d->pos;
    d->pos += 32;
    __m256i h0v = _mm256_loadu_si256((const __m256i *)h0p);
    __m256i h1v = _mm256_loadu_si256((const __m256i *)h1p);
    __m256i h2v = _mm256_loadu_si256((const __m256i *)h2p);
    __m256i w0v = _mm256_loadu_si256((const __m256i *)w0p);
    __m256i w1v = _mm256_loadu_si256((const __m256i *)w1p);
    __m256i w2v = _mm256_loadu_si256((const __m256i *)w2p);
    uint8_t *m = d->m;
    uint8_t *win = d->win + out_base;
    uint32_t r34v = d->r34, r38v = d->r38;
    RSlow rsl;
    rs_init_slow(&rsl, d);
    int mst = d->h12_mstate[0];
    uint32_t macc = d->h12_macc[0];
    for (int n = 0; n < 16; n++) {
        int delta = avx_lms_val(&r34v, &r38v, &rsl, m, 0x13070, 0, &mst, &macc);
        int pred = (avx_dot16(h2v, w2v) + 0x200) >> 10;
        int mid = s16((uint32_t)(delta + pred));
        w2v = avx_adapt16(h2v, w2v, delta);
        h2v = avx_shift14(h2v, mid);
        pred = (avx_dot16(h1v, w1v) + 0x200) >> 10;
        int mid2 = s16((uint32_t)(mid + pred));
        w1v = avx_adapt16_fit(h1v, w1v, mid);
        h1v = avx_shift14(h1v, mid2);
        pred = (avx_dot16(h0v, w0v) + 0x800) >> 12;
        int out = s16((uint32_t)(mid2 + pred));
        w0v = avx_adapt16_fit(h0v, w0v, mid2);
        h0v = avx_shift14(h0v, out);
        uint16_t ov = (uint16_t)out;
        memcpy(win + (size_t)n * 2, &ov, 2);
    }
    _mm256_storeu_si256((__m256i *)h0p, h0v);
    _mm256_storeu_si256((__m256i *)h1p, h1v);
    _mm256_storeu_si256((__m256i *)h2p, h2v);
    _mm256_storeu_si256((__m256i *)w0p, w0v);
    _mm256_storeu_si256((__m256i *)w1p, w1v);
    _mm256_storeu_si256((__m256i *)w2p, w2v);
    rs_save(r34v, r38v, &rsl, d);
    d->h12_mstate[0] = mst;
    d->h12_macc[0] = macc;
    d->h12_marker = d->pos;
}

static __attribute__((target("avx2"))) void handler_gzip_avx2(Dec *d) {
    if (d->marker != d->pos) {
        size_t base_wi = d->bias + d->pos - 32;
        for (int i = 0; i < 16; i++) {
            size_t wi = base_wi + (size_t)i * 2;
            uint16_t raw = 0;
            if (wi + 1 < d->win_cap)
                memcpy(&raw, d->win + wi, 2);
            int sample = s16(raw);
            int pred = (gz_dot(d->h0, d->w0[d->bank0]) + 0x800) >> 12;
            int err0 = s16((uint32_t)(sample - pred));
            gz_adapt(d->h0, d->w0[d->bank0], err0);
            gz_shift(d->h0, sample, 13);
            d->bank0 ^= 1;
            pred = (gz_dot(d->h1, d->w1[d->bank1]) + 0x200) >> 10;
            int err1 = s16((uint32_t)(err0 - pred));
            gz_adapt(d->h1, d->w1[d->bank1], err1);
            gz_shift(d->h1, err0, 13);
            d->bank1 ^= 1;
            d->toggle ^= 1;
            int t = d->toggle;
            pred = (gz_dot(d->h2[t], d->w2[t]) + 0x200) >> 10;
            gz_adapt(d->h2[t], d->w2[t], s16((uint32_t)(err1 - pred)));
            gz_shift(d->h2[t], err1, 14);
        }
    }
    size_t out_base = d->bias + d->pos;
    d->pos += 32;
    uint8_t *m = d->m;
    uint8_t *win = d->win + out_base;
    int b0 = d->bank0, b1 = d->bank1, tog = d->toggle;
    int tA = tog ^ 1, tB = tog;
    __m256i h0v = _mm256_loadu_si256((const __m256i *)d->h0);
    __m256i h1v = _mm256_loadu_si256((const __m256i *)d->h1);
    __m256i h2Av = _mm256_loadu_si256((const __m256i *)d->h2[tA]);
    __m256i h2Bv = _mm256_loadu_si256((const __m256i *)d->h2[tB]);
    __m256i w0Av = _mm256_loadu_si256((const __m256i *)d->w0[b0]);
    __m256i w0Bv = _mm256_loadu_si256((const __m256i *)d->w0[b0 ^ 1]);
    __m256i w1Av = _mm256_loadu_si256((const __m256i *)d->w1[b1]);
    __m256i w1Bv = _mm256_loadu_si256((const __m256i *)d->w1[b1 ^ 1]);
    __m256i w2Av = _mm256_loadu_si256((const __m256i *)d->w2[tA]);
    __m256i w2Bv = _mm256_loadu_si256((const __m256i *)d->w2[tB]);
    int mstA = d->mstate[tA], mstB = d->mstate[tB];
    uint32_t maccA = d->macc[tA], maccB = d->macc[tB];
    uint32_t r34v = d->r34, r38v = d->r38;
    RSlow rsl;
    rs_init_slow(&rsl, d);
    for (int n = 0; n < 16; n += 2) {
        int delta = avx_lms_val(&r34v, &r38v, &rsl, m, 0x14480, tA, &mstA, &maccA);
        int pred = (avx_dot16(h2Av, w2Av) + 0x200) >> 10;
        int mid = s16((uint32_t)(delta + pred));
        w2Av = avx_adapt16(h2Av, w2Av, delta);
        h2Av = avx_shift14(h2Av, mid);
        pred = (avx_dot16(h1v, w1Av) + 0x200) >> 10;
        int mid2 = s16((uint32_t)(mid + pred));
        w1Av = avx_adapt16_fit(h1v, w1Av, mid);
        h1v = avx_shift13(h1v, mid2);
        pred = (avx_dot16(h0v, w0Av) + 0x800) >> 12;
        int out = s16((uint32_t)(mid2 + pred));
        w0Av = avx_adapt16_fit(h0v, w0Av, mid2);
        h0v = avx_shift13(h0v, out);
        uint16_t ov = (uint16_t)out;
        memcpy(win + (size_t)n * 2, &ov, 2);

        delta = avx_lms_val(&r34v, &r38v, &rsl, m, 0x14480, tB, &mstB, &maccB);
        pred = (avx_dot16(h2Bv, w2Bv) + 0x200) >> 10;
        mid = s16((uint32_t)(delta + pred));
        w2Bv = avx_adapt16(h2Bv, w2Bv, delta);
        h2Bv = avx_shift14(h2Bv, mid);
        pred = (avx_dot16(h1v, w1Bv) + 0x200) >> 10;
        mid2 = s16((uint32_t)(mid + pred));
        w1Bv = avx_adapt16_fit(h1v, w1Bv, mid);
        h1v = avx_shift13(h1v, mid2);
        pred = (avx_dot16(h0v, w0Bv) + 0x800) >> 12;
        out = s16((uint32_t)(mid2 + pred));
        w0Bv = avx_adapt16_fit(h0v, w0Bv, mid2);
        h0v = avx_shift13(h0v, out);
        ov = (uint16_t)out;
        memcpy(win + (size_t)(n + 1) * 2, &ov, 2);
    }
    _mm256_storeu_si256((__m256i *)d->h0, h0v);
    _mm256_storeu_si256((__m256i *)d->h1, h1v);
    _mm256_storeu_si256((__m256i *)d->h2[tA], h2Av);
    _mm256_storeu_si256((__m256i *)d->h2[tB], h2Bv);
    _mm256_storeu_si256((__m256i *)d->w0[b0], w0Av);
    _mm256_storeu_si256((__m256i *)d->w0[b0 ^ 1], w0Bv);
    _mm256_storeu_si256((__m256i *)d->w1[b1], w1Av);
    _mm256_storeu_si256((__m256i *)d->w1[b1 ^ 1], w1Bv);
    _mm256_storeu_si256((__m256i *)d->w2[tA], w2Av);
    _mm256_storeu_si256((__m256i *)d->w2[tB], w2Bv);
    d->mstate[tA] = mstA; d->macc[tA] = maccA;
    d->mstate[tB] = mstB; d->macc[tB] = maccB;
    rs_save(r34v, r38v, &rsl, d);
    d->marker = d->pos;
}
#endif
