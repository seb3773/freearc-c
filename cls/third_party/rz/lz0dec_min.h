/*
 * lz0dec_min.h - Single-header minimal LZ0 (bitstream v0.1) decompressor.
 *
 * Usage:
 *   In ONE translation unit, before #include "lz0dec_min.h":
 *     #define LZ0DEC_IMPLEMENTATION
 *     #include "lz0dec_min.h"
 *
 *   In any other translation unit:
 *     #include "lz0dec_min.h"
 *
 * Optional:
 *   #define LZ0DEC_STATIC     - mark definitions static (e.g. header-only local use)
 *   #define LZ0DEC_NO_INT64   - omit <stdint.h> / int64_t / lz0dec_min_ex (pure 32-bit C89)
 */
#ifndef LZ0DEC_MIN_H
#define LZ0DEC_MIN_H

#include <stddef.h>
#ifndef LZ0DEC_NO_INT64
#include <stdint.h>
#endif

#ifdef LZ0DEC_STATIC
#define LZ0DEC_API static
#else
#define LZ0DEC_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

LZ0DEC_API int lz0dec_min(const unsigned char *in, int in_size,
                          unsigned char *out, int out_max);

#ifndef LZ0DEC_NO_INT64
LZ0DEC_API int64_t lz0dec_min_ex(const unsigned char *in, size_t in_size,
                                 unsigned char *out, size_t out_max);
#endif

#ifdef __cplusplus
}
#endif

#endif /* LZ0DEC_MIN_H */

#ifdef LZ0DEC_IMPLEMENTATION
#ifndef LZ0DEC_MIN_IMPLEMENTED
#define LZ0DEC_MIN_IMPLEMENTED

#include <limits.h>

#ifdef LZ0DEC_NO_INT64
typedef unsigned long lz0dec_uval_t;
#define LZ0DEC_ELIAS_STOP (1UL << 29)
LZ0DEC_API int lz0dec_min(const unsigned char *in, int in_size,
                          unsigned char *out, int out_max) {
#else
typedef uint64_t lz0dec_uval_t;
#define LZ0DEC_ELIAS_STOP ((uint64_t)1 << 29)
LZ0DEC_API int64_t lz0dec_min_ex(const unsigned char *in, size_t in_size,
                                 unsigned char *out, size_t out_max) {
#endif
    const unsigned char *src;
    const unsigned char *end;
    int mask;
    int val;
    size_t last;
    size_t pos;
    size_t u_in_size;
    size_t u_out_max;

#ifdef LZ0DEC_NO_INT64
    if (!in || in_size <= 0 || !out || out_max <= 0)
        return -1;
    u_in_size = (size_t)in_size;
    u_out_max = (size_t)out_max;
#else
    if (!in || in_size == 0 || !out || out_max == 0 || out_max > (size_t)INT64_MAX)
        return -1;
    u_in_size = in_size;
    u_out_max = out_max;
#endif
    src = in;
    end = in + u_in_size;
    mask = 0;
    val = 0;
    last = 1;
    pos = 0;

    /* bit: refill when mask is 0; MSB-first */
    #define LZ0DEC_FAIL return -1
    for (;;) {
        lz0dec_uval_t L, v, msb, e, off_m1;
        int b, p, x, t;
        size_t i;
        L = 1;
        /* read_elias not inverted: literal length */
        for (;;) {
            mask >>= 1;
            if (!mask) {
                if (src >= end)
                    LZ0DEC_FAIL;
                val = *src++;
                mask = 128;
            }
            b = (val & mask) != 0;
            if (b)
                break;
            mask >>= 1;
            if (!mask) {
                if (src >= end)
                    LZ0DEC_FAIL;
                val = *src++;
                mask = 128;
            }
            p = (val & mask) != 0;
            if (L >= LZ0DEC_ELIAS_STOP)
                LZ0DEC_FAIL;
            L = (L << 1) | (lz0dec_uval_t)p;
        }
        /* one input bounds check per literal run, not one per byte */
        if (L < 1u || L > (lz0dec_uval_t)(u_out_max - pos) ||
            (lz0dec_uval_t)(end - src) < L)
            LZ0DEC_FAIL;
        out[pos++] = *src++;
        for (i = 1; i < (size_t)L; i++)
            out[pos++] = *src++;
        /* decision bit */
        mask >>= 1;
        if (!mask) {
            if (src >= end)
                LZ0DEC_FAIL;
            val = *src++;
            mask = 128;
        }
        b = (val & mask) != 0;
        if (!b)
            goto lastm;
    newm:
        /* EOF (0) or new offset (1) */
        mask >>= 1;
        if (!mask) {
            if (src >= end)
                LZ0DEC_FAIL;
            val = *src++;
            mask = 128;
        }
        b = (val & mask) != 0;
#ifdef LZ0DEC_NO_INT64
        if (!b)
            return (int)pos;
#else
        if (!b)
            return (int64_t)pos;
#endif
        /* inverted elias msb */
        msb = 1;
        for (;;) {
            mask >>= 1;
            if (!mask) {
                if (src >= end)
                    LZ0DEC_FAIL;
                val = *src++;
                mask = 128;
            }
            b = (val & mask) != 0;
            if (b)
                break;
            mask >>= 1;
            if (!mask) {
                if (src >= end)
                    LZ0DEC_FAIL;
                val = *src++;
                mask = 128;
            }
            p = (val & mask) != 0;
            if (msb >= LZ0DEC_ELIAS_STOP)
                LZ0DEC_FAIL;
            msb = (msb << 1) | (lz0dec_uval_t)(p ^ 1);
        }
        if (src >= end)
            LZ0DEC_FAIL;
        t = *src++;
        if (pos == 0 || (msb - 1u) > (lz0dec_uval_t)((pos - 1u) >> 8))
            LZ0DEC_FAIL;
        off_m1 = ((msb - 1u) << 8) | (lz0dec_uval_t)(255u - (unsigned)t);
        if (off_m1 >= (lz0dec_uval_t)pos)
            LZ0DEC_FAIL;
        last = (size_t)off_m1 + 1u;
        /* len_new: 3-bit code */
        x = 0;
        for (i = 0; i < 3; i++) {
            mask >>= 1;
            if (!mask) {
                if (src >= end)
                    LZ0DEC_FAIL;
                val = *src++;
                mask = 128;
            }
            x = (x << 1) | ((val & mask) != 0);
        }
        if (x < 7)
            v = (lz0dec_uval_t)(x + 1);
        else {
            e = 1;
            for (;;) {
                mask >>= 1;
                if (!mask) {
                    if (src >= end)
                        LZ0DEC_FAIL;
                    val = *src++;
                    mask = 128;
                }
                b = (val & mask) != 0;
                if (b)
                    break;
                mask >>= 1;
                if (!mask) {
                    if (src >= end)
                        LZ0DEC_FAIL;
                    val = *src++;
                    mask = 128;
                }
                p = (val & mask) != 0;
                if (e >= LZ0DEC_ELIAS_STOP)
                    LZ0DEC_FAIL;
                e = (e << 1) | (lz0dec_uval_t)p;
            }
            v = 7u + e;
        }
        L = v + 1u;
        if (L < 2u || last < 1u || last > pos || L > (lz0dec_uval_t)(u_out_max - pos))
            LZ0DEC_FAIL;
        for (i = 0; i < (size_t)L; i++)
            out[pos + i] = out[pos - last + i];
        pos += (size_t)L;
        mask >>= 1;
        if (!mask) {
            if (src >= end)
                LZ0DEC_FAIL;
            val = *src++;
            mask = 128;
        }
        b = (val & mask) != 0;
        if (b)
            goto newm;
        continue;
    lastm:
        L = 1;
        for (;;) {
            mask >>= 1;
            if (!mask) {
                if (src >= end)
                    LZ0DEC_FAIL;
                val = *src++;
                mask = 128;
            }
            b = (val & mask) != 0;
            if (b)
                break;
            mask >>= 1;
            if (!mask) {
                if (src >= end)
                    LZ0DEC_FAIL;
                val = *src++;
                mask = 128;
            }
            p = (val & mask) != 0;
            if (L >= LZ0DEC_ELIAS_STOP)
                LZ0DEC_FAIL;
            L = (L << 1) | (lz0dec_uval_t)p;
        }
        if (L < 1u || last < 1u || last > pos || L > (lz0dec_uval_t)(u_out_max - pos))
            LZ0DEC_FAIL;
        for (i = 0; i < (size_t)L; i++)
            out[pos + i] = out[pos - last + i];
        pos += (size_t)L;
        mask >>= 1;
        if (!mask) {
            if (src >= end)
                LZ0DEC_FAIL;
            val = *src++;
            mask = 128;
        }
        b = (val & mask) != 0;
        if (b)
            goto newm;
    }
#undef LZ0DEC_FAIL
}

#ifndef LZ0DEC_NO_INT64
LZ0DEC_API int lz0dec_min(const unsigned char *in, int in_size,
                          unsigned char *out, int out_max) {
    int64_t r;
    if (in_size <= 0 || out_max <= 0)
        return -1;
    r = lz0dec_min_ex(in, (size_t)in_size, out, (size_t)out_max);
    return (r < 0 || r > INT_MAX) ? -1 : (int)r;
}
#endif

#endif /* LZ0DEC_MIN_IMPLEMENTED */
#endif /* LZ0DEC_IMPLEMENTATION */

