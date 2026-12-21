/* lz6rcopt.h: included by lz6seq.c only (after the adaptive block's coder).
 *
 * Level 15's own adaptive block: an LZMA-style optimal parse coded straight into the block. The parse is priced with
 * the model the coder holds at that point (prices follow the coded stream: every symbol is coded as soon as the parse
 * of its stretch is decided, and the next stretch is priced with the updated model), state-dependent (12 states,
 * matched literals after a match, rep0 of one byte, rep1-3 by state), with matches of 2 bytes and the composites
 * literal + rep0, rep + literal + rep0 and match + literal + rep0. The algorithm is the one of the LZMA SDK's encoder
 * (LzmaEnc.c, public domain): a binary-tree match finder with exact 2- and 3-byte heads, and an optimum over up to
 * RO_NUM_OPTS positions. Everything is integer and deterministic; no state outside the ro_t of the call.
 * The stream is a plain adaptive block (lz6_Seq_format.md, "Adaptive blocks"): every 2.2 decoder reads it.
 * Distances stay below 2^25 (the seq window). */

#define RO_NUM_OPTS 4096u
#define RO_INF 0x3FFFFFFFu
#define RO_FULL_DIST 128u
#define RO_LIT 0xFFFFFFFFu
#define RO_WIN_LOG 25
#define RO_H2_LOG 16
#define RO_H3_LOG 18
#define RO_LEN_REFRESH 8      /* a posState's length prices: every 8 lengths coded with it */
#define RO_DIST_REFRESH 4     /* slot and short distance prices: every 4 new distances (when the parse catches up) */
#define RO_ALIGN_REFRESH 1
#define RO_MATCH_BIAS 8       /* 1/16 bit added to a new distance in the parse: AIT -0.04%, Silesia -0.01% */
#ifndef RO_PICK_MAIN
#define RO_PICK_MAIN 1        /* the whole block: props picked on the parse of the first props, coded when new */
#endif
#ifndef RO_PICK_LANE
#define RO_PICK_LANE 1        /* the same for the lanes of plane blocks */
#endif

typedef struct {
    uint32_t price;
    uint32_t posPrev, posPrev2;
    uint32_t backPrev, backPrev2;   /* RO_LIT, 0..3 = rep, 4 + d = match of distance d + 1 */
    uint32_t backs[4];
    uint8_t state, prev1IsChar, prev2;
} ro_opt_t;

/* the non-literal ops of a parse, as coded: pos, len, back (0..3 = rep, 4 + d = match of distance d + 1) */
typedef struct { uint32_t* v; size_t n, cap; int err; } ro_rec_t;
static void ro_rec_push(ro_rec_t* q, uint32_t pos, uint32_t len, uint32_t back)
{
    if (q->err) return;
    if (q->n + 3 > q->cap) {
        const size_t nc = q->cap ? q->cap * 2 : 3 * 4096;
        uint32_t* const nv = (uint32_t*)realloc(q->v, nc * sizeof(uint32_t));
        if (!nv) { q->err = 1; return; }
        q->v = nv; q->cap = nc;
    }
    q->v[q->n++] = pos; q->v[q->n++] = len; q->v[q->n++] = back;
}

typedef struct {
    const uint8_t* src;
    size_t n;
    ro_rec_t* rec;
    /* match finder */
    uint32_t *son, *h4, *h3, *h2;
    uint32_t cyc, cpos, h4log, cut, nice;
    size_t mfpos;
    /* coder state */
    rc_model_t m;
    rc_props_t pr;
    unsigned pbm, lpm, state;
    uint32_t reps[4];
    /* prices (1/16 bit) */
    uint32_t lmp[16][RC_LEN_MAX - 1], lrp[16][RC_LEN_MAX - 1];
    unsigned lmc[16], lrc[16];
    uint32_t slotp[4][64], distp[4][RO_FULL_DIST], alignp[16];
    uint32_t ptab[RC_ONE + 1];
    unsigned pshift;
    int litbias, matchbias, repbias;
    unsigned matchCount, alignCount, lenRef, distRef, alignRef;
    /* optimum */
    uint32_t matches[2 * (RC_LEN_MAX + 8)];
    unsigned numPairs, longestLen, longestFound, optEnd, optCur;
    size_t addOff;
    ro_opt_t opt[RO_NUM_OPTS + 1];
} ro_t;

#define RO_LIT_NEXT(s) ((s) < 4 ? 0u : (s) < 10 ? (s) - 3u : (s) - 6u)
#define RO_MATCH_NEXT(s) ((s) < 7 ? 7u : 10u)
#define RO_REP_NEXT(s) ((s) < 7 ? 8u : 11u)
#define RO_SREP_NEXT(s) ((s) < 7 ? 9u : 11u)
#define RO_LITCTX(r, q) ((r)->m.lit + 0x300 * ((((unsigned)(q) & (r)->lpm) << (r)->pr.lc) + ((q) ? (unsigned)(r)->src[(q) - 1] >> (8 - (r)->pr.lc) : 0u)))

/* ---------- match finder: binary tree over 4-byte hashes, exact 2-byte heads, verified 3-byte heads ---------- */
static inline uint32_t ro_rd32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
/* the length of the common prefix of a and b from len on, at most lim (8 bytes at a time) */
static inline unsigned ro_extend(const uint8_t* a, const uint8_t* b, unsigned len, unsigned lim)
{
    while (len + 8 <= lim) {
        uint64_t x, y;
        memcpy(&x, a + len, 8); memcpy(&y, b + len, 8);
        const uint64_t v = x ^ y;
        if (v) {
#if (defined(__GNUC__) || defined(__clang__)) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
            return len + ((unsigned)__builtin_ctzll(v) >> 3);
#endif
            while (a[len] == b[len]) len++;
            return len;
        }
        len += 8;
    }
    while (len < lim && a[len] == b[len]) len++;
    return len;
}
static inline uint32_t ro_hash3(const uint8_t* p) { return (((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16)) * 2654435761u) >> (32 - RO_H3_LOG); }
static inline uint32_t ro_hash4(const uint8_t* p, unsigned lg) { return (((uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24)) * 2654435761u) >> (32 - lg); }

/* insert the position at r->mfpos into the tree; with d, append the matches longer than maxLen (len, dist - 1) */
static unsigned ro_bt(ro_t* r, unsigned lenLimit, uint32_t curMatch, uint32_t* d, unsigned maxLen)
{
    const uint8_t* const cur = r->src + r->mfpos;
    const uint32_t pos1 = (uint32_t)r->mfpos + 1, cyc = r->cyc, cpos = r->cpos;
    uint32_t* ptr0 = r->son + ((size_t)cpos << 1) + 1;
    uint32_t* ptr1 = r->son + ((size_t)cpos << 1);
    unsigned len0 = 0, len1 = 0, cut = r->cut, cnt = 0;
    for (;;) {
        const uint32_t delta = pos1 - curMatch;
        if (curMatch == 0 || cut-- == 0 || delta >= cyc) { *ptr0 = *ptr1 = 0; return cnt; }
        uint32_t* const pair = r->son + ((size_t)(cpos - delta + (delta > cpos ? cyc : 0)) << 1);
        const uint8_t* const pb = cur - delta;
        unsigned len = len0 < len1 ? len0 : len1;
        if (pb[len] == cur[len]) {
            len = ro_extend(pb, cur, len + 1, lenLimit);
            if (d && maxLen < len) { maxLen = len; d[cnt++] = len; d[cnt++] = delta - 1; }
            if (len == lenLimit) { *ptr1 = pair[0]; *ptr0 = pair[1]; return cnt; }
        }
        if (pb[len] < cur[len]) { *ptr1 = curMatch; ptr1 = pair + 1; curMatch = *ptr1; len1 = len; }
        else { *ptr0 = curMatch; ptr0 = pair; curMatch = *ptr0; len0 = len; }
    }
}

static inline void ro_mfnext(ro_t* r) { r->mfpos++; if (++r->cpos == r->cyc) r->cpos = 0; }

/* the matches at r->mfpos (pairs len, dist - 1, lengths increasing), then moves on; returns the number of uint32 */
static unsigned ro_find(ro_t* r, uint32_t* d, int collect)
{
    const size_t avail = r->n - r->mfpos;
    if (avail < 4) { ro_mfnext(r); return 0; }
    const unsigned lenLimit = avail < r->nice ? (unsigned)avail : r->nice;
    const uint8_t* const cur = r->src + r->mfpos;
    const uint32_t pos1 = (uint32_t)r->mfpos + 1;
    const uint32_t i2 = (uint32_t)cur[0] | ((uint32_t)cur[1] << 8), i3 = ro_hash3(cur), i4 = ro_hash4(cur, r->h4log);
    const uint32_t c2 = r->h2[i2], c3 = r->h3[i3], c4 = r->h4[i4];
    r->h2[i2] = pos1; r->h3[i3] = pos1; r->h4[i4] = pos1;
    unsigned cnt = 0, maxLen = 1;
    if (!collect) { ro_bt(r, lenLimit, c4, NULL, 0); ro_mfnext(r); return 0; }
    uint32_t d2 = 0;
    if (c2) {
        d2 = pos1 - c2;
        if (d2 < r->cyc) {
            const uint8_t* const pb = cur - d2;
            unsigned len = 2;
            len = ro_extend(pb, cur, len, lenLimit);
            maxLen = len; d[0] = len; d[1] = d2 - 1; cnt = 2;
        } else d2 = 0;
    }
    if (c3) {
        const uint32_t d3 = pos1 - c3;
        if (d3 < r->cyc && d3 != d2) {
            const uint8_t* const pb = cur - d3;
            if (pb[0] == cur[0] && pb[1] == cur[1] && pb[2] == cur[2]) {
                unsigned len = 3;
                len = ro_extend(pb, cur, len, lenLimit);
                if (len > maxLen) { maxLen = len; d[cnt] = len; d[cnt + 1] = d3 - 1; cnt += 2; }
            }
        }
    }
    if (maxLen >= lenLimit) { ro_bt(r, lenLimit, c4, NULL, 0); ro_mfnext(r); return cnt; }
    cnt += ro_bt(r, lenLimit, c4, d + cnt, maxLen < 3 ? 3 : maxLen);
    ro_mfnext(r);
    return cnt;
}

/* ---------- prices ----------
 * -log2(p / 2048) in 1/2^pshift bit for every 11-bit probability, by integer squaring (no FPU: every build the same) */
static void ro_ptab_init(ro_t* r, unsigned shift)
{
    r->pshift = shift;
    for (unsigned p = 1; p < RC_ONE; p++) {
        unsigned e = 31u - (unsigned)__builtin_clz(p);           /* p = 2^e * m, m in [1, 2) */
        uint64_t m = ((uint64_t)p << 30) >> e;                    /* Q30 */
        uint32_t frac = 0;
        for (unsigned i = 0; i < shift + 2; i++) {                /* two guard bits */
            m = (m * m) >> 30;
            frac <<= 1;
            if (m >= ((uint64_t)2 << 30)) { m >>= 1; frac |= 1; }
        }
        const uint32_t lg = (e << (shift + 2)) + frac;            /* log2(p) in 1/2^(shift+2) */
        const uint32_t v = ((RC_NB << (shift + 2)) - lg + 2) >> 2;
        r->ptab[p] = v;
    }
    r->ptab[0] = r->ptab[1];
    r->ptab[RC_ONE] = 0;
}
#define ro_pr(r, p, b) ((r)->ptab[(b) ? RC_ONE - (p) : (p)])
static inline unsigned ro_ptree(const ro_t* r, const rcp_t* p, int nb, unsigned s) { unsigned m = 1, c = 0; for (int i = nb - 1; i >= 0; i--) { const int b = (s >> i) & 1; c += ro_pr(r, p[m], b); m = (m << 1) | (unsigned)b; } return c; }
static inline unsigned ro_prtree(const ro_t* r, const rcp_t* p, int nb, unsigned s) { unsigned m = 1, c = 0; for (int i = 0; i < nb; i++) { const int b = s & 1; s >>= 1; c += ro_pr(r, p[m], b); m = (m << 1) | (unsigned)b; } return c; }
static inline unsigned ro_plit(const ro_t* r, const rcp_t* pr, unsigned sym, int matched, unsigned mb)
{
    unsigned c = 0;
    if (!matched) return ro_ptree(r, pr, 8, sym);
    unsigned offs = 0x100;
    sym |= 0x100;
    do {
        mb <<= 1;
        const unsigned mbit = mb & offs, idx = offs + mbit + (sym >> 8);
        const int b = (sym >> 7) & 1;
        sym <<= 1;
        c += ro_pr(r, pr[idx], b);
        offs &= ~(mb ^ sym);
    } while (sym < 0x10000);
    return c;
}

static void ro_lentab(const ro_t* r, const rc_lenc_t* c, unsigned ps, uint32_t* out)
{
    const uint32_t a = ro_pr(r, c->choice, 0), b = ro_pr(r, c->choice, 1) + ro_pr(r, c->choice2, 0), h = ro_pr(r, c->choice, 1) + ro_pr(r, c->choice2, 1);
    for (unsigned i = 0; i < 8; i++) out[i] = a + ro_ptree(r, c->low[ps], 3, i);
    for (unsigned i = 0; i < 8; i++) out[8 + i] = b + ro_ptree(r, c->mid[ps], 3, i);
    for (unsigned i = 0; i < RC_LEN_MAX - 1 - 16; i++) out[16 + i] = h + ro_ptree(r, c->high, 8, i);
}
static void ro_distprices(ro_t* r)
{
    uint32_t tmp[RO_FULL_DIST];
    for (uint32_t i = 4; i < RO_FULL_DIST; i++) {
        const unsigned sl = rc_dslot(i), fb = (sl >> 1) - 1;
        const uint32_t base = (2u | (sl & 1)) << fb;
        tmp[i] = ro_prtree(r, r->m.spec + base - sl - 1, (int)fb, i - base);
    }
    for (unsigned lps = 0; lps < 4; lps++) {
        for (unsigned sl = 0; sl < 2 * RO_WIN_LOG; sl++) {
            uint32_t p = ro_ptree(r, r->m.slot[lps], 6, sl);
            if (sl >= 14) p += (((sl >> 1) - 1) - 4) << r->pshift;
            r->slotp[lps][sl] = p;
        }
        for (uint32_t i = 0; i < 4; i++) r->distp[lps][i] = r->slotp[lps][i];
        for (uint32_t i = 4; i < RO_FULL_DIST; i++) r->distp[lps][i] = r->slotp[lps][rc_dslot(i)] + tmp[i];
    }
    r->matchCount = 0;
}
static void ro_alignprices(ro_t* r) { for (unsigned i = 0; i < 16; i++) r->alignp[i] = ro_prtree(r, r->m.align, 4, i); r->alignCount = 0; }
static inline uint32_t ro_dprice(const ro_t* r, uint32_t d, unsigned len)
{
    const unsigned lps = len - 2 < 3 ? len - 2 : 3;
    if (d < RO_FULL_DIST) return r->distp[lps][d];
    return r->slotp[lps][rc_dslot(d)] + r->alignp[d & 15];
}
static inline uint32_t ro_litprice(const ro_t* r, size_t pos, unsigned st, unsigned mb, unsigned cb)
{
    const rcp_t* const probs = RO_LITCTX(r, pos);
    return st < 7 ? ro_ptree(r, probs, 8, cb) : ro_plit(r, probs, cb, 1, mb);
}
static inline uint32_t ro_rep1price(const ro_t* r, unsigned st, unsigned ps) { return ro_pr(r, r->m.isRepG0[st], 0) + ro_pr(r, r->m.isRep0Long[st][ps], 0); }
static inline uint32_t ro_purerep(const ro_t* r, unsigned ri, unsigned st, unsigned ps)
{
    if (ri == 0) return ro_pr(r, r->m.isRepG0[st], 0) + ro_pr(r, r->m.isRep0Long[st][ps], 1);
    uint32_t p = ro_pr(r, r->m.isRepG0[st], 1);
    if (ri == 1) return p + ro_pr(r, r->m.isRepG1[st], 0);
    return p + ro_pr(r, r->m.isRepG1[st], 1) + ro_pr(r, r->m.isRepG2[st], (int)ri - 2);
}

/* ---------- the optimum ---------- */
static unsigned ro_readmd(ro_t* r, unsigned* np)
{
    const size_t at = r->mfpos;
    const unsigned c = ro_find(r, r->matches, 1);
    r->addOff++;
    *np = c;
    if (!c) return 0;
    unsigned len = r->matches[c - 2];
    if (len == r->nice) {
        const size_t av = r->n - at;
        const unsigned lim = av < RC_LEN_MAX ? (unsigned)av : RC_LEN_MAX;
        const uint8_t* const p = r->src + at;
        const uint8_t* const q = p - r->matches[c - 1] - 1;
        len = ro_extend(p, q, len, lim);
    }
    return len;
}
static void ro_skip(ro_t* r, unsigned num) { r->addOff += num; while (num--) ro_find(r, NULL, 0); }

static unsigned ro_backward(ro_t* r, uint32_t* backRes, unsigned cur)
{
    ro_opt_t* const opt = r->opt;
    unsigned posMem = opt[cur].posPrev;
    uint32_t backMem = opt[cur].backPrev;
    r->optEnd = cur;
    do {
        if (opt[cur].prev1IsChar) {
            opt[posMem].backPrev = RO_LIT; opt[posMem].prev1IsChar = 0;
            opt[posMem].posPrev = posMem - 1;
            if (opt[cur].prev2) {
                opt[posMem - 1].prev1IsChar = 0;
                opt[posMem - 1].posPrev = opt[cur].posPrev2;
                opt[posMem - 1].backPrev = opt[cur].backPrev2;
            }
        }
        const unsigned posPrev = posMem;
        const uint32_t backCur = backMem;
        backMem = opt[posPrev].backPrev;
        posMem = opt[posPrev].posPrev;
        opt[posPrev].backPrev = backCur;
        opt[posPrev].posPrev = cur;
        cur = posPrev;
    } while (cur != 0);
    *backRes = opt[0].backPrev;
    r->optCur = opt[0].posPrev;
    return r->optCur;
}

#define RO_SETPRICE(o, pr_, pp_, bp_) do { (o)->price = (pr_); (o)->posPrev = (pp_); (o)->backPrev = (bp_); (o)->prev1IsChar = 0; } while (0)

static unsigned ro_optimum(ro_t* r, size_t position, uint32_t* backRes)
{
    ro_opt_t* const opt = r->opt;
    if (r->optEnd != r->optCur) {
        const ro_opt_t* const o = &opt[r->optCur];
        const unsigned len = o->posPrev - r->optCur;
        *backRes = o->backPrev;
        r->optCur = o->posPrev;
        return len;
    }
    r->optCur = r->optEnd = 0;
    unsigned mainLen, numPairs;
    if (!r->longestFound) mainLen = ro_readmd(r, &numPairs);
    else { mainLen = r->longestLen; numPairs = r->numPairs; r->longestFound = 0; }
    const uint32_t* const matches = r->matches;
    const uint8_t* data = r->src + position;
    const size_t availAll = r->n - position;
    unsigned numAvail = availAll < RC_LEN_MAX ? (unsigned)availAll : RC_LEN_MAX;
    const unsigned nice = r->nice;
    if (numAvail < 2) { *backRes = RO_LIT; return 1; }
    unsigned repLens[4], repMax = 0;
    for (unsigned i = 0; i < 4; i++) {
        const uint8_t* const d2 = data - r->reps[i] - 1;
        if (data[0] != d2[0] || data[1] != d2[1]) { repLens[i] = 0; continue; }
        unsigned len = 2;
        len = ro_extend(data, d2, len, numAvail);
        repLens[i] = len;
        if (len > repLens[repMax]) repMax = i;
    }
    if (repLens[repMax] >= nice) { *backRes = repMax; const unsigned len = repLens[repMax]; ro_skip(r, len - 1); return len; }
    if (mainLen >= nice) { *backRes = matches[numPairs - 1] + 4; ro_skip(r, mainLen - 1); return mainLen; }
    unsigned st = r->state;
    const unsigned curByte = data[0], matchByte = data[-(ptrdiff_t)r->reps[0] - 1];
    if (mainLen < 2 && curByte != matchByte && repLens[repMax] < 2) { *backRes = RO_LIT; return 1; }
    opt[0].state = (uint8_t)st;
    unsigned ps = (unsigned)position & r->pbm;
    opt[1].price = ro_pr(r, r->m.isMatch[st][ps], 0) + ro_litprice(r, position, st, matchByte, curByte) + r->litbias;
    opt[1].backPrev = RO_LIT; opt[1].prev1IsChar = 0;
    uint32_t matchPrice = ro_pr(r, r->m.isMatch[st][ps], 1);
    uint32_t repMatchPrice = matchPrice + ro_pr(r, r->m.isRep[st], 1);
    if (matchByte == curByte) {
        const uint32_t sp = repMatchPrice + ro_rep1price(r, st, ps);
        if (sp <= opt[1].price) { opt[1].price = sp; opt[1].backPrev = 0; opt[1].prev1IsChar = 0; }
    }
    unsigned lenEnd = mainLen >= repLens[repMax] ? mainLen : repLens[repMax];
    if (lenEnd < 2) { *backRes = opt[1].backPrev; return 1; }
    opt[1].posPrev = 0;
    for (unsigned i = 0; i < 4; i++) opt[0].backs[i] = r->reps[i];
    for (unsigned len = lenEnd; len >= 2; len--) opt[len].price = RO_INF;
    for (unsigned i = 0; i < 4; i++) {
        unsigned repLen = repLens[i];
        if (repLen < 2) continue;
        const uint32_t price = repMatchPrice + ro_purerep(r, i, st, ps);
        do {
            const uint32_t c = price + r->lrp[ps][repLen - 2];
            ro_opt_t* const o = &opt[repLen];
            if (c < o->price) RO_SETPRICE(o, c, 0, i);
        } while (--repLen >= 2);
    }
    {
        const uint32_t normalMatchPrice = matchPrice + ro_pr(r, r->m.isRep[st], 0) + r->matchbias;
        unsigned len = repLens[0] >= 2 ? repLens[0] + 1 : 2;
        if (len <= mainLen) {
            unsigned offs = 0;
            while (len > matches[offs]) offs += 2;
            for (;; len++) {
                const uint32_t dist = matches[offs + 1];
                const uint32_t c = normalMatchPrice + r->lmp[ps][len - 2] + ro_dprice(r, dist, len);
                ro_opt_t* const o = &opt[len];
                if (c < o->price) RO_SETPRICE(o, c, 0, dist + 4);
                if (len == matches[offs]) { offs += 2; if (offs == numPairs) break; }
            }
        }
    }
    unsigned cur = 0;
    for (;;) {
        cur++;
        if (cur == lenEnd) return ro_backward(r, backRes, cur);
        unsigned newLen = ro_readmd(r, &numPairs);
        if (newLen >= nice) { r->numPairs = numPairs; r->longestLen = newLen; r->longestFound = 1; return ro_backward(r, backRes, cur); }
        const size_t pos = position + cur;
        ro_opt_t* const curOpt = &opt[cur];
        unsigned posPrev = curOpt->posPrev;
        uint32_t reps[4];
        if (curOpt->prev1IsChar) {
            posPrev--;
            if (curOpt->prev2) {
                st = opt[curOpt->posPrev2].state;
                st = curOpt->backPrev2 < 4 ? RO_REP_NEXT(st) : RO_MATCH_NEXT(st);
            } else st = opt[posPrev].state;
            st = RO_LIT_NEXT(st);
        } else st = opt[posPrev].state;
        if (posPrev == cur - 1) {
            st = curOpt->backPrev == 0 ? RO_SREP_NEXT(st) : RO_LIT_NEXT(st);
            for (unsigned i = 0; i < 4; i++) reps[i] = opt[cur - 1].backs[i];
        } else {
            uint32_t b;
            if (curOpt->prev1IsChar && curOpt->prev2) { posPrev = curOpt->posPrev2; b = curOpt->backPrev2; st = RO_REP_NEXT(st); }
            else { b = curOpt->backPrev; st = b < 4 ? RO_REP_NEXT(st) : RO_MATCH_NEXT(st); }
            const ro_opt_t* const prevOpt = &opt[posPrev];
            if (b < 4) {
                unsigned i;
                reps[0] = prevOpt->backs[b];
                for (i = 1; i <= b; i++) reps[i] = prevOpt->backs[i - 1];
                for (; i < 4; i++) reps[i] = prevOpt->backs[i];
            } else {
                reps[0] = b - 4;
                for (unsigned i = 1; i < 4; i++) reps[i] = prevOpt->backs[i - 1];
            }
        }
        curOpt->state = (uint8_t)st;
        for (unsigned i = 0; i < 4; i++) curOpt->backs[i] = reps[i];
        const uint32_t curPrice = curOpt->price;
        int nextIsChar = 0;
        data = r->src + pos;
        const unsigned cb = data[0], mb = data[-(ptrdiff_t)reps[0] - 1];
        ps = (unsigned)pos & r->pbm;
        const uint32_t curAnd1Price = curPrice + ro_pr(r, r->m.isMatch[st][ps], 0) + ro_litprice(r, pos, st, mb, cb) + r->litbias;
        ro_opt_t* const nextOpt = &opt[cur + 1];
        if (curAnd1Price < nextOpt->price) {
            nextOpt->price = curAnd1Price; nextOpt->posPrev = cur; nextOpt->backPrev = RO_LIT; nextOpt->prev1IsChar = 0;
            nextIsChar = 1;
        }
        matchPrice = curPrice + ro_pr(r, r->m.isMatch[st][ps], 1);
        repMatchPrice = matchPrice + ro_pr(r, r->m.isRep[st], 1);
        if (mb == cb && !(nextOpt->posPrev < cur && nextOpt->backPrev == 0)) {
            const uint32_t sp = repMatchPrice + ro_rep1price(r, st, ps);
            if (sp <= nextOpt->price) {
                nextOpt->price = sp; nextOpt->posPrev = cur; nextOpt->backPrev = 0; nextOpt->prev1IsChar = 0;
                nextIsChar = 1;
            }
        }
        const size_t avl = r->n - pos;
        const unsigned numAvailFull = avl < RO_NUM_OPTS - 1 - cur ? (unsigned)avl : RO_NUM_OPTS - 1 - cur;
        if (numAvailFull < 2) continue;
        numAvail = numAvailFull < nice ? numAvailFull : nice;
        if (!nextIsChar && mb != cb) {   /* literal + rep0 */
            const unsigned t = numAvailFull - 1 < nice ? numAvailFull - 1 : nice;
            const uint8_t* const d1 = data + 1;
            const uint8_t* const d2 = d1 - reps[0] - 1;
            unsigned lenTest2 = 0;
            lenTest2 = ro_extend(d1, d2, lenTest2, t);
            if (lenTest2 >= 2) {
                const unsigned st2 = RO_LIT_NEXT(st), psn = (unsigned)(pos + 1) & r->pbm;
                const uint32_t nrm = curAnd1Price + ro_pr(r, r->m.isMatch[st2][psn], 1) + ro_pr(r, r->m.isRep[st2], 1);
                const unsigned offset = cur + 1 + lenTest2;
                while (lenEnd < offset) opt[++lenEnd].price = RO_INF;
                const uint32_t c = nrm + r->lrp[psn][lenTest2 - 2] + ro_purerep(r, 0, st2, psn);
                ro_opt_t* const o = &opt[offset];
                if (c < o->price) { o->price = c; o->posPrev = cur + 1; o->backPrev = 0; o->prev1IsChar = 1; o->prev2 = 0; }
            }
        }
        unsigned startLen = 2;
        for (unsigned ri = 0; ri < 4; ri++) {
            const uint8_t* const d2 = data - reps[ri] - 1;
            if (data[0] != d2[0] || data[1] != d2[1]) continue;
            unsigned lenTest = 2;
            lenTest = ro_extend(data, d2, lenTest, numAvail);
            while (lenEnd < cur + lenTest) opt[++lenEnd].price = RO_INF;
            const unsigned lenTestTemp = lenTest;
            const uint32_t price = repMatchPrice + ro_purerep(r, ri, st, ps);
            do {
                const uint32_t c = price + r->lrp[ps][lenTest - 2];
                ro_opt_t* const o = &opt[cur + lenTest];
                if (c < o->price) RO_SETPRICE(o, c, cur, ri);
            } while (--lenTest >= 2);
            lenTest = lenTestTemp;
            if (ri == 0) startLen = lenTest + 1;
            {   /* rep + literal + rep0 */
                unsigned lenTest2 = lenTest + 1;
                const unsigned limit = lenTest2 + nice < numAvailFull ? lenTest2 + nice : numAvailFull;
                lenTest2 = ro_extend(data, d2, lenTest2, limit);
                lenTest2 -= lenTest + 1;
                if (lenTest2 >= 2) {
                    unsigned st2 = RO_REP_NEXT(st), psn = (unsigned)(pos + lenTest) & r->pbm;
                    const uint32_t c1 = price + r->lrp[ps][lenTest - 2] + ro_pr(r, r->m.isMatch[st2][psn], 0) +
                                        ro_litprice(r, pos + lenTest, st2, d2[lenTest], data[lenTest]);
                    st2 = RO_LIT_NEXT(st2);
                    psn = (unsigned)(pos + lenTest + 1) & r->pbm;
                    const uint32_t nrm = c1 + ro_pr(r, r->m.isMatch[st2][psn], 1) + ro_pr(r, r->m.isRep[st2], 1);
                    const unsigned offset = cur + lenTest + 1 + lenTest2;
                    while (lenEnd < offset) opt[++lenEnd].price = RO_INF;
                    const uint32_t c = nrm + r->lrp[psn][lenTest2 - 2] + ro_purerep(r, 0, st2, psn);
                    ro_opt_t* const o = &opt[offset];
                    if (c < o->price) {
                        o->price = c; o->posPrev = cur + lenTest + 1; o->backPrev = 0; o->prev1IsChar = 1; o->prev2 = 1;
                        o->posPrev2 = cur; o->backPrev2 = ri;
                    }
                }
            }
        }
        if (newLen > numAvail) {
            newLen = numAvail;
            for (numPairs = 0; newLen > r->matches[numPairs]; numPairs += 2) { }
            r->matches[numPairs] = newLen;
            numPairs += 2;
        }
        if (newLen >= startLen) {
            const uint32_t normalMatchPrice = matchPrice + ro_pr(r, r->m.isRep[st], 0) + r->matchbias;
            while (lenEnd < cur + newLen) opt[++lenEnd].price = RO_INF;
            unsigned offs = 0;
            while (startLen > matches[offs]) offs += 2;
            uint32_t curBack = matches[offs + 1];
            for (unsigned lenTest = startLen;; lenTest++) {
                const uint32_t c = normalMatchPrice + r->lmp[ps][lenTest - 2] + ro_dprice(r, curBack, lenTest);
                ro_opt_t* const o = &opt[cur + lenTest];
                if (c < o->price) RO_SETPRICE(o, c, cur, curBack + 4);
                if (lenTest == matches[offs]) {   /* match + literal + rep0 */
                    const uint8_t* const d2 = data - curBack - 1;
                    unsigned lenTest2 = lenTest + 1;
                    const unsigned limit = lenTest2 + nice < numAvailFull ? lenTest2 + nice : numAvailFull;
                    lenTest2 = ro_extend(data, d2, lenTest2, limit);
                    lenTest2 -= lenTest + 1;
                    if (lenTest2 >= 2) {
                        unsigned st2 = RO_MATCH_NEXT(st), psn = (unsigned)(pos + lenTest) & r->pbm;
                        const uint32_t c1 = c + ro_pr(r, r->m.isMatch[st2][psn], 0) + ro_litprice(r, pos + lenTest, st2, d2[lenTest], data[lenTest]);
                        st2 = RO_LIT_NEXT(st2);
                        psn = (psn + 1) & r->pbm;
                        const uint32_t nrm = c1 + ro_pr(r, r->m.isMatch[st2][psn], 1) + ro_pr(r, r->m.isRep[st2], 1);
                        const unsigned offset = cur + lenTest + 1 + lenTest2;
                        while (lenEnd < offset) opt[++lenEnd].price = RO_INF;
                        const uint32_t c2 = nrm + r->lrp[psn][lenTest2 - 2] + ro_purerep(r, 0, st2, psn);
                        ro_opt_t* const o2 = &opt[offset];
                        if (c2 < o2->price) {
                            o2->price = c2; o2->posPrev = cur + lenTest + 1; o2->backPrev = 0; o2->prev1IsChar = 1; o2->prev2 = 1;
                            o2->posPrev2 = cur; o2->backPrev2 = curBack + 4;
                        }
                    }
                    offs += 2;
                    if (offs == numPairs) break;
                    curBack = matches[offs + 1];
                }
            }
        }
    }
}

/* ---------- coding ---------- */
static void ro_elit(ro_t* r, rc_enc_t* e, size_t pos)
{
    const unsigned ps = (unsigned)pos & r->pbm;
    rc_ebit(e, &r->m.isMatch[r->state][ps], 0);
    rcp_t* const lp = RO_LITCTX(r, pos);
    unsigned sym = r->src[pos];
    if (r->state < 7) rc_etree(e, lp, 8, sym);
    else {
        unsigned offs = 0x100, mbb = r->src[pos - r->reps[0] - 1];
        sym |= 0x100;
        do {
            mbb <<= 1;
            const unsigned mbit = mbb & offs, idx = offs + mbit + (sym >> 8);
            const int bit = (sym >> 7) & 1;
            sym <<= 1;
            rc_ebit(e, &lp[idx], bit);
            offs &= ~(mbb ^ sym);
        } while (sym < 0x10000);
    }
    r->state = RO_LIT_NEXT(r->state);
}
static void ro_elen(ro_t* r, rc_enc_t* e, int rep, unsigned len, unsigned ps)
{
    rc_elen(e, rep ? &r->m.lr : &r->m.lm, len, ps);
    unsigned* const cnt = rep ? &r->lrc[ps] : &r->lmc[ps];
    if (--*cnt == 0) { ro_lentab(r, rep ? &r->m.lr : &r->m.lm, ps, rep ? r->lrp[ps] : r->lmp[ps]); *cnt = r->lenRef; }
}
static void ro_encode_one(ro_t* r, rc_enc_t* e, size_t pos, unsigned len, uint32_t back)
{
    const unsigned ps = (unsigned)pos & r->pbm;
    if (back == RO_LIT) { ro_elit(r, e, pos); return; }
    if (r->rec) ro_rec_push(r->rec, (uint32_t)pos, len, back);
    const unsigned st = r->state;
    rc_ebit(e, &r->m.isMatch[st][ps], 1);
    if (back < 4) {
        rc_ebit(e, &r->m.isRep[st], 1);
        if (back == 0) {
            rc_ebit(e, &r->m.isRepG0[st], 0);
            rc_ebit(e, &r->m.isRep0Long[st][ps], len != 1);
        } else {
            const uint32_t d = r->reps[back];
            rc_ebit(e, &r->m.isRepG0[st], 1);
            if (back == 1) rc_ebit(e, &r->m.isRepG1[st], 0);
            else { rc_ebit(e, &r->m.isRepG1[st], 1); rc_ebit(e, &r->m.isRepG2[st], (int)back - 2); }
            for (unsigned k = back; k > 0; k--) r->reps[k] = r->reps[k - 1];
            r->reps[0] = d;
        }
        if (len == 1) r->state = RO_SREP_NEXT(st);
        else { ro_elen(r, e, 1, len, ps); r->state = RO_REP_NEXT(st); }
        return;
    }
    const uint32_t d = back - 4;
    rc_ebit(e, &r->m.isRep[st], 0);
    ro_elen(r, e, 0, len, ps);
    const unsigned sl = rc_dslot(d);
    rc_etree(e, r->m.slot[len - 2 < 3 ? len - 2 : 3], 6, sl);
    if (sl >= 4) {
        const unsigned fb = (sl >> 1) - 1;
        const uint32_t base = (2u | (sl & 1)) << fb, rr = d - base;
        if (sl < 14) rc_ertree(e, r->m.spec + base - sl - 1, (int)fb, rr);
        else { rc_edirect(e, rr >> 4, (int)fb - 4); rc_ertree(e, r->m.align, 4, rr & 15); r->alignCount++; }
    }
    r->reps[3] = r->reps[2]; r->reps[2] = r->reps[1]; r->reps[1] = r->reps[0]; r->reps[0] = d;
    r->state = RO_MATCH_NEXT(st);
    r->matchCount++;
}

/* the block (0x60), or 0 when it does not fit in cap or memory is short. nice: 8..273, cut: tree depth */
static size_t rc_opt_block(const uint8_t* src, size_t n, rc_props_t pr, unsigned nice, unsigned cut, uint8_t* dst, size_t cap, ro_rec_t* rec)
{
    if (n < 16 || cap < 16 || n > 0x7FFFFFFFu) return 0;
    ro_t* const r = (ro_t*)malloc(sizeof(ro_t));
    if (!r) return 0;
    memset(r, 0, sizeof(*r));
    r->src = src; r->n = n; r->pr = pr; r->rec = rec;
    r->pbm = (1u << pr.pb) - 1; r->lpm = (1u << pr.lp) - 1;
    r->nice = nice < 8 ? 8 : nice > RC_LEN_MAX ? RC_LEN_MAX : nice;
    r->cut = cut ? cut : 1;
    r->cyc = n < ((size_t)1 << RO_WIN_LOG) ? (uint32_t)n : (1u << RO_WIN_LOG);
    unsigned hl = 16;
    while (hl < 24 && ((size_t)1 << (hl + 1)) <= n) hl++;
    r->h4log = hl;
    r->son = (uint32_t*)malloc((size_t)r->cyc * 2 * sizeof(uint32_t));
    r->h4 = (uint32_t*)calloc((size_t)1 << hl, sizeof(uint32_t));
    r->h3 = (uint32_t*)calloc((size_t)1 << RO_H3_LOG, sizeof(uint32_t));
    r->h2 = (uint32_t*)calloc((size_t)1 << RO_H2_LOG, sizeof(uint32_t));
    size_t res = 0;
    if (r->son && r->h4 && r->h3 && r->h2) {
        /* prices refreshed far more often than LZMA's 272 / 128 / 16 (AIT -0.12%) */
        r->lenRef = RO_LEN_REFRESH;
        r->distRef = RO_DIST_REFRESH;
        r->alignRef = RO_ALIGN_REFRESH;
        r->litbias = 0;
        r->matchbias = RO_MATCH_BIAS;
        ro_ptab_init(r, 4);
        rc_model_init(&r->m);
        for (unsigned ps = 0; ps <= r->pbm; ps++) {
            ro_lentab(r, &r->m.lm, ps, r->lmp[ps]); r->lmc[ps] = r->lenRef;
            ro_lentab(r, &r->m.lr, ps, r->lrp[ps]); r->lrc[ps] = r->lenRef;
        }
        ro_distprices(r);
        ro_alignprices(r);
        uint8_t* p = dst;
        w8(&p, RC_FLAG);
        w32le(&p, (uint32_t)n);
        w8(&p, 0x80 + pr.lc + 5 * pr.lp + 25 * pr.pb);
        rc_enc_t e = { 0, 0xFFFFFFFFu, 0, 1, p, dst + cap, 0 };
        /* position 0: a literal (the reps point before the block) */
        unsigned np;
        ro_readmd(r, &np);
        ro_elit(r, &e, 0);
        r->addOff--;
        size_t pos = 1;
        while (pos < n && !e.err) {
            uint32_t back;
            const unsigned len = ro_optimum(r, pos, &back);
            ro_encode_one(r, &e, pos, len, back);
            r->addOff -= len;
            pos += len;
            if (r->addOff == 0) {
                if (r->matchCount >= r->distRef) ro_distprices(r);
                if (r->alignCount >= r->alignRef) ro_alignprices(r);
            }
        }
        for (int k = 0; k < 5; k++) rc_shift(&e);
        if (!e.err && pos == n) res = (size_t)(e.out - dst);
    }
    free(r->son); free(r->h4); free(r->h3); free(r->h2);
    free(r);
    return res;
}

/* the props (lc, lp, pb) that code a recorded parse smallest: the separable estimate of rc_props_cost (lz6seq.c), here
 * on the parse of rc_opt_block (shortrep, rep0-3 by index, 2-byte matches). lcost/mcost as there; 0 on success */
static int ro_ops_cost(const ro_rec_t* q, const uint8_t* src, size_t n, uint64_t* lcost, uint64_t* mcost)
{
    int klc[RC_PICK_NL], klp[RC_PICK_NL], nk = 0;
    size_t koff[RC_PICK_NL + 1];
    koff[0] = 0;
    for (int lp = 0; lp <= RC_PICK_LP; lp++) for (int lc = 0; lc + lp <= 4; lc++) {
        klc[nk] = lc; klp[nk] = lp; koff[nk + 1] = koff[nk] + ((size_t)0x300 << (lc + lp)); nk++;
    }
    rcp_t* const lit = (rcp_t*)malloc(koff[nk] * sizeof(rcp_t));
    rc_mmodel_t* const mm = (rc_mmodel_t*)malloc(5 * sizeof(rc_mmodel_t));
    if (!lit || !mm) { free(lit); free(mm); return -1; }
    for (size_t i = 0; i < koff[nk]; i++) lit[i] = RC_ONE / 2;
    { rcp_t* p = (rcp_t*)mm; for (size_t i = 0; i < 5 * sizeof(rc_mmodel_t) / sizeof(rcp_t); i++) p[i] = RC_ONE / 2; }
    for (int k = 0; k < nk; k++) lcost[k] = 0;
    for (int b = 0; b < 5; b++) mcost[b] = 0;
    unsigned st = 0;
    uint32_t rep[4] = { 0, 0, 0, 0 };   /* distance - 1, as the coder holds them */
    size_t pos = 0, j = 0;
    int bad = 0;
    while (pos < n && !bad) {
        const size_t next = j < q->n ? (size_t)q->v[j] : n;
        if (next < pos || next > n) { bad = 1; break; }
        for (; pos < next; pos++) {   /* literals */
            const int matched = st >= 7;
            const unsigned mb = matched ? src[pos - rep[0] - 1] : 0, prev = pos ? src[pos - 1] : 0;
            for (int b = 0; b < 5; b++) mcost[b] += rc_pu(&mm[b].isMatch[st][pos & ((1u << b) - 1)], 0);
            for (int c = 0; c < nk; c++) {
                rcp_t* const lp = lit + koff[c] + 0x300 * (((pos & ((1u << klp[c]) - 1)) << klc[c]) + (prev >> (8 - klc[c])));
                lcost[c] += rc_pulit(lp, src[pos], matched, mb);
            }
            st = rc_next_state_lit(st);
        }
        if (j >= q->n) break;
        const unsigned len = q->v[j + 1];
        const uint32_t back = q->v[j + 2];
        j += 3;
        if (len < 1 || len > RC_LEN_MAX || len > n - pos || (len == 1 && back != 0) || (back >= 4 && back - 4 >= pos)) { bad = 1; break; }
        for (int b = 0; b < 5; b++) {
            rc_mmodel_t* const m = &mm[b];
            const unsigned ps = (unsigned)pos & ((1u << b) - 1);
            uint64_t c = rc_pu(&m->isMatch[st][ps], 1);
            if (back >= 4) {
                const uint32_t d = back - 4;
                const unsigned sl = rc_dslot(d);
                c += rc_pu(&m->isRep[st], 0) + rc_pulen(&m->lm, len, ps);
                c += rc_putree(m->slot[len - 2 < 3 ? len - 2 : 3], 6, sl);
                if (sl >= 4) {
                    const unsigned fb = (sl >> 1) - 1;
                    const uint32_t base = (2u | (sl & 1)) << fb, rr = d - base;
                    if (sl < 14) c += rc_purtree(m->spec + base - sl - 1, (int)fb, rr);
                    else c += 16u * (fb - 4) + rc_purtree(m->align, 4, rr & 15);
                }
            } else {
                c += rc_pu(&m->isRep[st], 1);
                if (back == 0) c += rc_pu(&m->isRepG0[st], 0) + rc_pu(&m->isRep0Long[st][ps], len != 1);
                else {
                    c += rc_pu(&m->isRepG0[st], 1);
                    if (back == 1) c += rc_pu(&m->isRepG1[st], 0);
                    else c += rc_pu(&m->isRepG1[st], 1) + rc_pu(&m->isRepG2[st], (int)back - 2);
                }
                if (len != 1) c += rc_pulen(&m->lr, len, ps);
            }
            mcost[b] += c;
        }
        if (back >= 4) { rep[3] = rep[2]; rep[2] = rep[1]; rep[1] = rep[0]; rep[0] = back - 4; st = st < 7 ? 7 : 10; }
        else {
            const uint32_t x = rep[back];
            for (unsigned k = back; k > 0; k--) rep[k] = rep[k - 1];
            rep[0] = x;
            st = len == 1 ? (st < 7 ? 9 : 11) : (st < 7 ? 8 : 11);
        }
        pos += len;
    }
    free(lit); free(mm);
    return bad || pos != n ? -1 : 0;
}

/* the smallest of the blocks coded with each of the k props (lc, lp, pb); with pick, the parse of the first props is also
 * priced under every lc/lp(<= RC_PICK_LP)/pb (ro_ops_cost), and when the best of those is not in the list it is coded too */
static size_t rc_opt_best(const uint8_t* src, size_t n, const rc_props_t* pl, int k, unsigned nice, unsigned cut, uint8_t* dst, size_t cap, int pick)
{
    size_t best = 0;
    uint8_t* const tmp = k > 1 || pick ? (uint8_t*)malloc(cap) : NULL;
    ro_rec_t rec = { NULL, 0, 0, 0 };
    for (int i = 0; i < k; i++) {
        uint8_t* const o = best ? tmp : dst;
        if (!o) break;
        const size_t r = rc_opt_block(src, n, pl[i], nice, cut, o, cap, pick && i == 0 ? &rec : NULL);
        if (r && (!best || r < best)) { if (o != dst) memcpy(dst, o, r); best = r; }
    }
    if (pick && tmp && !rec.err) {
        uint64_t lc[RC_PICK_NL], mc[5];
        if (ro_ops_cost(&rec, src, n, lc, mc) == 0) {
            int bk = 0, bp = 0, kk = 0;
            rc_props_t q = { 0, 0, 0 };
            for (int lp = 0; lp <= RC_PICK_LP; lp++) for (int c = 0; c + lp <= 4; c++, kk++)
                if (lc[kk] < lc[bk]) { bk = kk; q.lc = c; q.lp = lp; }
            for (int b = 1; b < 5; b++) if (mc[b] < mc[bp]) bp = b;
            q.pb = bp;
            int seen = 0;
            for (int i = 0; i < k; i++) seen |= pl[i].lc == q.lc && pl[i].lp == q.lp && pl[i].pb == q.pb;
            if (!seen) {
                const size_t r = rc_opt_block(src, n, q, nice, cut, best ? tmp : dst, cap, NULL);
                if (r && (!best || r < best)) { if (best) memcpy(dst, tmp, r); best = r; }
            }
        }
    }
    free(rec.v);
    free(tmp);
    return best;
}
