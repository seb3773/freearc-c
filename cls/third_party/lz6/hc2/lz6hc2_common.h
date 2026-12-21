/* lz6hc2_common.h: internals shared by the hc v2 decoder and encoders (not part of the API).
 * Layout of the sources (lib/hc2/):
 *   lz6hc2_dec.c      decoder (no state)
 *   lz6hc2_enc.c      encoder driver: level table, context, stored sub-blocks, block writer, API
 *   lz6hc2_fast.c     strat 0 (L1-3)            lz6hc2_dfast.c   strat 4 (L4-8)
 *   lz6hc2_mid.c      strat 7 (L9-12)           lz6hc2_opt.c     strat 6 (L13-15)
 *   lz6hc2_kinds.h    token layout; lz6hc2_gentab.c generates lz6hc2_tab.h from it (make -C lib tabcheck)
 * The parsers emit sequences only through LZ6HC2_putseq(), which also drives the stored sub-block decision. */
#ifndef LZ6HC2_COMMON_H
#define LZ6HC2_COMMON_H
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "lz6hc2_internal.h"
#include "lz6hc2_kinds.h"

typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;

#if defined(__GNUC__)
#  define LZ6HC2_LIKELY(x) __builtin_expect(!!(x), 1)
#  define LZ6HC2_UNLIKELY(x) __builtin_expect(!!(x), 0)
#  define LZ6HC2_INLINE static inline __attribute__((always_inline))
#  define LZ6HC2_NOINLINE __attribute__((noinline))
#  define LZ6HC2_COLD __attribute__((noinline, cold))
#  define LZ6HC2_ALIGN(a) __attribute__((aligned(a)))
#else
#  define LZ6HC2_LIKELY(x) (x)
#  define LZ6HC2_UNLIKELY(x) (x)
#  define LZ6HC2_INLINE static inline
#  define LZ6HC2_NOINLINE
#  define LZ6HC2_COLD
#  define LZ6HC2_ALIGN(a)
#endif
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#  define LZ6HC2_LE 0
#else
#  define LZ6HC2_LE 1
#endif

/* block types and segment header (lz6_HC2_format.md section 2) */
#define LZ6HC2_BT_RAW 0
#define LZ6HC2_BT_LZ 1

/* decoder token table (generated: lz6hc2_tab.h). 8-byte entries, so the decoder indexes them with a scaled index
 * (no address arithmetic per field); the offset masks follow in the same object, so one base register serves both. */
typedef struct { u8 osz, ll, mlb, fl, xm, adv, mlt, pad; } LZ6HC2_tok;
typedef struct { LZ6HC2_tok t[256]; u32 mask[256]; } LZ6HC2_toktab;
#include "lz6hc2_tab.h"

/* ---------- memory helpers ---------- */
LZ6HC2_INLINE u16 LZ6HC2_rd16(const void* p) { u16 v; memcpy(&v, p, 2); return v; }
LZ6HC2_INLINE u32 LZ6HC2_rd32(const void* p) { u32 v; memcpy(&v, p, 4); return v; }
LZ6HC2_INLINE u64 LZ6HC2_rd64(const void* p) { u64 v; memcpy(&v, p, 8); return v; }
LZ6HC2_INLINE void LZ6HC2_cp8(void* d, const void* s) { memcpy(d, s, 8); }
LZ6HC2_INLINE void LZ6HC2_cp16(void* d, const void* s) { memcpy(d, s, 16); }
#if LZ6HC2_LE
LZ6HC2_INLINE u32 LZ6HC2_rdle32(const void* p) { return LZ6HC2_rd32(p); }
#else
LZ6HC2_INLINE u32 LZ6HC2_rdle32(const void* p) { return __builtin_bswap32(LZ6HC2_rd32(p)); }
#endif
LZ6HC2_INLINE u32 LZ6HC2_rdle24(const u8* p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16; }

/* ============================== ENCODER ============================== */

typedef struct { u32 len, off; } LZ6HC2_match;
typedef struct { int32_t price; u32 mlen, off, litlen; u32 rep0, rep1; } LZ6HC2_opt;
typedef struct { u32 start, len, raw, tok, side, lit, ntok, nside, nlit; } LZ6HC2_seg;   /* stream offsets of an LZ segment */

#define LZ6HC2_OPTN 4096
#define LZ6HC2_MAXM 512

struct LZ6_hc2ctx_s {
    u8 *tok, *sd, *lit;         /* stream buffers */
    u8 *tp, *sp, *lp;           /* write pointers */
    size_t cap;                 /* block size the stream buffers are sized for */
    u32 rep0, rep1;
    u32 *ht; size_t htcap;      /* hash heads */
    u32 *ch; size_t chcap;      /* chain, tree or second hash table */
    LZ6HC2_opt* opt;
    LZ6HC2_match* mt;
    u32* bsp;                   /* optimal parser: backtrack lists */
    u32 nextins;                /* hc: next position to insert */
    LZ6HC2_params lv;
    /* emission state */
    const u8* src; size_t n;
    size_t anchor;              /* start of the pending literals */
    /* stored sub-blocks (lz6_HC2_format.md section 5): the current sub-block starts at sbstart, its streams at sbtp/sbsp/sblp
     * and the reps were sbr0/sbr1 there. When it is at least sblen long (checked after each sequence), it is
     * evaluated: kept, or rolled back and stored raw. Consecutive sub-blocks of the same kind form one segment. */
    size_t sbstart, sblen; u8 *sbtp, *sbsp, *sblp; u32 sbr0, sbr1;
    int curraw;                 /* kind of the open segment: -1 none, 0 LZ, 1 raw */
    LZ6HC2_seg cur;               /* the open segment */
    LZ6HC2_seg* seg; size_t nseg, segcap;
};

/* parsers (one file each) */
LZ6HC2_HIDDEN void LZ6HC2_parse_fast(LZ6HC2_cctx* w, const u8* s, size_t n);    /* strat 0 (L1-3): lz6hc2_fast.c */
LZ6HC2_HIDDEN void LZ6HC2_parse_dfast(LZ6HC2_cctx* w, const u8* s, size_t n);   /* strat 4 (L4-8): lz6hc2_dfast.c */
LZ6HC2_HIDDEN void LZ6HC2_parse_opt2(LZ6HC2_cctx* w, const u8* s, size_t n);    /* strat 6 (L13-15): lz6hc2_opt.c */
LZ6HC2_HIDDEN void LZ6HC2_parse_mid(LZ6HC2_cctx* w, const u8* s, size_t n);     /* strat 7 (L9-12): lz6hc2_mid.c */
#define LZ6HC2_O2_H3N 4096   /* strat 6: extra u32 entries after the tree in ch (3-byte hash heads) */
/* lz6hc2_enc.c: end of a sub-block (called by LZ6HC2_putseq) */
LZ6HC2_HIDDEN void LZ6HC2_sb_end(LZ6HC2_cctx* w);

LZ6HC2_INLINE void LZ6HC2_putext(LZ6HC2_cctx* w, u32 v) {
    if (v < 255) *w->sp++ = (u8)v;
    else { u32 x = v - 255; w->sp[0] = 255; w->sp[1] = (u8)x; w->sp[2] = (u8)(x >> 8); w->sp[3] = (u8)(x >> 16); w->sp += 4; }
}
LZ6HC2_INLINE u32 LZ6HC2_extcost(u32 v) { return v < 255 ? 1 : 4; }

/* kind of a match at offset off after ll literals, given the current reps */
LZ6HC2_INLINE u32 LZ6HC2_kind(u32 off, u32 ll, u32 r0, u32 r1) {
    if (off == r0 && ll >= LZ6HC2_KD[LZ6HC2_K_REP0].llb) return LZ6HC2_K_REP0;
    if (off == r1 && ll >= LZ6HC2_KD[LZ6HC2_K_REP1].llb) return LZ6HC2_K_REP1;
    if (off < 256) return LZ6HC2_K_O8;
    return off < 65536 ? LZ6HC2_K_O16 : LZ6HC2_K_O24;
}

/* byte cost of a sequence (the ll literal bytes not counted) */
LZ6HC2_INLINE u32 LZ6HC2_seqbytes(u32 ll, u32 ml, u32 k) {
    const LZ6HC2_kinddesc* d = &LZ6HC2_KD[k];
    u32 c = 1u + d->osz, lx = ll - d->llb, mx = ml - d->mm;
    if (lx >= d->nll - 1u) c += LZ6HC2_extcost(lx - (d->nll - 1u));
    if (mx >= d->nml - 1u) c += LZ6HC2_extcost(mx - (d->nml - 1u));
    return c;
}

/* Emit the sequence: literals from w->anchor to st, then a match of ml bytes at offset off. The kind is chosen
 * here from the current reps. A match that is too short for its kind is dropped (its bytes stay literals): this only
 * happens after a sub-block was stored raw, which restores the reps under a parser that already planned with others.
 * Literals are copied 16 bytes at a time: every parser keeps st < n - 16, and lit has 16 bytes of slack. */
LZ6HC2_INLINE void LZ6HC2_putseq(LZ6HC2_cctx* w, const u8* s, size_t st, u32 ml, u32 off) {
    const u32 ll = (u32)(st - w->anchor);
    const u32 k = LZ6HC2_kind(off, ll, w->rep0, w->rep1);
    const LZ6HC2_kinddesc* d = &LZ6HC2_KD[k];
    if (LZ6HC2_UNLIKELY(ml < d->mm)) return;
#ifdef LZ6HC2_DEBUG
    { const u8* p = s + st; u32 i; if (off == 0 || off >= (1u << 24) || off > st || st + 16 > w->n) abort();
      for (i = 0; i < ml; i++) if (p[i] != p[(long)i - (long)off]) abort(); }
#endif
    const u32 lx = ll - d->llb, mx = ml - d->mm;
    const u32 llc = lx < d->nll - 1u ? lx : d->nll - 1u, mlc = mx < d->nml - 1u ? mx : d->nml - 1u;
    *w->tp++ = (u8)(LZ6HC2_KBASE[k] + llc * d->nml + mlc);
    if (d->osz) { w->sp[0] = (u8)off; if (d->osz > 1) w->sp[1] = (u8)(off >> 8); if (d->osz > 2) w->sp[2] = (u8)(off >> 16); w->sp += d->osz; }
    if (llc == d->nll - 1u) LZ6HC2_putext(w, lx - llc);
    if (mlc == d->nml - 1u) LZ6HC2_putext(w, mx - mlc);
    if (k != LZ6HC2_K_REP0) { w->rep1 = w->rep0; w->rep0 = off; }
    { const u8* l = s + w->anchor; u8* o = w->lp; u8* e = o + ll; do { LZ6HC2_cp16(o, l); o += 16; l += 16; } while (o < e); w->lp = e; }
    w->anchor = st + ml;
    if (LZ6HC2_UNLIKELY(w->anchor - w->sbstart >= w->sblen)) LZ6HC2_sb_end(w);
}

/* number of equal bytes of a and b (b < a), a stops at end */
LZ6HC2_INLINE u32 LZ6HC2_count(const u8* a, const u8* b, const u8* end) {
    const u8* s = a;
    while (a + 8 <= end) {
        u64 x = LZ6HC2_rd64(a) ^ LZ6HC2_rd64(b);
        if (x) {
#if LZ6HC2_LE
            return (u32)(a - s) + (u32)(__builtin_ctzll(x) >> 3);
#else
            break;
#endif
        }
        a += 8; b += 8;
    }
    while (a < end && *a == *b) { a++; b++; }
    return (u32)(a - s);
}

/* hashes. The 64-bit read is a little-endian value, so the hash (and the output) is the same on every platform. */
#if LZ6HC2_LE
LZ6HC2_INLINE u64 LZ6HC2_rdle64(const void* p) { return LZ6HC2_rd64(p); }
#else
LZ6HC2_INLINE u64 LZ6HC2_rdle64(const void* p) { return __builtin_bswap64(LZ6HC2_rd64(p)); }
#endif
LZ6HC2_INLINE u32 LZ6HC2_hash(const u8* p, int hlog, int hmin) {
    if (hmin == 4) return (LZ6HC2_rdle32(p) * 2654435761u) >> (32 - hlog);
    u64 v = LZ6HC2_rdle64(p) << (64 - 8 * hmin);
    return (u32)((v * 0xCF1BBCDCB7A56463ull) >> (64 - hlog));
}
/* tagged hash value: the top bits index the table, bits 56..63 of (hv >> 24)... see the fast parsers */
LZ6HC2_INLINE u64 LZ6HC2_hv(const u8* p, int hm) { return (LZ6HC2_rdle64(p) << (64 - 8 * hm)) * 0xCF1BBCDCB7A56463ull; }
#define LZ6HC2_TAGM 0xFF000000u
/* strat 0 long table (scan flag bit 3, lz6hc2_fast.c): 2^LZ6HC2_fltlog(n) entries after ht, n / 256 for an n-byte
 * block, between 2^10 and 2^16 */
LZ6HC2_INLINE int LZ6HC2_fltlog(size_t n) { int l = 10; while (l < 16 && ((size_t)1 << (l + 8)) < n) l++; return l; }
/* strat 4 grid table (pen bit 12, lz6hc2_dfast.c): 2^LZ6HC2_dltlog(n) entries after ht, n / 128, between 2^10 and 2^17 */
LZ6HC2_INLINE int LZ6HC2_dltlog(size_t n) { int l = 10; while (l < 17 && ((size_t)1 << (l + 7)) < n) l++; return l; }

/* hash chain insertion up to (not including) upto */
LZ6HC2_INLINE void LZ6HC2_hc_ins(LZ6HC2_cctx* w, const u8* s, u32 upto) {
    const int hlog = w->lv.hlog, hm = w->lv.hmin; const u32 cm = (1u << w->lv.clog) - 1;
    u32* ht = w->ht; u32* ch = w->ch; u32 i = w->nextins;
    for (; i < upto; i++) { u32 h = LZ6HC2_hash(s + i, hlog, hm); ch[i & cm] = ht[h]; ht[h] = i; }
    w->nextins = i;
}

/* gain in 1/16 bytes of a match (literal-length bytes not charged: a later sequence pays them anyway) */
LZ6HC2_INLINE int LZ6HC2_gain(u32 ml, u32 off, u32 ll, u32 r0, u32 r1) {
    u32 k = LZ6HC2_kind(off, ll, r0, r1);
    if (ml < LZ6HC2_KD[k].mm) return -1000;
    return 16 * ((int)ml - (int)LZ6HC2_seqbytes(0, ml, k)) - (k >= LZ6HC2_K_O8 ? (int)(31 - __builtin_clz(off)) / 4 : 0);
}

/* rep match length at ip for offset r (0 if shorter than 3) */
LZ6HC2_INLINE u32 LZ6HC2_replen(const u8* s, u32 ip, u32 r, const u8* end) {
    if (r > ip || (size_t)(end - (s + ip)) < 4) return 0;
    const u8* p = s + ip;
    if (LZ6HC2_rd16(p) != LZ6HC2_rd16(p - r) || p[2] != (p - r)[2]) return 0;
    return 3 + LZ6HC2_count(p + 3, p + 3 - r, end);
}

#endif
