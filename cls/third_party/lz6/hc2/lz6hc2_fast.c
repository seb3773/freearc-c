/* lz6hc2_fast.c: strat 0, LZ4-style greedy (levels 1-3). */
#include "lz6hc2_common.h"
#ifdef LZ6HC2_FSTATS
unsigned long long LZ6HC2_st_probe, LZ6HC2_st_rep, LZ6HC2_st_hit, LZ6HC2_st_rej, LZ6HC2_st_seq, LZ6HC2_st_back, LZ6HC2_st_len;
#define ST(x) (x)
#else
#define ST(x) ((void)0)
#endif

/* Hash entries: position (24 bits) | 8-bit tag of the hashed bytes (blocks <= 16 MB), so most misses need no load of
 * the candidate position. Accelerating search: the step starts at accel and grows by one every 64 failed probes. rep0
 * is checked at every probe. Blocks over 16 MB use an untagged table and a simpler skip.
 * Speed (v8/t_fast NOTES.md): the scan is an always-inline body specialised for the ladder's (hlog, hmin, accel)
 * constants; the emission state (stream pointers, reps, anchor) lives in locals, written back to the context only
 * around a sub-block evaluation (LZ6HC2_sb_end) and at the end, and each token kind has its own emission code with its
 * constants folded. The bytes written are exactly those of LZ6HC2_putseq (same kinds, same rules). */

/* emit one sequence of kind K (the caller checked ml >= mm(K) and the kind rules) */
#define LZ6HC2_FEMIT(K) do { const LZ6HC2_kinddesc* d_ = &LZ6HC2_KD[K]; \
    const u32 lx_ = ll - d_->llb, mx_ = ml - d_->mm; \
    const u32 llc_ = lx_ < d_->nll - 1u ? lx_ : d_->nll - 1u, mlc_ = mx_ < d_->nml - 1u ? mx_ : d_->nml - 1u; \
    *tp++ = (u8)(LZ6HC2_KBASE[K] + llc_ * d_->nml + mlc_); \
    if (d_->osz) { sp[0] = (u8)off; if (d_->osz > 1) sp[1] = (u8)(off >> 8); if (d_->osz > 2) sp[2] = (u8)(off >> 16); sp += d_->osz; } \
    if (LZ6HC2_UNLIKELY(llc_ == d_->nll - 1u)) { u32 v_ = lx_ - llc_; if (v_ < 255) *sp++ = (u8)v_; else { v_ -= 255; sp[0] = 255; sp[1] = (u8)v_; sp[2] = (u8)(v_ >> 8); sp[3] = (u8)(v_ >> 16); sp += 4; } } \
    if (mlc_ == d_->nml - 1u) { u32 v_ = mx_ - mlc_; if (v_ < 255) *sp++ = (u8)v_; else { v_ -= 255; sp[0] = 255; sp[1] = (u8)v_; sp[2] = (u8)(v_ >> 8); sp[3] = (u8)(v_ >> 16); sp += 4; } } \
    if ((K) != LZ6HC2_K_REP0) { r1 = r0; r0 = off; } } while (0)

/* Scan flags fl (the level's depth - 1; depth is unused otherwise by strat 0):
 *   bit 0     no hash insertion at match end - 2 (the hc2s rule; one hash per sequence saved)
 *   bit 2     hash insertion at match start + 1 (better candidates than end - 2 for the same cost)
 *   bit 3     long table (2.3, L1-3): at anchors, the probes whose ht index is a multiple of 2^LZ6HC2_FAK (content-
 *             defined, so a copy meets the anchors of its original; no extra hashing), and only after the ht candidate
 *             failed, look up and insert an 8-byte hash in a table of 2^LZ6HC2_fltlog(n) entries after ht; a candidate
 *             there is taken when it matches LZ6HC2_FLTMIN bytes or more. The small ht forgets anything more than a
 *             few hundred KB back; this finds long repeats at any distance in the block, and rep0 then follows them
 *             (repeats of 1-15 MiB in a 16 MiB block: 56-84 MB -> 36-145 KB at L1-3; Silesia -0.2%, +1.5-4% time).
 *   bit 4     grid table (2.3, L1-2): copies of random or compressed data, where the probes skip and the anchors of
 *             bit 3 rarely meet the same positions in the original and its copy. At an anchor while skipping (step >=
 *             LZ6HC2_FGSTEP), the positions that are multiples of LZ6HC2_FGRID passed since the last such anchor go into
 *             a table of 2^LZ6HC2_dltlog(n) entries after the long table, and up to LZ6HC2_FGRID positions from ip are
 *             looked up there (LZ6HC2_fast_gt); a candidate of LZ6HC2_FGMIN bytes or more is taken. With this bit the
 *             anchors also come more often as the step grows ((h & 255) <= step >> LZ6HC2_FGSH), so that a copy is
 *             caught within about 64 KB whatever the step. Repeats of 1-15 MiB of random data: up to 4 MB -> 30 bytes
 *             at L1-2; +0.7-1.5% time on Silesia (x-ray, the skipping file, +15%).
 *   bits 6..7 skip ramp: the probe step grows by one every 2^rs failed probes, rs = 6 (hc2s), 5, 4, 7
 * mmin (nice, >= 4): minimum new-offset match, minus 1 below 64 KB and minus 2 below 256 (never below the kind's). */
#ifndef LZ6HC2_FAK
#define LZ6HC2_FAK 8
#endif
#ifndef LZ6HC2_FGRID
#define LZ6HC2_FGRID 256
#endif
#ifndef LZ6HC2_FGSH
#define LZ6HC2_FGSH 6
#endif
#ifndef LZ6HC2_FGSTEP
#define LZ6HC2_FGSTEP 16
#endif
#define LZ6HC2_FGMIN 256
#ifndef LZ6HC2_FLTMIN   /* 48: with 32, AIT B grew 266 bytes at L1 against 2.2.0 (short far matches displaced near ones) */
#define LZ6HC2_FLTMIN 48
#endif
/* the long and grid tables (scan flags bits 3 and 4) live after ht: out of the probe loop (cold), so that the loop
 * keeps its registers; the tables are rarely visited */
static LZ6HC2_COLD u32 LZ6HC2_fast_lt(LZ6HC2_cctx* w, const u8* s, size_t n, const int hlog, size_t ip) {
    u32* const lt = w->ht + ((size_t)1 << hlog); const int ltlog = LZ6HC2_fltlog(n);
    const u64 g = LZ6HC2_rdle64(s + ip) * 0x9E3779B97F4A7C15ull;
    const u32 li = (u32)(g >> (64 - ltlog)), lg = (u32)(g >> 24) & LZ6HC2_TAGM;
    u32 e = lt[li]; lt[li] = (u32)ip | lg;
    if ((e & LZ6HC2_TAGM) == lg && (e &= 0xFFFFFFu) != 0 && LZ6HC2_rd64(s + e) == LZ6HC2_rd64(s + ip)
        && 8 + LZ6HC2_count(s + ip + 8, s + e + 8, s + n) >= LZ6HC2_FLTMIN) return (u32)(ip - e);
    return 0;
}
/* at an anchor while skipping by span bytes: look up min(span, LZ6HC2_FGRID) positions from ip (a copy of grid-inserted
 * data has one of its original's grid points in every LZ6HC2_FGRID of them: since anchors come once in 2^LZ6HC2_FAK
 * probes, i.e. once in about span << LZ6HC2_FAK bytes, a copy is caught about once in LZ6HC2_FGRID << LZ6HC2_FAK bytes
 * whatever the step, for one lookup in 2^LZ6HC2_FAK bytes); on a hit return the offset and its position in *qp; otherwise insert the grid
 * points of [*gcur, ip] and move *gcur past ip */
static LZ6HC2_COLD u32 LZ6HC2_fast_gt(LZ6HC2_cctx* w, const u8* s, size_t n, const int hlog, size_t ip, size_t span, size_t* gcur, size_t* qp) {
    u32* const gt = w->ht + ((size_t)1 << hlog) + ((size_t)1 << LZ6HC2_fltlog(n)); const int gtlog = LZ6HC2_dltlog(n);
    const size_t nq = span < LZ6HC2_FGRID ? span : LZ6HC2_FGRID, qe = ip + nq < n - 24 ? ip + nq : n - 24;
    size_t q, gp;
    for (q = ip; q < qe; q++) {
        const u64 g = LZ6HC2_rdle64(s + q) * 0x9E3779B97F4A7C15ull;
        const u32 e = gt[g >> (64 - gtlog)], ep = e & 0xFFFFFFu;
        if (!((e ^ (u32)(g >> 24)) & LZ6HC2_TAGM) && ep && ep < q && LZ6HC2_rd64(s + ep) == LZ6HC2_rd64(s + q)
            && 8 + LZ6HC2_count(s + q + 8, s + ep + 8, s + n) >= LZ6HC2_FGMIN) { *qp = q; return (u32)(q - ep); }
    }
    for (gp = (*gcur + LZ6HC2_FGRID - 1) & ~(size_t)(LZ6HC2_FGRID - 1); gp <= ip; gp += LZ6HC2_FGRID) {
        const u64 g2 = LZ6HC2_rdle64(s + gp) * 0x9E3779B97F4A7C15ull;
        gt[g2 >> (64 - gtlog)] = (u32)gp | ((u32)(g2 >> 24) & LZ6HC2_TAGM);
    }
    *gcur = ip + 1;
    return 0;
}
LZ6HC2_INLINE void LZ6HC2_fast_body(LZ6HC2_cctx* w, const u8* s, size_t n, const int hlog, const int hm, const int acc, const int mmin, const int fl) {
    u32* const ht = w->ht; const u8* const end = s + n;
    const size_t ilimit = n - 24;
    size_t ip = 1, anchor = w->anchor, gcur = 1;   /* gcur: grid points below it are in the grid table (fl bit 4) */
    u32 r0 = w->rep0, r1 = w->rep1;
    u8 *tp = w->tp, *sp = w->sp, *lp = w->lp;
    size_t sbnext = w->sblen > n ? (size_t)-1 : w->sbstart + w->sblen;
    const int rs = ((fl >> 6) & 3) == 0 ? 6 : ((fl >> 6) & 3) == 1 ? 5 : ((fl >> 6) & 3) == 2 ? 4 : 7;
    const u32 nbase = (u32)acc << rs;
    while (ip < ilimit) {
        size_t fip = ip; u32 nb = nbase, step = (u32)acc, off = 0; size_t c;
        u64 fh = LZ6HC2_hv(s + fip, hm);
        for (;;) {
            u64 hv = fh; ip = fip; fip += step; step = nb++ >> rs;
            if (LZ6HC2_UNLIKELY(fip >= ilimit)) goto out;
            ST(LZ6HC2_st_probe++);
            fh = LZ6HC2_hv(s + fip, hm);
            u32 h = (u32)(hv >> (64 - hlog)), tag = (u32)(hv >> 24) & LZ6HC2_TAGM;
            c = ht[h]; ht[h] = (u32)ip | tag;
            u32 cur = LZ6HC2_rd32(s + ip);
            /* r0 <= ip always: reps start at 1 with ip >= 1, and a rep is an offset used at an earlier position (the
             * sub-block rollback restores reps of an earlier position) */
            if (LZ6HC2_rd32(s + ip - r0) == cur) { off = r0; ST(LZ6HC2_st_rep++); break; }
            if ((c & LZ6HC2_TAGM) == tag && ((c &= 0xFFFFFFu) != 0) && LZ6HC2_rd32(s + c) == cur) { off = (u32)(ip - c); ST(LZ6HC2_st_hit++); break; }
            /* anchor (1 probe in 2^LZ6HC2_FAK); with the grid table also more often as the step grows (skipping) */
            if ((fl & 8) && LZ6HC2_UNLIKELY((h & ((1u << LZ6HC2_FAK) - 1)) <= ((fl & 16) ? step >> LZ6HC2_FGSH : 0))) {
                if ((off = LZ6HC2_fast_lt(w, s, n, hlog, ip)) != 0) break;
                if ((fl & 16) && fip - ip >= LZ6HC2_FGSTEP) {   /* skipping: grid table (rides on the anchor, so the
                                                                  * probe loop itself pays nothing) */
                    size_t q; if ((off = LZ6HC2_fast_gt(w, s, n, hlog, ip, fip - ip, &gcur, &q)) != 0) { ip = q; break; }
                }
            }
        }
        u32 ml = 4 + LZ6HC2_count(s + ip + 4, s + ip + 4 - off, end);
        {   /* backward extension, at most min(ip - anchor, ip - off) bytes: 8 at a time, then bytewise */
            size_t lim = ip - anchor < ip - off ? ip - anchor : ip - off;
#if LZ6HC2_LE
            while (lim >= 8) {
                u64 x = LZ6HC2_rd64(s + ip - 8) ^ LZ6HC2_rd64(s + ip - 8 - off);
                if (x) { u32 k = (u32)__builtin_clzll(x) >> 3; ip -= k; ml += k; lim = 0; break; }
                ip -= 8; ml += 8; lim -= 8;
            }
#endif
            while (lim && s[ip - 1] == s[ip - 1 - off]) { ip--; ml++; lim--; }
        }
        {   const u32 ll = (u32)(ip - anchor);
            const u32 k = LZ6HC2_kind(off, ll, r0, r1);
            u32 need = LZ6HC2_KD[k].mm;
            if (k >= LZ6HC2_K_O8) { u32 m2 = (u32)mmin - (off < 65536) - (off < 256); if (m2 > need) need = m2; }
            if (ml < need) { ST(LZ6HC2_st_rej++); ip += ml; continue; }
            ST(LZ6HC2_st_seq++); ST(LZ6HC2_st_len += ml);
#ifdef LZ6HC2_DEBUG
            { const u8* p = s + ip; u32 i; if (off == 0 || off >= (1u << 24) || off > ip || ip + 16 > n) abort();
              for (i = 0; i < ml; i++) if (p[i] != p[(long)i - (long)off]) abort(); }
#endif
            switch (k) {
            case LZ6HC2_K_REP0: LZ6HC2_FEMIT(LZ6HC2_K_REP0); break;
            case LZ6HC2_K_REP1: LZ6HC2_FEMIT(LZ6HC2_K_REP1); break;
            case LZ6HC2_K_O8: LZ6HC2_FEMIT(LZ6HC2_K_O8); break;
            case LZ6HC2_K_O16: LZ6HC2_FEMIT(LZ6HC2_K_O16); break;
            default: LZ6HC2_FEMIT(LZ6HC2_K_O24); break;
            }
            { const u8* l = s + anchor; u8* o = lp; u8* e = o + ll; do { LZ6HC2_cp16(o, l); o += 16; l += 16; } while (o < e); lp = e; }
        }
        if ((fl & 4) && ml > 2) { u64 h2 = LZ6HC2_hv(s + ip + 1, hm); ht[h2 >> (64 - hlog)] = (u32)(ip + 1) | ((u32)(h2 >> 24) & LZ6HC2_TAGM); }
        ip += ml; anchor = ip;
        if (LZ6HC2_UNLIKELY(anchor >= sbnext)) {
            w->tp = tp; w->sp = sp; w->lp = lp; w->rep0 = r0; w->rep1 = r1; w->anchor = anchor;
            LZ6HC2_sb_end(w);
            tp = w->tp; sp = w->sp; lp = w->lp; r0 = w->rep0; r1 = w->rep1;
            sbnext = w->sbstart + w->sblen;
        }
        if (!(fl & 1) && ip < ilimit) { u64 h2 = LZ6HC2_hv(s + ip - 2, hm); ht[h2 >> (64 - hlog)] = (u32)(ip - 2) | ((u32)(h2 >> 24) & LZ6HC2_TAGM); }
    }
out:
    w->tp = tp; w->sp = sp; w->lp = lp; w->rep0 = r0; w->rep1 = r1; w->anchor = anchor;
}

/* specialised copies (hlog, hmin, accel, fl) for the level table (lz6hc2_enc.c); mmin 4 (the nice field is 0 there).
 * Any other parameter set runs the generic copy (same output, slower). */
#ifndef LZ6HC2_FAST_SPECS
#define LZ6HC2_FAST_SPECS(X) X(12,5,4,153) X(13,6,2,157) X(13,5,1,141)
#endif
#define LZ6HC2_FX(H, M, A, F) static LZ6HC2_NOINLINE void LZ6HC2_fast_##H##_##M##_##A##_##F(LZ6HC2_cctx* w, const u8* s, size_t n) { LZ6HC2_fast_body(w, s, n, H, M, A, 4, F); }
LZ6HC2_FAST_SPECS(LZ6HC2_FX)
#undef LZ6HC2_FX
static LZ6HC2_NOINLINE void LZ6HC2_fast_gen(LZ6HC2_cctx* w, const u8* s, size_t n) { LZ6HC2_fast_body(w, s, n, w->lv.hlog, w->lv.hmin, w->lv.accel, w->lv.nice, w->lv.depth - 1); }

void LZ6HC2_parse_fast(LZ6HC2_cctx* w, const u8* s, size_t n) {
    /* accel 0 (allowed by LZ6HC2_sanitize) would make the first probes step 0: the position finds itself in the hash
     * table and gives offset 0 (invalid output; found by tests/fast_rt.c, also in v8/core). Strat 0 uses accel >= 1. */
    if (w->lv.accel < 1) w->lv.accel = 1;
    const int hlog = w->lv.hlog, hm = w->lv.hmin, acc = w->lv.accel;
    u32* const ht = w->ht; const u8* const end = s + n;
    size_t ip = 1, anchor = 0;
    if (n < 32) return;
    if (n <= (1u << 24)) {
        const int mm = w->lv.nice;
        const int fl = w->lv.depth - 1;
#define LZ6HC2_FX(H, M, A, F) if (hlog == H && hm == M && acc == A && mm == 4 && fl == F) { LZ6HC2_fast_##H##_##M##_##A##_##F(w, s, n); return; }
        LZ6HC2_FAST_SPECS(LZ6HC2_FX)
#undef LZ6HC2_FX
        LZ6HC2_fast_gen(w, s, n);
        return;
    }
    {
        /* blocks > 16 MiB (untagged positions). Stage 3: the probe step grows by one every 64 failed probes from acc
         * (LZ4 style, as the main path); it was 1 + ((ip - anchor) >> acc), which grows geometrically: at L2-3 a
         * 17 MiB block came out nearly stored (mozilla 17 MiB: L3 17.58 MB vs 8.56 MB for 16 MiB). */
        const size_t ilimit = n - 24; const int hm5 = 5; const u32 nb0 = (u32)acc << 6; u32 nb = nb0;
        while (ip < ilimit) {
            u32 h = LZ6HC2_hash(s + ip, hlog, hm5);
            size_t c = ht[h]; ht[h] = (u32)ip;
            u32 cur = LZ6HC2_rd32(s + ip), off = 0;
            if (w->rep0 <= ip && LZ6HC2_rd32(s + ip - w->rep0) == cur) { off = w->rep0; }
            else if (c && LZ6HC2_rd32(s + c) == cur && ip - c < (1u << 24)) { off = (u32)(ip - c); }
            else { ip += nb++ >> 6; continue; }
            u32 ml = 4 + LZ6HC2_count(s + ip + 4, s + ip + 4 - off, end);
            while (ip > anchor && ip > off && s[ip - 1] == s[ip - 1 - off]) { ip--; ml++; }
            if (ml < LZ6HC2_KD[LZ6HC2_kind(off, (u32)(ip - anchor), w->rep0, w->rep1)].mm) { ip += ml; continue; }
            LZ6HC2_putseq(w, s, ip, ml, off);
            ip += ml; anchor = w->anchor; nb = nb0;
            if (ip < ilimit) ht[LZ6HC2_hash(s + ip - 2, hlog, hm5)] = (u32)(ip - 2);
        }
    }
}
