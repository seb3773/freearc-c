/* SPDX-License-Identifier: MIT */
/*
 * lz6huf.c — static Huffman coding for literals
 *
 * Encode: canonical Huffman over the byte alphabet, single MSB-first
 * bitstream (cheap encode). Decode: direct 2^k lookup table for codes
 * up to k=12 bits; codes longer than k (up to 16) fall back to a
 * canonical bit-by-bit walk (rare symbols, negligible cost).
 *
 * Layout:
 *   [1B k]                    max code length used in the table (<=12)
 *   [256 B]                   code length per symbol (0 = unused)
 *   [4B total]                total bits in the stream (LE)
 *   [stream]                  ceil(total/8) bytes, MSB-first
 *
 * k = min(max_code_len, 12). If max_code_len > 16 (pathological
 * Fibonacci-style distribution), huf_build_header returns 0 and the
 * caller falls back to raw storage.
 */

#include "lz6huf.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

#define HUF_MAX_TABLE_BITS 12
#define HUF_MAX_CODE_BITS  16

/* ------------------------------------------------------------------ */
/* Tree construction                                                   */
/* ------------------------------------------------------------------ */

/* Build code lengths (depth) for a Huffman tree over counts[0..maxSym].
 * Returns the max length, 0 if no symbols. Fills len[]. */
static int huf_leaf_cmp(const void* x, const void* y)
{
    const uint64_t a = *(const uint64_t*)x, b = *(const uint64_t*)y;
    return a < b ? -1 : a > b;
}

static int build_lengths(const unsigned* counts, int maxSym, uint8_t* len)
{
    /* leaves sorted by (count, symbol), then the two-queue construction: the merged nodes come out in
     * nondecreasing weight, so the two smallest roots are always at the fronts of the two queues */
    uint64_t leaf[256];
    int n = 0;
    for (int i = 0; i <= maxSym; i++)
        if (counts[i] > 0) leaf[n++] = ((uint64_t)counts[i] << 8) | (uint64_t)i;
    if (n == 0) return 0;
    if (n == 1) { len[leaf[0] & 255] = 1; return 1; }
    qsort(leaf, (size_t)n, sizeof(leaf[0]), huf_leaf_cmp);

    uint64_t w[512];          /* weights: leaves 0..n-1, merged nodes n.. */
    int parent[512];
    for (int i = 0; i < n; i++) w[i] = leaf[i] >> 8;
    int li = 0, qi = n, next = n;
    for (int k = 0; k < n - 1; k++) {
        int pick[2];
        for (int j = 0; j < 2; j++) {
            if (li < n && (qi >= next || w[li] <= w[qi])) pick[j] = li++;
            else pick[j] = qi++;
        }
        w[next] = w[pick[0]] + w[pick[1]];
        parent[pick[0]] = parent[pick[1]] = next;
        next++;
    }
    /* depths top down: the root is the last node, every parent comes after its children */
    int depth[512];
    depth[next - 1] = 0;
    for (int i = next - 2; i >= 0; i--) depth[i] = depth[parent[i]] + 1;
    int maxd = 0;
    for (int i = 0; i < n; i++) {
        len[leaf[i] & 255] = (uint8_t)depth[i];
        if (depth[i] > maxd) maxd = depth[i];
    }
    return maxd;
}

/* Limit code lengths to L bits and keep the code COMPLETE (Kraft sum
 * exactly 2^L: the canonical assignment below needs it). Clamp, then
 * lengthen the rarest symbols until the sum fits, then shorten the most
 * frequent ones while it stays <= 2^L. Returns 0 if the sum did not
 * close exactly (the caller then falls back). */
static int limit_lengths(const unsigned* counts, int maxSym, uint8_t* len, int L)
{
    /* optimal length-limited code (package-merge): the leaves in ascending (count, symbol) order; list d merges
     * the leaves with the pairs of list d-1 (a leaf first on equal weight). The first 2n-2 items of list L
     * give each leaf its length: one per list in which it is selected. The code is complete (Kraft sum 2^L). */
    int idx[256], n = 0;
    for (int i = 0; i <= maxSym; i++) if (len[i]) idx[n++] = i;
    if (n < 2) return 1;
    if (n > (1 << L)) return 0;
    for (int i = 1; i < n; i++) {   /* ascending count, ties by symbol */
        const int v = idx[i];
        int j = i - 1;
        while (j >= 0 && counts[idx[j]] > counts[v]) { idx[j + 1] = idx[j]; j--; }
        idx[j + 1] = v;
    }
    enum { PM_MAXL = 16, PM_MAXN = 512 };
    if (L > PM_MAXL) return 0;
    uint64_t w[2][PM_MAXN];
    uint8_t isleaf[PM_MAXL + 1][PM_MAXN];
    int cnt[PM_MAXL + 1];
    int cur = 0;
    for (int i = 0; i < n; i++) { w[cur][i] = counts[idx[i]] ? counts[idx[i]] : 1; isleaf[1][i] = 1; }
    cnt[1] = n;
    for (int d = 2; d <= L; d++) {
        const uint64_t* pw = w[cur];
        uint64_t* nw = w[cur ^ 1];
        const int np = cnt[d - 1] / 2;
        int li = 0, pi = 0, k = 0;
        while (li < n || pi < np) {
            const uint64_t lw = li < n ? (uint64_t)(counts[idx[li]] ? counts[idx[li]] : 1) : ~(uint64_t)0;
            const uint64_t pwv = pi < np ? pw[2 * pi] + pw[2 * pi + 1] : ~(uint64_t)0;
            if (li < n && lw <= pwv) { nw[k] = lw; isleaf[d][k] = 1; li++; }
            else { nw[k] = pwv; isleaf[d][k] = 0; pi++; }
            k++;
        }
        cnt[d] = k;
        cur ^= 1;
    }
    int nl[256];
    for (int i = 0; i < n; i++) nl[i] = 0;
    int take = 2 * n - 2;
    for (int d = L; d >= 1 && take > 0; d--) {
        if (take > cnt[d]) return 0;
        int leaves = 0, packs = 0;
        for (int k = 0; k < take; k++) { if (isleaf[d][k]) leaves++; else packs++; }
        for (int i = 0; i < leaves; i++) nl[i]++;
        take = 2 * packs;
    }
    long K = 0;
    for (int i = 0; i < n; i++) {
        if (nl[i] < 1 || nl[i] > L) return 0;
        K += 1L << (L - nl[i]);
    }
    if (K != (1L << L)) return 0;
    for (int i = 0; i < n; i++) len[idx[i]] = (uint8_t)nl[i];
    return 1;
}

/* ------------------------------------------------------------------ */
/* Canonical code assignment (backward, Kraft-safe)                    */
/* ------------------------------------------------------------------ */

/* Assign codes from the longest length down: first[16] = 0, then
 * first[l] = (first[l+1] + count[l+1]) >> 1. Guarantees every code of
 * length l is < 2^l (Kraft = 1), so table fills never overflow. */
static void canonical_codes(const uint8_t* len, int maxSym, uint16_t* code)
{
    int count[17];
    for (int i = 0; i <= 16; i++) count[i] = 0;
    for (int i = 0; i <= maxSym; i++) count[len[i]]++;
    int first[17];
    first[16] = 0;
    for (int l = 15; l >= 1; l--)
        first[l] = (first[l + 1] + count[l + 1]) >> 1;
    for (int i = 0; i <= maxSym; i++) {
        int l = len[i];
        if (l > 0) code[i] = (uint16_t)(first[l]++);
    }
}

/* ------------------------------------------------------------------ */
/* Header + encode                                                     */
/* ------------------------------------------------------------------ */

size_t huf_build_header(const unsigned* counts, int maxSym,
                        uint8_t* out, size_t out_cap, int* out_k, int* out_limited,
                        int max_bits)
{
    if (max_bits < HUF_MAX_TABLE_BITS) max_bits = HUF_MAX_TABLE_BITS;
    if (max_bits > HUF_MAX_CODE_BITS) max_bits = HUF_MAX_CODE_BITS;
    if (out_limited) *out_limited = 0;
    if (maxSym > 255) return 0;
    uint8_t len[256];
    memset(len, 0, sizeof(len));
    int maxd = build_lengths(counts, maxSym, len);
    if (maxd == 0) return 0;
    /* big text literals reach 17-21-bit codes on rare bytes: without a
     * limit Huffman was rejected there (dickens, xml fell back to rANS at
     * every level). Literals limit to the table width (no code then needs
     * the slow long-code path); byte planes keep 16 (skewed exponent lanes
     * lost up to 0.8% at 12). */
    if (maxd > HUF_MAX_TABLE_BITS) {
        /* the table width when it costs <= 0.5% (text), else up to
         * max_bits (skewed streams such as float exponent planes lost up
         * to 0.8% at 12 bits) */
        uint8_t l12[256], lmx[256];
        memcpy(l12, len, sizeof(l12));
        memcpy(lmx, len, sizeof(lmx));
        const int ok12 = limit_lengths(counts, maxSym, l12, HUF_MAX_TABLE_BITS);
        const int okmx = maxd <= max_bits || limit_lengths(counts, maxSym, lmx, max_bits);
        unsigned long long b12 = 0, bmx = 0;
        for (int i = 0; i <= maxSym; i++) { b12 += (unsigned long long)counts[i] * l12[i]; bmx += (unsigned long long)counts[i] * lmx[i]; }
        if (ok12 && (!okmx || b12 * 200 <= bmx * 201)) {
            memcpy(len, l12, sizeof(l12));
            maxd = HUF_MAX_TABLE_BITS;
            if (out_limited) *out_limited = 1;
        } else if (okmx) {
            memcpy(len, lmx, sizeof(lmx));
            if (maxd > max_bits) { maxd = max_bits; if (out_limited) *out_limited = 1; }
        } else return 0;
    }
    if (out_cap < 257) return 0;

    int k = maxd < HUF_MAX_TABLE_BITS ? maxd : HUF_MAX_TABLE_BITS;
    out[0] = (uint8_t)k;
    memcpy(out + 1, len, 256);
    if (out_k) *out_k = k;
    return 257;
}

/* Encode syms[0..n) with the lengths in hdr (huf_build_header output).
 * Writes [4B total][stream] at `out`; the caller appends this after the
 * 257-byte header. Returns bytes written (4 + stream), or 0 on error.
 * Codes are <= 16 bits, so a 64-bit accumulator flushed 32 bits at a
 * time (big-endian = the MSB-first byte order) never overflows. */
#define HUF_ENCODE_BODY                                                      \
{                                                                           \
    const uint8_t* len = hdr + 1;                                           \
    uint16_t code[256];                                                     \
    canonical_codes(len, 255, code);                                        \
    if (out_cap < 4 + 2 * n + 1) {  /* tight buffer: size the stream first */ \
        size_t tb = 0;                                                      \
        for (size_t i = 0; i < n; i++) tb += len[syms[i]];                  \
        if (out_cap < 4 + (tb ? (tb + 7) / 8 : 1)) return 0;                \
    }                                                                       \
    uint8_t* p = out + 4;                                                   \
    uint64_t acc = 0;                                                       \
    unsigned nbits = 0;                                                     \
    size_t total = 0;                                                       \
    for (size_t i = 0; i < n; i++) {                                        \
        unsigned s = syms[i], l = len[s];                                   \
        acc = (acc << l) | code[s];                                         \
        nbits += l;                                                         \
        if (nbits >= 32) {                                                  \
            nbits -= 32;                                                    \
            uint32_t v = (uint32_t)(acc >> nbits);                          \
            p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);           \
            p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;                   \
            p += 4; total += 32;                                            \
        }                                                                   \
    }                                                                       \
    total += nbits;                                                         \
    while (nbits >= 8) { nbits -= 8; *p++ = (uint8_t)(acc >> nbits); }      \
    if (nbits > 0) *p++ = (uint8_t)(acc << (8 - nbits));                    \
    out[0] = (uint8_t)(total);                                              \
    out[1] = (uint8_t)(total >> 8);                                         \
    out[2] = (uint8_t)(total >> 16);                                        \
    out[3] = (uint8_t)(total >> 24);                                        \
    return 4 + (size_t)(p - (out + 4));                                     \
}

size_t huf_encode_stream(const uint8_t* hdr, const unsigned* syms, size_t n,
                         uint8_t* out, size_t out_cap)
HUF_ENCODE_BODY

size_t huf_encode_stream8(const uint8_t* hdr, const uint8_t* syms, size_t n,
                          uint8_t* out, size_t out_cap)
HUF_ENCODE_BODY

/* ------------------------------------------------------------------ */
/* Decode                                                              */
/* ------------------------------------------------------------------ */

size_t huf_decode(const uint8_t* in, size_t in_len, size_t n, uint8_t* out)
{
    huf_dstate s;
    size_t consumed = huf_dec_init(&s, in, in_len);
    if (consumed == 0) return 0;
    if (huf_dec_n(&s, out, n)) { huf_dec_free(&s); return 0; }
    huf_dec_free(&s);
    return consumed;
}

/* Streaming decode API: parse the header + build the lookup table once,
 * then decode literal chunks on demand (inline into the sequence loop).
 * huf_dec_init returns the consumed header+stream length, 0 on error. */
size_t huf_dec_tables(huf_dstate* s, const uint8_t* in, size_t in_len)
{
    memset(s, 0, sizeof(*s));
    if (in_len < 257) return 0;
    int k = in[0];
    if (k == 0 || k > HUF_MAX_TABLE_BITS) return 0;
    const uint8_t* len = in + 1;
    /* code lengths index cnt[17]/off[17] and drive table fills: anything
     * over HUF_MAX_CODE_BITS is corrupt and would write out of bounds */
    for (int s2 = 0; s2 <= 255; s2++)
        if (len[s2] > HUF_MAX_CODE_BITS) return 0;
    /* canonical table for the walk (codes longer than k) */
    int* cnt = s->cnt;
    uint8_t* sorted = s->sorted;
    int* off = s->off;
    int* first_code = s->first_code;
    {
        for (int l = 0; l <= 16; l++) cnt[l] = 0;
        for (int s2 = 0; s2 <= 255; s2++) cnt[len[s2]]++;
        first_code[16] = 0;
        for (int l = 15; l >= 1; l--)
            first_code[l] = (first_code[l + 1] + cnt[l + 1]) >> 1;
        int acc = 0;
        for (int l = 1; l <= 16; l++) { off[l] = acc; acc += cnt[l]; }
        int pos[17];
        memcpy(pos, off, sizeof(pos));
        for (int s2 = 0; s2 <= 255; s2++)
            if (len[s2] > 0) sorted[pos[len[s2]]++] = (uint8_t)s2;
    }

    uint16_t code[256];
    canonical_codes(len, 255, code);

    /* lookup table: 2^k entries of (sym << 4) | len; 0xFFFF = long code */
    size_t tsize = (size_t)1 << k;
    uint16_t* table = (uint16_t*)malloc(tsize * sizeof(uint16_t));
    if (!table) return 0;
    for (size_t i = 0; i < tsize; i++) table[i] = 0xFFFF;
    for (int s2 = 0; s2 <= 255; s2++) {
        int l = len[s2];
        if (l == 0) continue;
        if (l <= k) {
            int shift = k - l;
            uint16_t v = (uint16_t)((s2 << 4) | l);
            uint32_t base = (uint32_t)code[s2] << shift;
            for (uint32_t sub = 0; sub < (1u << shift); sub++) {
                if ((base | sub) >= tsize) { free(table); return 0; }
                table[base | sub] = v;
            }
        } else {
            /* prefix of the long code fills exactly one slot; an
             * oversubscribed length set makes the prefix overflow k bits */
            uint32_t ix = (uint32_t)code[s2] >> (l - k);
            if (ix >= tsize) { free(table); return 0; }
            table[ix] = 0xFFFF;
        }
    }

    /* two-symbol table: when the code at the window head leaves room for
     * a second complete code inside the k-bit index, one lookup emits
     * both. A second code of length l2 is fully determined by the index
     * iff l2 <= k - l1 (its bits are all inside the window). */
    uint32_t* table2 = (uint32_t*)malloc(tsize * sizeof(uint32_t));
    if (!table2) { free(table); return 0; }
    for (size_t i = 0; i < tsize; i++) {
        uint16_t v1 = table[i];
        unsigned l1 = v1 & 15;
        if (l1 - 1u >= (unsigned)k) { table2[i] = 0; continue; }
        uint32_t e = (uint32_t)(v1 >> 4) | ((uint32_t)l1 << 16) | (1u << 20);
        if ((int)l1 < k) {
            uint16_t v2 = table[(i << l1) & (tsize - 1)];
            unsigned l2 = v2 & 15;
            if (l2 >= 1 && (int)l2 <= k - (int)l1)
                e = (uint32_t)(v1 >> 4) | ((uint32_t)(v2 >> 4) << 8)
                  | ((uint32_t)(l1 + l2) << 16) | (2u << 20);
        }
        table2[i] = e;
    }

    s->k = k;
    s->table = table;
    s->table2 = table2;
    return 257;
}

size_t huf_dec_init(huf_dstate* s, const uint8_t* in, size_t in_len)
{
    if (in_len < 261 || huf_dec_tables(s, in, in_len) == 0) return 0;
    uint32_t total = (uint32_t)in[257] | ((uint32_t)in[258] << 8) |
                     ((uint32_t)in[259] << 16) | ((uint32_t)in[260] << 24);
    size_t nbytes = (total + 7) / 8;
    if (in_len - 261 < nbytes) { huf_dec_free(s); return 0; }
    s->base = in + 261;
    s->nbytes = nbytes;
    s->bitpos = 0;
    return 261 + nbytes;
}

/* big-endian 64-bit load (compiles to one load + bswap on gcc/clang) */
static inline uint64_t huf_read_be64(const uint8_t* q)
{
    return ((uint64_t)q[0] << 56) | ((uint64_t)q[1] << 48) | ((uint64_t)q[2] << 40)
         | ((uint64_t)q[3] << 32) | ((uint64_t)q[4] << 24) | ((uint64_t)q[5] << 16)
         | ((uint64_t)q[6] << 8) | (uint64_t)q[7];
}

/* one symbol at s->bitpos through a zero-extended 32-bit window (stream
 * tail and long codes); returns -1 on an invalid code */
static int huf_dec_one(const huf_dstate* s, size_t* bitpos, uint8_t* out)
{
    const size_t idx = *bitpos >> 3;
    uint32_t win = 0;
    for (int j = 0; j < 4; j++)
        win = (win << 8) | (idx + (size_t)j < s->nbytes ? s->base[idx + (size_t)j] : 0u);
    win <<= (*bitpos & 7);   /* >= 25 valid bits, MSB-aligned */
    uint16_t v = s->table[win >> (32 - s->k)];
    unsigned l = v & 15;
    if (l - 1u < (unsigned)s->k) {
        *out = (uint8_t)(v >> 4);
        *bitpos += l;
        return 0;
    }
    /* long code: canonical walk (rare) */
    int codev = 0;
    for (int l2 = 1; l2 <= HUF_MAX_CODE_BITS; l2++) {
        codev = (codev << 1) | (int)((win >> (32 - l2)) & 1);
        int d = codev - s->first_code[l2];
        if (d >= 0 && d < s->cnt[l2]) {
            *out = s->sorted[s->off[l2] + d];
            *bitpos += (size_t)l2;
            return 0;
        }
    }
    return -1;
}

int huf_dec_n(huf_dstate* s, uint8_t* out, size_t n)
{
    const int k = s->k;
    const unsigned kl = (unsigned)k;
    const uint16_t* table = s->table;
    const uint8_t* base = s->base;
    /* a full 8-byte load fits while the byte index is <= lastw */
    const size_t lastw = s->nbytes >= 8 ? s->nbytes - 8 : 0;
    const int fast_ok = s->nbytes >= 8;
    size_t bitpos = s->bitpos;
    size_t i = 0;

    const uint32_t* table2 = s->table2;
    while (i < n) {
        if (fast_ok && i + 8 <= n && (bitpos >> 3) <= lastw) {
            /* up to 4 lookups x 2 symbols per window (<= 48 bits) */
            uint64_t w = huf_read_be64(base + (bitpos >> 3)) << (bitpos & 7);
            int j;
            for (j = 0; j < 4; j++) {
                uint32_t e = table2[w >> (64 - k)];
                unsigned cnt = e >> 20;
                unsigned l = (e >> 16) & 15;
                if (cnt == 0) break;       /* long code */
                out[i] = (uint8_t)e;
                out[i + 1] = (uint8_t)(e >> 8);   /* junk when cnt == 1, overwritten next */
                i += cnt;
                w <<= l;
                bitpos += l;
            }
            if (j == 4) continue;
            if (huf_dec_one(s, &bitpos, &out[i])) return -1;
            i++;
            continue;
        }
        if (fast_ok && i + 4 <= n && (bitpos >> 3) <= lastw) {
            /* 64-bit window: >= 57 valid bits, 4 codes of <= 12 bits fit */
            uint64_t w = huf_read_be64(base + (bitpos >> 3)) << (bitpos & 7);
            int j;
            for (j = 0; j < 4; j++) {
                uint16_t v = table[w >> (64 - k)];
                unsigned l = v & 15;
                if (l - 1u >= kl) break;   /* long code */
                out[i + (size_t)j] = (uint8_t)(v >> 4);
                w <<= l;
                bitpos += l;
            }
            i += (size_t)j;
            if (j == 4) continue;
        }
        if (huf_dec_one(s, &bitpos, &out[i])) return -1;
        i++;
    }
    s->bitpos = bitpos;
    return 0;
}

/* ---- 4 interleaved streams (zstd HUF 4X) ----
 * Literals split in 4 segments of ceil(n/4) (the last one shorter), each an
 * independent MSB-first stream [total bits:4][bytes] with the same code
 * table. Four independent bit positions let the core decode 4 symbols at a
 * time instead of one after another. */
size_t huf_encode4_8(const uint8_t* hdr, const uint8_t* syms, size_t n,
                     uint8_t* out, size_t out_cap)
{
    const size_t seg = (n + 3) / 4;
    uint8_t* p = out;
    for (int j = 0; j < 4; j++) {
        const size_t start = (size_t)j * seg < n ? (size_t)j * seg : n;
        const size_t len = n - start < seg ? n - start : seg;
        const size_t r = huf_encode_stream8(hdr, syms + start, len, p, out_cap - (size_t)(p - out));
        if (r == 0) return 0;
        p += r;
    }
    return (size_t)(p - out);
}

#if defined(__GNUC__) || defined(__clang__)
#  define HUF_FORCE_INLINE static inline __attribute__((always_inline))
#else
#  define HUF_FORCE_INLINE static inline
#endif

/* The fast loop below is dominated by variable-count shifts; with BMI2
 * (shlx: 1 uop instead of 3) it runs ~20% faster. Compile it twice and pick
 * at run time, like decode_normal in lz6seq.c (same switch to turn it off). */
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(_M_X64)) \
    && !defined(LZ6SEQ_NO_DYNAMIC_BMI2)
#  define LZ6HUF_DYNAMIC_BMI2 1
#endif

/* State of the fast loop. src/pos: each stream's bytes and bit position;
 * lim: the last bit position at which an 8-byte load is still inside the
 * stream; dst: where each stream writes; room: symbols each may still write. */
typedef struct {
    const uint8_t* src[4];
    size_t pos[4];
    size_t lim[4];
    uint8_t* dst[4];
    size_t room;
} huf4_job;

/* Iterations that cannot read past the stream whatever the codes are: one
 * iteration takes at most NS * K <= 56 bits, so p <= lim holds at the start
 * of each of the first ((lim - p) >> 6) + 1 of them. */
static inline size_t huf4_iters(size_t lim, size_t p)
{
    return p <= lim ? ((lim - p) >> 6) + 1 : 0;
}

/* The four streams advance in lockstep, NS symbols each per iteration, one
 * lookup per symbol in `tab` (2^K symbol bytes, then 2^K length bytes) and no
 * per-symbol branch: the table has no long code and no unused slot, and a
 * window (>= 57 bits) is loaded once per iteration. Returns the symbols
 * decoded per stream; the bit positions are left in job->pos. */
HUF_FORCE_INLINE size_t huf4_core(const uint8_t* tab, const int K, const int NS, huf4_job* job)
{
    const uint8_t *b0 = job->src[0], *b1 = job->src[1], *b2 = job->src[2], *b3 = job->src[3];
    uint8_t *const o0 = job->dst[0], *const o1 = job->dst[1], *const o2 = job->dst[2], *const o3 = job->dst[3];
    const size_t l0 = job->lim[0], l1 = job->lim[1], l2 = job->lim[2], l3 = job->lim[3];
    const size_t room = job->room;
    size_t p0 = job->pos[0], p1 = job->pos[1], p2 = job->pos[2], p3 = job->pos[3];
    size_t i = 0;
    for (;;) {
        /* the bounds are checked once per batch of iterations; batches shrink towards the stream ends */
        size_t it = (room - i) / (size_t)NS, t;
        t = huf4_iters(l0, p0); if (t < it) it = t;
        t = huf4_iters(l1, p1); if (t < it) it = t;
        t = huf4_iters(l2, p2); if (t < it) it = t;
        t = huf4_iters(l3, p3); if (t < it) it = t;
        if (it == 0) break;
        do {
            uint64_t w0 = huf_read_be64(b0 + (p0 >> 3)) << (p0 & 7);
            uint64_t w1 = huf_read_be64(b1 + (p1 >> 3)) << (p1 & 7);
            uint64_t w2 = huf_read_be64(b2 + (p2 >> 3)) << (p2 & 7);
            uint64_t w3 = huf_read_be64(b3 + (p3 >> 3)) << (p3 & 7);
#define HUF4_SYM(J, S) do { const size_t x = w##J >> (64 - K);                          \
                const unsigned l = tab[((size_t)1 << K) + x];                           \
                o##J[i + (S)] = tab[x]; w##J <<= l; p##J += l; } while (0)
#define HUF4_ROUND(S) do { HUF4_SYM(0, S); HUF4_SYM(1, S); HUF4_SYM(2, S); HUF4_SYM(3, S); } while (0)
            HUF4_ROUND(0); HUF4_ROUND(1); HUF4_ROUND(2); HUF4_ROUND(3);
            if (NS > 4) HUF4_ROUND(4);
            if (NS > 5) HUF4_ROUND(5);
#undef HUF4_ROUND
#undef HUF4_SYM
            i += (size_t)NS;
        } while (--it);
    }
    job->pos[0] = p0; job->pos[1] = p1; job->pos[2] = p2; job->pos[3] = p3;
    return i;
}

/* table width K and symbols per iteration NS: NS * K <= 56 */
HUF_FORCE_INLINE size_t huf4_fast_body(const uint8_t* tab, int K, huf4_job* job)
{
    switch (K) {
    case 9:  return huf4_core(tab, 9, 6, job);
    case 11: return huf4_core(tab, 11, 5, job);
    default: return huf4_core(tab, 12, 4, job);
    }
}

static size_t huf4_fast_default(const uint8_t* tab, int K, huf4_job* job)
{
    return huf4_fast_body(tab, K, job);
}

#ifdef LZ6HUF_DYNAMIC_BMI2
__attribute__((target("bmi2")))
static size_t huf4_fast_bmi2(const uint8_t* tab, int K, huf4_job* job)
{
    return huf4_fast_body(tab, K, job);
}
#endif

static size_t huf4_fast(const uint8_t* tab, int K, huf4_job* job)
{
#ifdef LZ6HUF_DYNAMIC_BMI2
    __builtin_cpu_init();
    if (__builtin_cpu_supports("bmi2")) return huf4_fast_bmi2(tab, K, job);
#endif
    return huf4_fast_default(tab, K, job);
}

/* Table of the fast loop: the decode table widened to K = 9, 11 or 12 bits
 * (entries repeated over the extra low bits) as 2^K symbol bytes followed by
 * 2^K length bytes. Returns K, or 0 unless the code is a complete prefix code
 * with every length <= k: the fast loop has no check for a long code or an
 * unused slot, and a corrupt header with overlapping codes has to keep
 * decoding through the pair table of the 1-2 symbol loop, which reads such a
 * table differently from a lookup per symbol. */
static int huf4_table(const huf_dstate* t, uint8_t* tab)
{
    const int k = t->k;
    const int K = k <= 9 ? 9 : k <= 11 ? 11 : 12;
    uint32_t kraft = 0;
    for (int l = k + 1; l <= HUF_MAX_CODE_BITS; l++) if (t->cnt[l]) return 0;
    for (int l = 1; l <= k; l++) kraft += (uint32_t)t->cnt[l] << (k - l);
    if (kraft != (1u << k)) return 0;
    for (uint32_t i = 0; i < (1u << K); i++) {
        const uint16_t v = t->table[i >> (K - k)];
        if (v == 0xFFFF) return 0;
        tab[i] = (uint8_t)(v >> 4);
        tab[(1u << K) + i] = (uint8_t)(v & 15);
    }
    return K;
}

size_t huf_decode4(const huf_dstate* t, const uint8_t* in, size_t in_len,
                   uint8_t* out, size_t n)
{
    huf_dstate st[4];
    size_t pos[4];
    uint8_t *o[4], *oe[4];
    const size_t seg = (n + 3) / 4;
    size_t q = 0;
    for (int j = 0; j < 4; j++) {
        if (in_len - q < 4) return 0;
        const uint32_t total = (uint32_t)in[q] | ((uint32_t)in[q+1] << 8) |
                               ((uint32_t)in[q+2] << 16) | ((uint32_t)in[q+3] << 24);
        const size_t nb = (total + 7) / 8;
        q += 4;
        if (in_len - q < nb) return 0;
        st[j] = *t;                    /* shares the tables */
        st[j].base = in + q;
        st[j].nbytes = nb;
        pos[j] = 0;
        const size_t start = (size_t)j * seg < n ? (size_t)j * seg : n;
        o[j] = out + start;
        oe[j] = out + start + (n - start < seg ? n - start : seg);
        q += nb;
    }
    uint8_t tab[2 << HUF_MAX_TABLE_BITS];
    int K = 0;
    /* the fast table costs ~9 instructions per entry and saves ~4 or more per
     * symbol: only worth building for a block with several symbols per entry */
    if (n >= ((size_t)4 << t->k) && st[0].nbytes >= 8 && st[1].nbytes >= 8 && st[2].nbytes >= 8 && st[3].nbytes >= 8)
        K = huf4_table(t, tab);
    if (K) {
        huf4_job job;
        job.room = (size_t)(oe[3] - o[3]);   /* the last stream is the shortest */
        for (int j = 0; j < 4; j++) {
            job.src[j] = st[j].base;
            job.pos[j] = 0;
            job.lim[j] = 8 * (st[j].nbytes - 8);
            job.dst[j] = o[j];
        }
        const size_t done = huf4_fast(tab, K, &job);
        for (int j = 0; j < 4; j++) { pos[j] = job.pos[j]; o[j] += done; }
    }
    /* 1-2 symbols per lookup: tables with long codes or unused slots, small
     * blocks, and what the fast loop leaves of the stream ends */
    const int k = t->k;
    const uint32_t* const table2 = t->table2;
    /* interleaved core, with each stream's state in scalars so it stays in
     * registers (arrays indexed by stream number went through memory and
     * made this loop slower than one stream) */
    const uint8_t *b0 = st[0].base, *b1 = st[1].base, *b2 = st[2].base, *b3 = st[3].base;
    size_t p0 = pos[0], p1 = pos[1], p2 = pos[2], p3 = pos[3];
    uint8_t *o0 = o[0], *o1 = o[1], *o2 = o[2], *o3 = o[3];
    if (st[0].nbytes >= 8 && st[1].nbytes >= 8 && st[2].nbytes >= 8 && st[3].nbytes >= 8) {
        const size_t l0 = st[0].nbytes - 8, l1 = st[1].nbytes - 8, l2 = st[2].nbytes - 8, l3 = st[3].nbytes - 8;
        while ((p0 >> 3) <= l0 && (p1 >> 3) <= l1 && (p2 >> 3) <= l2 && (p3 >> 3) <= l3
               && oe[0] - o0 >= 8 && oe[1] - o1 >= 8 && oe[2] - o2 >= 8 && oe[3] - o3 >= 8) {
            uint64_t w0 = huf_read_be64(b0 + (p0 >> 3)) << (p0 & 7);
            uint64_t w1 = huf_read_be64(b1 + (p1 >> 3)) << (p1 & 7);
            uint64_t w2 = huf_read_be64(b2 + (p2 >> 3)) << (p2 & 7);
            uint64_t w3 = huf_read_be64(b3 + (p3 >> 3)) << (p3 & 7);
            unsigned longc = 0;   /* bit j: stream j stopped at a long code */
            /* up to 4 lookups x 2 symbols per stream (<= 48 bits of a >= 57-bit window) */
#define HUF4_STEP(J) do { if (!(longc & (1u << J))) {                            \
                const uint32_t e = table2[w##J >> (64 - k)];                    \
                const unsigned c = e >> 20, l = (e >> 16) & 15;                  \
                if (c == 0) longc |= 1u << J;                                    \
                else { o##J[0] = (uint8_t)e; o##J[1] = (uint8_t)(e >> 8);        \
                       o##J += c; w##J <<= l; p##J += l; } } } while (0)
            for (int r = 0; r < 4; r++) { HUF4_STEP(0); HUF4_STEP(1); HUF4_STEP(2); HUF4_STEP(3); }
#undef HUF4_STEP
            if (longc) {
                /* a code longer than the table: the bounded single-symbol
                 * path (the stream emitted < 8 symbols, so o < oe) */
                if (longc & 1u) { if (huf_dec_one(&st[0], &p0, o0)) return 0; o0++; }
                if (longc & 2u) { if (huf_dec_one(&st[1], &p1, o1)) return 0; o1++; }
                if (longc & 4u) { if (huf_dec_one(&st[2], &p2, o2)) return 0; o2++; }
                if (longc & 8u) { if (huf_dec_one(&st[3], &p3, o3)) return 0; o3++; }
            }
        }
    }
    pos[0] = p0; pos[1] = p1; pos[2] = p2; pos[3] = p3;
    o[0] = o0; o[1] = o1; o[2] = o2; o[3] = o3;
    /* tails (and short streams) one stream at a time */
    for (int j = 0; j < 4; j++) {
        st[j].bitpos = pos[j];
        if (oe[j] > o[j] && huf_dec_n(&st[j], o[j], (size_t)(oe[j] - o[j]))) return 0;
    }
    return q;
}

void huf_dec_free(huf_dstate* s)
{
    free(s->table);
    free(s->table2);
    s->table = NULL;
    s->table2 = NULL;
}
