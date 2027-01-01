#include "rz_enc_priv.h"

#include <stdlib.h>
#include <string.h>

/* Range-coded token/record layer: literals, short/long/ROLZ tokens, ROLZ
 * history and binary tree, step dispatch and record stream flush. */

static int rolz_push(RolzHist *rolz, uint8_t ctx, size_t pos, uint8_t len);

static void encode_literal(Enc *e, uint8_t byte) {
    uint8_t prev = e->win[e->bias + e->pos - 1];
    int model = 0x11C0 + LITBIT[prev] * 0xA20;
    int hi = byte >> 4, lo = byte & 0xF;
    enc_symbol(e, model, hi, 16, 0x406F);
    enc_symbol(e, model + 0x20 + hi * 0x20, lo, 16, 0x406F);
    putb(e, byte);
}

static void encode_matched_literal(Enc *e, uint8_t byte) {
    uint8_t prev = e->win[e->bias + e->pos - 1];
    int litbit = LITBIT[prev];
    int cls = LITCLASS[e->state];
    uint32_t dist;
    memcpy(&dist, e->m + 0x98, 4);
    uint8_t match = e->win[e->bias + e->pos - dist];
    int model = ((cls - 1) * 16 + litbit * 81 + 0x9F + (match >> 4)) * 32;
    int hi = byte >> 4, lo = byte & 0xF;
    enc_symbol(e, model, hi, 16, 0x406F);
    int model2;
    if (((match ^ (hi << 4)) & 0xFF) > 0x0F)
        model2 = (litbit * 81 + hi + 0x8F) * 32;
    else
        model2 = ((cls - 1) * 16 + litbit * 81 + 0xBF + (match & 0x0F)) * 32;
    enc_symbol(e, model2, lo, 16, 0x406F);
    putb(e, byte);
}

static int encode_short(Enc *e, uint32_t dist, uint32_t length) {
    uint32_t dists[4];
    memcpy(dists, e->m + 0x98, 16);
    int dist_sym = -1;
    for (int s = 0; s < 16; s++) {
        if ((uint32_t)(SHORT_B100[s] + (int)dists[SHORT_B120[s]]) == dist) {
            dist_sym = s;
            break;
        }
    }
    if (dist_sym < 0)
        return -1;
    enc_symbol(e, 0xA790 + e->state * 32, dist_sym, 16, 0x406F);
    int rot = SHORT_B130[dist_sym] ^ 1;
    if (rot > 1) {
        uint32_t saved = dists[rot];
        dists[3] = saved;
        dists[2] = dists[1];
        dists[1] = dists[0];
        dists[0] = dist;
    } else {
        dists[1] = dists[rot];
        dists[0] = dist;
    }
    memcpy(e->m + 0x98, dists, 16);
    int len_sym = -1, extra = 0;
    for (int s = 0; s < 16; s++) {
        uint32_t span = SHORT_EXTRA[s] ? (1u << SHORT_EXTRA[s]) : 1u;
        uint32_t base = 1u + (uint32_t)SHORT_BASES[s];
        if (length >= base && length < base + span) {
            len_sym = s;
            extra = (int)(length - base);
            break;
        }
    }
    if (len_sym < 0)
        return -1;
    int len_index = (dist_sym == 0 ? 0 : 1) + e->state * 2;
    enc_symbol(e, 0xA950 + len_index * 32, len_sym, 16, 0x406F);
    if (SHORT_EXTRA[len_sym])
        enc_raw(e, SHORT_EXTRA[len_sym], (uint32_t)extra);
    size_t wi = e->bias + e->pos;
    if (dist >= length) {
        memcpy(e->win + wi, e->win + wi - dist, length);
    } else {
        for (uint32_t i = 0; i < length; i++)
            e->win[wi + i] = e->win[wi + i - dist];
    }
    e->pos += length;
    return 0;
}

static int encode_long(Enc *e, uint32_t dist, uint32_t length) {
    uint32_t slot_total = dist - 1u;
    if (slot_total + 256u >= 0x40000000u)
        return -1;
    int len_slot = (31 - __builtin_clz(slot_total + 256u)) - 8;
    if (len_slot < 0)
        len_slot = 0;
    if (len_slot > 21)
        return -1;
    uint32_t local = slot_total - 256u * ((1u << len_slot) - 1u);
    uint32_t hi = local & 0xFu;
    uint32_t lo = local >> 4;
    enc_symbol(e, 0x9AE0, len_slot, 24, 0x4069);
    enc_symbol(e, 0x9DD0 + len_slot * 32, (int)hi, 16, 0x406F);
    enc_symbol(e, 0x9B10 + len_slot * 32, (int)(lo >> len_slot), 16, 0x406F);
    if (len_slot)
        enc_raw(e, len_slot, lo & ((1u << len_slot) - 1u));
    uint32_t dists[4];
    memcpy(dists, e->m + 0x98, 16);
    dists[3] = dists[2];
    dists[2] = dists[1];
    dists[1] = dists[0];
    dists[0] = dist;
    memcpy(e->m + 0x98, dists, 16);
    int mag = dist ? (31 - __builtin_clz(dist)) : 0;
    int len_ctx = mag >> 3;
    int len_sym = -1, extra = 0;
    for (int s = 0; s < 16; s++) {
        uint32_t span = LONG_EXTRA[s] ? (1u << LONG_EXTRA[s]) : 1u;
        uint32_t base = 2u + (uint32_t)LONG_BASES[s];
        if (length >= base && length < base + span) {
            len_sym = s;
            extra = (int)(length - base);
            break;
        }
    }
    if (len_sym < 0)
        return -1;
    enc_symbol(e, 0xA090 + (len_ctx + e->state * 4) * 32, len_sym, 16, 0x406F);
    if (LONG_EXTRA[len_sym])
        enc_raw(e, LONG_EXTRA[len_sym], (uint32_t)extra);
    size_t wi = e->bias + e->pos;
    if (dist >= length) {
        memcpy(e->win + wi, e->win + wi - dist, length);
    } else {
        for (uint32_t i = 0; i < length; i++)
            e->win[wi + i] = e->win[wi + i - dist];
    }
    e->pos += length;
    if (e->pos > length) {
        uint8_t c0 = e->win[e->bias + e->pos - length - 1];
        uint8_t c1 = e->win[e->bias + e->pos - length];
        if (rolz_push(e->rolz, c0, e->pos - length, (uint8_t)length))
            return -1;
        if (rt_insert(&e->rtree, e->pending, e->in_n, e->pos - length, (uint8_t)length))
            return -1;
        if (rolz_push(e->rolz, c1, e->pos - length + 1, (uint8_t)(length - 1)))
            return -1;
        if (rt_insert(&e->rtree, e->pending, e->in_n, e->pos - length + 1, (uint8_t)(length - 1)))
            return -1;
    }
    return 0;
}

static int rolz_ht_grow(RolzHist *h, size_t want) {
    size_t ncap = h->ht_cap ? h->ht_cap : 64;
    while (ncap < want)
        ncap *= 2;
    uint32_t *nt = calloc(ncap, sizeof *nt);
    if (!nt)
        return -1;
    uint32_t mask = (uint32_t)(ncap - 1);
    for (size_t i = 0; i < h->count; i++) {
        uint32_t k = (uint32_t)(h->data[i].pos * 2654435761u) & mask;
        while (nt[k])
            k = (k + 1) & mask;
        nt[k] = (uint32_t)(i + 1);
    }
    free(h->ht);
    h->ht = nt;
    h->ht_cap = ncap;
    return 0;
}

static int rolz_push(RolzHist *rolz, uint8_t ctx, size_t pos, uint8_t len) {
    RolzHist *h = &rolz[ctx];
    if (h->count == h->cap) {
        size_t ncap = h->cap ? h->cap * 2 : 8;
        RolzEntry *nd = realloc(h->data, ncap * sizeof(RolzEntry));
        if (!nd)
            return -1;
        h->data = nd;
        h->cap = ncap;
    }
    /* Keep the load factor at or below 0.25: probe chains are short and
     * the table adds only a few MiB even on large inputs. */
    if (!h->ht || (h->count + 1) * 4 > h->ht_cap) {
        if (rolz_ht_grow(h, (h->count + 1) * 4))
            return -1;
    }
    uint32_t mask = (uint32_t)(h->ht_cap - 1);
    uint32_t k = (uint32_t)(pos * 2654435761u) & mask;
    while (h->ht[k])
        k = (k + 1) & mask;
    h->ht[k] = (uint32_t)(h->count + 1);
    h->data[h->count++] = (RolzEntry){pos, len, 0};
    return 0;
}

void rolz_clear(RolzHist *rolz) {
    for (int i = 0; i < 256; i++) {
        free(rolz[i].data);
        free(rolz[i].ht);
        rolz[i].data = NULL;
        rolz[i].ht = NULL;
        rolz[i].count = 0;
        rolz[i].cap = 0;
        rolz[i].ht_cap = 0;
    }
}

/* Lookup in committed ROLZ history for one context (hash map, binary-search fallback). */
int rolz_committed_find(const RolzHist *committed, size_t target,
                                      RolzEntry *out, uint32_t *rev_idx) {
    if (committed->ht) {
        uint32_t mask = (uint32_t)(committed->ht_cap - 1);
        uint32_t k = (uint32_t)(target * 2654435761u) & mask;
        for (;;) {
            uint32_t e = committed->ht[k];
            if (!e)
                return 0;
            size_t idx = (size_t)(e - 1);
            if (committed->data[idx].pos == target) {
                *out = committed->data[idx];
                *rev_idx = (uint32_t)(committed->count - 1 - idx);
                return 1;
            }
            k = (k + 1) & mask;
        }
    }
    size_t lo = 0, hi = committed->count;
    while (lo < hi) {
        size_t mid = lo + ((hi - lo) >> 1);
        size_t p = committed->data[mid].pos;
        if (p < target)
            lo = mid + 1;
        else if (p > target)
            hi = mid;
        else {
            *out = committed->data[mid];
            *rev_idx = (uint32_t)(committed->count - 1 - mid);
            return 1;
        }
    }
    return 0;
}

int rt_init(RTree *t, uint32_t window) {
    memset(t, 0, sizeof *t);
    if (window == 0)
        window = 0x100000u;
    uint32_t count = (uint32_t)(((uint64_t)window * 0xcccccccdULL) >> 32) >> 3;
    if (count <= 0x1000u)
        count = 0x1000u;
    uint32_t bsr = 31u - (uint32_t)__builtin_clz(count - 1u);
    uint32_t v59 = 0x1eu - (bsr ^ 0x1fu);
    if (v59 > 0x18u)
        v59 = 0x18u;
    uint32_t shift = 0x20u - v59;
    t->cap = count;
    t->age = count - 0xff0u;
    t->dist = window;
    t->shift = shift;
    t->h4n = 1u << (0x20u - shift);
    t->node = malloc((size_t)t->cap * sizeof(RNode));
    t->h2 = malloc((size_t)RT_H2 * sizeof(uint32_t));
    t->h3 = malloc((size_t)RT_H3 * sizeof(uint32_t));
    t->h4 = malloc((size_t)t->h4n * sizeof(uint32_t));
    if (!t->node || !t->h2 || !t->h3 || !t->h4)
        return -1;
    for (uint32_t i = 0; i < (uint32_t)RT_H2; i++) t->h2[i] = RT_EMPTY;
    for (uint32_t i = 0; i < (uint32_t)RT_H3; i++) t->h3[i] = RT_EMPTY;
    for (uint32_t i = 0; i < t->h4n; i++) t->h4[i] = RT_EMPTY;
    return 0;
}

void rt_free(RTree *t) {
    free(t->node);
    free(t->h2);
    free(t->h3);
    free(t->h4);
    memset(t, 0, sizeof *t);
}

int rt_insert(RTree *t, const uint8_t *data, size_t n, size_t start, uint8_t len) {
    if (!t->node || start == 0)
        return 0;
    uint8_t cur[8];
    ptrdiff_t cpos = (ptrdiff_t)start - 1;
    rt_bytes(data, n, cpos, cur);
    uint32_t v;
    memcpy(&v, cur, 4);
    uint32_t h4 = rt_mix((v >> 16) ^ (v ^ 0x3du)) >> t->shift;
    uint32_t tv = v << 8;
    uint32_t h3 = rt_mix((tv >> 16) ^ (tv ^ 0x3du)) >> 12;
    uint32_t h2 = (uint32_t)cur[0] | ((uint32_t)cur[1] << 8);
    uint32_t walk = t->h4[h4];
    t->counter++;
    if (t->counter - t->base == t->cap)
        t->base = t->counter;
    t->h4[h4] = t->counter;
    t->h3[h3] = t->counter;
    t->h2[h2] = t->counter;
    t->ctx[cur[0]]++;
    RNode *nd = &t->node[rt_slot(t, t->counter)];
    nd->seq = t->ctx[cur[0]];
    nd->len = len;
    nd->pred = 0;
    nd->pos = (uint32_t)cpos;
    uint32_t *leftp = &nd->left;
    uint32_t *rightp = &nd->right;
    uint32_t ml = 0, mr = 0;
    for (int depth = RT_DEPTH; depth > 1; depth--) {
        if (t->counter - walk >= t->age)
            break;
        RNode *wn = &t->node[rt_slot(t, walk)];
        if ((uint32_t)cpos - wn->pos >= t->dist)
            break;
        size_t floor = ml < mr ? ml : mr;
        size_t m = rt_common(data, n, cpos, (ptrdiff_t)wn->pos, floor);
        if (m > 0x88) {
            *leftp = wn->left;
            *rightp = wn->right;
            return 0;
        }
        if (rt_at(data, n, cpos + (ptrdiff_t)m) >= rt_at(data, n, (ptrdiff_t)wn->pos + (ptrdiff_t)m)) {
            ml = (uint32_t)m;
            *leftp = walk;
            leftp = &wn->right;
            walk = wn->right;
        } else {
            mr = (uint32_t)m;
            *rightp = walk;
            rightp = &wn->left;
            walk = wn->left;
        }
    }
    uint32_t nil = t->counter - 0x60000000u;
    *leftp = nil;
    *rightp = nil;
    return 0;
}

int rolz_index_sym(uint32_t delta, int *sym, int *extra) {
    return rolz_index_sym_fast(delta, sym, extra);
}

int rolz_len_sym(int lval, int *sym, int *extra) {
    return rolz_len_sym_fast(lval, sym, extra);
}

static int encode_rolz(Enc *e, uint32_t delta, uint32_t length) {
    size_t start = e->pos;
    uint8_t prev = e->win[e->bias + start - 1];
    int isym, iextra;
    if (rolz_index_sym(delta, &isym, &iextra))
        return -1;
    enc_symbol(e, 0xB5D0 + (int)prev * 64, isym, 32, 0x4064);
    if (RZ_IDX_EXTRA[isym])
        enc_raw(e, RZ_IDX_EXTRA[isym], (uint32_t)iextra);
    RolzHist *h = &e->rolz[prev];
    if (delta >= h->count)
        return -1;
    RolzEntry *ent = &h->data[h->count - 1 - delta];
    int use_base = 0;
    int lctx = rolz_lctx(delta, ent->len, ent->pred_len, &use_base);
    int lval = (int)length - use_base;
    int lsym, lextra;
    if (rolz_len_sym(lval, &lsym, &lextra))
        return -1;
    enc_symbol(e, 0xACD0 + lctx * 48, lsym, 24, 0x4069);
    if (RZ_LEN_EXTRA[lsym])
        enc_raw(e, RZ_LEN_EXTRA[lsym], (uint32_t)lextra);
    ent->pred_len = (uint8_t)(length + 1);
    uint32_t dist = (uint32_t)(start - ent->pos);
    uint32_t dists[4];
    memcpy(dists, e->m + 0x98, 16);
    dists[3] = dists[2];
    dists[2] = dists[1];
    dists[1] = dists[0];
    dists[0] = dist;
    memcpy(e->m + 0x98, dists, 16);
    size_t wi = e->bias + start;
    for (uint32_t i = 0; i < length; i++)
        e->win[wi + i] = e->win[wi + i - dist];
    e->pos += length;
    if (rolz_push(e->rolz, prev, start, (uint8_t)length))
        return -1;
    if (rt_insert(&e->rtree, e->pending, e->in_n, start, (uint8_t)length))
        return -1;
    return 0;
}

int step_encode(Enc *e, const Step *st) {
    uint8_t prev = e->win[e->bias + e->pos - 1];
    int c_a = 0x9560 + prev * 4;
    int c_b = 0x9960 + e->state * 16 + (int)(e->pos & 3) * 4;
    int length_class;
    if (st->kind == PK_L) {
        enc_bit(e, prob_off(e->m[c_a], e->m[c_b]), 1);
        e->m[c_a] = RZ_NEXT_PTR[e->m[c_a] * 2 + 1];
        e->m[c_b] = RZ_NEXT_PTR[e->m[c_b] * 2 + 1];
        if (LITCLASS[e->state])
            encode_matched_literal(e, (uint8_t)st->a);
        else
            encode_literal(e, (uint8_t)st->a);
        length_class = 4;
    } else {
        int bit2, bit3;
        enc_bit(e, prob_off(e->m[c_a], e->m[c_b]), 0);
        e->m[c_a] = RZ_NEXT_PTR[e->m[c_a] * 2];
        e->m[c_b] = RZ_NEXT_PTR[e->m[c_b] * 2];
        if (st->kind == PK_S) {
            bit2 = 0; bit3 = 1;
        } else if (st->kind == PK_M) {
            bit2 = 1; bit3 = 1;
        } else if (st->kind == PK_R) {
            bit2 = 1; bit3 = 0;
        } else {
            bit2 = 0; bit3 = 0;
        }
        enc_bit(e, prob_off(e->m[c_a + 1], e->m[c_b + 1]), bit2);
        e->m[c_a + 1] = RZ_NEXT_PTR[e->m[c_a + 1] * 2 + bit2];
        e->m[c_b + 1] = RZ_NEXT_PTR[e->m[c_b + 1] * 2 + bit2];
        int adv = bit2 ? 3 : 2;
        enc_bit(e, prob_off(e->m[c_a + adv], e->m[c_b + adv]), bit3);
        e->m[c_a + adv] = RZ_NEXT_PTR[e->m[c_a + adv] * 2 + bit3];
        e->m[c_b + adv] = RZ_NEXT_PTR[e->m[c_b + adv] * 2 + bit3];
        if (st->kind == PK_S) {
            if (encode_short(e, (uint32_t)st->a, (uint32_t)st->b)) return -1;
            length_class = 1;
        } else if (st->kind == PK_M) {
            if (encode_long(e, (uint32_t)st->a, (uint32_t)st->b)) return -1;
            length_class = 3;
        } else if (st->kind == PK_R) {
            if (encode_rolz(e, (uint32_t)st->a, (uint32_t)st->b)) return -1;
            length_class = 2;
        } else {
            enc_symbol(e, 0x9AC0, st->a, 16, 0x406F);
            switch (st->a) {
            case 0: case 1: if (encode_byte_handler(e, st->a)) return -1; break;
            case 2: case 3: if (encode_stride_handler(e, st->a)) return -1; break;
            case 4: if (encode_word_handler(e)) return -1; break;
            case 5: if (encode_wordpred_handler(e)) return -1; break;
            case 6: if (encode_dword_handler(e)) return -1; break;
            case 7: if (encode_rgb_handler(e)) return -1; break;
            case 8: if (encode_pair_handler(e)) return -1; break;
            case 9: if (encode_rgb2d_handler(e, (uint32_t)st->b)) return -1; break;
            case 10: if (encode_lms8m_handler(e)) return -1; break;
            case 11: if (encode_lms8s_handler(e)) return -1; break;
            case 12: if (encode_lms16_handler(e)) return -1; break;
            case 13: if (encode_gzip_handler(e)) return -1; break;
            case 14: if (encode_nibble32(e)) return -1; break;
            case 15: if (encode_raw32(e)) return -1; break;
            default: return -1;
            }
            length_class = 0;
        }
    }
    int idx = length_class * 14 + e->state;
    e->state = idx < 14 * 16 ? STATE[idx] : 0;
    return 0;
}

uint8_t *flush_recs(const Rec *recs, size_t nrec, size_t *out_n) {
    if (nrec == 0) {
        uint8_t *out = calloc(4, 2);
        *out_n = 8;
        return out;
    }
    uint16_t *words = malloc((nrec + 4) * sizeof(uint16_t));
    if (!words) {
        *out_n = 0;
        return NULL;
    }
    uint32_t eax = 0xFFFFu, esi = 0xFFFFu, last = 0;
    size_t edi = 0;
    for (size_t i = nrec; i-- > 0;) {
        uint32_t r9 = recs[i].a;
        uint32_t r12 = recs[i].b;
        if (r9 > 0x1Fu) {
            uint32_t r15 = (uint32_t)(31 - __builtin_clz(r9));
            uint32_t r9n = r9 ^ (1u << r15);
            if ((r9n << (32u - r15)) <= eax) {
                words[edi++] = (uint16_t)eax;
                eax >>= 16;
            }
            uint32_t quot = eax / r9n;
            uint32_t rem = eax % r9n;
            r12 = (r12 + rem) | (quot << r15);
        } else {
            if (r9 && (eax >> (32u - r9))) {
                words[edi++] = (uint16_t)eax;
                eax >>= 16;
            }
            r12 |= eax << r9;
        }
        last = r12;
        if (i == 0)
            break;
        eax = esi;
        esi = r12;
    }
    words[edi] = (uint16_t)esi;
    words[edi + 1] = (uint16_t)(esi >> 16);
    words[edi + 2] = (uint16_t)last;
    words[edi + 3] = (uint16_t)(last >> 16);
    *out_n = (edi + 4) * 2;
    return (uint8_t *)words;
}
