#ifndef RZ_MODEL_H
#define RZ_MODEL_H

#include <stdint.h>
#include <string.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

#include "rz_price.h"

/* Model primitives shared by the main encoder (rz_encode.c) and handler 9
 * (rz_h9.c): price tables, frequency lookup and model adaptation. */

static const int GZ_EXTRA_N[24] = {0, 0, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 0, 0, 0};
static const int GZ_BASES[24] = {0, 1, 2, 3, 4, 5, 7, 11, 19, 35, 67, 131, 259, 515, 1027, 2051, 4099, 8195, 16387, 32771, 0, 0, 0, 0};

static inline uint16_t u16_p(const uint8_t *m, int off) {
    uint16_t v;
    memcpy(&v, m + off, 2);
    return v;
}

static inline uint16_t sym_price(const uint8_t *m, int model, int sym, int width) {
    uint16_t lo = u16_p(m, model + sym * 2);
    uint16_t hi = (sym == width - 1) ? 0x4000 : u16_p(m, model + (sym + 1) * 2);
    uint32_t freq = (uint32_t)((hi - lo) & 0x3FFFu);
    return RZ_PRICE_B[(freq >> 4) & 1023u];
}

static inline int gz_split_fast(uint32_t high, int *extra) {
    if (high < 5u) {
        *extra = 0;
        return (int)high;
    }
    if (high >= 65539u)
        return -1;
    int s = 5 + (31 - __builtin_clz(high - 3u)) - 1;
    *extra = (int)(high - (uint32_t)GZ_BASES[s]);
    return s;
}

/* 16-tap LMS predictor primitives shared by the encoder and handler 9. */
static inline int gz_s16(uint32_t v) {
    return (int)(int16_t)(uint16_t)v;
}

static inline int gz_dot(const int16_t *h, const int16_t *w) {
#if defined(__SSE2__)
    __m128i p0 = _mm_madd_epi16(_mm_loadu_si128((const __m128i *)h),
                                _mm_loadu_si128((const __m128i *)w));
    __m128i p1 = _mm_madd_epi16(_mm_loadu_si128((const __m128i *)(h + 8)),
                                _mm_loadu_si128((const __m128i *)(w + 8)));
    __m128i s = _mm_add_epi32(p0, p1);
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(2, 3, 0, 1)));
    s = _mm_add_epi32(s, _mm_shuffle_epi32(s, _MM_SHUFFLE(1, 0, 3, 2)));
    return _mm_cvtsi128_si32(s);
#else
    int total = 0;
    for (int i = 0; i < 16; i++)
        total += (int)h[i] * (int)w[i];
    return total;
#endif
}

static inline void gz_adapt(const int16_t *h, int16_t *w, int err) {
    if (!err)
        return;
#if defined(__SSE2__)
    __m128i zero = _mm_setzero_si128();
    __m128i vpos = _mm_set1_epi16(err < 0 ? -1 : 1);
    __m128i vneg = _mm_set1_epi16(err < 0 ? 1 : -1);
    for (int i = 0; i < 16; i += 8) {
        __m128i vh = _mm_loadu_si128((const __m128i *)(h + i));
        __m128i vw = _mm_loadu_si128((const __m128i *)(w + i));
        __m128i gt = _mm_cmpgt_epi16(vh, zero);
        __m128i lt = _mm_cmplt_epi16(vh, zero);
        __m128i delta = _mm_or_si128(_mm_and_si128(gt, vpos), _mm_and_si128(lt, vneg));
        _mm_storeu_si128((__m128i *)(w + i), _mm_add_epi16(vw, delta));
    }
#else
    for (int i = 0; i < 16; i++) {
        if (!h[i])
            continue;
        w[i] = (int16_t)(w[i] + (((h[i] < 0) == (err < 0)) ? 1 : -1));
    }
#endif
}

static inline void gz_shift(int16_t *h, int sample, int adj) {
    int16_t sv = (int16_t)gz_s16((uint32_t)sample);
#if defined(__SSE2__)
    __m128i lo = _mm_loadu_si128((const __m128i *)h);
    __m128i hi = _mm_loadu_si128((const __m128i *)(h + 8));
    lo = _mm_or_si128(_mm_srli_si128(lo, 2), _mm_slli_si128(hi, 14));
    hi = _mm_srli_si128(hi, 2);
    _mm_storeu_si128((__m128i *)h, lo);
    _mm_storeu_si128((__m128i *)(h + 8), hi);
#else
    int16_t tmp[15];
    memcpy(tmp, h + 1, sizeof tmp);
    memcpy(h, tmp, sizeof tmp);
#endif
    h[adj] = (int16_t)(h[adj] - sv);
    h[15] = sv;
}


static inline void adapt_model_buf(uint8_t *m, int model, int sym, int width, int base) {
    int nsym = 0x407F - base;
#if defined(__SSE2__)
    if (width == 16 && nsym == 16) {
        __m128i vs = _mm_set1_epi16((short)sym);
        __m128i vb = _mm_set1_epi16((short)base);
        __m128i idx0 = _mm_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7);
        __m128i idx1 = _mm_setr_epi16(8, 9, 10, 11, 12, 13, 14, 15);
        __m128i r0 = _mm_add_epi16(idx0, _mm_and_si128(_mm_cmpgt_epi16(idx0, vs), vb));
        __m128i r1 = _mm_add_epi16(idx1, _mm_and_si128(_mm_cmpgt_epi16(idx1, vs), vb));
        __m128i c0 = _mm_loadu_si128((const __m128i *)(m + model));
        __m128i c1 = _mm_loadu_si128((const __m128i *)(m + model + 16));
        c0 = _mm_add_epi16(c0, _mm_srai_epi16(_mm_sub_epi16(r0, c0), 7));
        c1 = _mm_add_epi16(c1, _mm_srai_epi16(_mm_sub_epi16(r1, c1), 7));
        _mm_storeu_si128((__m128i *)(m + model), c0);
        _mm_storeu_si128((__m128i *)(m + model + 16), c1);
        return;
    }
    if (width == 32 && nsym == 32) {
        __m128i vs = _mm_set1_epi16((short)sym);
        __m128i vb = _mm_set1_epi16((short)base);
        for (int g = 0; g < 32; g += 8) {
            __m128i idx = _mm_setr_epi16((short)g, (short)(g + 1), (short)(g + 2), (short)(g + 3),
                                         (short)(g + 4), (short)(g + 5), (short)(g + 6), (short)(g + 7));
            __m128i r = _mm_add_epi16(idx, _mm_and_si128(_mm_cmpgt_epi16(idx, vs), vb));
            __m128i c = _mm_loadu_si128((const __m128i *)(m + model + g * 2));
            c = _mm_add_epi16(c, _mm_srai_epi16(_mm_sub_epi16(r, c), 7));
            _mm_storeu_si128((__m128i *)(m + model + g * 2), c);
        }
        return;
    }
    if (width == 24) {
        __m128i vs = _mm_set1_epi16((short)sym);
        __m128i vb = _mm_set1_epi16((short)base);
        __m128i vns = _mm_set1_epi16((short)nsym);
        __m128i v4k = _mm_set1_epi16(0x4000);
        __m128i idx0 = _mm_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7);
        __m128i idx1 = _mm_setr_epi16(8, 9, 10, 11, 12, 13, 14, 15);
        __m128i idx2 = _mm_setr_epi16(16, 17, 18, 19, 20, 21, 22, 23);
        __m128i gt0 = _mm_cmpgt_epi16(idx0, vs), lt0 = _mm_cmplt_epi16(idx0, vns);
        __m128i r0 = _mm_or_si128(_mm_and_si128(gt0, _mm_or_si128(_mm_and_si128(lt0, _mm_add_epi16(idx0, vb)), _mm_andnot_si128(lt0, v4k))), _mm_andnot_si128(gt0, idx0));
        __m128i gt1 = _mm_cmpgt_epi16(idx1, vs), lt1 = _mm_cmplt_epi16(idx1, vns);
        __m128i r1 = _mm_or_si128(_mm_and_si128(gt1, _mm_or_si128(_mm_and_si128(lt1, _mm_add_epi16(idx1, vb)), _mm_andnot_si128(lt1, v4k))), _mm_andnot_si128(gt1, idx1));
        __m128i gt2 = _mm_cmpgt_epi16(idx2, vs), lt2 = _mm_cmplt_epi16(idx2, vns);
        __m128i r2 = _mm_or_si128(_mm_and_si128(gt2, _mm_or_si128(_mm_and_si128(lt2, _mm_add_epi16(idx2, vb)), _mm_andnot_si128(lt2, v4k))), _mm_andnot_si128(gt2, idx2));
        __m128i c0 = _mm_loadu_si128((const __m128i *)(m + model));
        __m128i c1 = _mm_loadu_si128((const __m128i *)(m + model + 16));
        __m128i c2 = _mm_loadu_si128((const __m128i *)(m + model + 32));
        c0 = _mm_add_epi16(c0, _mm_srai_epi16(_mm_sub_epi16(r0, c0), 7));
        c1 = _mm_add_epi16(c1, _mm_srai_epi16(_mm_sub_epi16(r1, c1), 7));
        c2 = _mm_add_epi16(c2, _mm_srai_epi16(_mm_sub_epi16(r2, c2), 7));
        _mm_storeu_si128((__m128i *)(m + model), c0);
        _mm_storeu_si128((__m128i *)(m + model + 16), c1);
        _mm_storeu_si128((__m128i *)(m + model + 32), c2);
        return;
    }
#endif
    for (int i = 0; i < width; i++) {
        uint16_t cur = u16_p(m, model + i * 2);
        int row = i <= sym ? i : (i < nsym ? ((base + i) & 0xFFFF) : 0x4000);
        int diff = (int)(int16_t)(uint16_t)(row - cur);
        uint16_t nv = (uint16_t)(cur + (diff >> 7));
        memcpy(m + model + i * 2, &nv, 2);
    }
}

#endif
