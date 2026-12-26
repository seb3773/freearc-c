/*
 * entropy.c
 *
 * Description:  TTA entropy coding functions.
 * Developed by: Alexander Djourik <sasha@iszf.irk.ru>
 *               Pavel Zhilin <pzh@iszf.irk.ru>
 *
 * Copyright (c) 1999-2002 Alexander Djourik. All rights reserved.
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

#include <stdlib.h>
#include <limits.h>
#include <malloc.h>
#include <string.h>
#include "entropy.h"
#include "ttaenc.h"

#define mymax(a,b)               ((a)>(b)? (a) : (b))

const uint32 bit_mask32[33] = {
    0x00000000, 0x00000001, 0x00000003, 0x00000007,
    0x0000000f, 0x0000001f, 0x0000003f, 0x0000007f,
    0x000000ff, 0x000001ff, 0x000003ff, 0x000007ff,
    0x00000fff, 0x00001fff, 0x00003fff, 0x00007fff,
    0x0000ffff, 0x0001ffff, 0x0003ffff, 0x0007ffff,
    0x000fffff, 0x001fffff, 0x003fffff, 0x007fffff,
    0x00ffffff, 0x01ffffff, 0x03ffffff, 0x07ffffff,
    0x0fffffff, 0x1fffffff, 0x3fffffff, 0x7fffffff,
    0xffffffff
};

const uint32 bit_shift[40] = {
    0x00000001, 0x00000002, 0x00000004, 0x00000008,
    0x00000010, 0x00000020, 0x00000040, 0x00000080,
    0x00000100, 0x00000200, 0x00000400, 0x00000800,
    0x00001000, 0x00002000, 0x00004000, 0x00008000,
    0x00010000, 0x00020000, 0x00040000, 0x00080000,
    0x00100000, 0x00200000, 0x00400000, 0x00800000,
    0x01000000, 0x02000000, 0x04000000, 0x08000000,
    0x10000000, 0x20000000, 0x40000000, 0x80000000,
    0x80000000, 0x80000000, 0x80000000, 0x80000000,
    0x80000000, 0x80000000, 0x80000000, 0x80000000
};

const uint32 *shift_16 = bit_shift + 4;

void
init_bit_array_write (TtaBitArray *bw, unsigned long size) {
    bw->data = (unsigned char *) malloc1d (size, sizeof(char));
    bw->bits = 0;
    bw->size = size;
}

int
init_bit_array_read (TtaBitArray *br, unsigned long size) {
    br->size = size;
    // Eight extra zeroed bytes let the 64-bit reader peek past the last word.
    if (size > SIZE_MAX - 8) { br->data = NULL; return 0; }
    br->data = (unsigned char *) BigAlloc (br->size + 8);
    if (!br->data) return 0;
    memset (br->data, 0, br->size + 8);
    br->bits = 0;
    return 1;
}

// 64-bit window over the stream of 32-bit words: bit 0 of the stream is bit 0
// of word 0, so the two words at the current position hold the next 64 bits.
static __inline uint64
peek_bits64 (const TtaBitArray *br, unsigned long bitpos) {
    unsigned long maxbits = br->size << 3;
    if (bitpos >= maxbits) return 0;
    const uint32 *s = ((const uint32 *) br->data) + (bitpos >> 5);
    return (((uint64) s[1] << 32) | (uint64) s[0]) >> (bitpos & 31);
}

long
get_len (const TtaBitArray *bw) {
    return (bw->bits >> 3) + ((bw->bits & 7UL)? 1:0);
}

__inline void
put_binary (TtaBitArray *bw, uint32 value, uint32 bits) {
    uint32 fbit = bw->bits & 0x1FUL;
    uint32 rbit = 32 - fbit;
    uint32 pos = bw->bits >> 5;

    if ((pos << 2) + 8 > bw->size) {
        bw->bits = UINT_MAX;
        return;
    }
    uint32 *s = ((uint32 *)bw->data) + pos;

    *s &= bit_mask32[fbit];
    *s |= (value & bit_mask32[bits]) << fbit;
    if (bits > rbit) *(++s) = value >> rbit;

    bw->bits += bits;
}

__inline void
put_unary (TtaBitArray *bw, uint32 value) {
    uint32 fbit = bw->bits & 0x1FUL;
    uint32 rbit = 32 - fbit;
    uint32 pos = bw->bits >> 5;

    if ((pos << 2) + 8 + value/8 > bw->size) {
        bw->bits = UINT_MAX;
        return;
    }
    uint32 *s = ((uint32 *)bw->data) + pos;

    *s &= bit_mask32[fbit];
    if (value < rbit) *s |= (bit_mask32[value]) << fbit;
    else {
        uint32 unary = value;
        *s++ |= (bit_mask32[rbit]) << fbit; unary -= rbit;
        for (;unary > 32; unary -= 32) *s++ = bit_mask32[32];
        if (unary) *s = bit_mask32[unary];
    }

    bw->bits += (value + 1);
}

__inline void
get_binary (TtaBitArray *br, uint32 *value, uint32 bits) {
    unsigned long maxbits = br->size << 3;
    if (bits > 32 || br->bits >= maxbits) {
        *value = 0;
        br->bits = maxbits + 1;
        return;
    }
    uint64 w = peek_bits64 (br, br->bits);

    *value = (uint32) w & bit_mask32[bits];

    br->bits += bits;
}

__inline void
get_unary (TtaBitArray *br, uint32 *value) {
    unsigned long maxbits = br->size << 3;
    unsigned long b = br->bits;
    if (b >= maxbits) {
        *value = 0;
        br->bits = maxbits + 1;
        return;
    }
    uint64 w = peek_bits64 (br, b);
    uint32 avail = 64 - (uint32) (b & 31);
    uint64 inv = ~w;
    uint32 ones = inv ? (uint32) __builtin_ctzll (inv) : 64;

    if (ones >= avail) {
        // The whole window is set: count the following aligned words as well.
        unsigned long bitpos = b + avail;

        ones = avail;
        for (;;) {
            if (bitpos >= maxbits)
                break;
            uint64 w2 = peek_bits64 (br, bitpos);
            if (w2 != (uint64) -1) {
                ones += (uint32) __builtin_ctzll (~w2);
                break;
            }
            ones += 64;
            bitpos += 64;
        }
    }

    *value = ones;
    br->bits = b + ones + 1;
}

/* Hot-path reader: the caller guarantees at least 128 bits remain, and
   init_bit_array_read pads eight zero bytes past the payload. */
static __inline uint64
peek_bits64_fast (const TtaBitArray *br, unsigned long bitpos) {
    const uint32 *s = ((const uint32 *) br->data) + (bitpos >> 5);
    return (((uint64) s[1] << 32) | (uint64) s[0]) >> (bitpos & 31);
}

static __inline void
get_binary_fast (TtaBitArray *br, uint32 *value, uint32 bits) {
    uint64 w = peek_bits64_fast (br, br->bits);
    *value = (uint32) w & bit_mask32[bits];
    br->bits += bits;
}

static __inline void
get_unary_fast (TtaBitArray *br, uint32 *value) {
    unsigned long b = br->bits;
    uint64 w = peek_bits64_fast (br, b);
    uint32 avail = 64 - (uint32) (b & 31);
    uint64 inv = ~w;
    uint32 ones = inv ? (uint32) __builtin_ctzll (inv) : 64;

    if (ones >= avail) {
        unsigned long maxbits = br->size << 3;
        unsigned long bitpos = b + avail;
        ones = avail;
        for (;;) {
            if (bitpos >= maxbits)
                break;
            uint64 w2 = peek_bits64_fast (br, bitpos);
            if (w2 != (uint64) -1) {
                ones += (uint32) __builtin_ctzll (~w2);
                break;
            }
            ones += 64;
            bitpos += 64;
        }
    }

    *value = ones;
    br->bits = b + ones + 1;
}

static __inline int32
rice_decode_fast (TtaBitArray *br, rice_state *rs) {
    int32 value;
    uint32 unary, binary;
    uint32 k;
    int depth;

    unsigned long maxbits = br->size << 3;
    get_unary_fast (br, &unary);
    if (br->bits >= maxbits) {
        br->bits = maxbits + 1;
        return 0;
    }
    if (unary==50) {
        get_binary_fast (br, &unary, 32);
        if (br->bits >= maxbits) {
            br->bits = maxbits + 1;
            return 0;
        }
    }

    switch (unary) {
    case 0:  depth = 0; k = rs->k0; break;

    default: depth = 1; k = rs->k1;
             unary--;
    }

    if (k) {
        if (br->bits + k > maxbits) {
            br->bits = maxbits + 1;
            return 0;
        }
        get_binary_fast(br, &binary, k);
        value = (unary << k) + binary;
    } else {
        value = unary;
    }

    switch (depth) {
    case 1:
        rs->sum1 += value - (rs->sum1 >> 4);
        if (rs->k1 > 0 && rs->sum1 < shift_16[rs->k1])   rs->k1--;
        else if (rs->k1 < 31 && rs->sum1 > shift_16[rs->k1 + 1]) rs->k1++;
        value += bit_shift[rs->k0];
    default:
        rs->sum0 += value - (rs->sum0 >> 4);
        if (rs->k0 > 0 && rs->sum0 < shift_16[rs->k0])   rs->k0--;
        else if (rs->k0 < 31 && rs->sum0 > shift_16[rs->k0 + 1]) rs->k0++;
    }

    return DEC(value);
}

void
encode_frame (TtaBitArray *bw, int32 *data, unsigned long len) {
    int32 *p;
    uint32 value;
    uint32 unary, binary;

    uint32 k;
    uint32 k0 = 10;
    uint32 k1 = 10;
    uint32 sum0 = shift_16[k0];
    uint32 sum1 = shift_16[k1];


    for (p = data; p < data + len; p++) {
        // convert sample from signed to unsigned
        value = ENC(*p);

        // encode Rice unsigned
        k = k0;

        sum0 += value - (sum0 >> 4);
        if (k0 > 0 && sum0 < shift_16[k0])
            k0--;
        else if (k0 < 31 && sum0 > shift_16[k0 + 1])
            k0++;

        if (value >= bit_shift[k]) {
            value -= bit_shift[k];
            k = k1;

            sum1 += value - (sum1 >> 4);
            if (k1 > 0 && sum1 < shift_16[k1])
            	k1--;
            else if (k1 < 31 && sum1 > shift_16[k1 + 1])
            	k1++;

            unary = 1 + (value >> k);
        } else {
            unary = 0;
        }

        // put Rice code
        if (unary>=50) {
            put_unary (bw, 50);
            put_binary (bw, unary, 32);
        } else {
            put_unary (bw, unary);
        }
        if (k) {
            binary = value & bit_mask32[k];
            put_binary(bw, binary, k);
        }
    }
}

void
rice_init (rice_state *rs) {
    rs->k0 = rs->k1 = 10;
    rs->sum0 = rs->sum1 = shift_16[10];
}

__inline int32
rice_decode (TtaBitArray *br, rice_state *rs) {
    int32 value;
    uint32 unary, binary;
    uint32 k;
    int depth;

    // decode Rice unsigned
    get_unary (br, &unary);
    if (unary==50) {
        get_binary (br, &unary, 32);
    }

    switch (unary) {
    case 0:  depth = 0; k = rs->k0; break;

    default: depth = 1; k = rs->k1;
             unary--;
    }

    if (k) {
        get_binary(br, &binary, k);
        value = (unary << k) + binary;
    } else {
        value = unary;
    }

    switch (depth) {
    case 1:
        rs->sum1 += value - (rs->sum1 >> 4);
        if (rs->k1 > 0 && rs->sum1 < shift_16[rs->k1])   rs->k1--;
        else if (rs->k1 < 31 && rs->sum1 > shift_16[rs->k1 + 1]) rs->k1++;
        value += bit_shift[rs->k0];
        // no break!
    default:
        rs->sum0 += value - (rs->sum0 >> 4);
        if (rs->k0 > 0 && rs->sum0 < shift_16[rs->k0])   rs->k0--;
        else if (rs->k0 < 31 && rs->sum0 > shift_16[rs->k0 + 1]) rs->k0++;
    }

    return DEC(value);
}

/* eof */

