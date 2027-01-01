#include "rz_match.h"

#include <stdlib.h>
#include <string.h>

/* Exact reproduction of the legacy match-list generator (sub_40f970).
 *
 * The generator keeps three hash tables of previous positions:
 *   - t2: 65536 entries keyed by the first two bytes,
 *   - tA: 1<<20 entries keyed by a 3-byte hash,
 *   - tB: sized from the match window, keyed by a 4-byte hash.
 * Auxiliary entries hold two uint32 links per stream position.  The match
 * window is min(max(effective window, 1 MiB), max(round_up(n, 1024), 1 MiB)).
 * The main chain walks at most 98 candidates and updates the binary-tree
 * links as it inserts the current position.  Hash collisions and the tree
 * shape are observable in the candidate lists, so they must be reproduced
 * exactly. */

#define MG_MIN_WINDOW (1u << 20)
#define MG_CHAIN 99u
#define MG_MAX_LEN 137u
#define MG_INVALID_BASE 0x60000000u

struct MatchIndex {
    const uint8_t *data;
    size_t n;
    uint32_t w;
    uint32_t aux_n;
    uint32_t shift;
    uint32_t tb_size;
    uint32_t *t2;
    uint32_t *tA;
    uint32_t *tB;
    uint32_t *aux; /* 2 entries per stream position: field_0, field_4 */
    size_t next_pos;
};

static inline uint32_t mg_read32(const MatchIndex *mi, size_t p) {
    if (p + 4 <= mi->n)
        return (uint32_t)mi->data[p] | ((uint32_t)mi->data[p + 1] << 8) |
               ((uint32_t)mi->data[p + 2] << 16) |
               ((uint32_t)mi->data[p + 3] << 24);
    uint32_t v = 0;
    for (size_t k = 0; k < 4; k++)
        if (p + k < mi->n)
            v |= (uint32_t)mi->data[p + k] << (8u * k);
    return v;
}

static inline uint64_t mg_read64(const MatchIndex *mi, size_t p) {
    if (p + 8 <= mi->n) {
        uint64_t v;
        memcpy(&v, mi->data + p, sizeof v);
        return v;
    }
    uint64_t v = 0;
    for (size_t k = 0; k < 8; k++)
        if (p + k < mi->n)
            v |= (uint64_t)mi->data[p + k] << (8u * k);
    return v;
}

static inline uint8_t mg_read8(const MatchIndex *mi, size_t p) {
    return p < mi->n ? mi->data[p] : 0;
}

static inline uint64_t mg_load64(const MatchIndex *mi, size_t p, int safe) {
    if (__builtin_expect(safe, 1)) {
        uint64_t v;
        memcpy(&v, mi->data + p, sizeof v);
        return v;
    }
    return mg_read64(mi, p);
}

static inline uint8_t mg_load8(const MatchIndex *mi, size_t p, int safe) {
    if (__builtin_expect(safe, 1))
        return mi->data[p];
    return mg_read8(mi, p);
}

static inline unsigned mg_ctz64(uint64_t x) {
    if (x == 0)
        return 64;
#if defined(__GNUC__) || defined(__clang__)
    return (unsigned)__builtin_ctzll(x);
#else
    unsigned c = 0;
    while ((x & 1u) == 0) {
        x >>= 1;
        c++;
    }
    return c;
#endif
}

MatchIndex *match_index_create(const uint8_t *data, size_t n, uint32_t window) {
    MatchIndex *mi = calloc(1, sizeof *mi);
    if (!mi)
        return NULL;
    mi->data = data;
    mi->n = n;
    uint64_t a64 = ((uint64_t)n + 1023u) & ~(uint64_t)1023u;
    if (a64 < MG_MIN_WINDOW)
        a64 = MG_MIN_WINDOW;
    uint64_t w64 = window ? (uint64_t)window : a64;
    if (w64 < MG_MIN_WINDOW)
        w64 = MG_MIN_WINDOW;
    if (w64 > a64)
        w64 = a64;
    if (a64 > 0xffffffffu) {
        free(mi);
        return NULL;
    }
    mi->w = (uint32_t)w64;
    mi->aux_n = (uint32_t)a64;
    uint32_t wm1 = mi->w - 1u;
    unsigned b = 0;
    while ((wm1 >> (b + 1u)) != 0)
        b++;
    int v42 = 30 - (int)(b ^ 31u);
    int m = v42 > 24 ? 24 : v42;
    mi->shift = (uint32_t)(32 - m);
    mi->tb_size = 1u << m;

    mi->t2 = malloc(65536u * sizeof(uint32_t));
    mi->tA = malloc((1u << 20) * sizeof(uint32_t));
    mi->tB = malloc((size_t)mi->tb_size * sizeof(uint32_t));
    mi->aux = malloc((size_t)mi->aux_n * 2u * sizeof(uint32_t));
    if (!mi->t2 || !mi->tA || !mi->tB || !mi->aux) {
        match_index_destroy(mi);
        return NULL;
    }
    uint32_t inv = 0u - MG_INVALID_BASE;
    for (size_t i = 0; i < 65536u; i++)
        mi->t2[i] = inv;
    for (size_t i = 0; i < (1u << 20); i++)
        mi->tA[i] = inv;
    for (size_t i = 0; i < (size_t)mi->tb_size; i++)
        mi->tB[i] = inv;
    /* mi->aux entries are always written before being read via t2/tA/tB. */
    mi->next_pos = 0;
    return mi;
}

void match_index_destroy(MatchIndex *mi) {
    if (!mi)
        return;
    free(mi->t2);
    free(mi->tA);
    free(mi->tB);
    free(mi->aux);
    free(mi);
}

static inline void mg_append(uint32_t *lens, uint32_t *dists, size_t cap,
                             size_t *count, uint32_t len, uint32_t dist) {
    if (*count < cap) {
        lens[*count] = len;
        dists[*count] = dist;
    }
    (*count)++;
}

static size_t mg_generate(MatchIndex *mi, size_t pos, uint32_t *lens,
                          uint32_t *dists, size_t cap) {
    size_t out_count = 0;
    uint32_t p = (uint32_t)pos;
    int safe = (pos <= mi->n && mi->n - pos >= 144u);
    if (pos + 8u < mi->n) {
        uint32_t pv10;
        memcpy(&pv10, mi->data + pos + 8u, 4);
        uint32_t px = pv10 << 8;
        uint32_t pv11 = (px >> 16) ^ (px ^ 0x3du);
        uint32_t pv12 = pv11 + pv11 * 8u;
        uint32_t pv13 = (pv12 ^ (pv12 >> 4)) * 0x27d4eb2du;
        uint32_t pv14 = pv10 ^ 0x3du ^ (pv10 >> 16);
        uint32_t pv15 = pv14 + pv14 * 8u;
        uint32_t pv16 = (pv15 ^ (pv15 >> 4)) * 0x27d4eb2du;
        __builtin_prefetch(&mi->tA[((pv13 >> 15) ^ pv13) >> 12], 1, 1);
        __builtin_prefetch(&mi->tB[((pv16 >> 15) ^ pv16) >> mi->shift], 1, 1);
    }
    uint32_t v10 = mg_read32(mi, pos);
    uint32_t x = v10 << 8;
    uint32_t v11 = (x >> 16) ^ (x ^ 0x3du);
    uint32_t v12 = v11 + v11 * 8u;
    uint32_t v13 = (v12 ^ (v12 >> 4)) * 0x27d4eb2du;
    uint32_t v14 = v10 ^ 0x3du ^ (v10 >> 16);
    uint32_t v15 = v14 + v14 * 8u;
    uint32_t v16 = (v15 ^ (v15 >> 4)) * 0x27d4eb2du;

    uint32_t key = v10 & 0xFFFFu;
    size_t hA = ((v13 >> 15) ^ v13) >> 12;
    size_t hB = ((v16 >> 15) ^ v16) >> mi->shift;

    uint32_t v18 = mi->t2[key];
    uint32_t v21 = mi->tA[hA];
    uint32_t v24 = mi->tB[hB];
    mi->tB[hB] = p;
    mi->tA[hA] = p;
    mi->t2[key] = p;

    uint32_t v26 = p - v18;
    if (v26 < mi->w && v18 != v21 && v18 != v24)
        mg_append(lens, dists, cap, &out_count, 2, v26);

    uint32_t v31 = p - v21;
    if (v21 != v24 && v31 < mi->w) {
        uint64_t a = mg_load64(mi, pos, safe);
        uint64_t b = mg_load64(mi, v21, safe);
        uint64_t diff = a ^ b;
        if (diff == 0 || mg_ctz64(diff) > 23)
            mg_append(lens, dists, cap, &out_count, 3, v31);
    }

    uint32_t slot_cur = p;
    uint32_t *pending80 = &mi->aux[2u * slot_cur];
    uint32_t *pending78 = &mi->aux[2u * slot_cur + 1u];
    uint32_t local_88 = 3;
    uint32_t local_8c = 0;
    uint32_t v42 = 0;
    uint32_t v39 = p - v24;
    uint32_t v25 = v24;
    uint32_t local_60 = MG_CHAIN;
    uint32_t inv = p - MG_INVALID_BASE;

    if (v39 >= mi->w) {
        *pending78 = inv;
        *pending80 = inv;
        return out_count;
    }

    for (;;) {
        uint32_t v43 = local_60;
        local_60 = v43 - 1u;
        if (v43 == 1u) {
            *pending78 = inv;
            *pending80 = inv;
            break;
        }
        uint32_t v45 = v25;
        uint32_t v48 = v45;
        uint32_t slot_cand;
        if ((int32_t)v48 < 0)
            slot_cand = v48 + mi->w;
        else
            slot_cand = v48;
        uint32_t v50 = v42 <= local_8c ? v42 : local_8c;
        uint64_t cur64 = mg_load64(mi, pos + v50, safe);
        uint64_t cand64 = mg_load64(mi, (size_t)v45 + v50, safe);
        uint32_t v58 = 0, v59 = 0;
        int ended = 0;
        if (cur64 != cand64) {
            uint32_t k = mg_ctz64(cur64 ^ cand64) >> 3;
            uint32_t v56 = v50 + k;
            uint32_t v57 = v56 > MG_MAX_LEN ? MG_MAX_LEN : v56;
            v58 = v57;
            v59 = v57;
            if (v57 > local_88) {
                mg_append(lens, dists, cap, &out_count, v57, v39);
                if (v57 > 136u) {
                    *pending80 = mi->aux[2u * slot_cand];
                    *pending78 = mi->aux[2u * slot_cand + 1u];
                    ended = 1;
                } else {
                    local_88 = v57;
                }
            }
        } else if (v50 + 8u > 0x88u) {
            if (local_88 <= 0x88u) {
                mg_append(lens, dists, cap, &out_count, MG_MAX_LEN, v39);
                *pending80 = mi->aux[2u * slot_cand];
                *pending78 = mi->aux[2u * slot_cand + 1u];
                ended = 1;
            } else {
                v58 = MG_MAX_LEN;
                v59 = MG_MAX_LEN;
            }
        } else {
            uint32_t v66 = 8;
            for (;;) {
                uint64_t c1 = mg_load64(mi, pos + v50 + v66, safe);
                uint64_t c2 = mg_load64(mi, (size_t)v45 + v50 + v66, safe);
                uint32_t v54 = v50 + v66;
                if (c1 != c2) {
                    uint32_t k = mg_ctz64(c1 ^ c2) >> 3;
                    uint32_t v56 = v54 + k;
                    uint32_t v57 = v56 > MG_MAX_LEN ? MG_MAX_LEN : v56;
                    v58 = v57;
                    if (v57 > local_88) {
                        mg_append(lens, dists, cap, &out_count, v57, v39);
                        if (v57 > 136u) {
                            *pending80 = mi->aux[2u * slot_cand];
                            *pending78 = mi->aux[2u * slot_cand + 1u];
                            ended = 1;
                            break;
                        }
                        local_88 = v57;
                    }
                    v59 = v58;
                    break;
                }
                v66 += 8u;
                if ((((0x80u - v50) >> 3) * 8u + 0x10u) == v66) {
                    if (local_88 <= 0x88u) {
                        mg_append(lens, dists, cap, &out_count, MG_MAX_LEN,
                                  v39);
                        *pending80 = mi->aux[2u * slot_cand];
                        *pending78 = mi->aux[2u * slot_cand + 1u];
                        ended = 1;
                        break;
                    }
                    v58 = MG_MAX_LEN;
                    v59 = MG_MAX_LEN;
                    break;
                }
            }
        }
        if (ended)
            break;
        if (mg_load8(mi, pos + v59, safe) >= mg_load8(mi, (size_t)v45 + v59, safe)) {
            local_8c = v58;
            *pending80 = v45;
            pending80 = &mi->aux[2u * slot_cand + 1u];
            v25 = mi->aux[2u * slot_cand + 1u];
        } else {
            v42 = v58;
            uint32_t *old = pending78;
            pending78 = &mi->aux[2u * slot_cand];
            *old = v45;
            v25 = mi->aux[2u * slot_cand];
        }
        uint32_t v71 = p - v25;
        v39 = v71;
        if (v71 >= mi->w) {
            *pending78 = inv;
            *pending80 = inv;
            break;
        }
    }
    return out_count;
}

size_t match_index_candidates(MatchIndex *mi, size_t i, uint32_t *lens,
                              uint32_t *dists, size_t cap) {
    if (!mi || i < mi->next_pos)
        return 0;
    uint32_t dummy_len = 0, dummy_dist = 0;
    while (mi->next_pos < i) {
        (void)mg_generate(mi, mi->next_pos, &dummy_len, &dummy_dist, 0);
        mi->next_pos++;
    }
    size_t count = mg_generate(mi, mi->next_pos, lens, dists, cap);
    mi->next_pos++;
    return count > cap ? cap : count;
}
