/* lz6hc2_dec.c: hc v2 block decoder (lz6_HC2_format.md). No state: everything lives in locals, the token table is const. */
#include "lz6hc2_common.h"

/* write prefetch distance (bytes ahead of the output; 0 = off). Measured only on a Xeon E5 v4 (+5..75% on big text,
 * whose 16 MB output stream misses L2). The address is formed through uintptr_t: it may point past the buffer. */
#ifndef LZ6HC2_WPFD
#  define LZ6HC2_WPFD 1024
#endif
#if LZ6HC2_WPFD && defined(__GNUC__)
#  define LZ6HC2_WPF(p) __builtin_prefetch((const void*)((uintptr_t)(p) + LZ6HC2_WPFD), 1)
#elif LZ6HC2_WPFD && defined(_MSC_VER) && (defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 1))
#  include <xmmintrin.h>   /* gcc and clang emit prefetcht0 for the builtin above on x86 without -march: the same */
#  define LZ6HC2_WPF(p) _mm_prefetch((const char*)((uintptr_t)(p) + LZ6HC2_WPFD), _MM_HINT_T0)
#else
#  define LZ6HC2_WPF(p) ((void)0)
#endif

/* LZ6HC2_SOFF: match copy for offsets 1..7 by 8-byte pattern expansion (LZ4's inc/dec tables) instead of byte by byte
 * (default 1). Other variants tried (branch-free ll extension and rep update, 48-byte fast match, unrolling): NOTES.md. */
/* the fast loop must stay a separate function (see LZ6HC2_dec_fast); LZ6HC2_NOINLINE is empty for non-GNU compilers */
#if defined(_MSC_VER)
#  define LZ6HC2_DEC_NOINLINE __declspec(noinline)
#else
#  define LZ6HC2_DEC_NOINLINE LZ6HC2_NOINLINE
#endif

#ifndef LZ6HC2_SOFF
#  define LZ6HC2_SOFF 1
#endif

/* LEB128 varint, at most 5 bytes, value < 2^32 */
static int LZ6HC2_rdvar(const u8** pp, const u8* end, u32* v) {
    const u8* p = *pp; u32 r = 0; int sh = 0;
    for (;;) {
        if (p >= end || sh > 28) return -1;
        u32 b = *p++; r |= (b & 127) << sh;
        if (!(b & 128)) break;
        sh += 7;
    }
    if (sh == 28 && (p[-1] & 0x70)) return -1;
    *pp = p; *v = r; return 0;
}

/* checked extension read: one byte, or 255 + u24 */
#define LZ6HC2_EXT_SAFE(sp, send, out) do { \
    if (LZ6HC2_UNLIKELY((sp) >= (send))) return -1; \
    u32 b_ = *(sp)++; \
    if (LZ6HC2_UNLIKELY(b_ == 255)) { if ((size_t)((send) - (sp)) < 3) return -1; b_ = 255 + LZ6HC2_rdle24(sp); (sp) += 3; } \
    (out) = b_; } while (0)

/* room = bytes writable from op (>= ml); copies byte by byte semantics for o < ml */
LZ6HC2_INLINE void LZ6HC2_matchcopy(u8* op, const u8* m, size_t ml, size_t room, size_t o) {
    u8* e = op + ml;
    if (o >= 16 && room >= ml + 16) { do { LZ6HC2_cp16(op, m); op += 16; m += 16; } while (op < e); }
    else if (o >= 8 && room >= ml + 8) { do { LZ6HC2_cp8(op, m); op += 8; m += 8; } while (op < e); }
#if LZ6HC2_SOFF
    else if (room >= ml + 8) {
        /* 1 <= o <= 7: the first 8 bytes by pattern expansion; after it, the source is 8..14 bytes behind (a multiple
         * of o), so 8-byte copies are exact. Writes stay below op + ml + 8 <= op + room. */
        static const u8 inc[8] = { 0, 1, 2, 1, 0, 4, 4, 4 };
        static const signed char adj[8] = { 0, 0, 0, 1, 4, -1, -2, -3 };
        op[0] = m[0]; op[1] = m[1]; op[2] = m[2]; op[3] = m[3];
        m += inc[o]; memcpy(op + 4, m, 4); m += adj[o];
        op += 8;
        while (op < e) { LZ6HC2_cp8(op, m); op += 8; m += 8; }
    }
#endif
    else { while (op < e) *op++ = *m++; }
}

/* Fully checked decode of one sequence. The fast loop lets sd run past sdend into the literal stream (memory-safe
 * there; such a block is rejected at the end), so the first check is needed before any (sdend - sd). Every other
 * difference below has its left side >= its right side: lit <= litend and pos <= segend hold on entry. */
#define LZ6HC2_SAFE_SEQ() do { \
        if (LZ6HC2_UNLIKELY(sd > sdend)) return -1; \
        const size_t tk_ = *tok++; \
        const LZ6HC2_tok* const e = &LZ6HC2_TOK.t[tk_]; \
        const u32 fl = e->fl; \
        size_t o; \
        if (!(fl & 2)) { \
            if ((size_t)(sdend - sd) < e->osz) return -1; \
            o = e->osz == 1 ? (size_t)sd[0] : e->osz == 2 ? ((size_t)sd[0] | (size_t)sd[1] << 8) : LZ6HC2_rdle24(sd); \
            sd += e->osz; rep1 = rep0; \
        } else if (fl & 4) { o = rep1; rep1 = rep0; } \
        else o = rep0; \
        rep0 = o; \
        size_t ll = e->ll; \
        if (fl & 8) { u32 b; LZ6HC2_EXT_SAFE(sd, sdend, b); ll += b; } \
        if (ll > (size_t)(litend - lit) || ll > segend - pos) return -1; \
        if (ll) memcpy(dst + pos, lit, ll); \
        pos += ll; lit += ll; \
        size_t ml = e->mlb; \
        if (fl & 1) { u32 b; LZ6HC2_EXT_SAFE(sd, sdend, b); ml += b; } \
        if (o - 1 >= pos) return -1; \
        if (ml > segend - pos) return -1; \
        LZ6HC2_matchcopy(dst + pos, dst + pos - o, ml, segend - pos, o); \
        pos += ml; \
    } while (0)

/* The fast loop runs in its own function, on a copy of the decoding state (LZ6HC2_fst), with the limits it uses only
 * outside its hot path in memory (LZ6HC2_flim, read through a pointer). This keeps the values that are not used in the
 * hot path out of the registers: some compilers (clang 19) otherwise spill the literal pointer and the reps instead. */
typedef struct { const u8* tok; const u8* sd; const u8* lit; size_t pos, rep0, rep1; } LZ6HC2_fst;
typedef struct { u8* dst; const u8* tokend; const u8* litend; const u8* lfast; size_t segend, nfast; } LZ6HC2_flim;

/* Fast loop. A fast sequence (no long branch) reads <= 16 literal bytes and <= 12 side bytes (offset read as 4,
 * extensions 4 + 4; side reads may run into the literal stream; one read of sd[-1]) and writes <= 16 + 32 bytes past
 * pos. The loop works on op = dst + pos (pos is resynchronised around the checked paths). Before each
 * batch, K = the number of sequences that cannot pass the limits even at those maxima; the long-literal and
 * long-match branches (which check exactly) shrink K. sd may pass sdend inside a batch but stays below
 * litend - 16 (12 bytes per sequence against a budget of 16); lit stays <= lfast and pos <= nfast.
 * Requires pos >= 16 (the fast match test). Returns 0 when fewer than 4 sequences fit the limits, 1 when the next
 * sequence (a long literal run near the limits) must be decoded by the checked code, -1 if the input is invalid. */
static LZ6HC2_DEC_NOINLINE int LZ6HC2_dec_fast(LZ6HC2_fst* const S, const LZ6HC2_flim* const L) {
    const u8* tok = S->tok; const u8* sd = S->sd; const u8* lit = S->lit;
    size_t pos = S->pos, rep0 = S->rep0, rep1 = S->rep1;
    int r = 0;
    for (;;) {
        size_t k1 = (size_t)(L->tokend - tok), k2 = lit < L->lfast ? (size_t)(L->lfast - lit) >> 4 : 0;
        size_t k3 = (size_t)(L->litend - sd) > 16 ? (size_t)(L->litend - 16 - sd) >> 4 : 0;   /* sd <= litend */
        size_t k4 = pos < L->nfast ? (L->nfast - pos) >> 6 : 0;
        if (k2 < k1) k1 = k2;
        if (k3 < k1) k1 = k3;
        if (k4 < k1) k1 = k4;
        if (k1 < 4) break;
        const u8* tokK = tok + k1;
        u8* op = L->dst + pos;
        const u8* const lim = op - pos + 15;   /* dst + 15: o <= pos <=> o - 16 < op - lim (pos >= 16) */
        do {
            const size_t tk = *tok++;
            const LZ6HC2_tok* const e = &LZ6HC2_TOK.t[tk];   /* 8-byte entries: scaled-index loads, see lz6hc2_common.h */
            const u32 fl = e->fl;
            /* sd moves past all the sequence's side bytes at once (adv: the count without a 255 extension). The
             * ml extension byte, when there is one, is the last of them, so it is sd[-1] below (sd is past the
             * token stream start, so sd[-1] is always inside src; it is masked off when there is no ml extension) */
            const u8* const s0 = sd;
            const size_t v = LZ6HC2_rdle32(s0) & LZ6HC2_TOK.mask[tk];
            sd += e->adv;
            size_t ll = e->ll;
            if (LZ6HC2_UNLIKELY(fl & 8)) {
                u32 b = s0[e->osz];
                if (LZ6HC2_UNLIKELY(b == 255)) { b = 255 + LZ6HC2_rdle24(s0 + e->osz + 1); sd += 3; }
                ll += b;
                if (ll > 16) {
                    /* the run must leave room for this sequence's fast match and stay inside the fast limits;
                     * otherwise this sequence is decoded by the checked code (reps not touched yet). The copy
                     * reads < lit + ll + 16 <= litend and writes < op + ll + 16 <= dst + segend. */
                    pos = (size_t)(op - L->dst);
                    if (LZ6HC2_UNLIKELY(ll > (size_t)(L->lfast - lit) || ll > L->nfast - pos)) { tok--; sd = s0; r = 1; goto out; }
                    { u8* d = op; const u8* l = lit; u8* const de = op + ll; do { LZ6HC2_cp16(d, l); d += 16; l += 16; } while (d < de); }
                    op += ll; lit += ll; pos += ll;
                    { size_t rr = (size_t)(L->lfast - lit) >> 4, q = (L->nfast - pos) >> 6;
                      q = q ? q - 1 : 0;   /* this sequence's match still writes up to 32 bytes */
                      if (q < rr) rr = q;
                      if ((size_t)(tokK - tok) > rr) tokK = tok + rr; }
                    goto have_lit;
                }
            }
            LZ6HC2_WPF(op);
            LZ6HC2_cp16(op, lit); op += ll; lit += ll;
        have_lit:
            if (LZ6HC2_UNLIKELY(fl & 2)) {   /* rep */
                if (fl & 4) { size_t t = rep1; rep1 = rep0; rep0 = t; }
            } else { rep1 = rep0; rep0 = v; }
            /* x <= mlt: no 255 escape and ml <= 32 (one test for both); rep0 - 16 < pos - 15: 16 <= rep0 <= pos */
            const size_t mlb = e->mlb;
            size_t x = (size_t)sd[-1] & e->xm;
            if (LZ6HC2_LIKELY(x <= e->mlt && rep0 - 16 < (size_t)(op - lim))) {
                const u8* m = op - rep0; LZ6HC2_cp16(op, m); LZ6HC2_cp16(op + 16, m + 16); op += mlb + x;
            } else {
                if (LZ6HC2_UNLIKELY(x == 255)) { x = 255 + LZ6HC2_rdle24(sd); sd += 3; }
                const size_t o = rep0, ml = mlb + x;
                pos = (size_t)(op - L->dst);
                if (LZ6HC2_UNLIKELY(o - 1 >= pos || ml > L->segend - pos)) return -1;
                LZ6HC2_matchcopy(op, op - o, ml, L->segend - pos, o);
                pos += ml; op += ml;
                { size_t q = pos < L->nfast ? (L->nfast - pos) >> 6 : 0; if ((size_t)(tokK - tok) > q) tokK = tok + q; }
            }
        } while (tok < tokK);
        pos = (size_t)(op - L->dst);
    }
out:
    S->tok = tok; S->sd = sd; S->lit = lit; S->pos = pos; S->rep0 = rep0; S->rep1 = rep1;
    return r;
}

/* Decode one LZ segment: output [pos, segend) of the block at dst, streams [tok, tokend), [sd, sdend), [lit, litend)
 * (contiguous: tokend == sd, sdend == lit). The reps carry over between segments. Returns 0, or -1 if invalid. */
LZ6HC2_INLINE int LZ6HC2_dec_seg(u8* const dst, size_t pos, const size_t segend,
                             const u8* tok, const u8* const tokend, const u8* sd, const u8* const sdend,
                             const u8* lit, const u8* const litend, size_t* r0p, size_t* r1p) {
    size_t rep0 = *r0p, rep1 = *r1p;
    if (segend - pos >= 128 && (size_t)(litend - lit) >= 64) {
        LZ6HC2_flim L;
        while (pos < 16 && tok < tokend) LZ6HC2_SAFE_SEQ();   /* the fast match test needs pos >= 16 */
        L.dst = dst; L.tokend = tokend; L.litend = litend; L.lfast = litend - 16; L.segend = segend; L.nfast = segend - 64;
        for (;;) {
            LZ6HC2_fst S;
            int r;
            S.tok = tok; S.sd = sd; S.lit = lit; S.pos = pos; S.rep0 = rep0; S.rep1 = rep1;
            r = LZ6HC2_dec_fast(&S, &L);
            tok = S.tok; sd = S.sd; lit = S.lit; pos = S.pos; rep0 = S.rep0; rep1 = S.rep1;
            if (r < 0) return -1;
            if (r == 0) break;
            LZ6HC2_SAFE_SEQ();
        }
    }
    /* checked loop: small segments, the tail, and whatever the fast loop left */
    while (tok < tokend) LZ6HC2_SAFE_SEQ();
    if (sd != sdend) return -1;
    {
        size_t tl = (size_t)(litend - lit);
        if (tl != segend - pos) return -1;
        if (tl) memcpy(dst + pos, lit, tl);
    }
    *r0p = rep0; *r1p = rep1;
    return 0;
}

long LZ6HC2_decompress(const void* src_, size_t cn, void* dst_, size_t n) {
    const u8* ip = (const u8*)src_; const u8* const iend = ip + cn; u8* const dst = (u8*)dst_;
    if (cn < 1 || n > LZ6HC2_MAXBLOCK_U) return -1;   /* format limit (lz6_HC2_format.md 1): the result always fits a 32-bit long */
    u32 bt = *ip++;
    if (bt == LZ6HC2_BT_RAW) { if (cn - 1 != n) return -1; if (n) memcpy(dst, ip, n); return (long)n; }
    if (bt != LZ6HC2_BT_LZ) return -1;
    u32 osize;
    if (LZ6HC2_rdvar(&ip, iend, &osize) || osize != n) return -1;
    size_t pos = 0, rep0 = 1, rep1 = 1;
    while (pos < n) {
        u32 h, nseq, slen, llen;
        if (LZ6HC2_rdvar(&ip, iend, &h)) return -1;
        size_t len = h >> 1;
        if (len == 0 || len > n - pos) return -1;
        if (h & 1) {   /* stored segment */
            if (len > (size_t)(iend - ip)) return -1;
            memcpy(dst + pos, ip, len); ip += len; pos += len;
            continue;
        }
        if (LZ6HC2_rdvar(&ip, iend, &nseq) || LZ6HC2_rdvar(&ip, iend, &slen) || LZ6HC2_rdvar(&ip, iend, &llen)) return -1;
        if ((u64)nseq + slen + llen > (u64)(iend - ip)) return -1;
        const u8* tok = ip; const u8* sd = tok + nseq; const u8* lit = sd + slen; ip = lit + llen;
        if (LZ6HC2_dec_seg(dst, pos, pos + len, tok, sd, sd, lit, lit, ip, &rep0, &rep1)) return -1;
        pos += len;
    }
    if (ip != iend) return -1;
    return (long)n;
}

long LZ6HC2_decoded_size(const void* src_, size_t cn) {
    const u8* ip = (const u8*)src_; const u8* const iend = ip + cn;
    u32 osize;
    if (cn < 1) return -1;
    if (*ip == LZ6HC2_BT_RAW) return cn - 1 <= LZ6HC2_MAXBLOCK_U ? (long)(cn - 1) : -1;
    if (*ip++ != LZ6HC2_BT_LZ || LZ6HC2_rdvar(&ip, iend, &osize) || osize > LZ6HC2_MAXBLOCK_U) return -1;
    return (long)osize;
}

long LZ6HC2_decompress_cap(const void* src, size_t cn, void* dst, size_t cap) {
    long const n = LZ6HC2_decoded_size(src, cn);
    if (n < 0 || (size_t)n > cap) return -1;
    return LZ6HC2_decompress(src, cn, dst, (size_t)n);
}

/* ---------- public API (lz6hc2.h); every result is <= LZ6HC2_MAXBLOCK, so it fits an int ---------- */

int LZ6_decompress_hc2(const char* src, char* dst, int compressedSize, int dstCapacity) {
    if (!src || compressedSize <= 0 || dstCapacity < 0 || (!dst && dstCapacity > 0)) return -1;
    return (int)LZ6HC2_decompress_cap(src, (size_t)compressedSize, dst, (size_t)dstCapacity);
}

int LZ6_decompress_hc2_exact(const char* src, char* dst, int compressedSize, int decompressedSize) {
    if (!src || compressedSize <= 0 || decompressedSize < 0 || (!dst && decompressedSize > 0)) return -1;
    return (int)LZ6HC2_decompress(src, (size_t)compressedSize, dst, (size_t)decompressedSize);
}

int LZ6_getDecodedSize_hc2(const char* src, int compressedSize) {
    if (!src || compressedSize <= 0) return -1;
    return (int)LZ6HC2_decoded_size(src, (size_t)compressedSize);
}
