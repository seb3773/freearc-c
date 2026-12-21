/* lz6hc2_opt.c: strat 6, the optimal parser of levels 14-15 (stage 2 "opt" tier; forked from the plain
 * optimal parser of the development tree, strat 3, not in lz6). Binary tree + forward optimal parse, prices in 1/16 byte (exact byte cost of
 * the format plus a per-sequence penalty pen). Differences from that parser (strat 3):
 *  - literal-length extension bytes are charged to the node as the literal run grows (LZ6HC2_o2_llx), not only when
 *    the next match is priced: the DP compared literal paths with match paths without them (the A / x-ray gap);
 *  - near 3-byte matches (offset < 256) from a small 3-byte hash table;
 *  - hmin >= 5: tree roots hash hmin bytes, plus a 4-byte head table for the nearest 4+ byte match (fewer nodes walked);
 *  - the tree is ordered on strings truncated to nice bytes (consistent when a node is replaced);
 *  - prefetch of the hash heads and of both children while walking; cheaper relaxation (no ext table lookups per
 *    length, only the tail of matches longer than 32).
 * Parameter fields with a strat-6 meaning: accel = extra penalty of a 3-byte o8 match in 1/4 byte (pen3 = 4 * accel),
 * lazy = 1: positions inside long (>= nice) matches are inserted with the full depth (else at most 8). */
#include "lz6hc2_common.h"
/* 3-byte hash heads for near matches (offset < 256, o8 mm 3; the tree only finds 4+ bytes): LZ6HC2_O2_H3N entries
 * after the tree in w->ch (LZ6HC2_ws allocates them for strat 6). */
#define LZ6HC2_O2_H3LOG 12
#ifndef LZ6HC2_O2_SKIPL
#define LZ6HC2_O2_SKIPL 0
#endif
#ifndef LZ6HC2_O2_RFULL
#define LZ6HC2_O2_RFULL 32   /* relax every length up to this, */
#endif
#ifndef LZ6HC2_O2_RTAIL
#define LZ6HC2_O2_RTAIL 4    /* and only the last RTAIL+1 lengths of a longer match */
#endif
#ifndef LZ6HC2_O2_PF
#define LZ6HC2_O2_PF 1
#endif
#define LZ6HC2_XK(i, def) (def)   /* the development tree could override these profile values at run time (experiments) */
LZ6HC2_INLINE u32 LZ6HC2_o2_hash3(const u8* p) { return ((LZ6HC2_rdle32(p) << 8) * 2654435761u) >> (32 - LZ6HC2_O2_H3LOG); }

/* binary tree: ch[2*(i & m)] = smaller child, ch[2*(i & m)+1] = larger child. Inserts ip. */
static int LZ6HC2_o2_bt_all(LZ6HC2_cctx* w, const u8* s, u32 ip, const u8* end, LZ6HC2_match* mt, int collect) {
    /* hmin 4: one table of 2^hlog tree roots on 4-byte hashes. hmin 5..8: the roots hash hmin bytes into the first half
     * of ht (hlog - 1 bits) and the second half holds the most recent position of each 4-byte hash (h4): it gives
     * the nearest 4+ byte match, which the tree no longer sees below hmin bytes. Shorter trees per root = fewer nodes
     * walked (the cost of this parser is the cache misses of the walk). */
    const int split = w->lv.hmin > 4, hlog = w->lv.hlog - split, hm = w->lv.hmin; const u32 bm = (1u << w->lv.clog) - 1;
    const u32 lowc = ip > bm ? ip - bm : 0;
    u32* ht = w->ht; u32* bt = w->ch; const u8* p = s + ip;
    u32 h = LZ6HC2_hash(p, hlog, hm); u32 c = ht[h]; ht[h] = ip;
#if defined(__GNUC__) && LZ6HC2_O2_PF
    /* prefetch (no effect on the output): the hash head 4 positions ahead, the first tree node 2 positions ahead */
    if ((size_t)(end - p) >= 16) { u32 c2 = ht[LZ6HC2_hash(p + 2, hlog, hm)];
        __builtin_prefetch(&ht[LZ6HC2_hash(p + 4, hlog, hm)]); if (split) __builtin_prefetch(&ht[((size_t)1 << hlog) + LZ6HC2_hash(p + 4, hlog, 4)]); __builtin_prefetch(&bt[2 * (c2 & bm)]); __builtin_prefetch(s + c2); }
#endif
    u32* sm = &bt[2 * (ip & bm)]; u32* lg = sm + 1;
    u32 csm = 0, clg = 0; int d = collect || w->lv.lazy ? w->lv.depth : (w->lv.depth < 8 ? w->lv.depth : 8);
    int nm = 0; u32 best = 3; u32 maxl = (u32)(end - p), nice = (u32)w->lv.nice;
    { u32* h3t = bt + (2u << w->lv.clog); u32 h3 = LZ6HC2_o2_hash3(p), c3 = h3t[h3]; h3t[h3] = ip;
        if (collect && c3 < ip && ip - c3 < 256 && LZ6HC2_rd16(p) == LZ6HC2_rd16(s + c3) && p[2] == s[c3 + 2]) {
            u32 l3 = 3 + LZ6HC2_count(p + 3, s + c3 + 3, end); if (l3 > maxl) l3 = maxl;
            mt[0].len = l3; mt[0].off = ip - c3; nm = 1; best = l3; } }
    if (split) { u32* h4t = ht + ((size_t)1 << hlog); u32 h4 = LZ6HC2_hash(p, hlog, 4), c4 = h4t[h4]; h4t[h4] = ip;
        if (collect && c4 < ip && c4 > lowc && LZ6HC2_rd32(p) == LZ6HC2_rd32(s + c4)) {
            u32 l4 = 4 + LZ6HC2_count(p + 4, s + c4 + 4, end), o4 = ip - c4;
            if (l4 > best && (o4 < 65536 || l4 >= LZ6HC2_KD[LZ6HC2_K_O24].mm)) { mt[nm].len = l4; mt[nm].off = o4; nm++; best = l4; } } }
    /* The tree orders the strings truncated to tl bytes (LZMA style): a node equal to p over tl bytes takes p's
     * place (p inherits its children) and the search stops. Comparing beyond tl while inheriting would break the
     * order and with it the "min(csm, clg) bytes are equal" invariant (wrong match lengths). */
    const u32 tl = maxl < nice ? maxl : nice; const u8* te = p + tl;
    while (d-- > 0 && c > lowc && c < ip) {
        const u8* q = s + c; const u32* nd = &bt[2 * (c & bm)];
        u32 l = csm < clg ? csm : clg;
#if defined(__GNUC__) && LZ6HC2_O2_PF
        /* both children are loaded now; prefetch their nodes and data so the next step does not wait for both in turn */
        { const u32 c0 = nd[0], c1 = nd[1];
          __builtin_prefetch(&bt[2 * (c0 & bm)]); __builtin_prefetch(&bt[2 * (c1 & bm)]); __builtin_prefetch(s + c0 + l); __builtin_prefetch(s + c1 + l); }
#endif
        l += LZ6HC2_count(p + l, q + l, te);
        if (l == tl) {
            u32 L = tl + (tl < maxl ? LZ6HC2_count(p + tl, q + tl, end) : 0), o = ip - c;
            if (collect && L > best && (o < 65536 || L >= LZ6HC2_KD[LZ6HC2_K_O24].mm) && nm < LZ6HC2_MAXM) { mt[nm].len = L; mt[nm].off = o; nm++; }
            *sm = bt[2 * (c & bm)]; *lg = bt[2 * (c & bm) + 1]; return nm;
        }
        if (l > best) {
            u32 o = ip - c;
            if (collect && (o < 65536 || l >= LZ6HC2_KD[LZ6HC2_K_O24].mm) && nm < LZ6HC2_MAXM) { mt[nm].len = l; mt[nm].off = o; nm++; }
            best = l;
        }
        if (q[l] < p[l]) { *sm = c; csm = l; sm = &bt[2 * (c & bm) + 1]; c = *sm; }
        else { *lg = c; clg = l; lg = &bt[2 * (c & bm)]; c = *lg; }
    }
    *sm = 0; *lg = 0;
    return nm;
}

LZ6HC2_INLINE int LZ6HC2_o2_find(LZ6HC2_cctx* w, const u8* s, u32 ip, const u8* end, LZ6HC2_match* mt) {
    return LZ6HC2_o2_bt_all(w, s, ip, end, mt, 1);
}
/* insert the positions inside a long match (tree only; the chain inserts lazily) */
static void LZ6HC2_o2_skip(LZ6HC2_cctx* w, const u8* s, u32 from, u32 to, const u8* end) {
    u32 lim = (u32)(end - s) - 16; if (to > lim) to = lim;
    { u32 i; for (i = from; i < to; i++) { if (to - i > 16 && i - from >= 16) { i = to - 16; } LZ6HC2_o2_bt_all(w, s, i, end, 0, 0); } }
}

/* rep match length at ip for offset r, at most cap (>= 3), 0 if shorter than 3 */
LZ6HC2_INLINE u32 LZ6HC2_o2_replen(const u8* s, u32 ip, u32 r, const u8* end, u32 cap) {
    if (r > ip || (size_t)(end - (s + ip)) < 4) return 0;
    const u8* p = s + ip;
    if (LZ6HC2_rd16(p) != LZ6HC2_rd16(p - r) || p[2] != (p - r)[2]) return 0;
    { const u8* e = (size_t)(end - p) > cap ? p + cap : end; return 3 + LZ6HC2_count(p + 3, p + 3 - r, e); }
}
/* literal-length extension bytes of a run of ll literals before an o8/o16/o24/rep1 match (llb 0, codes 0..2 + ext).
 * Nodes charge them as the run grows, so that the DP compares a literal path with a match path at their true cost;
 * a match then pays its kind's real extension minus this (rep0, llb 1, gets one byte back at ll = 3). */
LZ6HC2_INLINE int32_t LZ6HC2_o2_llx(u32 ll, int32_t cx, int32_t px, int32_t p16) { return ll < 3 ? 0 : (ll < 3 + 255 ? cx : 4 * cx) + px + (ll > 16 ? p16 : 0); }
#undef LZ6HC2_INF
#define LZ6HC2_INF 0x3FFFFFFF

/* relax the nodes cur+L for L = lo..hi (lo >= mm of kind k) with a match at offset off of kind k after ll literals:
 * price = b (node price + pen, ll extension already charged by the node) + 16 * (token + offset bytes + the kind's ll
 * extension - the charged one + ml extension) */
LZ6HC2_INLINE int32_t LZ6HC2_o2_relax(LZ6HC2_opt* opt, u32 cur, u32* lastp, u32 lo, u32 hi, u32 off, u32 k, int32_t b, int32_t pen3, u32 ll, u32 cr0, u32 cr1, int32_t pmm) {
    const LZ6HC2_kinddesc* d = &LZ6HC2_KD[k];
    const u32 nr0 = k == LZ6HC2_K_REP0 ? cr0 : k == LZ6HC2_K_REP1 ? cr1 : off, nr1 = k == LZ6HC2_K_REP0 ? cr1 : cr0;
    const int32_t c0 = b + 16 * (int32_t)LZ6HC2_seqbytes(ll, d->mm, k);   /* at ml = mm: no ml extension */
    const u32 t1 = d->mm + d->nml - 1u, t2 = t1 + 255u;                  /* ml >= t1: +1 byte, >= t2: +4 */
    u32 last = *lastp, L; int32_t pr = LZ6HC2_INF;
    if (lo > hi) return pr;
    if (cur + hi > last) { u32 z; for (z = last + 1; z <= cur + hi; z++) opt[z].price = LZ6HC2_INF; *lastp = cur + hi; }
    for (L = lo; L <= hi; L++) {
        pr = c0 + (L < t1 ? 0 : L < t2 ? 16 : 64) + (L == 3 && k == LZ6HC2_K_O8 ? pen3 : 0) + (L == d->mm ? pmm : 0);
        LZ6HC2_opt* t = &opt[cur + L];
        if (pr < t->price) { t->price = pr; t->mlen = L; t->off = off; t->litlen = 0; t->rep0 = nr0; t->rep1 = nr1; }
        if (L == LZ6HC2_O2_RFULL && hi > LZ6HC2_O2_RFULL + LZ6HC2_O2_RTAIL) L = hi - LZ6HC2_O2_RTAIL;   /* long match: only its tail */
    }
    return pr;   /* the price at hi */
}
/* Decode-cost profiles (v9 t_hi). A level selects one with bits 6-11 of pen. Prices are in 1/16 byte.
 *  cllx   part of an ll extension byte charged to the node as its literal run grows (16 = all of it, exact pricing;
 *         below 16, literal paths look cheaper until a match is priced, as in the core / strat 5 parsers)
 *  skipk  as strat 5's lazy field: inside the optimal window, a position whose next position is already reachable at no
 *         higher price and that lies at least skipk bytes before the furthest candidate end is neither searched nor
 *         inserted, and relaxes its reps only beyond that end (0 = off)
 *  acc    outside the window, after 2^acc literals without a match, positions are stepped over (step 1 + run >> acc,
 *         at most 32) without inserting them (0 = off)
 *  p24/p16  extra price of a minimum-length o24 (5 bytes) / o16 (4 bytes) match (they save one byte)
 *  pfar @ farl, pfar2 @ farl2  extra price of a match (any kind, reps included) at an offset >= 2^farl (2^farl2): the
 *         decoder's copy from that far back misses its L2 cache. This is the main decode-speed knob of L13-15: on AIT
 *         files A and G it trades a few bytes for nearer matches (v9 NOTES.md)
 *  pllx / pll16 / psoff  extra price of a literal run of 3+ (17+) bytes, of a match at an offset below 16 (unused)
 *  combo  LZMA-style "match, 1-3 literals, rep0" step after the longest match (bits 0-1: literals, bit 2: after every
 *         candidate, bit 3: only in the first 512 positions of the window; L14-15 use 3: -2..-4 KB AIT, -0.2..-0.4%
 *         Silesia for +5..10% encoder instructions) */
typedef struct { u8 cllx, skipk, acc, p24, p16, pfar, farl, pfar2, farl2, pllx, pll16, psoff, combo; } LZ6HC2_o2_prof;
static const LZ6HC2_o2_prof LZ6HC2_O2_PROF[] = {
    /* cllx skipk acc p24 p16 pfar farl pfar2 farl2 pllx pll16 psoff combo */
    { 16, 0, 0, 0, 0, 0, 18, 0, 20, 0, 0, 0, 0 },     /* 0: v8 behaviour (exact pricing, no decode-cost penalties) */
    { 16, 6, 6, 0, 0, 4, 16, 8, 18, 0, 0, 0, 0 },     /* 1: L13 (v9 integ): far matches cost 0.25 byte (>= 64 KiB), 0.75 (>= 256 KiB); skip 6 */
    { 16, 16, 8, 0, 0, 2, 16, 4, 18, 0, 0, 0, 3 },    /* 2: L14 (v9 integ): 0.125 / 0.375 byte, skip 16, acc 8, combo with up to 3 literals */
    { 16, 0, 8, 0, 0, 2, 16, 4, 18, 0, 0, 0, 3 },     /* 3: L15 (v9 integ): as L14, no skip */
};
#define LZ6HC2_O2_NPROF (sizeof LZ6HC2_O2_PROF / sizeof LZ6HC2_O2_PROF[0])

void LZ6HC2_parse_opt2(LZ6HC2_cctx* w, const u8* s, size_t n) {
    const u8* end = s + n; u32 ip = 1, anchor = 0; LZ6HC2_opt* opt = w->opt; LZ6HC2_match* mt = w->mt;
    /* pen: bits 0-5 = per-sequence penalty (1/16 byte), bits 6-11 = decode-cost profile (LZ6HC2_O2_PROF) */
    const LZ6HC2_o2_prof* const pf = &LZ6HC2_O2_PROF[(u32)(w->lv.pen >> 6) < LZ6HC2_O2_NPROF ? w->lv.pen >> 6 : 0];
    const int pen = w->lv.pen & 63; const u32 nice = (u32)w->lv.nice;
    /* extra penalty (1/16 byte) of a 3-byte o8 match: it saves at most one byte, and costs a whole sequence to decode */
    const int32_t pen3 = 4 * w->lv.accel;
    /* decode-cost penalties (1/16 byte), see LZ6HC2_o2_prof */
    const int32_t pllx = LZ6HC2_XK(0, pf->pllx), pll16 = LZ6HC2_XK(1, pf->pll16), pfar = LZ6HC2_XK(2, pf->pfar), psoff = LZ6HC2_XK(4, pf->psoff);
    const u32 farthr = 1u << LZ6HC2_XK(3, pf->farl);
    const int32_t pfar2 = LZ6HC2_XK(10, pf->pfar2); const u32 farthr2 = 1u << LZ6HC2_XK(11, pf->farl2);
    const int32_t cllx = LZ6HC2_XK(5, pf->cllx);
    const int32_t p24 = LZ6HC2_XK(8, pf->p24), p16 = LZ6HC2_XK(9, pf->p16);
#define LZ6HC2_O2_XP(off) (((off) >= farthr ? pfar : 0) + ((off) >= farthr2 ? pfar2 : 0) + ((off) < 16 ? psoff : 0))
    /* skip threshold: a match of at least skipl bytes at a window position stops the search at the positions it covers
     * (except its first and last 16, which are inserted / searched as usual); 0 = off */
    const u32 skipl = LZ6HC2_O2_SKIPL;
    const u32 skipk = (u32)LZ6HC2_XK(6, pf->skipk); const int acc = LZ6HC2_XK(7, pf->acc);
    /* combo (LZMA's "match + literal + rep0"): after the longest match of each candidate (offset o, length e, kind k,
     * price pe at node cur + e), one literal and a rep0 match at o are tried as one step to node cur + e + 1 + rl. The
     * one-path-per-node DP misses it when node cur + e + 1 is reached more cheaply with other reps. The node keeps the
     * first match length in litlen (match nodes have no literal count; the readers mask it). */
    const int combo = LZ6HC2_XK(12, pf->combo);   /* bits 0-1: up to that many literals; bit 2: every match candidate (else the longest match and the reps) */
#define LZ6HC2_O2_COMBO(o, k, e, pe) do { \
        const u32 p1_ = pos + (e) + 1; \
        if ((pe) < LZ6HC2_INF && p1_ + 12 < ilimit && (e) + 6 < lim) { \
            /* bytes p1_.. against p1_ - o: a rep0 of 3+ after q literals needs bytes q-1 .. q+1 of x to be 0 */ \
            const u64 x_ = LZ6HC2_rdle64(s + p1_) ^ LZ6HC2_rdle64(s + p1_ - (o)); u32 q_; \
            for (q_ = 1; q_ <= (u32)(combo & 3); q_++) { \
                if ((x_ >> (8 * (q_ - 1))) & 0xFFFFFFu) continue; \
                { const u32 p2_ = p1_ + q_ - 1; u32 cap_ = lim - (e) - q_; if (cap_ > nice) cap_ = nice; \
                  const u32 rl_ = LZ6HC2_o2_replen(s, p2_, (o), end, cap_); \
                  if (rl_ >= 3) { \
                    const u32 T_ = cur + (e) + q_ + rl_; \
                    const int32_t pr_ = (pe) + 16 * (int32_t)q_ + 16 * (int32_t)LZ6HC2_seqbytes(q_, rl_, LZ6HC2_K_REP0) + pen + LZ6HC2_O2_XP(o); \
                    if (T_ > last) { u32 z_; for (z_ = last + 1; z_ <= T_; z_++) opt[z_].price = LZ6HC2_INF; last = T_; } \
                    if (pr_ < opt[T_].price) { LZ6HC2_opt* t_ = &opt[T_]; t_->price = pr_; t_->mlen = rl_; t_->off = (o); t_->litlen = (e) | (q_ - 1) << 16; \
                        t_->rep0 = (o); t_->rep1 = (k) == LZ6HC2_K_REP0 ? cr1 : cr0; } } } } } } while (0)
    u32 insd = 0;   /* positions below insd were inserted into the tree (or deliberately left out) */
    if (n < 24) return;
    memset(w->ch + (2u << w->lv.clog), 0, sizeof(u32) * LZ6HC2_O2_H3N);
    const u32 ilimit = (u32)(n - 16);
    while (ip < ilimit) {
        u32 r0 = w->rep0, r1 = w->rep1, litlen0 = ip - anchor;
        int nm = LZ6HC2_o2_find(w, s, ip, end, mt); insd = ip + 1;
        u32 rl0 = LZ6HC2_replen(s, ip, r0, end), rl1 = r1 != r0 ? LZ6HC2_replen(s, ip, r1, end) : 0;
        u32 mlong = nm ? mt[nm - 1].len : 0;
        if (!nm && !rl0 && !rl1) {
            if (acc) { u32 st = litlen0 >> acc; ip += 1 + (st < 32 ? st : 32); } else ip++;
            continue;
        }
        /* immediate long match */
        {
            u32 bl = mlong, bo = nm ? mt[nm - 1].off : 0;
            if (rl0 >= bl && rl0) { bl = rl0; bo = r0; }
            if (rl1 > bl) { bl = rl1; bo = r1; }
            if (bl >= nice) {
                LZ6HC2_putseq(w, s, ip, bl, bo);
                LZ6HC2_o2_skip(w, s, ip + 1, ip + bl, end); insd = ip + bl;
                ip += bl; anchor = (u32)w->anchor; continue;
            }
        }
        u32 last = 0;
        opt[0].price = LZ6HC2_o2_llx(litlen0, cllx, pllx, pll16); opt[0].mlen = 0; opt[0].litlen = litlen0; opt[0].rep0 = r0; opt[0].rep1 = r1;
        u32 cur = 0;
        for (;;) {
            /* candidates from cur: reps then matches. opt[cur] is final here. */
            const LZ6HC2_opt* oc = &opt[cur];
            u32 ll = oc->mlen ? 0 : oc->litlen; int32_t base = oc->price - LZ6HC2_o2_llx(ll, cllx, pllx, pll16);
            u32 cr0 = oc->rep0, cr1 = oc->rep1;
            u32 lim = LZ6HC2_OPTN - 1 - cur, rfrom = 0;
            u32 pos = ip + cur;
            if (cur > 0) {
                if (pos >= ilimit) { nm = 0; rl0 = rl1 = 0; }
                else {
                    if (skipk && cur + skipk <= last && opt[cur + 1].price <= oc->price) { nm = 0; rfrom = last - cur + 1; }
                    else if (pos >= insd) { nm = LZ6HC2_o2_find(w, s, pos, end, mt); insd = pos + 1; } else nm = 0;
                    rl0 = LZ6HC2_replen(s, pos, cr0, end); rl1 = cr1 != cr0 ? LZ6HC2_replen(s, pos, cr1, end) : 0;
                }
                u32 bl = nm ? mt[nm - 1].len : 0, bo = nm ? mt[nm - 1].off : 0;
                if (rl0 >= bl && rl0) { bl = rl0; bo = cr0; }
                if (rl1 > bl) { bl = rl1; bo = cr1; }
                if (bl >= nice && bl <= lim) {
                    u32 k = LZ6HC2_kind(bo, ll, cr0, cr1);
                    u32 tp = cur + bl; u32 z;
                    for (z = last + 1; z <= tp; z++) opt[z].price = LZ6HC2_INF;
                    LZ6HC2_opt* t = &opt[tp]; t->price = base + 16 * (int32_t)LZ6HC2_seqbytes(ll, bl, k) + pen; t->mlen = bl; t->off = bo; t->litlen = 0;
                    if (k == LZ6HC2_K_REP0) { t->rep0 = cr0; t->rep1 = cr1; } else if (k == LZ6HC2_K_REP1) { t->rep0 = cr1; t->rep1 = cr0; } else { t->rep0 = bo; t->rep1 = cr0; }
                    last = tp;
                    LZ6HC2_o2_skip(w, s, pos + 1 > insd ? pos + 1 : insd, pos + bl, end); if (insd < pos + bl) insd = pos + bl;
                    break;
                }
            }
            if (skipl && pos >= insd - 1 && pos < ilimit) {
                u32 bl = nm ? mt[nm - 1].len : 0; if (rl0 > bl) bl = rl0; if (rl1 > bl) bl = rl1;
                if (bl > lim) bl = lim;
                if (bl >= skipl && bl > 20) { u32 i, e = pos + 17 < ilimit ? pos + 17 : ilimit; for (i = pos + 1; i < e; i++) LZ6HC2_o2_bt_all(w, s, i, end, 0, 0); insd = pos + bl - 16; }
            }
            if (rl0) { u32 k = LZ6HC2_kind(cr0, ll, cr0, cr1), e = rl0 < lim ? rl0 : lim; int32_t pe = LZ6HC2_o2_relax(opt, cur, &last, LZ6HC2_KD[k].mm > rfrom ? LZ6HC2_KD[k].mm : rfrom, e, cr0, k, base + pen + LZ6HC2_O2_XP(cr0), pen3, ll, cr0, cr1, k == LZ6HC2_K_O24 ? p24 : k == LZ6HC2_K_O16 ? p16 : 0);
                if (combo && e == rl0) LZ6HC2_O2_COMBO(cr0, k, e, pe); }
            if (rl1) { u32 k = LZ6HC2_kind(cr1, ll, cr0, cr1), e = rl1 < lim ? rl1 : lim; int32_t pe = LZ6HC2_o2_relax(opt, cur, &last, LZ6HC2_KD[k].mm > rfrom ? LZ6HC2_KD[k].mm : rfrom, e, cr1, k, base + pen + LZ6HC2_O2_XP(cr1), pen3, ll, cr0, cr1, k == LZ6HC2_K_O24 ? p24 : k == LZ6HC2_K_O16 ? p16 : 0);
                if (combo && e == rl1) LZ6HC2_O2_COMBO(cr1, k, e, pe); }
            {
                u32 L = 3; int i;
                for (i = 0; i < nm; i++) {
                    u32 o = mt[i].off, k = LZ6HC2_kind(o, ll, cr0, cr1), e = mt[i].len < lim ? mt[i].len : lim;
                    if (L < LZ6HC2_KD[k].mm) L = LZ6HC2_KD[k].mm;
                    if (o == cr0 || o == cr1) { L = e + 1; continue; }   /* covered by the rep candidates */
                    if (L <= e) { int32_t pe = LZ6HC2_o2_relax(opt, cur, &last, L, e, o, k, base + pen + LZ6HC2_O2_XP(o), pen3, ll, cr0, cr1, k == LZ6HC2_K_O24 ? p24 : k == LZ6HC2_K_O16 ? p16 : 0);
                        if (combo && e == mt[i].len && (combo & 4 || i == nm - 1)) LZ6HC2_O2_COMBO(o, k, e, pe);
                        L = e + 1; }
                }
            }
            /* advance */
            cur++;
            if (cur > last) break;
            {
                const u32 nl = (opt[cur - 1].mlen ? 0 : opt[cur - 1].litlen) + 1; int32_t pl = opt[cur - 1].price + 16 + LZ6HC2_o2_llx(nl, cllx, pllx, pll16) - LZ6HC2_o2_llx(nl - 1, cllx, pllx, pll16);
                if (pl < opt[cur].price) {
                    LZ6HC2_opt* t = &opt[cur]; const LZ6HC2_opt* f = &opt[cur - 1];
                    t->price = pl; t->mlen = 0; t->litlen = nl; t->rep0 = f->rep0; t->rep1 = f->rep1;
                }
            }
            if (cur == last) break;
        }
        if (last == 0) { ip++; continue; }   /* nothing usable here */
        /* backtrack from last, then emit in order */
        {
            u32 p = last, ns = 0;
            u32* bs_pos = w->bsp; u32* bs_len = bs_pos + LZ6HC2_OPTN + 1; u32* bs_off = bs_len + LZ6HC2_OPTN + 1;
            while (p > 0) {
                if (opt[p].mlen) {
                    const u32 ml = opt[p].mlen, c = opt[p].litlen, o = opt[p].off;
                    bs_pos[ns] = p - ml; bs_len[ns] = ml; bs_off[ns] = o; ns++; p -= ml;
                    if (c) { const u32 e = c & 0xFFFF; p -= 1 + (c >> 16) + e; bs_pos[ns] = p; bs_len[ns] = e; bs_off[ns] = o; ns++; }   /* combo: match, literal(s), rep0 */
                }
                else p--;
            }
            while (ns-- > 0) LZ6HC2_putseq(w, s, ip + bs_pos[ns], bs_len[ns], bs_off[ns]);
            anchor = (u32)w->anchor;
            ip += last;
        }
    }
}
