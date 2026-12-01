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

unsigned char *bit_array_read;
unsigned long bit_array_read_size, bit_array_read_bits;

unsigned char *bit_array_write;
unsigned long bit_array_write_size, bit_array_write_bits;

void
init_bit_array_write (unsigned long size) {
    bit_array_write = (unsigned char *) malloc1d (size, sizeof(char));
    bit_array_write_bits = 0;
    bit_array_write_size = size;
}

void
init_bit_array_read (unsigned long size) {
    bit_array_read_size = size;
    // Eight extra zeroed bytes let the 64-bit reader peek past the last word.
    bit_array_read = (unsigned char *) malloc1d (bit_array_read_size + 8, sizeof(char));
    memset (bit_array_read + bit_array_read_size, 0, 8);
    bit_array_read_bits = 0;
}

// 64-bit window over the stream of 32-bit words: bit 0 of the stream is bit 0
// of word 0, so the two words at the current position hold the next 64 bits.
static __inline uint64
peek_bits64 (unsigned long bitpos) {
    const uint32 *s = ((const uint32 *) bit_array_read) + (bitpos >> 5);
    return (((uint64) s[1] << 32) | (uint64) s[0]) >> (bitpos & 31);
}

long
get_len (void) {
    return (bit_array_write_bits >> 3) + ((bit_array_write_bits & 7UL)? 1:0);
}

__inline void
put_binary (uint32 value, uint32 bits) {
    uint32 fbit = bit_array_write_bits & 0x1FUL;
    uint32 rbit = 32 - fbit;
    uint32 pos = bit_array_write_bits >> 5;

    if ((pos << 2) + 8 > bit_array_write_size) {
        bit_array_write_bits = UINT_MAX;
        return;
    }
    uint32 *s = ((uint32 *)bit_array_write) + pos;

    *s &= bit_mask32[fbit];
    *s |= (value & bit_mask32[bits]) << fbit;
    if (bits > rbit) *(++s) = value >> rbit;

    bit_array_write_bits += bits;
}

__inline void
put_unary (uint32 value) {
    uint32 fbit = bit_array_write_bits & 0x1FUL;
    uint32 rbit = 32 - fbit;
    uint32 pos = bit_array_write_bits >> 5;

    if ((pos << 2) + 8 + value/8 > bit_array_write_size) {
        bit_array_write_bits = UINT_MAX;
        return;
    }
    uint32 *s = ((uint32 *)bit_array_write) + pos;

    *s &= bit_mask32[fbit];
    if (value < rbit) *s |= (bit_mask32[value]) << fbit;
    else {
        uint32 unary = value;
        *s++ |= (bit_mask32[rbit]) << fbit; unary -= rbit;
        for (;unary > 32; unary -= 32) *s++ = bit_mask32[32];
        if (unary) *s = bit_mask32[unary];
    }

    bit_array_write_bits += (value + 1);
}

__inline void
get_binary (uint32 *value, uint32 bits) {
    uint64 w = peek_bits64 (bit_array_read_bits);

    *value = (uint32) w & bit_mask32[bits];

    bit_array_read_bits += bits;
}

__inline void
get_unary (uint32 *value) {
    unsigned long b = bit_array_read_bits;
    uint64 w = peek_bits64 (b);
    uint32 avail = 64 - (uint32) (b & 31);
    uint64 inv = ~w;
    uint32 ones = inv ? (uint32) __builtin_ctzll (inv) : 64;

    if (ones >= avail) {
        // The whole window is set: count the following aligned words as well.
        unsigned long bitpos = b + avail;

        ones = avail;
        for (;;) {
            uint64 w2 = peek_bits64 (bitpos);
            if (w2 != (uint64) -1) {
                ones += (uint32) __builtin_ctzll (~w2);
                break;
            }
            ones += 64;
            bitpos += 64;
        }
    }

    *value = ones;
    bit_array_read_bits = b + ones + 1;
}

void
encode_frame (int32 *data, unsigned long len) {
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
        else if (sum0 > shift_16[k0 + 1])
            k0++;

        if (value >= bit_shift[k]) {
            value -= bit_shift[k];
            k = k1;

            sum1 += value - (sum1 >> 4);
            if (k1 > 0 && sum1 < shift_16[k1])
            	k1--;
            else if (sum1 > shift_16[k1 + 1])
            	k1++;

            unary = 1 + (value >> k);
        } else {
            unary = 0;
        }

        // put Rice code
        if (unary>=50) {
            put_unary (50);
            put_binary (unary, 32);
        } else {
            put_unary (unary);
        }
        if (k) {
            binary = value & bit_mask32[k];
            put_binary(binary, k);
        }
    }
}

void
rice_init (rice_state *rs) {
    rs->k0 = rs->k1 = 10;
    rs->sum0 = rs->sum1 = shift_16[10];
}

__inline int32
rice_decode (rice_state *rs) {
    int32 value;
    uint32 unary, binary;
    uint32 k;
    int depth;

    // decode Rice unsigned
    get_unary (&unary);
    if (unary==50) {
        get_binary (&unary, 32);
    }

    switch (unary) {
    case 0:  depth = 0; k = rs->k0; break;

    default: depth = 1; k = rs->k1;
             unary--;
    }

    if (k) {
        get_binary(&binary, k);
        value = (unary << k) + binary;
    } else {
        value = unary;
    }

    switch (depth) {
    case 1:
        rs->sum1 += value - (rs->sum1 >> 4);
        if (rs->k1 > 0 && rs->sum1 < shift_16[rs->k1])   rs->k1--;
        else if (rs->sum1 > shift_16[rs->k1 + 1])        rs->k1++;
        value += bit_shift[rs->k0];
        // no break!
    default:
        rs->sum0 += value - (rs->sum0 >> 4);
        if (rs->k0 > 0 && rs->sum0 < shift_16[rs->k0])   rs->k0--;
        else if (rs->sum0 > shift_16[rs->k0 + 1])        rs->k0++;
    }

    return DEC(value);
}

void
decode_frame (int32 *data, unsigned long len) {
    int32 *p;
    rice_state rs;

    rice_init (&rs);
    for (p = data; p < data + len; p++)
        *p = rice_decode (&rs);
}

/* eof */

