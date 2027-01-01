#include "rz_enc_priv.h"

/* Jump-handler model emitters 0-9, 14 and 15:
 * byte, stride, word, word-predicted, dword, RGB, pair, RGB2D, nibble32, raw32. */

static void h14_adapt(Enc *e) {
    uint32_t marker;
    memcpy(&marker, e->m + 0x14F00, 4);
    if ((size_t)marker == e->pos)
        return;
    size_t count = e->pos - (size_t)marker;
    if (count > 256)
        count = 256;
    size_t start = e->bias + e->pos - count;
    for (size_t i = 0; i < count; i++) {
        int b = e->win[start + i];
        int hi = b >> 4, lo = b & 0xF;
        h14_update_model(e->m, 0x14AC0, hi);
        h14_update_model(e->m, 0x14AE0 + hi * 32, lo);
    }
}

int encode_nibble32(Enc *e) {
    h14_adapt(e);
    for (int i = 0; i < 32; i++) {
        int b = e->pending[e->pos];
        int hi = b >> 4, lo = b & 0xF;
        enc_symbol(e, 0x14AC0, hi, 16, 0x406F);
        enc_symbol(e, 0x14AC0 + (hi + 1) * 32, lo, 16, 0x406F);
        putb(e, (uint8_t)b);
    }
    uint32_t nm = (uint32_t)e->pos;
    memcpy(e->m + 0x14F00, &nm, 4);
    return 0;
}

int encode_raw32(Enc *e) {
    for (int i = 0; i < 16; i++) {
        uint16_t w;
        memcpy(&w, e->pending + e->pos, 2);
        enc_raw(e, 16, w);
        memcpy(e->win + e->bias + e->pos, &w, 2);
        e->pos += 2;
    }
    return 0;
}

int encode_wordpred_handler(Enc *e) {
    for (int i = 0; i < 4; i++) {
        size_t wi = e->bias + e->pos;
        uint16_t w4, w8, w12, want;
        memcpy(&w4, e->win + wi - 4, 2);
        memcpy(&w8, e->win + wi - 8, 2);
        memcpy(&w12, e->win + wi - 12, 2);
        memcpy(&want, e->pending + e->pos, 2);
        int pred = (w4 + w4 - w8) & 0xFFFF;
        int delta = (w4 - (w8 + w8 - w12)) & 0xFFFF;
        int sign = (delta & 0x8000) ? 1 : 0;
        int model = 0xF930 + ((sign + e->m[0xFA33 - i] * 2) << 6);
        int extra;
        int sym = split_word_fast((want - pred) & 0xFFFF, &extra);
        enc_symbol(e, model, sym, 32, 0x405F);
        if (TAB_WORD[sym])
            enc_raw(e, TAB_WORD[sym], (uint32_t)extra);
        memcpy(e->win + wi, &want, 2);
        e->pos += 2;
    }
    return 0;
}

int encode_byte_handler(Enc *e, int kind) {
    int ctx_base = kind == 0 ? 0xF617 : 0xF6A7;
    int model_base = kind == 0 ? 0xF5D0 : 0xF620;
    for (int i = 0; i < 8; i++) {
        size_t wi = e->bias + e->pos;
        int base, delta;
        if (kind == 0) {
            int prev = e->win[wi - 1];
            int prev2 = e->win[wi - 2];
            delta = (prev - prev2) & 0xFF;
            base = prev;
        } else {
            int prev2 = e->win[wi - 2];
            int prev4 = e->win[wi - 4];
            delta = (prev2 - prev4) & 0xFF;
            base = prev2;
        }
        int sign = (delta & 0x80) ? 1 : 0;
        int model = model_base + ((sign + e->m[ctx_base - i] * 2) << 5);
        int want = e->pending[e->pos];
        int extra;
        int sym = split_byte_fast(want - base, &extra);
        enc_symbol(e, model, sym, 16, 0x406F);
        if (TAB_BYTE[sym])
            enc_raw(e, TAB_BYTE[sym], (uint32_t)extra);
        putb(e, (uint8_t)want);
    }
    return 0;
}

int encode_stride_handler(Enc *e, int kind) {
    int count = kind == 2 ? 9 : 8;
    size_t back_a = kind == 2 ? 3 : 4;
    size_t back_b = kind == 2 ? 6 : 8;
    int ctx_base = kind == 2 ? 0xF778 : 0xF897;
    int model_base = kind == 2 ? 0xF6B0 : 0xF790;
    for (int i = 0; i < count; i++) {
        size_t wi = e->bias + e->pos;
        int prev_a = e->win[wi - back_a];
        int prev_b = e->win[wi - back_b];
        int delta = (prev_a - prev_b) & 0xFF;
        int sign = (delta & 0x80) ? 1 : 0;
        int model = model_base + ((sign + e->m[ctx_base - i] * 2) << 5);
        int want = e->pending[e->pos];
        int extra;
        int sym = split_byte_fast(want - prev_a, &extra);
        enc_symbol(e, model, sym, 16, 0x406F);
        if (TAB_BYTE[sym])
            enc_raw(e, TAB_BYTE[sym], (uint32_t)extra);
        putb(e, (uint8_t)want);
    }
    return 0;
}

int encode_pair_handler(Enc *e) {
    static const int models[3] = {0xFB90, 0xFBC0, 0xFBF0};
    for (int it = 0; it < 2; it++) {
        size_t wi = e->bias + e->pos;
        int b = (int)e->pending[e->pos] - (int)e->win[wi - 4];
        int a = (int)e->pending[e->pos + 1] - (int)e->win[wi - 3];
        int c = (int)e->pending[e->pos + 2] - (int)e->win[wi - 2];
        int v4 = ((int)e->pending[e->pos + 3] - (int)e->win[wi - 1]) & 0xFF;
        int v2 = b - c;
        int s = c + (v2 >> 1);
        int v3 = a - s;
        int v1 = s + (v3 >> 1);
        int sym, extra;
        if ((sym = split_range_a(v1 + 255, &extra)) < 0) return -1;
        enc_symbol24(e, models[0], sym, 0x406E);
        if (RGB_COUNTS_A[sym]) enc_raw(e, RGB_COUNTS_A[sym], (uint32_t)extra);
        if ((sym = split_range_b(v2 + 510, &extra)) < 0) return -1;
        enc_symbol24(e, models[1], sym, 0x406E);
        if (RGB_COUNTS_B[sym]) enc_raw(e, RGB_COUNTS_B[sym], (uint32_t)extra);
        if ((sym = split_range_b(v3 + 510, &extra)) < 0) return -1;
        enc_symbol24(e, models[2], sym, 0x406E);
        if (RGB_COUNTS_B[sym]) enc_raw(e, RGB_COUNTS_B[sym], (uint32_t)extra);
        if ((sym = split_range_c(v4, &extra)) < 0) return -1;
        enc_symbol(e, 0xFC20, sym, 16, 0x406F);
        if (PAIR_COUNTS_C[sym]) enc_raw(e, PAIR_COUNTS_C[sym], (uint32_t)extra);
        memcpy(e->win + wi, e->pending + e->pos, 4);
        e->pos += 4;
    }
    return 0;
}

int encode_word_handler(Enc *e) {
    for (int i = 0; i < 4; i++) {
        size_t wi = e->bias + e->pos;
        uint16_t prev = 0, prev2 = 0, want;
        if (e->pos) memcpy(&prev, e->win + wi - 2, 2);
        if (e->pos > 1) memcpy(&prev2, e->win + wi - 4, 2);
        memcpy(&want, e->pending + e->pos, 2);
        int delta = (prev - prev2) & 0xFFFF;
        int sign = (delta & 0x8000) ? 1 : 0;
        int model = 0xF8A0 + ((sign + e->m[0xF923 - i] * 2) << 6);
        int extra;
        int sym = split_word_fast((want - prev) & 0xFFFF, &extra);
        enc_symbol(e, model, sym, 32, 0x405F);
        if (TAB_WORD[sym])
            enc_raw(e, TAB_WORD[sym], (uint32_t)extra);
        memcpy(e->win + wi, &want, 2);
        e->pos += 2;
    }
    return 0;
}

int encode_dword_handler(Enc *e) {
    static const int ctxs[2] = {0xFAC1, 0xFAC0};
    for (int k = 0; k < 2; k++) {
        size_t wi = e->bias + e->pos;
        uint32_t prev, prev2, want;
        memcpy(&prev, e->win + wi - 4, 4);
        memcpy(&prev2, e->win + wi - 8, 4);
        memcpy(&want, e->pending + e->pos, 4);
        uint32_t delta = prev - prev2;
        int sign = (delta & 0x80000000u) ? 1 : 0;
        int model = 0xFA40 + ((sign + e->m[ctxs[k]] * 2) << 6);
        uint32_t extra;
        int sym = split_dword_fast(want - prev, &extra);
        enc_symbol(e, model, sym, 32, 0x4060);
        if (EXTRA_DWORD[sym])
            enc_raw(e, EXTRA_DWORD[sym], extra);
        memcpy(e->win + wi, &want, 4);
        e->pos += 4;
    }
    return 0;
}

int encode_rgb_handler(Enc *e) {
    static const int models[3] = {0xFAE0, 0xFB10, 0xFB40};
    for (int it = 0; it < 3; it++) {
        size_t wi = e->bias + e->pos;
        int b = (int)e->pending[e->pos] - (int)e->win[wi - 3];
        int a = (int)e->pending[e->pos + 1] - (int)e->win[wi - 2];
        int c = (int)e->pending[e->pos + 2] - (int)e->win[wi - 1];
        int vb = b - c;
        int s = c + (vb >> 1);
        int va = a - s;
        int vs = s + (va >> 1);
        int sym, extra;
        if ((sym = split_range_a(vs + 255, &extra)) < 0) return -1;
        enc_symbol24(e, models[0], sym, 0x406E);
        if (RGB_COUNTS_A[sym]) enc_raw(e, RGB_COUNTS_A[sym], (uint32_t)extra);
        if ((sym = split_range_b(vb + 510, &extra)) < 0) return -1;
        enc_symbol24(e, models[1], sym, 0x406E);
        if (RGB_COUNTS_B[sym]) enc_raw(e, RGB_COUNTS_B[sym], (uint32_t)extra);
        if ((sym = split_range_b(va + 510, &extra)) < 0) return -1;
        enc_symbol24(e, models[2], sym, 0x406E);
        if (RGB_COUNTS_B[sym]) enc_raw(e, RGB_COUNTS_B[sym], (uint32_t)extra);
        memcpy(e->win + wi, e->pending + e->pos, 3);
        e->pos += 3;
    }
    return 0;
}

static void enc_bit12(Enc *e, int off, int value) {
    uint16_t p = u16(e, off);
    uint16_t thresh = (uint16_t)(p >> 4);
    if (value) {
        add_rec(e, (uint16_t)(thresh | 0x1000u), 0);
        set16(e, off, (uint16_t)(p + (((uint16_t)-p) >> 5)));
    } else {
        add_rec(e, (uint16_t)(0x2000u - thresh), thresh);
        set16(e, off, (uint16_t)(p - (p >> 5)));
    }
}

static void h9_emit_bit12(void *ctx, int off, int value) {
    enc_bit12((Enc *)ctx, off, value);
}

static void h9_emit_raw(void *ctx, int bits, uint32_t value) {
    enc_raw((Enc *)ctx, bits, value);
}

static void h9_emit_symbol(void *ctx, int model, int sym, int width, uint32_t base) {
    enc_symbol((Enc *)ctx, model, sym, width, base);
}

int encode_rgb2d_handler(Enc *e, uint32_t stride) {
    if (!stride)
        stride = e->h9_stride;
    H9Sink sink = {e, h9_emit_bit12, h9_emit_raw, h9_emit_symbol};
    if (h9_block(e->m, e->pending, e->pos + 12, e->pos, stride, &sink, e->h9->signed_err, NULL))
        return -1;
    e->h9_stride = stride;
    memcpy(e->win + e->bias + e->pos, e->pending + e->pos, 12);
    e->pos += 12;
    return 0;
}
