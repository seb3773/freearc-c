/* Bit-length lookup replacement (exact match for all 131,072 entries of
 * the original pbitlen_16n[-65536..65535] table, saving ~131 KiB of .rodata
 * across Linux, Win64 and ARM64). */
#ifndef PPNMBITLEN_H
#define PPNMBITLEN_H

static inline int ppnm_bitlen16n(int v) {
    unsigned int u = (v < 0) ? (unsigned int)(-(long long)v) : (unsigned int)v;
#if defined(__GNUC__) || defined(__clang__)
    return u ? (32 - __builtin_clz(u)) : 0;
#else
    int n = 0;
    while (u) {
        u >>= 1;
        n++;
    }
    return n;
#endif
}

#define BITLENB16N(v) (ppnm_bitlen16n((int)(v)))

#endif /* PPNMBITLEN_H */
