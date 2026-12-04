/*
 * filters.c
 *
 * Description:  TTA filters.
 * Developed by: Alexander Djourik <sasha@iszf.irk.ru>
 *               Pavel Zhilin <pzh@iszf.irk.ru>
 *
 * Copyright (c) 1999-2003 Alexander Djourik. All rights reserved.
 *
 */

/*
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * aint with this program; if not, write to the Free Software
 * Foundation, Inc., 675 Mass Ave, Cambridge, MA 02139, USA.
 *
 * Please see the file COPYING in this directory for full copyright
 * information.
 */

#include <stdio.h>
#include <memory.h>
#include "../Compression.h"
#include "filters.h"
#include "entropy.h"

typedef struct {
    int32 order;
    int32 mode;
    int32 shift;
    int32 round;
    int32 qm[MAX_ORDER];
    int32 dx[BUF_SIZE];
    int32 dl[BUF_SIZE];
    int32 *px;
    int32 *pl;
    int32 *pl_end;      // last position before the history window wraps
} fltst;

///////// Filters Settings /////////
static int flt_set [3][3][4][3] = {
   {{{8,10,0},  {8,9,0},   {8,10,0},  {8,12,1}},
    {{8,10,0},  {8,11,0},  {8,10,0},  {16,12,1}},
    {{8,10,0},  {8,11,0},  {8,10,0},  {32,12,1}}},

   {{{0,0,0},   {0,0,0},   {0,0,0},   {0,0,0}},
    {{16,10,1}, {16,9,1},  {16,10,1}, {0,0,0}},
    {{32,11,1}, {32,11,1}, {32,11,1}, {0,0,0}}},

   {{{0,0,0},   {0,0,0},   {0,0,0},   {0,0,0}},
    {{0,0,0},   {0,0,0},   {0,0,0},   {0,0,0}},
    {{0,0,0},   {16,9,1},  {16,10,1}, {0,0,0}}}
};

__inline void
filter_compress (fltst *fs, int32 *in) {
    int32 *pA, *pB, *pE;
    int32 out, sum;

    pA = fs->pl;
    pB = fs->qm;
    pE = pA + fs->order;

    for (sum = fs->round; pA < pE;
        pA += 8, pB += 8) {
        sum = (int32)((uint32)sum + (uint32)pA[0] * (uint32)pB[0]);
        sum = (int32)((uint32)sum + (uint32)pA[1] * (uint32)pB[1]);
        sum = (int32)((uint32)sum + (uint32)pA[2] * (uint32)pB[2]);
        sum = (int32)((uint32)sum + (uint32)pA[3] * (uint32)pB[3]);
        sum = (int32)((uint32)sum + (uint32)pA[4] * (uint32)pB[4]);
        sum = (int32)((uint32)sum + (uint32)pA[5] * (uint32)pB[5]);
        sum = (int32)((uint32)sum + (uint32)pA[6] * (uint32)pB[6]);
        sum = (int32)((uint32)sum + (uint32)pA[7] * (uint32)pB[7]);
    }

    out = *in - (sum >> fs->shift);

    pA = fs->pl + fs->order;
    *pA = *in;

    if (!fs->mode) {
        pB = fs->pl + fs->order - 1;

        // adaptive polynomial predictors
        *(pB-0) = *(pA-0) - *(pB-0);
        *(pB-1) = *(pA-1) - *(pB-1);
        *(pB-2) = *(pA-2) - *(pB-2);
    }

    pA = fs->qm;
    pB = fs->px;
    pE = pA + fs->order;

    if (out < 0)
        for (; pA < pE;
        pA += 8, pB += 8) {
        *(pA+0) += *(pB+0);
        *(pA+1) += *(pB+1);
        *(pA+2) += *(pB+2);
        *(pA+3) += *(pB+3);
        *(pA+4) += *(pB+4);
        *(pA+5) += *(pB+5);
        *(pA+6) += *(pB+6);
        *(pA+7) += *(pB+7);
    } else if (out > 0)
        for (; pA < pE;
        pA += 8, pB += 8) {
        *(pA+0) -= *(pB+0);
        *(pA+1) -= *(pB+1);
        *(pA+2) -= *(pB+2);
        *(pA+3) -= *(pB+3);
        *(pA+4) -= *(pB+4);
        *(pA+5) -= *(pB+5);
        *(pA+6) -= *(pB+6);
        *(pA+7) -= *(pB+7);
    }

    pA = fs->px + fs->order;
    pB = fs->pl + fs->order;

    *(pA-0) = ((*(pB-0) >> 28) & 8) - 4;
    *(pA-1) = ((*(pB-1) >> 29) & 4) - 2;
    *(pA-2) = ((*(pB-2) >> 29) & 4) - 2;
    *(pA-3) = ((*(pB-3) >> 30) & 2) - 1;

    if (fs->px + fs->order == fs->dx + (BUF_SIZE-1)) {
        memcpy(fs->dx, fs->px + 1, fs->order *
            sizeof(int32)); fs->px = fs->dx;
    } else  fs->px++;

    if (fs->pl + fs->order ==  fs->dl + (BUF_SIZE-1)) {
        memcpy(fs->dl, fs->pl + 1, fs->order *
            sizeof(int32)); fs->pl = fs->dl;
    } else fs->pl++;

    *in = out;
}

// Modulo-2^32 dot product of the adaptive predictor (a) and the sample history (b).
// Four partial accumulators break the serial add chain, and the restrict qualifiers
// tell the compiler that the two buffers never overlap.
static __inline int32
filter_dot (const int32 * __restrict a, const int32 * __restrict b, int32 order, int32 round) {
    const int32 *pE = a + order;
    uint32 s0 = (uint32)round, s1 = 0, s2 = 0, s3 = 0;

    for (; a < pE; a += 8, b += 8) {
        s0 = s0 + (uint32)a[0] * (uint32)b[0];
        s1 = s1 + (uint32)a[1] * (uint32)b[1];
        s2 = s2 + (uint32)a[2] * (uint32)b[2];
        s3 = s3 + (uint32)a[3] * (uint32)b[3];
        s0 = s0 + (uint32)a[4] * (uint32)b[4];
        s1 = s1 + (uint32)a[5] * (uint32)b[5];
        s2 = s2 + (uint32)a[6] * (uint32)b[6];
        s3 = s3 + (uint32)a[7] * (uint32)b[7];
    }

    return (int32)(s0 + s1 + s2 + s3);
}

__inline int32
filter_decompress (fltst *fs, int32 in) {
    int32 *pA, *pB, *pE;
    int32 out, sum;

    sum = filter_dot (fs->pl, fs->qm, fs->order, fs->round);

    out = in + (sum >> fs->shift);

    pA = fs->pl + fs->order;
    *pA = out;

    if (!fs->mode) {
        pB = fs->pl + fs->order - 1;

        // adaptive polynomial predictors
        *(pB-0) = *(pA-0) - *(pB-0);
        *(pB-1) = *(pA-1) - *(pB-1);
        *(pB-2) = *(pA-2) - *(pB-2);
    }

    pA = fs->qm;
    pB = fs->px;
    pE = pA + fs->order;

    if (in < 0)
        for (; pA < pE;
        pA += 8, pB += 8) {
        *(pA+0) += *(pB+0);
        *(pA+1) += *(pB+1);
        *(pA+2) += *(pB+2);
        *(pA+3) += *(pB+3);
        *(pA+4) += *(pB+4);
        *(pA+5) += *(pB+5);
        *(pA+6) += *(pB+6);
        *(pA+7) += *(pB+7);
    } else if (in > 0)
        for (; pA < pE;
        pA += 8, pB += 8) {
        *(pA+0) -= *(pB+0);
        *(pA+1) -= *(pB+1);
        *(pA+2) -= *(pB+2);
        *(pA+3) -= *(pB+3);
        *(pA+4) -= *(pB+4);
        *(pA+5) -= *(pB+5);
        *(pA+6) -= *(pB+6);
        *(pA+7) -= *(pB+7);
    }

    pA = fs->px + fs->order;
    pB = fs->pl + fs->order;

    *(pA-0) = ((*(pB-0) >> 28) & 8) - 4;
    *(pA-1) = ((*(pB-1) >> 29) & 4) - 2;
    *(pA-2) = ((*(pB-2) >> 29) & 4) - 2;
    *(pA-3) = ((*(pB-3) >> 30) & 2) - 1;

    // px and pl advance in lockstep, so one test covers both windows.
    if (fs->pl == fs->pl_end) {
        memcpy(fs->dx, fs->px + 1, fs->order *
            sizeof(int32)); fs->px = fs->dx;
        memcpy(fs->dl, fs->pl + 1, fs->order *
            sizeof(int32)); fs->pl = fs->dl;
    } else {
        fs->px++;
        fs->pl++;
    }

    return out;
}

static void
filter_init (fltst *fs, int order, int shift, int mode) {
    memset (fs, 0, sizeof(fltst));
    fs->px = fs->dx;
    fs->pl = fs->dl;
    fs->order = order;
    fs->shift = shift;
    fs->round = 1 << (shift - 1);
    fs->mode = mode;
}

void
filters_compress (int32 *data, unsigned long len, long level, long byte_size) {
    fltst fst1, fst2, fst3;

    int32 *p = data;
    int32 tmp, last;

    int *f1 = flt_set[0][level-1][byte_size-1];
    int *f2 = flt_set[1][level-1][byte_size-1];
    int *f3 = flt_set[2][level-1][byte_size-1];

    filter_init (&fst1, f1[0], f1[1], f1[2]);
    filter_init (&fst2, f2[0], f2[1], f2[2]);
    filter_init (&fst3, f3[0], f3[1], f3[2]);

    for (last = 0; p < data + len; p++) {
        tmp = *p; switch (byte_size) {
        case 1: *p -= PREDICTOR1(last, 4); break;
        case 2: *p -= PREDICTOR1(last, 5); break;
        case 3: *p -= PREDICTOR1(last, 5); break;
        case 4: *p -= last; break;
        } last = tmp;

        if (fst1.order) filter_compress (&fst1, p);
        if (fst2.order) filter_compress (&fst2, p);
        if (fst3.order) filter_compress (&fst3, p);
    }
}

// One decode chain: the three adaptive filters plus the fixed delay predictor,
// whose only variable part is the sample width.
typedef struct {
    fltst fst1, fst2, fst3;
    int32 pred_shift;   // PREDICTOR1 shift, 0 for the plain 32-bit delay
} fchain;

static void
fchain_init (fchain *fc, long level, long byte_size) {
    int *f1 = flt_set[0][level-1][byte_size-1];
    int *f2 = flt_set[1][level-1][byte_size-1];
    int *f3 = flt_set[2][level-1][byte_size-1];

    filter_init (&fc->fst1, f1[0], f1[1], f1[2]);
    filter_init (&fc->fst2, f2[0], f2[1], f2[2]);
    filter_init (&fc->fst3, f3[0], f3[1], f3[2]);

    fc->fst1.pl_end = fc->fst1.dl + (BUF_SIZE - 1) - fc->fst1.order;
    fc->fst2.pl_end = fc->fst2.dl + (BUF_SIZE - 1) - fc->fst2.order;
    fc->fst3.pl_end = fc->fst3.dl + (BUF_SIZE - 1) - fc->fst3.order;

    fc->pred_shift = (byte_size == 1)? 4 : (byte_size == 4)? 0 : 5;
}

static __inline int32
fchain_apply (fchain *fc, int32 v, int32 last) {
    if (fc->fst3.order) v = filter_decompress (&fc->fst3, v);
    if (fc->fst2.order) v = filter_decompress (&fc->fst2, v);
    if (fc->fst1.order) v = filter_decompress (&fc->fst1, v);

    return v + (fc->pred_shift? PREDICTOR1 (last, fc->pred_shift) : last);
}

void
filters_decompress (int32 *data, unsigned long len, long level, long byte_size) {
    fchain fc;
    int32 *p = data;
    int32 last = 0;

    fchain_init (&fc, level, byte_size);

    for (; p < data + len; p++)
        last = *p = fchain_apply (&fc, *p, last);
}

void
decode_filters_frame (TtaBitArray *br, int32 *data, unsigned long len, long level, long byte_size) {
    fchain fc;
    rice_state rs;
    int32 *p = data;
    int32 last = 0;

    fchain_init (&fc, level, byte_size);
    rice_init (&rs);

    for (; p < data + len; p++)
        last = *p = fchain_apply (&fc, rice_decode (br, &rs), last);
}

/* eof */

