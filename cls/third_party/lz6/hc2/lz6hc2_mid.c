/* lz6hc2_mid.c: strat 7 (levels 9-12, v9 t_mid): forward optimal parse on a 4-way bucket match finder plus a
 * whole-block long-match table.
 *
 * Match finder (one call per searched position, which it also inserts):
 *  - buckets: 2^(clog-2) buckets of 4 entries (24-bit position | 8-bit hash tag, most recent first) on an hmin-byte
 *    hash; the first `depth` entries whose tag matches are verified. Entries are never dropped for distance, so the
 *    window is the whole block (<= 16 MiB);
 *  - long table: 2^hlog single slots (position | tag) on an 8-byte hash: the most recent 8-byte match anywhere in the
 *    block (long repeats, judge finding D1);
 *  - 3-byte table: nearest 3-byte match at offsets below 256 (o8 has a minimum match of 3);
 *  - pen bit 8 (2.3, L11-12): a second table of 2^(clog-2) buckets of 4 on an 8-byte hash, after the first in the ch
 *    area (which reserves 2^(clog+1) u32), checked after the first: longer candidates for text.
 * Matches are listed with increasing lengths (a candidate is kept only if longer than the previous ones).
 * Parse: the forward optimal parse of strat 5 (v8; not in lz6) with the price model of strat 6 (exact byte costs in
 * 1/16 byte, literal-length extensions charged as the run grows, pen per sequence), plus an extra price for o24
 * matches (far matches are slow to decode: M7_P24, and M7_PFAR at offsets >= 2^farlog, chosen by the level). Shortcuts: a position
 * inside a match whose next position is reachable at no higher price (lazy = k: at least k before the reach) is not
 * searched and tests no reps; a match of at least nice bytes is taken at once; only the tail of long matches is
 * relaxed; accel steps over unmatched data (measured from the end of the last match of at least M7_ACCML bytes).
 * The table slots of a position are prefetched M7_PF positions ahead.
 * Tables (lz6hc2_enc.c workspace for strat 7): ch = buckets (2^clog u32) + long table (2^hlog) + 3-byte table. */
#include "lz6hc2_common.h"

#define M7_H3LOG 14
#define M7_PRIME 0xCF1BBCDCB7A56463ull
#ifndef M7_RFULL
#define M7_RFULL 32   /* relax every length up to this, */
#endif
#ifndef M7_RTAIL
#define M7_RTAIL 4    /* and only the last M7_RTAIL + 1 lengths of a longer match */
#endif
#ifndef M7_RS
#define M7_RS 0       /* > 0: relax only the first and last M7_RS lengths of a candidate */
#endif
#ifndef M7_PS16
#define M7_PS16 0     /* extra price (1/16 byte) of an o16 match of 4 bytes: it saves one byte, the sequence costs decode time */
#endif
#ifndef M7_PS8
#define M7_PS8 0      /* same for an o8 match of 3 bytes */
#endif
#ifndef M7_SKN
#define M7_SKN 4      /* a match of at least nice bytes inserts only its first and last M7_SKN positions */
#endif
#ifndef M7_PF
#define M7_PF 4       /* prefetch distance */
#endif
#ifndef M7_LLX
#define M7_LLX 1      /* charge literal-length extensions as the run grows (strat 6) */
#endif
#ifndef M7_P24
#define M7_P24 8      /* extra price of an o24 match (1/16 byte) */
#endif
#ifndef M7_PFAR
#define M7_PFAR 32    /* extra price of an o24 match at offset >= 2^farlog; farlog from the level's pen (see m7_body) */
#endif
#ifndef M7_WL
#define M7_WL 2       /* log2 of the entries per bucket */
#endif
#define M7_PRIME2 0x9E3779B97F4A7C15ull   /* hash of the second bucket table (H2 bytes) */
#ifndef M7_D2
#define M7_D2 4       /* ways checked in the second table */
#endif
#ifndef M7_ACCML
#define M7_ACCML 6    /* accel: unmatched data is measured from the end of the last match of at least this length */
#endif

/* hashes of one position */
typedef struct { u32 bi, btg, il, ltg, h3, bi2, btg2; } m7_hs;
typedef struct { u32 *bk, *lt, *h3, *bk2; } m7_mf;

LZ6HC2_INLINE void m7_hash(m7_hs* h, const u8* s, u32 pos, const int HM, const int BLOG, const int HLOG, const int H2) {
    const u64 v = LZ6HC2_rdle64(s + pos);
    const u64 hb = (v << (64 - 8 * HM)) * M7_PRIME, hl = v * M7_PRIME;
    h->bi = (u32)(hb >> (64 - BLOG)); h->btg = (u32)(hb >> (40 - BLOG)) & LZ6HC2_TAGM;
    h->il = (u32)(hl >> (64 - HLOG)); h->ltg = (u32)(hl >> (40 - HLOG)) & LZ6HC2_TAGM;
    h->h3 = ((u32)v & 0xFFFFFFu) * 2654435761u >> (32 - M7_H3LOG);
    if (H2) { const u64 h2 = (v << (64 - 8 * H2)) * M7_PRIME2;
              h->bi2 = (u32)(h2 >> (64 - BLOG)); h->btg2 = (u32)(h2 >> (40 - BLOG)) & LZ6HC2_TAGM; }
    else h->bi2 = h->btg2 = 0;
}
/* prefetch the table slots of pos (no effect on the output) */
LZ6HC2_INLINE void m7_pf(m7_mf* f, const u8* s, u32 pos, const int HM, const int BLOG, const int HLOG, const int H2) {
    m7_hs h_; m7_hs* h = &h_;
    m7_hash(h, s, pos, HM, BLOG, HLOG, H2);
    __builtin_prefetch(&f->bk[(size_t)h->bi << M7_WL]);
    if (H2) __builtin_prefetch(&f->bk2[(size_t)h->bi2 << M7_WL]);
    __builtin_prefetch(&f->lt[h->il]); __builtin_prefetch(&f->h3[h->h3]);
}

/* insert ip, and (collect) list its matches in mt with increasing lengths; returns their number */
LZ6HC2_INLINE int m7_find(m7_mf* f, const u8* s, u32 ip, const u8* end, LZ6HC2_match* mt, const int collect,
                        const int HM, const int BLOG, const int HLOG, const int H2, const int DEPTH, const u32 nice) {
    const u8* p = s + ip;
    m7_hs hl_; const m7_hs* h = &hl_;
    m7_hash(&hl_, s, ip, HM, BLOG, HLOG, H2);
    u32* const bk = f->bk + ((size_t)h->bi << M7_WL); const u32 btg = h->btg;
    u32 es[1 << M7_WL];
    {   int j;
        for (j = 0; j < (1 << M7_WL); j++) es[j] = bk[j];
        for (j = (1 << M7_WL) - 1; j > 0; j--) bk[j] = es[j - 1];
        bk[0] = ip | btg;
    }
    u32 es2[1 << M7_WL]; const u32 btg2 = h->btg2;
    if (H2) {   /* second table */
        u32* const bk2 = f->bk2 + ((size_t)h->bi2 << M7_WL); int j;
        for (j = 0; j < (1 << M7_WL); j++) es2[j] = bk2[j];
        for (j = (1 << M7_WL) - 1; j > 0; j--) bk2[j] = es2[j - 1];
        bk2[0] = ip | btg2;
    }
    const u32 el = f->lt[h->il], ltg = h->ltg; f->lt[h->il] = ip | ltg;
    const u32 c3 = f->h3[h->h3]; f->h3[h->h3] = ip;
    if (!collect) return 0;
   
    int nm = 0; u32 best = 3; const u32 maxl = (u32)(end - p), cur = LZ6HC2_rd32(p);
    if (c3 && ip - c3 < 256 && !((LZ6HC2_rd32(s + c3) ^ cur) & (LZ6HC2_LE ? 0xFFFFFFu : 0xFFFFFF00u))) {
        const u32 l = 3 + LZ6HC2_count(p + 3, s + c3 + 3, end); mt[0].len = l; mt[0].off = ip - c3; nm = 1; best = l;
        if (l >= maxl) return nm;
    }
    {   /* buckets, most recent first */
        int i;
        for (i = 0; i < DEPTH; i++) {
            const u32 e = es[i];
            if ((e ^ btg) & LZ6HC2_TAGM) continue;
            { const u32 c = e & 0xFFFFFFu; const u8* q = s + c;
              if (!c || q[best] != p[best] || LZ6HC2_rd32(q) != cur) continue;
              { const u32 l = 4 + LZ6HC2_count(p + 4, q + 4, end), o = ip - c;
                if (l > best && (o < 65536 || l >= LZ6HC2_KD[LZ6HC2_K_O24].mm)) {
                    mt[nm].len = l; mt[nm].off = o; nm++; best = l; if (l >= nice || l == maxl) return nm; } } }
        }
    }
    if (H2 && best < maxl) {   /* second table: longer hash */
        int i;
        for (i = 0; i < M7_D2; i++) {
            const u32 e = es2[i];
            if ((e ^ btg2) & LZ6HC2_TAGM) continue;
            { const u32 c = e & 0xFFFFFFu; const u8* q = s + c;
              if (!c || q[best] != p[best] || LZ6HC2_rd32(q) != cur) continue;
              { const u32 l = 4 + LZ6HC2_count(p + 4, q + 4, end), o = ip - c;
                if (l > best && (o < 65536 || l >= LZ6HC2_KD[LZ6HC2_K_O24].mm)) {
                    mt[nm].len = l; mt[nm].off = o; nm++; best = l; if (l >= nice || l == maxl) return nm; } } }
        }
    }
    if (!((el ^ ltg) & LZ6HC2_TAGM) && best < maxl) {   /* long table */
        const u32 o = ip - (el & 0xFFFFFFu);
        if (o && p[best] == p[(long)best - (long)o] && LZ6HC2_rd32(p - o) == cur) {
            const u32 l = 4 + LZ6HC2_count(p + 4, p + 4 - o, end);
            if (l > best && (o < 65536 || l >= LZ6HC2_KD[LZ6HC2_K_O24].mm)) { mt[nm].len = l; mt[nm].off = o; nm++; }
        }
    }
    return nm;
}
LZ6HC2_INLINE void m7_skip(m7_mf* f, const u8* s, u32 from, u32 to, const u8* end, const int HM, const int BLOG, const int HLOG, const int H2, const u32 nice) {
    u32 lim = (u32)(end - s) - 16, i; if (to > lim) to = lim;
    for (i = from; i < to; i++) { if (to - i > M7_SKN && i - from >= M7_SKN) i = to - M7_SKN; m7_find(f, s, i, end, 0, 0, HM, BLOG, HLOG, H2, 0, nice); }
}

#if M7_LLX
LZ6HC2_INLINE int32_t m7_llx(u32 ll) { return ll < 3 ? 0 : ll < 3 + 255 ? 16 : 64; }
#else
LZ6HC2_INLINE int32_t m7_llx(u32 ll) { (void)ll; return 0; }
#endif
#define M7_INF 0x3FFFFFFF

/* relax cur+L for L = lo..hi with a match of kind k at offset off after ll literals; b = node price without its
 * charged ll extension, + pen */
LZ6HC2_INLINE void m7_relax(LZ6HC2_opt* opt, u32 cur, u32* lastp, u32 lo, u32 hi, u32 off, u32 k, int32_t b, u32 ll, u32 cr0, u32 cr1, u32 farlim) {
    const LZ6HC2_kinddesc* d = &LZ6HC2_KD[k];
    const u32 nr0 = k == LZ6HC2_K_REP0 ? cr0 : k == LZ6HC2_K_REP1 ? cr1 : off, nr1 = k == LZ6HC2_K_REP0 ? cr1 : cr0;
    const int32_t c0 = b + 16 * (int32_t)LZ6HC2_seqbytes(ll, d->mm, k) + (k == LZ6HC2_K_O24 ? (off >= farlim ? M7_PFAR : M7_P24) : 0);
    const u32 t1 = d->mm + d->nml - 1u, t2 = t1 + 255u;
    u32 last = *lastp, L;
    if (lo > hi) return;
    if (cur + hi > last) { u32 z; for (z = last + 1; z <= cur + hi; z++) opt[z].price = M7_INF; *lastp = cur + hi; }
    const int32_t xs = k == LZ6HC2_K_O16 ? M7_PS16 : k == LZ6HC2_K_O8 ? M7_PS8 : 0;   /* extra price of a minimum-length o16 / o8 */
    for (L = lo; L <= hi; L++) {
        const int32_t pr = c0 + (L < t1 ? 0 : L < t2 ? 16 : 64) + (L == d->mm ? xs : 0);
        LZ6HC2_opt* t = &opt[cur + L];
        if (pr < t->price) { t->price = pr; t->mlen = L; t->off = off; t->litlen = 0; t->rep0 = nr0; t->rep1 = nr1; }
        if (L == M7_RFULL && hi > M7_RFULL + M7_RTAIL) L = hi - M7_RTAIL;
#if M7_RS
        if (L == lo + M7_RS - 1 && hi > lo + 2 * M7_RS) L = hi - M7_RS;   /* sparse: the first and last M7_RS lengths */
#endif
    }
}

LZ6HC2_INLINE void m7_body(LZ6HC2_cctx* w, const u8* s, size_t n, const int HM, const int BLOG, const int HLOG, const int H2, const int DEPTH) {
    const u8* end = s + n; u32 ip = 1, anchor = 0; LZ6HC2_opt* opt = w->opt; LZ6HC2_match* mt = w->mt;
    /* pen: bits 0-5 price per sequence (1/16 byte), bits 6-7 f: far o24 matches (offset >= 2^(21 - f)) cost M7_PFAR
     * instead of M7_P24 (f = 0: never), bit 8 the second bucket table (H2, see LZ6HC2_parse_mid) */
    const int pen = w->lv.pen & 63, fc = (w->lv.pen >> 6) & 3, skipm = w->lv.lazy, acc = w->lv.accel; const u32 nice = (u32)w->lv.nice;
    const u32 farlim = fc ? 1u << (21 - fc) : 1u << 24;
    /* ch: buckets (2^clog u32; the workspace reserves 2^(clog+1)), then the long table and the 3-byte table */
    m7_mf f; f.bk = w->ch; f.lt = f.bk + ((size_t)2 << (BLOG + M7_WL)); f.h3 = f.lt + ((size_t)1 << HLOG);
    if (n < 24) return;
    f.bk2 = f.bk + ((size_t)1 << (BLOG + M7_WL));
    memset(f.bk, 0, (size_t)(H2 ? 8 : 4) << (BLOG + M7_WL));
    memset(f.lt, 0, ((size_t)4 << HLOG) + ((size_t)4 << M7_H3LOG));
    const u32 ilimit = (u32)(n - 16);
    int nm; u32 rl0, rl1, qa = 0;
    while (ip < ilimit) {
        u32 r0 = w->rep0, r1 = w->rep1, litlen0 = ip - anchor;
        if (ip + M7_PF < ilimit) m7_pf(&f, s, ip + M7_PF, HM, BLOG, HLOG, H2);
        nm = m7_find(&f, s, ip, end, mt, 1, HM, BLOG, HLOG, H2, DEPTH, nice);
        rl0 = LZ6HC2_replen(s, ip, r0, end); rl1 = r1 != r0 ? LZ6HC2_replen(s, ip, r1, end) : 0;
        if (!nm && !rl0 && !rl1) {
            if (acc) { u32 st = (ip - qa) >> acc; ip += 1 + (st < 32 ? st : 32); } else ip++;
            continue;
        }
        {
            u32 bl = nm ? mt[nm - 1].len : 0, bo = nm ? mt[nm - 1].off : 0;
            if (rl0 >= bl && rl0) { bl = rl0; bo = r0; }
            if (rl1 > bl) { bl = rl1; bo = r1; }
            if (bl >= nice) {
                LZ6HC2_putseq(w, s, ip, bl, bo); qa = ip + bl;
                m7_skip(&f, s, ip + 1, ip + bl, end, HM, BLOG, HLOG, H2, nice);
                ip += bl; anchor = (u32)w->anchor; continue;
            }
        }
        u32 last = 0, cur = 0;
        opt[0].price = m7_llx(litlen0); opt[0].mlen = 0; opt[0].litlen = litlen0; opt[0].rep0 = r0; opt[0].rep1 = r1;
        for (;;) {
            const LZ6HC2_opt* oc = &opt[cur];
            const u32 ll = oc->litlen, cr0 = oc->rep0, cr1 = oc->rep1; const int32_t base = oc->price - m7_llx(ll);
            const u32 lim = LZ6HC2_OPTN - 1 - cur, pos = ip + cur;
            if (cur > 0) {
                if (pos >= ilimit) { nm = 0; rl0 = rl1 = 0; }
                else {
                    if (pos + M7_PF < ilimit) m7_pf(&f, s, pos + M7_PF, HM, BLOG, HLOG, H2);
                    /* inside a match whose next position is reachable at no higher price: no search, no rep test */
                    if (skipm && cur + (u32)skipm <= last && opt[cur + 1].price <= oc->price) goto m7_lit;
                    nm = m7_find(&f, s, pos, end, mt, 1, HM, BLOG, HLOG, H2, DEPTH, nice);
                    rl0 = LZ6HC2_replen(s, pos, cr0, end); rl1 = cr1 != cr0 ? LZ6HC2_replen(s, pos, cr1, end) : 0;
                }
                u32 bl = nm ? mt[nm - 1].len : 0, bo = nm ? mt[nm - 1].off : 0;
                if (rl0 >= bl && rl0) { bl = rl0; bo = cr0; }
                if (rl1 > bl) { bl = rl1; bo = cr1; }
                if (bl >= nice && bl <= lim) {
                    const u32 k = LZ6HC2_kind(bo, ll, cr0, cr1), tp = cur + bl; u32 z;
                    for (z = last + 1; z <= tp; z++) opt[z].price = M7_INF;
                    LZ6HC2_opt* t = &opt[tp]; t->price = base + 16 * (int32_t)LZ6HC2_seqbytes(ll, bl, k) + pen; t->mlen = bl; t->off = bo; t->litlen = 0;
                    last = tp;
                    m7_skip(&f, s, pos + 1, pos + bl, end, HM, BLOG, HLOG, H2, nice);
                    break;
                }
            }
            u32 rcov = 0;   /* lengths up to rcov are covered by a true rep kind: no explicit match can cost less */
            if (rl0) { const u32 k = LZ6HC2_kind(cr0, ll, cr0, cr1), e = rl0 < lim ? rl0 : lim;
                m7_relax(opt, cur, &last, LZ6HC2_KD[k].mm, e, cr0, k, base + pen, ll, cr0, cr1, farlim); if (k <= LZ6HC2_K_REP1) rcov = e; }
            if (rl1) { const u32 k = LZ6HC2_kind(cr1, ll, cr0, cr1), e = rl1 < lim ? rl1 : lim;
                m7_relax(opt, cur, &last, LZ6HC2_KD[k].mm, e, cr1, k, base + pen, ll, cr0, cr1, farlim); if (k <= LZ6HC2_K_REP1 && e > rcov) rcov = e; }
            {
                u32 L = rcov + 1 > 3 ? rcov + 1 : 3; int i;
                for (i = 0; i < nm; i++) {
                    const u32 o = mt[i].off, k = LZ6HC2_kind(o, ll, cr0, cr1), e = mt[i].len < lim ? mt[i].len : lim;
                    if (L < LZ6HC2_KD[k].mm) L = LZ6HC2_KD[k].mm;
                    if (o == cr0 || o == cr1) { L = e + 1; continue; }
                    if (L <= e) { m7_relax(opt, cur, &last, L, e, o, k, base + pen, ll, cr0, cr1, farlim); L = e + 1; }
                }
            }
        m7_lit:
            cur++;
            if (cur > last) break;
            {
                const u32 nl = opt[cur - 1].litlen + 1; const int32_t pl = opt[cur - 1].price + 16 + m7_llx(nl) - m7_llx(nl - 1);
                if (pl < opt[cur].price) {
                    LZ6HC2_opt* t = &opt[cur]; const LZ6HC2_opt* q = &opt[cur - 1];
                    t->price = pl; t->mlen = 0; t->litlen = nl; t->rep0 = q->rep0; t->rep1 = q->rep1;
                }
            }
            if (cur == last) break;
        }
        if (last == 0) { ip++; continue; }
        {
            u32 p = last, ns = 0;
            u32* bs_pos = w->bsp; u32* bs_len = bs_pos + LZ6HC2_OPTN + 1; u32* bs_off = bs_len + LZ6HC2_OPTN + 1;
            while (p > 0) {
                if (opt[p].mlen) { bs_pos[ns] = p - opt[p].mlen; bs_len[ns] = opt[p].mlen; bs_off[ns] = opt[p].off; ns++; p -= opt[p].mlen; }
                else p--;
            }
            while (ns-- > 0) { if (bs_len[ns] >= M7_ACCML) qa = ip + bs_pos[ns] + bs_len[ns]; LZ6HC2_putseq(w, s, ip + bs_pos[ns], bs_len[ns], bs_off[ns]); }
            anchor = (u32)w->anchor;
            ip += last;
        }
    }
}

/* instances with constant table parameters: hmin, clog (2^(clog-2) buckets of 4), hlog, depth (ways checked, 1..4),
 * second table (0 or its hash length; pen bit 8 = 8) */
#define M7_NAME(M, C, H, D, T) m7_##M##_##C##_##H##_##D##_##T
#define M7_DEF(M, C, H, D, T) static LZ6HC2_NOINLINE void M7_NAME(M, C, H, D, T)(LZ6HC2_cctx* w, const u8* s, size_t n) { m7_body(w, s, n, M, C - M7_WL, H, T, D); }
#define M7_CALL(M, C, H, D, T) if (p->hmin == M && p->clog == C && p->hlog == H && d == D && h2 == T) { M7_NAME(M, C, H, D, T)(w, s, n); return; }
#ifndef M7_LIST
#define M7_LIST(X) X(4, 22, 20, 2, 0) X(4, 22, 20, 3, 0) X(4, 22, 20, 4, 0) X(4, 22, 20, 4, 8) X(4, 22, 20, 3, 8)
#endif
M7_LIST(M7_DEF)
static LZ6HC2_NOINLINE void m7_generic(LZ6HC2_cctx* w, const u8* s, size_t n, int d, int h2) {
    const LZ6HC2_params* p = &w->lv; const int hm = p->hmin, bl = p->clog - M7_WL, hl = p->hlog;
    if (d == 1) m7_body(w, s, n, hm, bl, hl, h2, 1);
    else if (d == 2) m7_body(w, s, n, hm, bl, hl, h2, 2);
    else if (d == 3) m7_body(w, s, n, hm, bl, hl, h2, 3);
    else if (d == 4) m7_body(w, s, n, hm, bl, hl, h2, 4);
    else m7_body(w, s, n, hm, bl, hl, h2, d);
}
/* strat 7 (LZ6HC2_ws: ch holds 2^(clog+1) + 2^hlog + 2^14 u32; clog >= 10, so there is at least one bucket; the second
 * table uses the upper half of the 2^(clog+1)) */
void LZ6HC2_parse_mid(LZ6HC2_cctx* w, const u8* s, size_t n) {
    const LZ6HC2_params* p = &w->lv; const int d = p->depth < 1 ? 1 : p->depth > (1 << M7_WL) ? (1 << M7_WL) : p->depth;
    const int h2 = (p->pen >> 8) & 1 ? 8 : 0;
    M7_LIST(M7_CALL)
    m7_generic(w, s, n, d, h2);
}
