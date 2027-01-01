#include "rz_dec_priv.h"
#include "rz_tables.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const uint8_t *const DEC_STATE = RZ_CODEC;
const uint8_t *const DEC_LITCLASS = RZ_CODEC + 14 * 16;
const uint8_t *const DEC_LITBIT = RZ_CODEC + 14 * 16 + 256;
const uint8_t *const DEC_RZ_NEXT = RZ_NEXT;
const uint8_t *const DEC_RZ_H14 = RZ_H14;
const uint8_t *const DEC_RZ_CMD = RZ_CMD;

uint32_t dec_base_dword[32];
uint32_t dec_dword_sub;
_Alignas(64) uint16_t dec_adapt_tgt[7][32][32];
int dec_use_avx2;
static int g_dec_tables_ready;

#if defined(RZ_DEC_X86_AVX2)
#include <cpuid.h>
static int detect_avx2_cpu(void) {
    unsigned int eax, ebx, ecx, edx;
    if (!__get_cpuid(1, &eax, &ebx, &ecx, &edx))
        return 0;
    if ((ecx & (1u << 27)) == 0 || (ecx & (1u << 28)) == 0)
        return 0;
    unsigned int xlo, xhi;
    __asm__ __volatile__("xgetbv" : "=a"(xlo), "=d"(xhi) : "c"(0));
    if ((xlo & 6u) != 6u)
        return 0;
    if (!__get_cpuid_count(7, 0, &eax, &ebx, &ecx, &edx))
        return 0;
    (void)xhi;
    return (ebx & (1u << 5)) != 0;
}
#endif

static void init_dec_tables(void) {
    if (g_dec_tables_ready)
        return;
    rz_tables_init();
#if defined(RZ_DEC_X86_AVX2)
    dec_use_avx2 = detect_avx2_cpu();
#else
    dec_use_avx2 = 0;
#endif
    {
        static const int tb[7] = {0x406F, 0x406E, 0x406B, 0x4069, 0x405F, 0x4060, 0x4064};
        for (int t = 0; t < 7; t++) {
            int nsym = 0x407F - tb[t];
            for (int s = 0; s < 32; s++) {
                for (int i = 0; i < 32; i++) {
                    int row = i <= s ? i : (i < nsym ? (tb[t] + i) : 0x4000);
                    dec_adapt_tgt[t][s][i] = (uint16_t)row;
                }
            }
        }
    }
    for (int i = 0; i < 32; i++) {
        const uint8_t *p = RZ_DWORD + 0x38 + i * 4;
        dec_base_dword[i] = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                          ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    }
    dec_dword_sub = (uint32_t)RZ_DWORD[0x140] | ((uint32_t)RZ_DWORD[0x141] << 8) |
                  ((uint32_t)RZ_DWORD[0x142] << 16) | ((uint32_t)RZ_DWORD[0x143] << 24);
    g_dec_tables_ready = 1;
}

/* Precomputed adaptation target rows for (base, sym).
 * Each model width is 16, 24, or 32. */
/* Precomputed adaptation target rows for (base, sym).
 * Each model width is 16, 24, or 32. */
int step(Dec *d) {
    if (ensure_win(d, 256))
        return -3;
    int prev = d->win[d->bias + d->pos - 1];
    int c_a = 0x9560 + prev * 4;
    int c_b = 0x9960 + d->state * 16 + (int)(d->pos & 3) * 4;
    int b = dec_bit(d, prob_off(d->m[c_a], d->m[c_b]));
    int length_class;
    if (b == 1) {
        d->m[c_a] = RZ_NEXT[d->m[c_a] * 2 + 1];
        d->m[c_b] = RZ_NEXT[d->m[c_b] * 2 + 1];
        if (DEC_LITCLASS[d->state]) {
            uint32_t t = d->r34;
            d->r34 = d->r38;
            d->r38 = t;
            matched_literal(d);
        } else {
            literal(d);
        }
        length_class = 4;
    } else {
        d->m[c_a] = RZ_NEXT[d->m[c_a] * 2];
        d->m[c_b] = RZ_NEXT[d->m[c_b] * 2];
        int bit2 = dec_bit(d, prob_off(d->m[c_a + 1], d->m[c_b + 1]));
        d->m[c_a + 1] = RZ_NEXT[d->m[c_a + 1] * 2 + bit2];
        d->m[c_b + 1] = RZ_NEXT[d->m[c_b + 1] * 2 + bit2];
        int adv = bit2 ? 3 : 2;
        uint32_t code = norm(d);
        int p_off = prob_off(d->m[c_a + adv], d->m[c_b + adv]);
        uint16_t p = u16(d, p_off);
        uint32_t low = code & 0xFFFu;
        uint32_t split = code >> 12;
        uint32_t thresh = p >> 4;
        int bit3;
        uint32_t neu;
        if (thresh > low) {
            bit3 = 1;
            neu = thresh * split + low;
            set16(d, p_off, p + (((uint16_t)(-(int)p)) >> 7));
        } else {
            bit3 = 0;
            neu = code - thresh * (split + 1u);
            set16(d, p_off, p - (p >> 7));
        }
        d->m[c_a + adv] = RZ_NEXT[d->m[c_a + adv] * 2 + bit3];
        d->m[c_b + adv] = RZ_NEXT[d->m[c_b + adv] * 2 + bit3];
        d->r34 = d->r38;
        d->r38 = neu;
        if (d->r34 <= 0xFFFFu)
            refill(d);
        int ebx = (bit2 ? 2 : 0) | bit3;
        if (ebx == 1) {
            if (match_short(d))
                return -3;
            length_class = 1;
        } else if (ebx == 2) {
            int rrc = match_rolz(d);
            if (rrc)
                return rrc;
            length_class = 2;
        } else if (ebx == 3) {
            if (match_long(d))
                return -3;
            length_class = 3;
        } else {
            uint32_t code2 = d->r34;
            int sym = cum16(d, 0x9AC0, code2);
            uint16_t lo = u16(d, 0x9AC0 + sym * 2);
            uint16_t hi = u16(d, 0x9AC0 + (((sym + 1) & 0xF) * 2));
            d->r34 = (code2 >> 14) * ((hi - lo) & 0x3FFFu) + ((code2 - lo) & 0x3FFFu);
            adapt(d, 0x9AC0, sym, 16, 0x406F);
            switch (sym) {
            case 0: case 1: case 4: handler_block(d, sym); break;
            case 2: case 3: handler_stride(d, sym); break;
            case 5: handler_wordpred(d); break;
            case 6: handler_dword(d); break;
            case 7: handler_rgb(d); break;
            case 8: handler_pair(d); break;
            case 9: handler_rgb2d(d); break;
            case 10: handler_lms8m(d); break;
            case 11: handler_lms8s(d); break;
            case 12: handler_lms16(d); break;
            case 13: handler_gzip(d); break;
            case 14: handler_nibble32(d); break;
            case 15: handler_raw(d); break;
            default: return -2;
            }
            length_class = 0;
        }
    }
    int idx = length_class * 14 + d->state;
    d->state = idx < 14 * 16 ? DEC_STATE[idx] : 0;
    return 0;
}

void dec_init(Dec *d, const RzPayload *blocks, size_t nblocks, size_t init_want) {
    init_dec_tables();
    memset(d, 0, sizeof *d);
    memcpy(d->m, RZ_INIT, RZ_INIT_SIZE);
    h11_init_banks(d);
    d->bias = 0xFF0;
    d->win_cap = init_want + d->bias + 0x2000;
    if (d->win_cap < 0x40000)
        d->win_cap = 0x40000;
    d->win = calloc(d->win_cap, 1);
    d->p = blocks[0].payload;
    d->plen = blocks[0].len;
    d->nwords = (int)(d->plen / 2);
    d->blocks = blocks;
    d->nblocks = nblocks;
    d->iblock = 1;
}

int rz_inflate_until(const RzPayload *blocks, size_t nblocks, size_t max_out,
                     RzStopFn stop_fn, void *stop_ctx,
                     uint8_t **out, size_t *out_n, char *err, size_t errn) {
    if (nblocks == 0) {
        if (err && errn) snprintf(err, errn, "no compressed blocks");
        return -1;
    }
    Dec d;
    dec_init(&d, blocks, nblocks, 4096);
    if (!d.win) {
        if (err && errn) snprintf(err, errn, "out of memory");
        return -1;
    }
    while (d.pos < max_out) {
        int rc = step(&d);
        if (rc) {
            if (err && errn)
                snprintf(err, errn, "decode failed at byte %zu (code %d)", d.pos, rc);
            rolz_free(&d);
            free(d.win);
            return -1;
        }
        int s = stop_fn(d.win + d.bias, d.pos, stop_ctx);
        if (s > 0) {
            size_t got = d.pos;
            *out = malloc(got ? got : 1);
            if (!*out) {
                rolz_free(&d);
                free(d.win);
                return -1;
            }
            memcpy(*out, d.win + d.bias, got);
            *out_n = got;
            rolz_free(&d);
            free(d.win);
            return 0;
        }
        if (s < 0) {
            rolz_free(&d);
            free(d.win);
            return -1;
        }
    }
    if (err && errn)
        snprintf(err, errn, "stream exceeded %zu bytes", max_out);
    rolz_free(&d);
    free(d.win);
    return -1;
}

/* ------------------------------------------------------------------ */
/* x86 executable filter layer (type 2/3 blocks)                       */
/* ------------------------------------------------------------------ */

