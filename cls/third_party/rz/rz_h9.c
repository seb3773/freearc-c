#include "rz_h9.h"
#include "rz_model.h"

#include <string.h>

/* Handler 9 (BMP24) 2D predictor: header validation, context rules, model
 * pricing and block coding. */

static inline uint8_t h9_byte(const uint8_t *data, ptrdiff_t i) {
    return i < 0 ? 0 : data[i];
}

static void h9_hist_enc(int16_t *t, const uint8_t *data, size_t cur, uint32_t stride) {
    ptrdiff_t rsi = (ptrdiff_t)cur - (ptrdiff_t)stride;
    ptrdiff_t rbx = (ptrdiff_t)cur - 2 * (ptrdiff_t)stride;
    ptrdiff_t rdi = (ptrdiff_t)cur;
    t[0] = (int16_t)(h9_byte(data, rsi) - h9_byte(data, rbx));
    t[1] = (int16_t)(h9_byte(data, rsi + 1) - h9_byte(data, rbx + 1));
    t[2] = (int16_t)(h9_byte(data, rsi + 2) - h9_byte(data, rbx + 2));
    t[3] = (int16_t)(h9_byte(data, rsi) - h9_byte(data, rsi - 3));
    t[4] = (int16_t)(h9_byte(data, rsi + 1) - h9_byte(data, rsi - 2));
    t[5] = (int16_t)(h9_byte(data, rsi + 2) - h9_byte(data, rsi - 1));
    t[6] = (int16_t)(h9_byte(data, rsi) - h9_byte(data, rsi + 3));
    t[7] = (int16_t)(h9_byte(data, rsi + 1) - h9_byte(data, rsi + 4));
    t[8] = (int16_t)(h9_byte(data, rsi + 2) - h9_byte(data, rsi + 5));
    t[9] = (int16_t)(h9_byte(data, rsi - 3) - h9_byte(data, rdi - 3));
    t[10] = (int16_t)(h9_byte(data, rsi - 2) - h9_byte(data, rdi - 2));
    t[11] = (int16_t)(h9_byte(data, rsi - 1) - h9_byte(data, rdi - 1));
    t[12] = (int16_t)(h9_byte(data, rdi - 6) - h9_byte(data, rdi - 3));
    t[13] = (int16_t)(h9_byte(data, rdi - 5) - h9_byte(data, rdi - 2));
    t[14] = (int16_t)(h9_byte(data, rdi - 4) - h9_byte(data, rdi - 1));
    t[15] = 0;
}

static int h9_bmp24_info(const uint8_t *data, size_t n, uint32_t *stride_out, uint32_t *off_out, uint32_t *image_out) {
    uint32_t dib, offbits, compression, colors;
    int32_t width, height;
    uint16_t planes, bpp;
    if (n < 54 || data[0] != 'B' || data[1] != 'M')
        return 0;
    memcpy(&offbits, data + 10, 4);
    memcpy(&dib, data + 14, 4);
    memcpy(&width, data + 18, 4);
    memcpy(&height, data + 22, 4);
    memcpy(&planes, data + 26, 2);
    memcpy(&bpp, data + 28, 2);
    memcpy(&compression, data + 30, 4);
    memcpy(&colors, data + 46, 4);
    if (dib != 0x28 || planes != 1 || bpp != 24 || compression != 0 || colors != 0)
        return 0;
    if (height < width) {
        if (height <= 7 || width > 0x4000)
            return 0;
    } else if (width <= 7 || height > 0x4000) {
        return 0;
    }
    if (width <= 0 || height == 0 || offbits > n)
        return 0;
    uint32_t stride = ((uint32_t)width * 3u + 3u) & ~3u;
    int32_t rows = height < 0 ? -height : height;
    uint32_t image = stride * (uint32_t)rows;
    if (stride < 12)
        return 0;
    *stride_out = stride;
    *off_out = offbits;
    *image_out = image;
    return 1;
}

void h9_ctx_init(H9Ctx *c, const uint8_t *m) {
    memset(c, 0, sizeof *c);
    memcpy(c->price_m, m, sizeof c->price_m);
}

static int h9_bmp_try(H9Ctx *c, const uint8_t *data, size_t n, size_t i) {
    uint32_t st = 0, off = 0, img = 0;
    if (!h9_bmp24_info(data + i, n - i, &st, &off, &img))
        return 0;
    c->active = 1;
    c->start = i;
    c->stride = st;
    c->off = off;
    c->image = img;
    c->end = i + (size_t)off + (size_t)img;
    return 1;
}

int h9_find_bmp(H9Ctx *c, const uint8_t *data, size_t n) {
    if (n < 54)
        return 0;
    for (size_t i = 0; i + 54 <= n; i++) {
        if (data[i] == 'B' && data[i + 1] == 'M' && h9_bmp_try(c, data, n, i))
            return 1;
    }
    return 0;
}

void h9_bmp_step(H9Ctx *c, const uint8_t *data, size_t n, size_t i) {
    if (!c->active)
        return;
    if (i >= c->end) {
        c->active = 0;
        return;
    }
    if (i + 1 < n && data[i] == 'B' && data[i + 1] == 'M')
        h9_bmp_try(c, data, n, i);
}

uint32_t h9_bmp24_stride(const H9Ctx *c, size_t pos) {
    if (!c->active || pos >= c->end)
        return 0;
    uint32_t stride = c->stride;
    size_t pixel0 = c->start + c->off;
    if (pos < pixel0)
        return 0;
    size_t counter = pos - pixel0;
    if (counter < (size_t)stride * 2u || counter >= c->image)
        return 0;
    uint32_t phase = (uint32_t)(counter % stride);
    if ((counter & 3u) != 0 || (phase % 3u) != 0 || phase > stride - 12u)
        return 0;
    return stride;
}

static uint16_t bit12_price(const uint8_t *m, int off, int bit) {
    uint16_t p;
    memcpy(&p, m + off, 2);
    uint32_t idx = (p >> 6) & 1023u;
    return bit ? RZ_PRICE_B[idx] : RZ_PRICE_A[idx];
}

/* Simulate or emit one h9 block. data is the solid input; models live in m.
 * sink == NULL only prices the block and updates the model copy in m;
 * otherwise every coded field also goes to sink. */
int h9_block(uint8_t *m, const uint8_t *data, size_t n, size_t pos, uint32_t stride,
             const H9Sink *sink, int signed_err, uint32_t *cost) {
    static const int model_bases[3] = {0xFCD0, 0xFFE0, 0x102F0};
    static const int byte_offs[3] = {1, 0, 2};
    static const int w_off[3] = {0xfc70, 0xfc90, 0xfcb0};
    static const int st_off[3] = {0xffd0, 0x102e0, 0x105f0};
    if (!stride || pos + 12 > n || pos < 2u * stride)
        return -1;
    uint32_t prev = 0;
    memcpy(&prev, m + 0x10fb4, sizeof prev);
    int change = prev != stride;
    if (cost && !signed_err)
        *cost += bit12_price(m, 0x10FB0, change) + (change ? 16u * 512u : 0u);
    if (sink) {
        sink->bit12(sink->ctx, 0x10FB0, change);
        if (change)
            sink->raw(sink->ctx, 16, stride);
    }
    memcpy(m + 0x10fb4, &stride, sizeof stride);
    uint16_t p12;
    memcpy(&p12, m + 0x10FB0, 2);
    if (change)
        p12 = (uint16_t)(p12 + (((uint16_t)-p12) >> 5));
    else
        p12 = (uint16_t)(p12 - (p12 >> 5));
    if (!sink)
        memcpy(m + 0x10FB0, &p12, 2);

    for (int px = 0; px < 4; px++) {
        size_t cur = pos + (size_t)px * 3;
        int16_t hist[16];
        h9_hist_enc(hist, data, cur, stride);
        for (int ci = 0; ci < 3; ci++) {
            int16_t *w = (int16_t *)(m + w_off[ci]);
            int bo = byte_offs[ci];
            int pred = (gz_dot(hist, w) + 0x200) >> 10;
            int subctx = ((uint32_t)(pred + 4) > 8u) ? 1 : 0;
            int st;
            memcpy(&st, m + st_off[ci], sizeof st);
            if (st < 0 || st > 24)
                return -1;
            int model = model_bases[ci] + (st * 6 + subctx * 3) * 16;
            int lft = (cur >= (size_t)(3 - bo)) ? data[cur - 3 + (size_t)bo] : 0;
            int err = (int)data[cur + (size_t)bo] - pred - lft;
            if (signed_err)
                err = (int)(int8_t)err;
            uint32_t val = err >= 0 ? (uint32_t)err * 2u : (uint32_t)(-err) * 2u - 1u;
            uint32_t high = st > 0 ? val >> st : val;
            uint32_t low = st > 0 ? val & ((1u << st) - 1u) : 0;
            int extra;
            int sym = gz_split_fast(high, &extra);
            if (sym < 0)
                return -1;
            if (cost)
                *cost += sym_price(m, model, sym, 24) + ((uint32_t)GZ_EXTRA_N[sym] << 9) + ((uint32_t)st << 9);
            if (sink) {
                sink->symbol(sink->ctx, model, sym, 24, 0x406B);
                if (GZ_EXTRA_N[sym])
                    sink->raw(sink->ctx, GZ_EXTRA_N[sym], (uint32_t)extra);
                if (st)
                    sink->raw(sink->ctx, st, low);
            } else {
                adapt_model_buf(m, model, sym, 24, 0x406B);
            }
            if ((2u << st) < val)
                st = st + 1;
            else if (val < (1u << st))
                st = st - ((st + 31) >> 5);
            memcpy(m + st_off[ci], &st, sizeof st);
            gz_adapt(hist, w, err);
            if (ci == 0)
                hist[15] = (int16_t)((int)data[cur + (size_t)bo] - lft);
            else
                hist[0] = (int16_t)((int)data[cur + (size_t)bo] - lft);
        }
    }
    return 0;
}

