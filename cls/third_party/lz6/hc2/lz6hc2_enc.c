/* lz6hc2_enc.c: hc v2 encoder driver: level table, context and workspace, stored sub-blocks, block writer, API
 * (the public functions of lz6hc2.h are at the end of this file and of lz6hc2_dec.c). */
#include <limits.h>
#include "lz6hc2_common.h"
#ifdef LZ6HC2_SBSTATS
#include <stdio.h>
#endif

/* Level table (v8 stage 3, v9 integ). strat 0 fast greedy (L1-3, lz6hc2_fast.c), 4 double-hash lazy (L4-8,
 * lz6hc2_dfast.c; depth = skip cap, pen = flags), 7 optimal parse on 4-way buckets + long table (L9-12, lz6hc2_mid.c),
 * 6 optimal parse with decode-cost profiles (L13-15, lz6hc2_opt.c). The development tree had more strategies (1 lazy
 * hash chain, 2 and 3 plain optimal parsers, 5 optimal parse with shortcuts, 8 = strat 7 on a binary tree); no level
 * uses them and lz6 does not carry them (LZ6HC2_sanitize maps them to 0).
 * Sub-blocks (v8/core NOTES.md): 128 KiB, stored when LZ does not pay; stage 3: at L4-8 also when LZ saves no more
 * than rawseq/16 byte per sequence (sblog 12 at L4, 15 at L6-8): this stores parts of AIT file A (4-byte matches
 * saving ~1 byte each), for decode speed (b), within AIT's (a) margin.
 * v9: L8 and L13-15 price far matches higher (the decoder's copy from >= 64-128 KiB back misses its L2 cache): strat 4
 * through pen flags (lz6hc2_dfast.c), strat 6 through a decode-cost profile selected by pen bits 6-11
 * (lz6hc2_opt.c; pen bits 0-5 stay the per-sequence penalty). Strat 7 has the same knob (pen bits 6-7, far code),
 * but v9 integ turned it off at L9-12: with the v9 decoder (b) stays >= 1.09 on AIT without it, and it cost ~1.5%
 * of Silesia and ~0.3-0.5% of AIT (v9 integ NOTES.md).
 * v10 (D3): L13-15 use clog 24, a binary tree over the whole 16 MiB block (with clog 23 they saw just under 8 MiB back,
 * while L4-12 reach the whole block: a repeat 8-16 MiB back made L13 up to 2x larger than L12). The tree is sized to the
 * block (LZ6HC2_ws), so blocks up to 8 MiB allocate what clog 23 did and produce the same output.
 * 2.3: L11-12 add a second 4-way bucket table on an 8-byte hash (strat 7 pen bit 8): Silesia -1.8% / -1.5%, AIT -0.3%,
 * text (webster + dickens) -4% / -3%, compression time 0.91 / 0.89 of lz5-ex 1.5.6 at the same level on Silesia, decode
 * speed unchanged (measured 2026-12-17 on one core, thread CPU time). L12 also drops its 2^22 long table (hlog 22 -> 20), which ran the generic instance. */
static const LZ6HC2_params LZ6HC2_levels[LZ6HC2_MAX_CLEVEL + 1] = {
    /* strat hlog clog depth nice accel lazy pen hmin   sblog rawrel rawseq */
    { 0, 12,  0,  130,    0,   4, 0,   0, 5,   17, 0, 0 },
    { 0, 12,  0,  154,    0,   4, 0,   0, 5,   17, 0, 0 },   /* 1  strat 0: depth - 1 = scan flags (lz6hc2_fast.c); 2.3: + 8 long table, + 16 grid table */
    { 0, 13,  0,  158,    0,   2, 0,   0, 6,   17, 0, 0 },   /* 2 (2.3: long and grid tables) */
    { 0, 13,  0,  142,    0,   1, 0,   0, 5,   17, 0, 0 },   /* 3  (2.3: long table) (v10: scan flags 132 -> 133, no hash insertion at match end - 2: (c) Silesia 0.97 -> 0.92 of lz5ex in cycles, Silesia +0.24%, AIT +0.33%) */
    { 4, 17,  0,   32,   12,   3, 1, 4119, 4,  12, 0, 12 },  /* 4  strat 4: pen = flags (lz6hc2_dfast.c); 2.3: + 4096 = grid table */
    { 4, 17,  0,   32,   64,   3, 1, 4101, 4,  17, 0, 15 },  /* 5 (2.3: grid table) */
    { 4, 18,  0,    8,   64,   7, 1, 4224, 4,  15, 0, 16 },  /* 6 (2.3: grid table, so that L6 is not larger than L5 on repeats) */
    { 4, 19,  0,    8,   64,   7, 2, 128, 4,   15, 0, 16 },  /* 7  (stage 3: strat 1 rows were larger than L6) */
    { 4, 22,  0,    8,   64,   7, 2, 1152, 4,  15, 0, 16 },  /* 8  (v9 t_hi: hlog 22, far-match penalty: pen = flags 128 | 4 << 8) */
    { 7, 20, 22,    2,   20,  12, 1,  16, 4,   17, 0, 0 },   /* 9  strat 7: lz6hc2_mid.c (v9 t_mid; integ: nice 20, no far price) */
    { 7, 20, 22,    4,   32,  12, 4,  16, 4,   17, 0, 0 },   /* 10 (integ: nice 32, no far price) */
    { 7, 20, 22,    4,   96,  12, 8, 272, 4,   17, 0, 0 },   /* 11 (2.4: depth 3 -> 4, nice 48 -> 96: repetitive text, nci -11%) (2.3: second bucket table, pen 16 | 256; was depth 4, nice 64, pen 16) */
    { 7, 20, 22,    4,  128,  12, 12, 272, 4,  17, 0, 0 },   /* 12 (2.4: nice 64 -> 128) (2.3: second bucket table; was hlog 22, lazy 16, pen 16) */
    { 6, 21, 24,   32,  192,   0, 0,  76, 5,   17, 0, 0 },   /* 13 strat 6 (v9 t_hi; was strat 5): pen 12 | profile 1 << 6 (2.4: depth 16 -> 32, nice 64 -> 192) */
    { 6, 22, 24,   32,  256,   0, 0, 136, 5,   17, 0, 0 },   /* 14 strat 6: lz6hc2_opt.c (v9 t_hi: pen 8 | profile 2 << 6) (2.4: depth 24 -> 32, nice 128 -> 256) */
    { 6, 22, 24,  128,  512,   0, 1, 200, 5,   17, 0, 0 },   /* 15 (v9 t_hi: pen 8 | profile 3 << 6) */
};

int LZ6HC2_level_params(int level, LZ6HC2_params* p) {
    if (level < LZ6HC2_MIN_CLEVEL || level > LZ6HC2_MAX_CLEVEL) return -1;
    *p = LZ6HC2_levels[level];
    return 0;
}

size_t LZ6HC2_bound(size_t n) { return n + 16; }

LZ6HC2_cctx* LZ6HC2_cctx_create(void) {
    LZ6HC2_cctx* w = (LZ6HC2_cctx*)calloc(1, sizeof *w);
    return w;
}
void LZ6HC2_cctx_free(LZ6HC2_cctx* w) {
    if (!w) return;
    free(w->tok); free(w->sd); free(w->lit); free(w->ht); free(w->ch); free(w->opt); free(w->mt); free(w->bsp); free(w->seg);
    free(w);
}

static int LZ6HC2_clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }
static void LZ6HC2_sanitize(LZ6HC2_params* p) {
    if (p->strat != 0 && p->strat != 4 && p->strat != 6 && p->strat != 7) p->strat = 0;   /* the strats lz6 carries */
    p->hlog = LZ6HC2_clampi(p->hlog, 10, 24);
    p->clog = LZ6HC2_clampi(p->clog, 10, 24);
    p->depth = LZ6HC2_clampi(p->depth, 1, 1 << 16);
    p->nice = LZ6HC2_clampi(p->nice, 4, 1 << 16);
    p->accel = LZ6HC2_clampi(p->accel, 0, 16);
    p->lazy = LZ6HC2_clampi(p->lazy, 0, p->strat == 7 ? 64 : 2);
    p->pen = LZ6HC2_clampi(p->pen, 0, 8191);
    p->hmin = LZ6HC2_clampi(p->hmin, 4, 8);
    if (p->strat == 0 && p->hmin < 5) p->hmin = 5;
    if (p->sblog) p->sblog = LZ6HC2_clampi(p->sblog, 10, 24);
    p->rawrel = LZ6HC2_clampi(p->rawrel, 0, 256);
    p->rawseq = LZ6HC2_clampi(p->rawseq, 0, 4096);
}

/* (re)size the workspace for an n-byte block and reset the per-block state */
static int LZ6HC2_ws(LZ6HC2_cctx* w, size_t n, const LZ6HC2_params* lv) {
    if (n > w->cap || !w->tok) {
        size_t c = n < 4096 ? 4096 : n;
        free(w->tok); free(w->sd); free(w->lit);
        w->tok = (u8*)malloc(c / 3 + 16); w->sd = (u8*)malloc(c + 64); w->lit = (u8*)malloc(c + 16);
        if (!w->tok || !w->sd || !w->lit) { w->cap = 0; return -1; }
        w->cap = c;
    }
    size_t hn = (size_t)1 << lv->hlog; int clog6 = lv->clog;
    if (lv->strat == 0 && ((lv->depth - 1) & 24)) hn += ((size_t)1 << LZ6HC2_fltlog(n)) + (((lv->depth - 1) & 16) ? (size_t)1 << LZ6HC2_dltlog(n) : 0);   /* strat 0 long and grid tables after ht (lz6hc2_fast.c) */
    if (lv->strat == 4 && (lv->pen & 4096)) hn += (size_t)1 << LZ6HC2_dltlog(n);        /* strat 4 grid table after ht (lz6hc2_dfast.c) */
    if (hn > w->htcap) { free(w->ht); w->ht = (u32*)malloc(hn * 4); if (!w->ht) { w->htcap = 0; return -1; } w->htcap = hn; }
    if (lv->strat == 6) {
        /* the tree is indexed by position & (2^clog - 1) and only reaches 2^clog - 1 back, so for a block of n <= 2^c
         * bytes, c < clog, a tree of 2^c nodes gives the same output (every position is its own node, no window limit):
         * clog6 (stored in w->lv.clog below) is that c. Saves memory on small blocks (2^clog x 8 bytes, 128 MB at clog 24). */
        while (clog6 > 10 && ((size_t)1 << (clog6 - 1)) >= n) clog6--;
    }
    if (lv->strat >= 1) {
        size_t cn = (size_t)1 << (lv->strat == 4 ? lv->hlog : lv->strat == 6 ? clog6 : lv->clog);
        if (lv->strat == 6) cn = 2 * cn + LZ6HC2_O2_H3N;                  /* tree + 3-byte hash heads (lz6hc2_opt.c) */
        if (lv->strat == 7) cn = 2 * cn + ((size_t)1 << lv->hlog) + ((size_t)1 << 14);   /* buckets + long table + 3-byte table (lz6hc2_mid.c) */
        if (cn > w->chcap) { free(w->ch); w->ch = (u32*)malloc(cn * 4); if (!w->ch) { w->chcap = 0; return -1; } w->chcap = cn; }
    }
    if (lv->strat == 4) memset(w->ch, 0, (size_t)4 << lv->hlog);
    if (lv->strat >= 6 && !w->opt) {
        w->opt = (LZ6HC2_opt*)malloc(sizeof(LZ6HC2_opt) * (LZ6HC2_OPTN + 2)); w->mt = (LZ6HC2_match*)malloc(sizeof(LZ6HC2_match) * (LZ6HC2_MAXM + 8));
        w->bsp = (u32*)malloc(sizeof(u32) * 3 * (LZ6HC2_OPTN + 1));
        if (!w->opt || !w->mt || !w->bsp) { free(w->opt); free(w->mt); free(w->bsp); w->opt = 0; w->mt = 0; w->bsp = 0; return -1; }
    }
    /* segments: at most one is closed per evaluated sub-block, plus the last one */
    {
        size_t sbl = lv->sblog ? (size_t)1 << lv->sblog : 0;
        size_t need = sbl ? n / sbl + 4 : 4;
        if (need > w->segcap) { free(w->seg); w->seg = (LZ6HC2_seg*)malloc(need * sizeof(LZ6HC2_seg)); if (!w->seg) { w->segcap = 0; return -1; } w->segcap = need; }
        w->sblen = sbl ? sbl : (size_t)-1;
    }
    memset(w->ht, 0, hn * 4);
    w->tp = w->tok; w->sp = w->sd; w->lp = w->lit;
    w->rep0 = 1; w->rep1 = 1; w->nextins = 1; w->lv = *lv; w->lv.clog = clog6;
    w->anchor = 0;
    w->sbstart = 0; w->sbtp = w->tok; w->sbsp = w->sd; w->sblp = w->lit; w->sbr0 = 1; w->sbr1 = 1;
    w->curraw = -1; w->nseg = 0;
    return 0;
}

/* open a segment of kind raw at output position start, its streams starting at the sub-block's stream pointers */
static void LZ6HC2_seg_open(LZ6HC2_cctx* w, int raw, size_t start) {
    w->curraw = raw;
    w->cur.start = (u32)start; w->cur.raw = (u32)raw;
    w->cur.tok = (u32)(w->sbtp - w->tok); w->cur.side = (u32)(w->sbsp - w->sd); w->cur.lit = (u32)(w->sblp - w->lit);
}
/* close the open segment at output position end (its streams end at the sub-block's stream pointers) */
static void LZ6HC2_seg_close(LZ6HC2_cctx* w, size_t end) {
    LZ6HC2_seg* g = &w->seg[w->nseg++];
    *g = w->cur; g->len = (u32)(end - w->cur.start);
    g->ntok = (u32)(w->sbtp - w->tok) - g->tok; g->nside = (u32)(w->sbsp - w->sd) - g->side; g->nlit = (u32)(w->sblp - w->lit) - g->lit;
    if (g->raw) g->ntok = g->nside = g->nlit = 0;
}

/* Evaluate the sub-block [sbstart, anchor): keep it as LZ, or roll its sequences back and store it raw. A raw
 * sub-block leaves the reps as they were at its start (lz6_HC2_format.md: stored segments do not touch the reps). */
static void LZ6HC2_sb_eval(LZ6HC2_cctx* w, size_t end) {
    const size_t len = end - w->sbstart;
    const size_t cost = (size_t)(w->tp - w->sbtp) + (size_t)(w->sp - w->sbsp) + (size_t)(w->lp - w->sblp);
    const size_t nseq = (size_t)(w->tp - w->sbtp);
    /* LZ must save more than len * rawrel / 256 + nseq * rawseq / 16 bytes (in 1/256 byte units) */
    const u64 need = (u64)len * (u64)w->lv.rawrel + (u64)nseq * (u64)w->lv.rawseq * 16u;
    const int raw = w->lv.sblog && (cost >= len || (u64)(len - cost) * 256u <= need);
#ifdef LZ6HC2_SBSTATS
    fprintf(stderr, "SB %zu %zu %zu %zu %d\n", w->sbstart, len, cost, nseq, raw);
#endif
    if (raw) {
        w->tp = w->sbtp; w->sp = w->sbsp; w->lp = w->sblp;
        w->rep0 = w->sbr0; w->rep1 = w->sbr1;
    }
    if (w->curraw != raw) {
        if (w->curraw >= 0) LZ6HC2_seg_close(w, w->sbstart);
        LZ6HC2_seg_open(w, raw, w->sbstart);
    }
    w->sbstart = end; w->sbtp = w->tp; w->sbsp = w->sp; w->sblp = w->lp; w->sbr0 = w->rep0; w->sbr1 = w->rep1;
}

void LZ6HC2_sb_end(LZ6HC2_cctx* w) { LZ6HC2_sb_eval(w, w->anchor); }

static size_t LZ6HC2_putvar(u8* p, u32 v) { size_t i = 0; while (v >= 128) { p[i++] = (u8)(v | 128); v >>= 7; } p[i++] = (u8)v; return i; }

/* trailing literals, last sub-block, then the block: segments in order (lz6_HC2_format.md section 2) */
static size_t LZ6HC2_finish(LZ6HC2_cctx* w, const u8* src, size_t n, u8* dst, size_t cap) {
    if (n > w->anchor) { memcpy(w->lp, src + w->anchor, n - w->anchor); w->lp += n - w->anchor; w->anchor = n; }
    if (n > w->sbstart || w->curraw < 0) LZ6HC2_sb_eval(w, n);
    LZ6HC2_seg_close(w, n);
    /* size */
    u8 h[16]; size_t tot = 1 + LZ6HC2_putvar(h, (u32)n), i;
    int allraw = 1;
    for (i = 0; i < w->nseg; i++) {
        const LZ6HC2_seg* g = &w->seg[i];
        if (!g->len) continue;
        tot += LZ6HC2_putvar(h, g->len << 1 | g->raw);
        if (g->raw) tot += g->len;
        else { allraw = 0; tot += LZ6HC2_putvar(h, g->ntok) + LZ6HC2_putvar(h, g->nside) + LZ6HC2_putvar(h, g->nlit) + g->ntok + g->nside + g->nlit; }
    }
    if (allraw || tot >= n + 1) {
        if (cap < n + 1) return 0;
        dst[0] = LZ6HC2_BT_RAW; if (n) memcpy(dst + 1, src, n); return n + 1;
    }
    if (cap < tot) return 0;
    u8* d = dst;
    *d++ = LZ6HC2_BT_LZ; d += LZ6HC2_putvar(d, (u32)n);
    for (i = 0; i < w->nseg; i++) {
        const LZ6HC2_seg* g = &w->seg[i];
        if (!g->len) continue;
        d += LZ6HC2_putvar(d, g->len << 1 | g->raw);
        if (g->raw) { memcpy(d, src + g->start, g->len); d += g->len; continue; }
        d += LZ6HC2_putvar(d, g->ntok); d += LZ6HC2_putvar(d, g->nside); d += LZ6HC2_putvar(d, g->nlit);
        memcpy(d, w->tok + g->tok, g->ntok); d += g->ntok;
        memcpy(d, w->sd + g->side, g->nside); d += g->nside;
        memcpy(d, w->lit + g->lit, g->nlit); d += g->nlit;
    }
    return (size_t)(d - dst);
}

size_t LZ6HC2_compress_params(LZ6HC2_cctx* w, const LZ6HC2_params* p, const void* src_, size_t n, void* dst_, size_t cap) {
    const u8* src = (const u8*)src_; u8* dst = (u8*)dst_;
    if (!w || n > LZ6HC2_MAXBLOCK_U) return 0;
    LZ6HC2_params lv = *p; LZ6HC2_sanitize(&lv);
    if (LZ6HC2_ws(w, n, &lv)) return 0;
    w->src = src; w->n = n;
    switch (lv.strat) {
    case 0: LZ6HC2_parse_fast(w, src, n); break;
    case 4: if (n <= (1u << 24)) LZ6HC2_parse_dfast(w, src, n);
            else { w->lv.accel = 1; LZ6HC2_parse_fast(w, src, n); }   /* tags need 24-bit positions; strat 4's accel is a skip shift, not a step */
            break;
    case 6: LZ6HC2_parse_opt2(w, src, n); break;
    default: LZ6HC2_parse_mid(w, src, n); break;   /* 7 (LZ6HC2_sanitize leaves 0, 4, 6, 7) */
    }
    return LZ6HC2_finish(w, src, n, dst, cap);
}

size_t LZ6HC2_compress_ctx(LZ6HC2_cctx* w, int level, const void* src, size_t n, void* dst, size_t cap) {
    if (level < LZ6HC2_MIN_CLEVEL) level = LZ6HC2_MIN_CLEVEL;
    if (level > LZ6HC2_MAX_CLEVEL) level = LZ6HC2_MAX_CLEVEL;
    return LZ6HC2_compress_params(w, &LZ6HC2_levels[level], src, n, dst, cap);
}

/* ---------- public API (lz6hc2.h) ---------- */

int LZ6_compressBound_hc2(int srcSize) {
    if (srcSize < 0 || srcSize > LZ6HC2_MAXBLOCK) return 0;
    return LZ6HC2_COMPRESSBOUND(srcSize);
}

LZ6_hc2ctx_t* LZ6_createHC2(void) { return LZ6HC2_cctx_create(); }
void LZ6_freeHC2(LZ6_hc2ctx_t* ctx) { LZ6HC2_cctx_free(ctx); }

int LZ6_compress_hc2(LZ6_hc2ctx_t* ctx, const char* src, char* dst, int srcSize, int dstCapacity, int level) {
    size_t r;
    if (!ctx || !src || !dst || srcSize < 0 || srcSize > LZ6HC2_MAXBLOCK || dstCapacity <= 0) return 0;
    r = LZ6HC2_compress_ctx(ctx, level, src, (size_t)srcSize, dst, (size_t)dstCapacity);
    return r <= (size_t)INT_MAX ? (int)r : 0;   /* r <= dstCapacity */
}
