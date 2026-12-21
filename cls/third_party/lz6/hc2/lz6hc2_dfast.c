/* lz6hc2_dfast.c: strat 4, double-hash greedy/lazy (levels 4-8). Two tagged tables: ht hashes 8 bytes, ch hashes
 * hmin bytes (both 2^hlog entries, position 24 bits | 8-bit tag; blocks <= 16 MB).
 *
 * Per position: one 64-bit load gives both hashes; both slots are read and replaced; a candidate (rep0, rep1, the
 * 8-byte slot, the hmin-byte slot) is measured only when a cheap test passes (3 bytes for the reps; tag, then 4 bytes
 * for the slots). The best candidate by gain (bytes saved, 1/16 byte) is taken; lazy steps probe the next position
 * (a "lite" lazy probe only looks at rep0 and the 8-byte slot). The slots of the next position are prefetched.
 * The parameter sets of the levels are compiled with constant parameters (no variable shifts, no reloads).
 *
 * Experiments: LZ6HC2_P with strat 4 uses pen as flags: bit 0 lite lazy probe, bit 1 no second insertion after a
 * match, bit 2 no rep1 test at the main probe, bits 3-4 / 5-6: the hmin-byte / 8-byte table has 2^(hlog - x) slots,
 * bit 7: insert every position of a match (instead of two), bits 8-10 / 11 (v9): a candidate at an offset >= 2^17 (2^16 with
 * bit 11) loses 4 * (bits 8-10) / 16 byte of gain (decode cost: the copy misses the L2 cache; DF_FARP),
 * bit 12 (2.3, L4-6): grid table. Where the probes skip (no match, step >= DF_GSTEP or at its cap), the positions that are multiples of
 * DF_GRID in the skipped stretch go into a table of 2^LZ6HC2_dltlog(n) entries (8-byte hash) after ht, and each such
 * probe looks itself up there; a candidate of DF_GMIN bytes or more is taken. A copy of skipped data (random or
 * compressed data repeated megabytes later, which the tables of L4-5 have forgotten) meets the grid point of its
 * original in about one probe in DF_GRID, then rep0 follows it.
 * clog is unused. */
#include "lz6hc2_common.h"

#define DF_PRIME 0xCF1BBCDCB7A56463ull
#ifndef DF_GRID
#define DF_GRID 64
#endif
#ifndef DF_GSTEP
#define DF_GSTEP 16
#endif
#ifndef DF_GMIN
#define DF_GMIN 256
#endif
/* tag: the 8 hash bits just below the index bits (bits 24..31 of the entry). (The core took bits 48..55, which are
 * index bits for hlog >= 9, so its tag never rejected a candidate.) */
#define DF_TAG(h, hlog) ((u32)((h) >> (32 - (hlog))) & LZ6HC2_TAGM)
#define DF_LITE 1
#define DF_NOINS2 2
#define DF_NOREP1 4

/* per kind: llb, mm, nml - 1, log2(nml), token base, offset bytes (lz6hc2_kinds.h) */
typedef struct { u8 llb, mm, nmlm1, nmlsh, base, osz; } df_kd;
static const df_kd DF_KD[LZ6HC2_NK] = { { 1, 3, 15, 4, 0, 0 }, { 0, 3, 7, 3, 64, 0 }, { 0, 3, 7, 3, 96, 1 }, { 0, 4, 15, 4, 128, 2 }, { 0, 5, 15, 4, 192, 3 } };

/* gain in 1/16 bytes of a match of kind k (literal-length bytes not charged; negative if ml < mm) */
LZ6HC2_INLINE int df_gain(u32 ml, u32 off, u32 k) {
    const df_kd* d = &DF_KD[k];
    const u32 mx = ml - d->mm; int c = 1 + d->osz;
    if (mx >= d->nmlm1) c += mx - d->nmlm1 < 255 ? 1 : 4;
    return 16 * ((int)ml - c) - (k >= LZ6HC2_K_O8 ? (int)(31 - __builtin_clz(off)) / 4 : 0);
}
/* kind of a slot match at offset off (off != rep0) */
LZ6HC2_INLINE u32 df_okind(u32 off, u32 r1) {
    if (off == r1) return LZ6HC2_K_REP1;
    return off < 256 ? LZ6HC2_K_O8 : off < 65536 ? LZ6HC2_K_O16 : LZ6HC2_K_O24;
}

typedef struct { u32* htl; u32* hts; const u8* s; const u8* end; u32 r0, r1; } df_st;
typedef struct { u32 len, off, kind; } df_m;

/* Probe ip (inserting it into both tables): gain of the best candidate (<= 0: none), *m the match.
 * lite: only rep0 and the 8-byte slot are evaluated. */
/* v9: decode-cost penalty (1/16 byte) of a candidate at offset >= 2^(17 - bit 11 of fl): 4 * (bits 8-10 of fl); 0 = off
 * (matches that far back miss the decoder's L2 cache) */
#define DF_FARP(fl) (4 * (((fl) >> 8) & 7))
#define DF_FARL(fl) ((fl) & 2048 ? 16 : 17)
LZ6HC2_INLINE int df_probe(df_st* t, u32 ip, u32 anchor, df_m* m, const int lg, const int sg, const int hm, const int lite, const int rep1, const int fl) {
    const int fp = DF_FARP(fl); const u32 fthr = 1u << DF_FARL(fl);
    const u8* const p = t->s + ip;
    const u64 v = LZ6HC2_rdle64(p);
    const u64 hl = v * DF_PRIME, hs = (v << (64 - 8 * hm)) * DF_PRIME;
    const u32 il = (u32)(hl >> (64 - lg)), is = (u32)(hs >> (64 - sg));
    const u32 tl = DF_TAG(hl, lg), ts = DF_TAG(hs, sg);
    const u32 el = t->htl[il], es = lite ? 0 : t->hts[is];
    t->htl[il] = ip | tl; t->hts[is] = ip | ts;
    const u32 cur = (u32)v, r0 = t->r0, r1 = t->r1;
    int bg = 0, g; u32 l, o, k;
    m->off = 0; m->len = 0; m->kind = 0;
    if (ip > anchor && !((cur ^ LZ6HC2_rdle32(p - r0)) & 0xFFFFFFu)) {   /* rep0 needs a literal before it */
        l = 3 + LZ6HC2_count(p + 3, p + 3 - r0, t->end);
        bg = df_gain(l, r0, LZ6HC2_K_REP0) - (r0 >= fthr ? fp : 0); m->len = l; m->off = r0; m->kind = LZ6HC2_K_REP0;
    }
    if (!lite && rep1 && !((cur ^ LZ6HC2_rdle32(p - r1)) & 0xFFFFFFu) && r1 != r0) {
        l = 3 + LZ6HC2_count(p + 3, p + 3 - r1, t->end);
        g = df_gain(l, r1, LZ6HC2_K_REP1) - (r1 >= fthr ? fp : 0); if (g > bg) { bg = g; m->len = l; m->off = r1; m->kind = LZ6HC2_K_REP1; }
    }
    if (!((el ^ tl) & LZ6HC2_TAGM)) {
        o = ip - (el & 0xFFFFFFu);
        if (o && LZ6HC2_rdle32(p - o) == cur && o != r0) {
            l = 4 + LZ6HC2_count(p + 4, p + 4 - o, t->end); k = df_okind(o, r1);
            g = df_gain(l, o, k) - (o >= fthr ? fp : 0); if (g > bg) { bg = g; m->len = l; m->off = o; m->kind = k; }
        }
    }
    if (!lite && !((es ^ ts) & LZ6HC2_TAGM)) {
        o = ip - (es & 0xFFFFFFu);
        if (o && LZ6HC2_rdle32(p - o) == cur && o != r0 && o != m->off) {
            l = 4 + LZ6HC2_count(p + 4, p + 4 - o, t->end); k = df_okind(o, r1);
            g = df_gain(l, o, k) - (o >= fthr ? fp : 0); if (g > bg) { bg = g; m->len = l; m->off = o; m->kind = k; }
        }
    }
    return bg;
}

/* Emit a sequence of kind k (= LZ6HC2_kind(off, st - anchor, rep0, rep1), ml >= mm): same bytes as LZ6HC2_putseq. */
LZ6HC2_INLINE void df_put(LZ6HC2_cctx* w, const u8* s, u32 st, u32 ml, u32 off, u32 k) {
    const df_kd* d = &DF_KD[k];
    const u32 ll = st - (u32)w->anchor;
#ifdef LZ6HC2_DEBUG
    { const u8* p = s + st; u32 i; if (k != LZ6HC2_kind(off, ll, w->rep0, w->rep1) || ml < d->mm || off == 0 || off >= (1u << 24) || off > st || st + 16 > w->n) abort();
      for (i = 0; i < ml; i++) if (p[i] != p[(long)i - (long)off]) abort(); }
#endif
    { const u8* l = s + w->anchor; u8* o = w->lp; u8* e = o + ll; do { LZ6HC2_cp16(o, l); o += 16; l += 16; } while (o < e); w->lp = e; }
    u8* sp = w->sp;
    const u32 lx = ll - d->llb, mx = ml - d->mm;
    const u32 llc = lx < 3 ? lx : 3, mlc = mx < d->nmlm1 ? mx : d->nmlm1;
    *w->tp++ = (u8)(d->base + (llc << d->nmlsh) + mlc);
    sp[0] = (u8)off; sp[1] = (u8)(off >> 8); sp[2] = (u8)(off >> 16); sp += d->osz;   /* the side buffer has slack */
    if (k != LZ6HC2_K_REP0) { w->rep1 = w->rep0; w->rep0 = off; }
    if (llc == 3) { u32 v = lx - 3; if (v < 255) *sp++ = (u8)v; else { v -= 255; sp[0] = 255; sp[1] = (u8)v; sp[2] = (u8)(v >> 8); sp[3] = (u8)(v >> 16); sp += 4; } }
    if (mlc == d->nmlm1) { u32 v = mx - mlc; if (v < 255) *sp++ = (u8)v; else { v -= 255; sp[0] = 255; sp[1] = (u8)v; sp[2] = (u8)(v >> 8); sp[3] = (u8)(v >> 16); sp += 4; } }
    w->sp = sp;
    w->anchor = st + ml;
    if (LZ6HC2_UNLIKELY(w->anchor - w->sbstart >= w->sblen)) LZ6HC2_sb_end(w);
}

LZ6HC2_INLINE void df_ins(df_st* t, u32 p, const int lg, const int sg, const int hm) {
    const u64 v = LZ6HC2_rdle64(t->s + p), hl = v * DF_PRIME, hs = (v << (64 - 8 * hm)) * DF_PRIME;
    t->htl[hl >> (64 - lg)] = p | DF_TAG(hl, lg);
    t->hts[hs >> (64 - sg)] = p | DF_TAG(hs, sg);
}

LZ6HC2_INLINE void df_body(LZ6HC2_cctx* w, const u8* s, size_t n, const int hlog, const int hm, const int lazy, const int acc,
                         const u32 cap, const u32 nice, const int fl) {
    df_st t; t.htl = w->ht; t.hts = w->ch; t.s = s; t.end = s + n; t.r0 = w->rep0; t.r1 = w->rep1;
    u32* const gt = w->ht + ((size_t)1 << hlog); const int gtlog = LZ6HC2_dltlog(n);   /* grid table (fl bit 12) */
    const int lite = fl & DF_LITE, ins2 = !(fl & DF_NOINS2), rep1 = !(fl & DF_NOREP1), insall = fl & 128;
    const int sg = hlog - ((fl >> 3) & 3), lg = hlog - ((fl >> 5) & 3);   /* short / long table logs */
    u32 ip = 1, anchor = 0;
    if (n < 32) return;
    const u32 ilimit = (u32)n - 24;
    while (ip < ilimit) {
        u32 step = (ip - anchor) >> acc; step = 1 + (step < cap ? step : cap);   /* the step if ip has no match */
        { const u32 q = ip + step < ilimit ? ip + step : ip + 1; const u64 v1 = LZ6HC2_rdle64(s + q);   /* prefetch the slots of the next probe */
          __builtin_prefetch(&t.htl[(v1 * DF_PRIME) >> (64 - lg)]); __builtin_prefetch(&t.hts[((v1 << (64 - 8 * hm)) * DF_PRIME) >> (64 - sg)]); }
        df_m m; int bg = df_probe(&t, ip, anchor, &m, lg, sg, hm, 0, rep1, fl);
        if (bg <= 0) {
            if ((fl & 4096) && (step >= DF_GSTEP || step == cap + 1)) {   /* grid table: look ip up, insert the grid points it skips */
                const u64 v = LZ6HC2_rdle64(s + ip), g = v * 0x9E3779B97F4A7C15ull;
                const u32 e = gt[g >> (64 - gtlog)];
                if (!((e ^ (u32)(g >> 24)) & LZ6HC2_TAGM) && (e & 0xFFFFFFu) && LZ6HC2_rd64(s + (e & 0xFFFFFFu)) == LZ6HC2_rd64(s + ip)) {
                    const u32 o = ip - (e & 0xFFFFFFu), l = 8 + LZ6HC2_count(s + ip + 8, s + ip + 8 - o, t.end);
                    if (l >= DF_GMIN && o != t.r0) { m.len = l; m.off = o; m.kind = df_okind(o, t.r1); goto df_emit; }
                }
                { u32 gp = (ip + DF_GRID - 1) & ~(u32)(DF_GRID - 1);
                  for (; gp < ip + step && gp < ilimit; gp += DF_GRID) {
                      const u64 g2 = LZ6HC2_rdle64(s + gp) * 0x9E3779B97F4A7C15ull;
                      gt[g2 >> (64 - gtlog)] = gp | ((u32)(g2 >> 24) & LZ6HC2_TAGM); } }
            }
            ip += step; continue;
        }
        for (int i = 0; i < lazy && ip + 1 < ilimit && m.len < nice; i++) {
            df_m m2; int g2 = df_probe(&t, ip + 1, anchor, &m2, lg, sg, hm, lite, rep1, fl);
            if (g2 > bg + 16) { m = m2; bg = g2; ip++; } else break;
        }
        /* extend backwards (not into a rep0's mandatory literal, not before the block); the kind stays the same */
    df_emit:
        { u32 lo = anchor + (m.kind == LZ6HC2_K_REP0); if (lo < m.off) lo = m.off;
          while (ip > lo && s[ip - 1] == s[ip - 1 - m.off]) { ip--; m.len++; } }
        df_put(w, s, ip, m.len, m.off, m.kind);
        t.r0 = w->rep0; t.r1 = w->rep1;
        ip += m.len; anchor = (u32)w->anchor;
        if (insall) { u32 e = ip < ilimit ? ip : ilimit, j = ip - m.len + 1; for (; j < e; j++) df_ins(&t, j, lg, sg, hm); }
        else if (ip < ilimit) { df_ins(&t, ip - 2, lg, sg, hm); if (ins2 && m.len > 8) df_ins(&t, ip - m.len + 2, lg, sg, hm); }
    }
}

/* instances with constant parameters: hlog, hmin, lazy, accel, cap (depth), nice, flags (pen) */
#define DF_NAME(H, M, LZ, A, C, N, F) df_##H##_##M##_##LZ##_##A##_##C##_##N##_##F
#define DF_DEF(H, M, LZ, A, C, N, F) \
    static LZ6HC2_NOINLINE void DF_NAME(H, M, LZ, A, C, N, F)(LZ6HC2_cctx* w, const u8* s, size_t n) { df_body(w, s, n, H, M, LZ, A, C, N, F); }
#define DF_CALL(H, M, LZ, A, C, N, F) \
    if (p->hlog == H && p->hmin == M && p->lazy == LZ && p->accel == A && p->depth == C && p->nice == N && p->pen == F) { \
        DF_NAME(H, M, LZ, A, C, N, F)(w, s, n); return; }
#define DF_LIST(X) X(17, 4, 1, 3, 32, 12, 23) X(17, 4, 1, 3, 32, 64, 5) X(18, 4, 1, 7, 8, 64, 128) X(19, 4, 2, 7, 8, 64, 128) \
    X(22, 4, 2, 7, 8, 64, 1152) X(17, 4, 1, 3, 32, 12, 4119) X(17, 4, 1, 3, 32, 64, 4101) X(18, 4, 1, 7, 8, 64, 4224) \
    /* levels 4, 5, 6, 7, 8 (2.3: L4, L5 and L6 are the last three, pen + 4096 = grid table) (v9: L8 hlog 22, far penalty 1 byte at >= 128 KiB, flags 128 | 4 << 8) */
DF_LIST(DF_DEF)

/* n <= 16 MB (the driver falls back to strat 0 above) */
void LZ6HC2_parse_dfast(LZ6HC2_cctx* w, const u8* s, size_t n) {
    const LZ6HC2_params* p = &w->lv;
    DF_LIST(DF_CALL)
    df_body(w, s, n, p->hlog, p->hmin, p->lazy, p->accel, (u32)p->depth, (u32)p->nice, p->pen);
}
