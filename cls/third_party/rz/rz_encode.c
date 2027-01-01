#define _POSIX_C_SOURCE 200809L
#include "rz_enc_priv.h"
#include "rz_tables.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__SSE2__)
#include <emmintrin.h>
#endif

const uint8_t *const STATE = RZ_CODEC;
const uint8_t *const LITCLASS = RZ_CODEC + 14 * 16;
const uint8_t *const LITBIT = RZ_CODEC + 14 * 16 + 256;
const uint8_t *const RZ_NEXT_PTR = RZ_NEXT;
const uint8_t *const RZ_H14_PTR = RZ_H14;
const uint8_t *const RZ_INIT_PTR = RZ_INIT;
const uint8_t *const RZ_CMD_TBL = RZ_CMD;

uint8_t g_rolz_len_sym[272], g_rolz_len_extra[272];
uint8_t g_byte_sym[256], g_byte_extra[256];
uint8_t g_range_a_sym[512], g_range_b_sym[1024], g_range_c_sym[256];
uint16_t g_range_a_extra[512], g_range_b_extra[1024];
uint8_t g_range_c_extra[256];
uint32_t g_dword_raw[32], g_dword_base[32], g_dword_sub;
int g_tables_ready;

void init_enc_tables(void) {
    if (g_tables_ready)
        return;
    rz_tables_init();
    for (int v = 0; v < 256; v++) {
        g_byte_sym[v] = 0;
        g_byte_extra[v] = 0;
        for (int s = 0; s < 16; s++) {
            int n = TAB_BYTE[s];
            int span = n ? (1 << n) : 1;
            int off = (v - BASE_BYTE[s]) & 0xFF;
            if (off < span) {
                g_byte_sym[v] = (uint8_t)s;
                g_byte_extra[v] = (uint8_t)off;
                break;
            }
        }
    }
    for (int s = 0; s < 17; s++) {
        int span = RGB_COUNTS_A[s] ? (1 << RGB_COUNTS_A[s]) : 1;
        for (int x = 0; x < span && RGB_BASES_A[s] + x < 512; x++) {
            g_range_a_sym[RGB_BASES_A[s] + x] = (uint8_t)s;
            g_range_a_extra[RGB_BASES_A[s] + x] = (uint16_t)x;
        }
    }
    for (int s = 0; s < 17; s++) {
        int span = RGB_COUNTS_B[s] ? (1 << RGB_COUNTS_B[s]) : 1;
        for (int x = 0; x < span && RGB_BASES_B[s] + x < 1024; x++) {
            g_range_b_sym[RGB_BASES_B[s] + x] = (uint8_t)s;
            g_range_b_extra[RGB_BASES_B[s] + x] = (uint16_t)x;
        }
    }
    for (int s = 0; s < 16; s++) {
        int span = PAIR_COUNTS_C[s] ? (1 << PAIR_COUNTS_C[s]) : 1;
        for (int x = 0; x < span && PAIR_BASES_C[s] + x < 256; x++) {
            g_range_c_sym[PAIR_BASES_C[s] + x] = (uint8_t)s;
            g_range_c_extra[PAIR_BASES_C[s] + x] = (uint8_t)x;
        }
    }
    for (int s = 0; s < 22; s++) {
        int span = RZ_LEN_EXTRA[s] ? (1 << RZ_LEN_EXTRA[s]) : 1;
        int base = (int)RZ_LEN_BASE[s];
        for (int x = 0; x < span && base + x < 272; x++) {
            g_rolz_len_sym[base + x] = (uint8_t)s;
            g_rolz_len_extra[base + x] = (uint8_t)x;
        }
    }
    init_len_symbol_tables();
    g_dword_sub = (uint32_t)RZ_DWORD[0x140] | ((uint32_t)RZ_DWORD[0x141] << 8) |
                  ((uint32_t)RZ_DWORD[0x142] << 16) | ((uint32_t)RZ_DWORD[0x143] << 24);
    for (int s = 0; s < 32; s++) {
        const uint8_t *p = RZ_DWORD + 0x38 + s * 4;
        g_dword_raw[s] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        g_dword_base[s] = g_dword_raw[s] - g_dword_sub;
    }
    g_tables_ready = 1;
}

#define LEN_COST_CACHE(cache, last, sym, price) \
    do { \
        if ((sym) != (last)) { \
            (last) = (sym); \
            (cache)[(sym)] = (price); \
        } \
    } while (0)

/* Fast 8-byte-at-a-time match length comparison */
static inline size_t match_len_fast(const uint8_t *a, const uint8_t *b, size_t max_len) {
    size_t len = 0;
#if defined(__SSE2__)
    while (len + 16 <= max_len) {
        __m128i va = _mm_loadu_si128((const __m128i *)(a + len));
        __m128i vb = _mm_loadu_si128((const __m128i *)(b + len));
        unsigned mask = (unsigned)_mm_movemask_epi8(_mm_cmpeq_epi8(va, vb));
        if (mask != 0xFFFFu)
            return len + (size_t)__builtin_ctz((~mask) & 0xFFFFu);
        len += 16;
    }
#endif
    while (len + 8 <= max_len) {
        uint64_t va, vb;
        memcpy(&va, a + len, 8);
        memcpy(&vb, b + len, 8);
        if (va != vb)
            return len + (size_t)(__builtin_ctzll(va ^ vb) >> 3);
        len += 8;
    }
    while (len < max_len && a[len] == b[len])
        len++;
    return len;
}

/* Bytes before the stream start read as zero, matching the decoder window prefix. */
static inline size_t match_len_hist(const uint8_t *data, size_t n, size_t pos, uint32_t dist, size_t max_len) {
    size_t len = 0;
    if (dist == 0)
        return 0;
    if (pos >= dist)
        return match_len_fast(data + pos, data + pos - dist, max_len);
    while (len < max_len && pos + len < n) {
        size_t src = pos + len;
        uint8_t b = (dist > src) ? 0 : data[src - dist];
        if (b != data[pos + len])
            break;
        len++;
    }
    return len;
}


/* Lazy sequential state for handler 14 pricing (zero upfront cost, no leak) */

/* Sliding ring buffer DP state */
typedef struct {
    size_t cap;
    size_t mask;
    uint64_t *best;
    Step *prev;
    size_t *from;
    size_t *rolz_link;
    uint8_t *state_at;
    uint32_t *queue_at;
} DpBuf;

static int dp_init(DpBuf *dp, size_t cap) {
    memset(dp, 0, sizeof *dp);
    dp->cap = cap;
    dp->mask = cap - 1;
    dp->best = malloc(cap * sizeof(uint64_t));
    dp->prev = calloc(cap, sizeof(Step));
    dp->from = malloc(cap * sizeof(size_t));
    dp->rolz_link = malloc(cap * sizeof(size_t));
    dp->state_at = calloc(cap, 1);
    dp->queue_at = calloc(cap * 4, sizeof(uint32_t));
    if (!dp->best || !dp->prev || !dp->from || !dp->rolz_link || !dp->state_at || !dp->queue_at)
        return -1;
    for (size_t i = 0; i < cap; i++) {
        dp->best[i] = UINT64_MAX;
        dp->from[i] = i;
        dp->rolz_link[i] = i;
    }
    return 0;
}

static void dp_free(DpBuf *dp) {
    free(dp->best);
    free(dp->prev);
    free(dp->from);
    free(dp->rolz_link);
    free(dp->state_at);
    free(dp->queue_at);
    memset(dp, 0, sizeof *dp);
}

static int dp_grow(DpBuf *dp, size_t base, size_t valid_end) {
    size_t ncap = dp->cap * 2;
    size_t nmask = ncap - 1;
    uint64_t *best = malloc(ncap * sizeof(uint64_t));
    Step *prev = calloc(ncap, sizeof(Step));
    size_t *from = malloc(ncap * sizeof(size_t));
    size_t *rolz_link = malloc(ncap * sizeof(size_t));
    uint8_t *state_at = calloc(ncap, 1);
    uint32_t *queue_at = calloc(ncap * 4, sizeof(uint32_t));
    if (!best || !prev || !from || !rolz_link || !state_at || !queue_at) {
        free(best); free(prev); free(from); free(rolz_link); free(state_at); free(queue_at);
        return -1;
    }
    for (size_t i = 0; i < ncap; i++) {
        best[i] = UINT64_MAX;
        from[i] = i;
        rolz_link[i] = i;
    }
    for (size_t idx = base; idx <= valid_end; idx++) {
        size_t o = idx & dp->mask;
        size_t n = idx & nmask;
        best[n] = dp->best[o];
        prev[n] = dp->prev[o];
        from[n] = dp->from[o];
        rolz_link[n] = dp->rolz_link[o];
        state_at[n] = dp->state_at[o];
        memcpy(queue_at + n * 4, dp->queue_at + o * 4, 16);
    }
    free(dp->best); free(dp->prev); free(dp->from); free(dp->rolz_link);
    free(dp->state_at); free(dp->queue_at);
    dp->best = best; dp->prev = prev; dp->from = from; dp->rolz_link = rolz_link;
    dp->state_at = state_at; dp->queue_at = queue_at;
    dp->cap = ncap;
    dp->mask = nmask;
    return 0;
}

static inline size_t path_cut_dp(const DpBuf *dp, size_t filled, size_t start, size_t base) {
    size_t r13 = start, eax = filled;
    size_t rel = start - base;
    size_t stop_at = base + (rel > 136 ? rel - 136 : 0);
    const size_t *from = dp->from;
    size_t mask = dp->mask;
    size_t lo_i = start & mask;
    size_t hi_i = filled & mask;
    if (filled >= start && filled - start <= mask && lo_i <= hi_i) {
        size_t off = hi_i;
        while (eax != r13) {
            size_t edi = from[off];
            if (edi < r13) {
                if (edi >= base && edi <= stop_at)
                    return 0;
                r13 = edi;
                if (eax == 0)
                    break;
            }
            eax--;
            off = eax & mask;
        }
        return r13;
    }
    while (eax != r13) {
        size_t edi = from[eax & mask];
        if (edi < r13) {
            if (edi >= base && edi <= stop_at)
                return 0;
            r13 = edi;
            if (eax == 0)
                break;
        }
        eax--;
    }
    return r13;
}

static inline void reset_dp_slot(DpBuf *dp, size_t idx) {
    size_t s = idx & dp->mask;
    dp->best[s] = UINT64_MAX;
    dp->from[s] = idx;
    dp->rolz_link[s] = idx;
}

static inline int relax_gap(const uint8_t *data, size_t n, size_t end, uint32_t dist) {
    for (int g = 1; g <= 3; g++) {
        if (end + (size_t)g < n && data[end + (size_t)g] == data[end + (size_t)g - dist])
            return g;
    }
    return 0;
}

static void relax_comb(const uint8_t *m, const uint8_t *data, size_t n,
                       size_t pos, int st, const uint32_t *q0,
                       int first_kind, uint32_t dist, int symidx, size_t ml,
                       int gap, uint32_t first_cost, uint64_t base_cost,
                       DpBuf *dp, size_t *filled, size_t *valid_end) {
    size_t end = pos + ml;
    if (end >= n || dist < 1 || dist > pos || gap <= 0)
        return;
    if (data[end] == data[end - dist])
        return;
    int s1 = (first_kind == 1) ? STATE[1 * 14 + st]
           : (first_kind == 2) ? STATE[2 * 14 + st]
           : STATE[3 * 14 + st];
    uint32_t q1[4];
    memcpy(q1, q0, 16);
    if (first_kind == 1)
        queue_short(q1, dist, symidx);
    else
        queue_long(q1, dist);
    uint32_t gcost = 0;
    int gs = s1;
    for (int k = 0; k < gap; k++) {
        uint32_t lc = literal_cost_full(m, data, end + (size_t)k, gs, dist);
        gcost += lc;
        gs = STATE[4 * 14 + gs];
    }
    size_t pos_cont = end + (size_t)gap;
    size_t contmax = match_len_hist(data, n, pos_cont, dist,
                                    (n - pos_cont < 136) ? (n - pos_cont) : 136);
    if (contmax == 0)
        return;
    size_t lim = pos_cont + contmax;
    if (lim > n)
        lim = n;
    if (*filled < lim)
        *filled = lim;
    while (*valid_end < lim) {
        (*valid_end)++;
        reset_dp_slot(dp, *valid_end);
    }
    DecPrices cdp;
    compute_decision_prices(m, data, pos_cont, gs, &cdp);
    uint32_t dist0_p = cdp.sh + sym_price(m, 0xA790 + gs * 32, 0, 16);
    int len_model = 0xA950 + (gs * 2) * 32;
    uint64_t prefix_cost = base_cost + first_cost + gcost + dist0_p;
    size_t pos_rlink = dp->rolz_link[pos & dp->mask];
    uint64_t len_cost[16];
    int len_cost_sym = -1;
    for (size_t bp = 1; bp <= contmax; bp++) {
        size_t j = pos_cont + bp;
        if (j > n)
            break;
        int len_sym = g_short_len_sym[bp];
        if (len_sym == 0xFF)
            continue;
        LEN_COST_CACHE(len_cost, len_cost_sym, len_sym,
                       sym_price(m, len_model, len_sym, 16) + ((uint32_t)SHORT_EXTRA[len_sym] << 9));
        uint64_t total = prefix_cost + len_cost[len_sym];
        size_t js = j & dp->mask;
        if (total < dp->best[js]) {
            dp->best[js] = total;
            dp->prev[js] = (Step){(int32_t)dist, (uint16_t)ml, PK_C, (uint8_t)first_kind, (uint8_t)gap, (uint8_t)bp, (uint32_t)symidx};
            dp->from[js] = pos;
            dp->rolz_link[js] = (first_kind == 1) ? pos_rlink : j;
            dp->state_at[js] = 7;
            memcpy(dp->queue_at + js * 4, q1, 16);
        }
    }
}

int allow_rolz = 1;
int allow_rolz_comb = 1;

static inline void fcc_update_jprice(FilterCostCache *fc, const uint8_t *m) {
    for (int s = 0; s < 16; s++)
        fc->jprice[s] = sym_price(m, 0x9AC0, s, 16);
    fc->jdirty = 0;
}

static void compress_cleanup(Enc *e, uint8_t *pad, DpBuf *dp, MatchIndex *mi,
                             Step *rawsteps, Step *steps) {
    free(rawsteps);
    free(steps);
    match_index_destroy(mi);
    dp_free(dp);
    rolz_clear(e->rolz);
    rt_free(&e->rtree);
    free(e->recs);
    free(e->win);
    free(pad);
}

int compress_bytes(const uint8_t *data, size_t n, uint32_t window, RzEncBlock **out, size_t *out_n,
                          size_t **flush_pos, size_t *flush_n) {
    if (flush_pos)
        *flush_pos = NULL;
    if (flush_n)
        *flush_n = 0;
    init_enc_tables();
    Enc e;
    memset(&e, 0, sizeof e);
    memcpy(e.m, RZ_INIT, sizeof e.m);
    uint8_t *pad = NULL;
    DpBuf dp;
    memset(&dp, 0, sizeof dp);
    MatchIndex *mi = NULL;
    Step *rawsteps = NULL, *steps = NULL;
    size_t step_cap = 0;
    size_t *marks = NULL, nmarks = 0, mark_cap = 0, next_mark = 1048576;
    H9Ctx h9;
    h9_ctx_init(&h9, e.m);
    h9.signed_err = h9_find_bmp(&h9, data, n);
    e.h9 = &h9;
    if (rt_init(&e.rtree, window) != 0)
        goto fail;
    e.bias = 0xFF0;
    e.win_cap = n + e.bias + 0x2000;
    e.win = calloc(e.win_cap, 1);
    e.pending = data;
    /* Bounds invariant: pad has n+64 zero bytes.  Prefix hashes read up to
     * 8 bytes at positions < n, filter lookahead stays within 32 bytes past
     * n, and match scans use min(i+199, n); n+64 covers all of them. */
    pad = calloc(n + 64, 1);
    if (!pad)
        goto fail;
    if (n)
        memcpy(pad, data, n);
    data = pad;
    e.pending = pad;
    e.in_n = n + 64;

    H14Pricer h14;
    h14_init(&h14);
    H10Pricer h10p;
    h10p_init(&h10p);
    H12Pricer h12p[2];
    h12p_init(&h12p[0], 0, 0x12850);
    h12p_init(&h12p[1], 1, 0x12c60);
    H13Pricer h13p[2];
    h13p_init(&h13p[0], 0, 0x13520, 0x13830);
    h13p_init(&h13p[1], 1, 0x13cd0, 0x13fe0);
    H11Pricer h11p;
    h11p_init(&h11p);
    FilterCostCache fcc;
    fcc_init(&fcc);

    if (!e.win || dp_init(&dp, 4096) != 0 || (mi = match_index_create(data, n, window)) == NULL)
        goto fail;

    dp.best[0] = 0;
    dp.from[0] = 0;
    dp.rolz_link[0] = 0;
    dp.state_at[0] = 0;
    memcpy(dp.queue_at, e.m + 0x98, 16);

    size_t base = 0, pos = 0, valid_end = 0;
    size_t filled = n < 32 ? n : 32;
    valid_end = filled;

    while (base < n) {
        size_t cut;
        int forced = 0;
        if (pos >= base + 0xFF0 && base + 0xFF0 < n) {
            cut = base + 0xFF0;
            forced = 1;
            if (filled < cut)
                filled = cut;
            if (filled - base >= dp.cap - 512) {
                if (dp_grow(&dp, base, valid_end) != 0)
                    goto fail;
            }
            while (valid_end < filled) {
                valid_end++;
                reset_dp_slot(&dp, valid_end);
            }
        } else if (pos < n) {
            size_t new_filled = filled;
            if (new_filled < pos + 9)
                new_filled = pos + 9 < n ? pos + 9 : n;
            if (new_filled < pos + 1)
                new_filled = pos + 1;
            if (new_filled > filled)
                filled = new_filled;
            size_t need_hi = (filled > pos ? filled : pos) + 512;
            if (need_hi - base >= dp.cap) {
                if (dp_grow(&dp, base, valid_end) != 0)
                    goto fail;
            }
            while (valid_end < filled + 512 && valid_end < n + 32) {
                valid_end++;
                reset_dp_slot(&dp, valid_end);
            }
        }
        if (!forced && pos < n) {
            size_t i = pos;
            if (e.rtree.node && i + 8 < n) {
                uint32_t pv;
                memcpy(&pv, data + i + 7, 4);
                __builtin_prefetch(&e.rtree.h4[rt_mix((pv >> 16) ^ (pv ^ 0x3du)) >> e.rtree.shift], 0, 1);
                uint32_t ptv = pv << 8;
                __builtin_prefetch(&e.rtree.h3[rt_mix((ptv >> 16) ^ (ptv ^ 0x3du)) >> 12], 0, 1);
            }
            h9_bmp_step(&h9, data, n, i);
            uint32_t cand_len32[200], cand_dist32[200];
            size_t ncand = match_index_candidates(mi, i, cand_len32, cand_dist32, 200);
            size_t is = i & dp.mask;
            uint64_t bi = dp.best[is];
            if (bi != UINT64_MAX) {
                int st = dp.state_at[is];
                size_t is_rlink = dp.rolz_link[is];
                uint32_t qv[4];
                memcpy(qv, dp.queue_at + is * 4, 16);
                const uint8_t *pm = e.m;
                DecPrices decp;
                compute_decision_prices(pm, data, i, st, &decp);

                /* BMP handler 9 pricing adapts a running model at every eligible
                 * position, even when the DP limit means the candidate cannot win. */
                uint32_t h9_cost = 0;
                int h9_ready_cost = 0;
                if (h9_bmp24_stride(&h9, i)) {
                    if (filter_cost_dp(pm, data, n, i, 9, decp.jump, &h9, &h14, h12p, h13p, &h11p, &h10p,
                                       &fcc, UINT64_MAX, &h9_cost) == 0)
                        h9_ready_cost = 1;
                }

                {
                    int covered = 1;
                    int sh_next_st = (1 * 14 + st < 14 * 16) ? STATE[1 * 14 + st] : 0;
                    int sh_dist_model = 0xA790 + st * 32;
                    size_t sh_cap = (n - i < 136) ? (n - i) : 136;
                    for (int s = 0; s < 16; s++) {
                        uint32_t dist = (uint32_t)(SHORT_B100[s] + (int)qv[SHORT_B120[s]]);
                        if (dist < 1 || dist > i + 0xFF0u)
                            continue;
                        size_t ml = match_len_hist(data, n, i, dist, sh_cap);
                        if ((int)ml < covered)
                            continue;
                        if (filled < i + ml) {
                            filled = i + ml < n ? i + ml : n;
                            while (valid_end < filled) {
                                valid_end++;
                                reset_dp_slot(&dp, valid_end);
                            }
                        }
                        uint32_t nextq[4];
                        memcpy(nextq, qv, 16);
                        queue_short(nextq, dist, s);
                        uint32_t sh_dist_p = decp.sh + sym_price(pm, sh_dist_model, s, 16);
                        int sh_len_model = 0xA950 + ((s == 0 ? 0 : 1) + st * 2) * 32;
                        uint32_t last_fc = 0;
                        int have_last_fc = 0;
                        uint32_t sh_len_cost[16];
                        int sh_len_csym = -1;
                        for (int ln = covered; ln <= (int)ml; ln++) {
                            int len_sym = g_short_len_sym[ln];
                            if (len_sym == 0xFF)
                                continue;
                            LEN_COST_CACHE(sh_len_cost, sh_len_csym, len_sym,
                                           sym_price(pm, sh_len_model, len_sym, 16) + ((uint32_t)SHORT_EXTRA[len_sym] << 9));
                            uint32_t c = sh_dist_p + sh_len_cost[len_sym];
                            if (ln == (int)ml) {
                                last_fc = c;
                                have_last_fc = 1;
                            }
                            size_t js = (i + (size_t)ln) & dp.mask;
                            if (bi + c < dp.best[js]) {
                                dp.best[js] = bi + c;
                                dp.prev[js] = (Step){(int32_t)dist, (uint16_t)ln, PK_S, 0, 0, 0, 0};
                                dp.from[js] = i;
                                dp.rolz_link[js] = is_rlink;
                                dp.state_at[js] = (uint8_t)sh_next_st;
                                memcpy(dp.queue_at + js * 4, nextq, 16);
                            }
                        }
                        if (have_last_fc && i + ml < n && dist <= i &&
                            data[i + ml] != data[i + ml - dist]) {
                            int gap = relax_gap(data, n, i + ml, dist);
                            if (gap)
                                relax_comb(pm, data, n, i, st, qv, 1, dist, s, ml, gap,
                                           last_fc, bi, &dp, &filled, &valid_end);
                        }
                        covered = (int)ml + 1;
                    }

                /* ROLZ must stay before the long-match section: the oracle relaxes
                 * ROLZ first, so equal-cost long/ROLZ ties resolve to the ROLZ token. */
                /* ROLZ */
                if (allow_rolz && i > 0) {
                    uint8_t prev = data[i - 1];
                    const RolzHist *h = &e.rolz[prev];
                    size_t best_match = 0;
                    size_t cstart[64];
                    size_t cmatch[64];
                    uint32_t cprice[64];
                    int ncand = 0;
                    size_t rawbest = 1;
                    uint32_t walk_n = 0;
                    size_t max_len = n - i;
                    if (max_len > 137)
                        max_len = 137;
                    if (base < i) {
                        size_t at = is_rlink;
                        int seen = 0;
                        while (at > base && seen < 16 && ncand < 64) {
                            size_t start = dp.from[at & dp.mask];
                            if (start < base || start >= at)
                                break;
                            Step ast = dp.prev[at & dp.mask];
                            at = dp.rolz_link[start & dp.mask];
                            seen++;
                            size_t try_src[2];
                            int ntry = 0;
                            if (ast.kind == PK_M || (ast.kind == PK_C && ast.c == 3)) {
                                if (start < n && data[start] == prev)
                                    try_src[ntry++] = start + 1;
                            }
                            if (start > 0 && data[start - 1] == prev)
                                try_src[ntry++] = start;
                            for (int ti = 0; ti < ntry; ti++) {
                                size_t src = try_src[ti];
                                if (src != 0 && src < i) {
                                    size_t match = match_len_fast(data + i, data + src, max_len);
                                    if (match + 1 > rawbest) {
                                        cstart[ncand] = src;
                                        cmatch[ncand] = match;
                                        cprice[ncand] = walk_n;
                                        ncand++;
                                        rawbest = match + 1;
                                        if (rawbest > 0x88)
                                            break;
                                    }
                                }
                                walk_n++;
                            }
                            if (rawbest > 0x88)
                                break;
                        }
                    }
                    if (e.rtree.node && ncand < 64) {
                        uint8_t cur[8];
                        ptrdiff_t cpos = (ptrdiff_t)i - 1;
                        rt_bytes(data, n, cpos, cur);
                        uint32_t v;
                        memcpy(&v, cur, 4);
                        uint32_t n4 = e.rtree.h4[rt_mix((v >> 16) ^ (v ^ 0x3du)) >> e.rtree.shift];
                        uint32_t tv = v << 8;
                        uint32_t n3 = e.rtree.h3[rt_mix((tv >> 16) ^ (tv ^ 0x3du)) >> 12];
                        uint32_t n2 = e.rtree.h2[(uint32_t)cur[0] | ((uint32_t)cur[1] << 8)];
                        if (rawbest == 1 && e.rtree.counter - n2 < e.rtree.age && n3 != n2 && n4 != n2) {
                            RNode *sn = &e.rtree.node[rt_slot(&e.rtree, n2)];
                            if ((uint32_t)cpos - sn->pos < e.rtree.dist) {
                                cstart[ncand] = (size_t)sn->pos + 1;
                                cmatch[ncand] = 1;
                                cprice[ncand] = walk_n + e.rtree.ctx[prev] - sn->seq;
                                ncand++;
                                rawbest = 2;
                            }
                        }
                        if (rawbest <= 2 && e.rtree.counter - n3 < e.rtree.age && n4 != n3) {
                            RNode *sn = &e.rtree.node[rt_slot(&e.rtree, n3)];
                            if ((uint32_t)cpos - sn->pos < e.rtree.dist) {
                                size_t raw = rt_common(data, n, cpos, (ptrdiff_t)sn->pos, 0);
                                if (raw >= 3) {
                                    cstart[ncand] = (size_t)sn->pos + 1;
                                    cmatch[ncand] = 2;
                                    cprice[ncand] = walk_n + e.rtree.ctx[prev] - sn->seq;
                                    ncand++;
                                    rawbest = 3;
                                }
                            }
                        }
                        uint32_t walk = n4;
                        uint32_t ml = 0, mr = 0;
                        for (int depth = RT_DEPTH; depth > 1 && ncand < 64; depth--) {
                            if (e.rtree.counter - walk >= e.rtree.age)
                                break;
                            RNode *wn = &e.rtree.node[rt_slot(&e.rtree, walk)];
                            if ((uint32_t)cpos - wn->pos >= e.rtree.dist)
                                break;
                            size_t floor = ml < mr ? ml : mr;
                            size_t raw = rt_common(data, n, cpos, (ptrdiff_t)wn->pos, floor);
                            if (raw > 0x88)
                                raw = 0x89;
                            if (raw > rawbest) {
                                size_t match = raw - 1;
                                if (match > max_len)
                                    match = max_len;
                                cstart[ncand] = (size_t)wn->pos + 1;
                                cmatch[ncand] = match;
                                cprice[ncand] = walk_n + e.rtree.ctx[prev] - wn->seq;
                                ncand++;
                                rawbest = raw;
                                if (raw > 0x88)
                                    break;
                            }
                            if (rt_at(data, n, cpos + (ptrdiff_t)raw) < rt_at(data, n, (ptrdiff_t)wn->pos + (ptrdiff_t)raw)) {
                                mr = (uint32_t)raw;
                                walk = wn->left;
                            } else {
                                ml = (uint32_t)raw;
                                walk = wn->right;
                            }
                        }
                    }
                    if (ncand > 0) {
                        uint8_t cfound[64];
                        RolzEntry cent[64];
                        uint32_t cdelta[64];
                        int need_full = 0, spec_rem = 0;
                        size_t min_spec = SIZE_MAX, max_spec = 0;
                        for (int ci = 0; ci < ncand; ci++) {
                            cfound[ci] = 0;
                            if (cstart[ci] < base) {
                                need_full = 1;
                            } else if (cstart[ci] < i) {
                                spec_rem++;
                                if (cstart[ci] < min_spec) min_spec = cstart[ci];
                                if (cstart[ci] > max_spec) max_spec = cstart[ci];
                            }
                        }
                        uint32_t path_k = 0;
                        if (base < i && (need_full || spec_rem > 0)) {
                            size_t at = is_rlink;
                            while (at > base) {
                                size_t start = dp.from[at & dp.mask];
                                if (start < base || start >= at)
                                    break;
                                Step ast = dp.prev[at & dp.mask];
                                if (!need_full && (spec_rem == 0 || start + 1 < min_spec))
                                    break;
                                if (start > 0) {
                                    if (ast.kind == PK_M || (ast.kind == PK_C && ast.c == 3)) {
                                        if (data[start] == prev) {
                                            size_t tp = start + 1;
                                            if (spec_rem > 0 && tp >= min_spec && tp <= max_spec) {
                                                for (int ci = 0; ci < ncand; ci++) {
                                                    if (!cfound[ci] && cstart[ci] == tp) {
                                                        cfound[ci] = 1;
                                                        cent[ci] = (RolzEntry){tp, (uint8_t)(ast.b - 1), 0};
                                                        cdelta[ci] = path_k;
                                                        spec_rem--;
                                                    }
                                                }
                                            }
                                            path_k++;
                                        }
                                        if (data[start - 1] == prev) {
                                            size_t tp = start;
                                            if (spec_rem > 0 && tp >= min_spec && tp <= max_spec) {
                                                for (int ci = 0; ci < ncand; ci++) {
                                                    if (!cfound[ci] && cstart[ci] == tp) {
                                                        cfound[ci] = 1;
                                                        cent[ci] = (RolzEntry){tp, (uint8_t)ast.b, 0};
                                                        cdelta[ci] = path_k;
                                                        spec_rem--;
                                                    }
                                                }
                                            }
                                            path_k++;
                                        }
                                    } else if (ast.kind == PK_R || (ast.kind == PK_C && ast.c == 2)) {
                                        if (data[start - 1] == prev) {
                                            size_t tp = start;
                                            if (spec_rem > 0 && tp >= min_spec && tp <= max_spec) {
                                                for (int ci = 0; ci < ncand; ci++) {
                                                    if (!cfound[ci] && cstart[ci] == tp) {
                                                        cfound[ci] = 1;
                                                        cent[ci] = (RolzEntry){tp, (uint8_t)ast.b, 0};
                                                        cdelta[ci] = path_k;
                                                        spec_rem--;
                                                    }
                                                }
                                            }
                                            path_k++;
                                        }
                                    }
                                }
                                at = dp.rolz_link[start & dp.mask];
                            }
                        }
                        if (need_full && h->count > 0) {
                            for (int ci = 0; ci < ncand; ci++) {
                                if (!cfound[ci] && cstart[ci] < base) {
                                    uint32_t rev_idx = 0;
                                    if (rolz_committed_find(h, cstart[ci], &cent[ci], &rev_idx)) {
                                        cfound[ci] = 1;
                                        cdelta[ci] = path_k + rev_idx;
                                    }
                                }
                            }
                        }
                        int rz_imodel = 0xB5D0 + (int)prev * 64;
                        int rz_next_st = (2 * 14 + st < 14 * 16) ? STATE[2 * 14 + st] : 0;
                        for (int ci = 0; ci < ncand; ci++) {
                            if (!cfound[ci])
                                continue;
                            RolzEntry *ent = &cent[ci];
                            if (ent->pos >= i)
                                continue;
                            size_t match = cmatch[ci];
                            if (match <= best_match)
                                continue;
                            size_t prev_match = best_match;
                            best_match = match;
                            uint32_t delta = cdelta[ci];
                            uint32_t price_delta = cprice[ci];
                            int use_base = 0;
                            int lctx = rolz_lctx(price_delta, ent->len, ent->pred_len, &use_base);
                            int lo = use_base - 136;
                            if (lo < 1)
                                lo = 1;
                            int hi = use_base + 135;
                            if (hi > (int)match)
                                hi = (int)match;
                            if (hi > 136)
                                hi = 136;
                            if (hi < lo)
                                continue;
                            if (filled < i + (size_t)hi) {
                                filled = i + (size_t)hi < n ? i + (size_t)hi : n;
                                while (valid_end < filled) {
                                    valid_end++;
                                    reset_dp_slot(&dp, valid_end);
                                }
                            }
                            int isym, iextra;
                            if (rolz_index_sym_fast(price_delta, &isym, &iextra))
                                continue;
                            uint32_t rz_ip = decp.rz + sym_price(pm, rz_imodel, isym, 32) + ((uint32_t)RZ_IDX_EXTRA[isym] << 9);
                            int rz_lmodel = 0xACD0 + lctx * 48;
                            uint32_t nextq[4];
                            memcpy(nextq, qv, 16);
                            queue_long(nextq, (uint32_t)(i - ent->pos));
                            int len_lo = lo;
                            if (len_lo < (int)prev_match + 1)
                                len_lo = (int)prev_match + 1;
                            uint32_t last_fc = 0;
                            int have_last_fc = 0;
                            uint32_t rz_len_cost[22];
                            int rz_len_csym = -1;
                            for (int mlen = len_lo; mlen <= hi; mlen++) {
                                int lsym, lextra;
                                if (rolz_len_sym_fast(mlen - use_base, &lsym, &lextra))
                                    continue;
                                LEN_COST_CACHE(rz_len_cost, rz_len_csym, lsym,
                                               sym_price(pm, rz_lmodel, lsym, 24) + ((uint32_t)RZ_LEN_EXTRA[lsym] << 9));
                                uint32_t c = rz_ip + rz_len_cost[lsym];
                                if (mlen == hi) {
                                    last_fc = c;
                                    have_last_fc = 1;
                                }
                                size_t j = i + (size_t)mlen;
                                size_t js = j & dp.mask;
                                if (bi + c < dp.best[js]) {
                                    dp.best[js] = bi + c;
                                    dp.prev[js] = (Step){(int32_t)delta, (uint16_t)mlen, PK_R, 0, 0, 0, 0};
                                    dp.from[js] = i;
                                    dp.rolz_link[js] = j;
                                    dp.state_at[js] = (uint8_t)rz_next_st;
                                    memcpy(dp.queue_at + js * 4, nextq, 16);
                                }
                            }
                            if (allow_rolz_comb) {
                                if (!have_last_fc) {
                                    int lsym, lextra;
                                    if (rolz_len_sym_fast(hi - use_base, &lsym, &lextra) == 0) {
                                        last_fc = rz_ip + sym_price(pm, rz_lmodel, lsym, 24) + ((uint32_t)RZ_LEN_EXTRA[lsym] << 9);
                                        have_last_fc = 1;
                                    }
                                }
                                {
                                    uint32_t rdist = (uint32_t)(i - ent->pos);
                                    if (have_last_fc && i + (size_t)hi < n && rdist <= i &&
                                        data[i + (size_t)hi] != data[i + (size_t)hi - rdist]) {
                                        int gap = relax_gap(data, n, i + (size_t)hi, rdist);
                                        if (gap)
                                            relax_comb(pm, data, n, i, st, qv, 2, rdist,
                                                       (int)delta, (size_t)hi, gap, last_fc,
                                                       bi, &dp, &filled, &valid_end);
                                    }
                                }
                            }
                        }
                    }
                }

                    if (ncand > 0) {
                        size_t prev_len = 1;
                        int next_st = (3 * 14 + st < 14 * 16) ? STATE[3 * 14 + st] : 0;
                        for (size_t ci = 0; ci < ncand; ci++) {
                            size_t best_dist = cand_dist32[ci];
                            size_t max_len = cand_len32[ci] < 137 ? cand_len32[ci] : 137;
                            size_t ln0 = prev_len + 1;
                            if (ln0 < 2)
                                ln0 = 2;
                            if (max_len < ln0) {
                                prev_len = cand_len32[ci];
                                continue;
                            }
                            if (filled < i + max_len) {
                                filled = i + max_len < n ? i + max_len : n;
                                while (valid_end < filled) {
                                    valid_end++;
                                    reset_dp_slot(&dp, valid_end);
                                }
                            }
                            uint32_t dist32 = (uint32_t)best_dist;
                            uint32_t slot = dist32 - 1u;
                            int len_slot = (31 - __builtin_clz(slot + 256u)) - 8;
                            if (len_slot < 0)
                                len_slot = 0;
                            uint32_t local = slot - 256u * ((1u << len_slot) - 1u);
                            int mag = dist32 ? (31 - __builtin_clz(dist32)) : 0;
                            uint32_t lg_dist_p = decp.lg
                                + sym_price(pm, 0x9AE0, len_slot, 24)
                                + sym_price(pm, 0x9DD0 + len_slot * 32, (int)(local & 0xFu), 16)
                                + sym_price(pm, 0x9B10 + len_slot * 32, (int)((local >> 4) >> len_slot), 16)
                                + ((uint32_t)len_slot << 9);
                            int lg_len_model = 0xA090 + ((mag >> 3) + st * 4) * 32;
                            uint32_t nextq[4];
                            memcpy(nextq, qv, 16);
                            queue_long(nextq, dist32);
                            uint32_t last_fc = 0;
                            int have_last_fc = 0;
                            uint32_t lg_len_cost[16];
                            int lg_len_csym = -1;
                            for (size_t ln = ln0; ln <= max_len; ln++) {
                                int len_sym = g_long_len_sym[ln];
                                if (len_sym == 0xFF)
                                    continue;
                                LEN_COST_CACHE(lg_len_cost, lg_len_csym, len_sym,
                                               sym_price(pm, lg_len_model, len_sym, 16) + ((uint32_t)LONG_EXTRA[len_sym] << 9));
                                uint32_t c = lg_dist_p + lg_len_cost[len_sym];
                                if (ln == max_len) {
                                    last_fc = c;
                                    have_last_fc = 1;
                                }
                                size_t j = i + ln;
                                size_t js = j & dp.mask;
                                if (bi + c < dp.best[js]) {
                                    dp.best[js] = bi + c;
                                    dp.prev[js] = (Step){(int32_t)best_dist, (uint16_t)ln, PK_M, 0, 0, 0, 0};
                                    dp.from[js] = i;
                                    dp.rolz_link[js] = j;
                                    dp.state_at[js] = (uint8_t)next_st;
                                    memcpy(dp.queue_at + js * 4, nextq, 16);
                                }
                            }
                            if (have_last_fc && i + max_len < n && dist32 >= 1 && dist32 <= i &&
                                data[i + max_len] != data[i + max_len - dist32]) {
                                int gap = relax_gap(data, n, i + max_len, dist32);
                                if (gap)
                                    relax_comb(pm, data, n, i, st, qv, 3, dist32, 0, max_len, gap,
                                               last_fc, bi, &dp, &filled, &valid_end);
                            }
                            prev_len = cand_len32[ci];
                        }
                    }
                }

                /* Literal */
                {
                    uint32_t c = literal_cost_dp(pm, data, i, st, qv[0], decp.lit);
                    size_t js = (i + 1) & dp.mask;
                    if (bi + c < dp.best[js]) {
                        int idx = 4 * 14 + st;
                        dp.best[js] = bi + c;
                        dp.prev[js] = (Step){data[i], 0, PK_L, 0, 0, 0, 0};
                        dp.from[js] = i;
                        dp.rolz_link[js] = is_rlink;
                        dp.state_at[js] = (uint8_t)(idx < 14 * 16 ? STATE[idx] : 0);
                        memcpy(dp.queue_at + js * 4, qv, 16);
                    }
                }

                /* Jump-table filters */
                if (fcc.jdirty)
                    fcc_update_jprice(&fcc, pm);
                if ((pos & 31u) <= 3 && filled < pos + 32)
                    filled = pos + 32;
                int long_syms[4];
                int nlong = 0;
                switch (i & 31u) {
                case 0:
                    long_syms[nlong++] = 15;
                    long_syms[nlong++] = 14;
                    long_syms[nlong++] = 10;
                    long_syms[nlong++] = 12;
                    break;
                case 1:
                    long_syms[nlong++] = 12;
                    break;
                case 2:
                    long_syms[nlong++] = 11;
                    long_syms[nlong++] = 13;
                    break;
                case 3:
                    long_syms[nlong++] = 13;
                    break;
                default:
                    break;
                }
                uint32_t raw08[9];
                uint32_t mask08 = 0;
                if (i >= 12) {
                    uint32_t dirty = fcc.dirty & 0x1FFu;
                    uint64_t b8 = dp.best[(i + 8) & dp.mask];
                    uint64_t b9 = dp.best[(i + 9) & dp.mask];
                    for (int sym = 0; sym < 9; sym++) {
                        if (dirty & (1u << sym))
                            continue;
                        uint64_t bj = (sym == 2 || sym == 7) ? b9 : b8;
                        uint64_t jb = (uint64_t)decp.jump + fcc.jprice[sym];
                        if (bi + jb < bj)
                            mask08 |= 1u << sym;
                    }
                    if (mask08)
                        eval_filter_08_masked(data + i, &fcc, mask08, raw08);
                }
                {
                    size_t need = i + (nlong ? 32 : 12);
                    if (filled < need) {
                        filled = need;
                        if (filled - base >= dp.cap - 512) {
                            if (dp_grow(&dp, base, valid_end) != 0)
                                goto fail;
                        }
                        while (valid_end < filled) {
                            valid_end++;
                            reset_dp_slot(&dp, valid_end);
                        }
                    }
                }
                for (int si = 0; si < 10 + nlong; si++) {
                    int sym = si < 10 ? si : long_syms[si - 10];
                    int flen = filter_len(sym);
                    size_t js = (i + (size_t)flen) & dp.mask;
                    uint32_t c;
                    if (sym <= 8 && (mask08 & (1u << sym))) {
                        c = decp.jump + fcc.jprice[sym] + raw08[sym];
                    } else if (sym == 9) {
                        uint64_t limit = (dp.best[js] == UINT64_MAX) ? UINT64_MAX
                                       : (dp.best[js] > bi ? dp.best[js] - bi : 0);
                        if (limit == 0 || !h9_ready_cost)
                            continue;
                        c = h9_cost;
                    } else if (sym <= 8 && i >= 12 && !(fcc.dirty & (1u << sym))) {
                        continue;
                    } else {
                        uint64_t limit = (dp.best[js] == UINT64_MAX) ? UINT64_MAX
                                       : (dp.best[js] > bi ? dp.best[js] - bi : 0);
                        if (limit == 0)
                            continue;
                        uint32_t jbase = decp.jump + fcc.jprice[sym];
                        if (sym != 9 && (uint64_t)jbase >= limit)
                            continue;
                        if (filter_cost_dp(pm, data, n, i, sym, decp.jump, &h9, &h14, h12p, h13p,
                                           &h11p, &h10p, &fcc, limit, &c) != 0)
                            continue;
                    }
                    if (bi + c < dp.best[js]) {
                        dp.best[js] = bi + c;
                        dp.prev[js] = (Step){sym, 0, PK_J, 0, 0, 0, 0};
                        if (sym == 9)
                            dp.prev[js].b = (uint16_t)h9.stride;
                        dp.from[js] = i;
                        dp.rolz_link[js] = is_rlink;
                        dp.state_at[js] = (uint8_t)(st < 14 * 16 ? STATE[st] : 0);
                        memcpy(dp.queue_at + js * 4, qv, 16);
                    }
                }
            }
            cut = path_cut_dp(&dp, filled, pos, base);
            if (cut > n)
                cut = n;
            pos++;
        } else if (!forced && filled < n) {
            filled++;
            if (filled - base >= dp.cap - 512) {
                if (dp_grow(&dp, base, valid_end) != 0)
                    goto fail;
            }
            while (valid_end < filled) {
                valid_end++;
                reset_dp_slot(&dp, valid_end);
            }
            continue;
        } else if (!forced) {
            cut = n;
        }

        if (cut > base) {
            size_t at = cut, count = 0;
            while (at != base) {
                count++;
                at = dp.from[at & dp.mask];
            }
            if (count > step_cap) {
                step_cap = count * 2 + 16;
                rawsteps = realloc(rawsteps, step_cap * sizeof(Step));
                steps = realloc(steps, (step_cap * 5 + 8) * sizeof(Step));
                if (!rawsteps || !steps)
                    goto fail;
            }
            at = cut;
            for (size_t s = count; s-- > 0;) {
                rawsteps[s] = dp.prev[at & dp.mask];
                at = dp.from[at & dp.mask];
            }
            size_t nsteps = 0, curpos = base;
            for (size_t ri = 0; ri < count; ri++) {
                Step q = rawsteps[ri];
                if (q.kind != PK_C) {
                    steps[nsteps++] = q;
                    if (q.kind == PK_L) curpos += 1;
                    else if (q.kind == PK_S || q.kind == PK_M || q.kind == PK_R) curpos += (size_t)q.b;
                    else if (q.kind == PK_J) curpos += (size_t)filter_len(q.a);
                } else {
                    int fk = q.c;
                    uint32_t dist = (uint32_t)q.a;
                    int fl = (int)q.b;
                    int gap = (int)q.d;
                    int cl = (int)q.e;
                    if (fk == 2)
                        steps[nsteps++] = (Step){(int32_t)q.f, (uint16_t)fl, PK_R, 0, 0, 0, 0};
                    else
                        steps[nsteps++] = (Step){(int32_t)dist, (uint16_t)fl, fk == 1 ? PK_S : PK_M, 0, 0, 0, 0};
                    curpos += (size_t)fl;
                    for (int g = 0; g < gap; g++) {
                        steps[nsteps++] = (Step){data[curpos], 0, PK_L, 0, 0, 0, 0};
                        curpos += 1;
                    }
                    steps[nsteps++] = (Step){(int32_t)dist, (uint16_t)cl, PK_S, 0, 0, 0, 0};
                    curpos += (size_t)cl;
                }
            }
            for (size_t s = 0; s < nsteps; s++) {
                if (steps[s].kind == PK_J) {
                    fcc.jdirty = 1;
                    if (steps[s].a <= 8)
                        fcc.dirty |= (1u << steps[s].a);
                }
                if (step_encode(&e, &steps[s]))
                    goto fail;
            }
            /* Note: reset_dp_slot happens as valid_end advances; base slots are freed by advancing base */
            base = cut;
            if (flush_pos) {
                while (e.nrec >= next_mark) {
                    if (nmarks == mark_cap) {
                        size_t ncap = mark_cap ? mark_cap * 2 : 8;
                        size_t *nm = realloc(marks, ncap * sizeof *nm);
                        if (!nm)
                            goto fail;
                        marks = nm;
                        mark_cap = ncap;
                    }
                    marks[nmarks++] = base;
                    next_mark += 1048576u;
                }
            }
            if (forced) {
                pos = cut;
                dp.rolz_link[cut & dp.mask] = cut;
                for (size_t x = cut + 1; x <= valid_end; x++)
                    reset_dp_slot(&dp, x);
                valid_end = cut;
                filled = cut;
            }
        }
        if (base < n && pos >= n && filled >= n)
            cut = n;
        if (base < n && filled >= n && pos >= n && cut <= base)
            goto fail;
    }

    if (e.pos != n)
        goto fail;
    *out = NULL;
    *out_n = 0;
    {
        size_t at = 0;
        while (at < e.nrec) {
            size_t chunk = e.nrec - at;
            if (chunk > 1048576)
                chunk = 1048576;
            RzEncBlock block;
            block.payload = flush_recs(e.recs + at, chunk, &block.len);
            if (!block.payload)
                goto fail_blocks;
            RzEncBlock *nb = realloc(*out, (*out_n + 1) * sizeof(RzEncBlock));
            if (!nb) {
                free(block.payload);
                goto fail_blocks;
            }
            *out = nb;
            (*out)[(*out_n)++] = block;
            at += chunk;
        }
    }
    if (flush_pos) {
        *flush_pos = marks;
        *flush_n = nmarks;
        marks = NULL;
    }
    free(marks);
    compress_cleanup(&e, pad, &dp, mi, rawsteps, steps);
    return 0;

fail_blocks:
    for (size_t i = 0; i < *out_n; i++)
        free((*out)[i].payload);
    free(*out);
    *out = NULL;
    *out_n = 0;
    goto fail;

fail:
    free(marks);
    compress_cleanup(&e, pad, &dp, mi, rawsteps, steps);
    return -1;
}

