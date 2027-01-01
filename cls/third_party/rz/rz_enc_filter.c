#include "rz_enc_priv.h"

#include <stdlib.h>
#include <string.h>

/* Executable filter encoder, command-stream writer and repeat finder. */

#define REP_Q 256u
#define REP_B 0x100000001B3ull

static void cmd_bit_write(uint8_t *ctx, Rec **recs, size_t *n, size_t *cap, int slot, int bit) {
    int c = ctx[slot];
    uint16_t prob;
    memcpy(&prob, RZ_CMD_TBL + 0x300 + c * 4, 2);
    if (*n == *cap) {
        *cap = *cap ? *cap * 2 : 64;
        *recs = realloc(*recs, *cap * sizeof(Rec));
    }
    if (bit) {
        (*recs)[*n].a = (uint16_t)(prob | 0x1000u);
        (*recs)[*n].b = 0;
        ctx[slot] = RZ_CMD_TBL[c * 2 + 1];
    } else {
        (*recs)[*n].a = (uint16_t)(0x2000u - prob);
        (*recs)[*n].b = prob;
        ctx[slot] = RZ_CMD_TBL[c * 2];
    }
    (*n)++;
}

static void cmd_write_value(uint8_t *ctx, Rec **recs, size_t *n, size_t *cap, uint32_t value) {
    int edi = 0;
    uint32_t x = value + 1u;
    while (x > 1u) {
        edi++;
        x >>= 1;
    }
    uint32_t ebx = ((uint32_t)edi << 11) | 0x20400u;
    for (;;) {
        int slot = (int)((ebx >> 17) & 0xFFFFu);
        int bit = (int)((ebx >> 16) & 1u);
        cmd_bit_write(ctx, recs, n, cap, slot, bit);
        ebx <<= 1;
        if ((ebx & 0xFFFFu) == 0)
            break;
    }
    if (edi) {
        uint32_t extra = (value + 1u) ^ (1u << edi);
        int widths[4];
        int nwidth = 0, left = edi;
        while (left > 16) {
            widths[nwidth++] = left - 16;
            left = 16;
        }
        widths[nwidth++] = left;
        for (int w = 0; w < nwidth; w++) {
            int shift = 0;
            for (int k = w + 1; k < nwidth; k++)
                shift += widths[k];
            if (*n == *cap) {
                *cap = *cap ? *cap * 2 : 64;
                *recs = realloc(*recs, *cap * sizeof(Rec));
            }
            (*recs)[*n].a = (uint16_t)widths[w];
            (*recs)[*n].b = (uint16_t)((extra >> shift) & ((1u << widths[w]) - 1u));
            (*n)++;
        }
    }
}

static void filter_raw(Rec **recs, size_t *n, size_t *cap, int width, uint32_t value)
{
    if (width > 16) {
        filter_raw(recs, n, cap, width - 16, value >> 16);
        filter_raw(recs, n, cap, 16, value & 0xFFFFu);
        return;
    }
    if (!width)
        return;
    if (*n == *cap) {
        size_t ncap = *cap ? *cap * 2 : 64;
        Rec *nr = realloc(*recs, ncap * sizeof(Rec));
        if (!nr)
            return;
        *recs = nr;
        *cap = ncap;
    }
    (*recs)[*n].a = (uint16_t)width;
    (*recs)[*n].b = (uint16_t)(value & ((1u << width) - 1u));
    (*n)++;
}

static int tab_append(uint32_t **tab, size_t *n, size_t *cap, uint32_t v)
{
    if (*n == *cap) {
        size_t ncap = *cap ? *cap * 2 : 1024;
        uint32_t *nt = realloc(*tab, ncap * sizeof *nt);
        if (!nt)
            return -1;
        *tab = nt;
        *cap = ncap;
    }
    (*tab)[(*n)++] = v;
    return 0;
}

static int b_append(uint8_t **buf, size_t *n, size_t *cap, const void *src, size_t len)
{
    if (*n + len > *cap) {
        size_t ncap = *cap ? *cap : 4096;
        while (ncap < *n + len)
            ncap *= 2;
        uint8_t *nb = realloc(*buf, ncap);
        if (!nb)
            return -1;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *n, src, len);
    *n += len;
    return 0;
}

static int chunk_push(uint32_t **ca, uint32_t **cb, size_t *n, size_t *cap,
                      uint32_t apos, uint32_t blen)
{
    if (*n == *cap) {
        size_t ncap = *cap ? *cap * 2 : 16;
        uint32_t *na = realloc(*ca, ncap * sizeof *na);
        if (!na)
            return -1;
        *ca = na;
        uint32_t *nb = realloc(*cb, ncap * sizeof *nb);
        if (!nb)
            return -1;
        *cb = nb;
        *cap = ncap;
    }
    (*ca)[*n] = apos;
    (*cb)[*n] = blen;
    (*n)++;
    return 0;
}

int filter_encode(const uint8_t *lit, size_t lit_n,
                  uint8_t **a_out, size_t *a_n,
                  uint8_t **b_out, size_t *b_n,
                  uint8_t **c_out, size_t *c_n,
                  uint32_t **chunk_a, uint32_t **chunk_b, size_t *chunk_n)
{
    *a_out = NULL;
    *b_out = NULL;
    *c_out = NULL;
    *a_n = *b_n = *c_n = 0;
    if (chunk_a)
        *chunk_a = NULL;
    if (chunk_b)
        *chunk_b = NULL;
    if (chunk_n)
        *chunk_n = 0;
    if (lit_n == 0)
        return 0;
    uint8_t *a = malloc(lit_n);
    uint8_t *b = NULL;
    size_t b_len = 0, b_cap = 0;
    uint32_t *tabs[3] = {NULL, NULL, NULL};
    size_t tcnt[3] = {0, 0, 0}, tcap[3] = {0, 0, 0};
    uint16_t *bitlist = malloc(65536 * sizeof(uint16_t));
    Rec *recs = NULL;
    size_t nrec = 0, crec = 0;
    if (!a || !bitlist) {
        free(a);
        free(bitlist);
        return -1;
    }
    uint8_t chunk_ctx = 0x80;
    uint8_t inst_ctx[0x120];
    memset(inst_ctx, 0x80, sizeof inst_ctx);
    uint32_t base = 0;
    size_t apos = 0;
    uint32_t *ca = NULL, *cb = NULL;
    size_t cn = 0, ccap = 0;
    int ret = -1;
    for (size_t off = 0; off < lit_n; off += 65536) {
        size_t len = lit_n - off;
        if (len > 65536)
            len = 65536;
        const uint8_t *in = lit + off;
        int transform = 0;
        if (len > 9) {
            uint32_t count = 0;
            for (size_t i = 0; i + 10 <= len; i++) {
                uint16_t w = (uint16_t)(in[i] | ((uint16_t)in[i + 1] << 8));
                if (w == 0x5a4du) {
                    uint16_t a2 = (uint16_t)(in[i + 2] | ((uint16_t)in[i + 3] << 8));
                    uint16_t a8 = (uint16_t)(in[i + 8] | ((uint16_t)in[i + 9] << 8));
                    if (a2 <= 0x200u && a8 <= 0x100u) {
                        transform = 1;
                        break;
                    }
                } else if (in[i] == 0x50 && in[i + 1] == 0x45 && in[i + 2] == 0 && in[i + 3] == 0) {
                    uint16_t a6 = (uint16_t)(in[i + 6] | ((uint16_t)in[i + 7] << 8));
                    if (a6 <= 0x60u) {
                        transform = 1;
                        break;
                    }
                } else if ((w & 0xf0ffu) == 0x800fu) {
                    uint32_t v;
                    memcpy(&v, in + i + 2, 4);
                    if ((uint32_t)(v + 0x800000u) <= 0xffffffu)
                        count++;
                }
            }
            if (!transform && len <= (size_t)count * 4096u)
                transform = 1;
        }
        if (!transform) {
            cmd_bit_write(&chunk_ctx, &recs, &nrec, &crec, 0, 0);
            memcpy(a + apos, in, len);
            apos += len;
            base += (uint32_t)len;
            if (chunk_a && chunk_push(&ca, &cb, &cn, &ccap, (uint32_t)apos, (uint32_t)b_len))
                goto done;
            continue;
        }
        cmd_bit_write(&chunk_ctx, &recs, &nrec, &crec, 0, 1);
        for (int i = 0; i < 3; i++)
            tcnt[i] = 0;
        size_t nbits = 0;
        uint8_t *out = a + apos;
        out[0] = in[0];
        out[1] = in[1];
        size_t outpos = 2, inpos = 2;
        size_t limit = len - 4;
        while (inpos < limit) {
            uint8_t cur = in[inpos];
            out[outpos] = cur;
            if (inpos >= 9) {
                const uint8_t *h = in + inpos - 9;
                uint16_t mz = (uint16_t)(h[0] | ((uint16_t)h[1] << 8));
                if (mz == 0x5a4du) {
                    uint16_t a2 = (uint16_t)(h[2] | ((uint16_t)h[3] << 8));
                    uint16_t a8 = (uint16_t)(h[8] | ((uint16_t)h[9] << 8));
                    if (a2 <= 0x200u && a8 <= 0x100u)
                        base = ~(uint32_t)inpos;
                } else if (h[0] == 0x50 && h[1] == 0x45 && h[2] == 0 && h[3] == 0) {
                    uint16_t a6 = (uint16_t)(h[6] | ((uint16_t)h[7] << 8));
                    if (a6 <= 0x60u)
                        base = ~(uint32_t)inpos;
                }
            }
            uint32_t w = (uint32_t)in[inpos - 2] |
                         ((uint32_t)in[inpos - 1] << 8) |
                         ((uint32_t)cur << 16);
            int which = -1, cx = 0;
            if ((w & 0x00FE0000u) == 0x00E80000u) {
                which = cur & 1;
                cx = in[inpos - 1];
            } else if ((w & 0x00F0FF00u) == 0x00800F00u) {
                which = 1;
                cx = 0x80 + cur;
            } else if ((w & 0x00C7F0FBu) == 0x00058048u) {
                which = 2;
                cx = 0x90 + in[inpos - 1];
            }
            if (which >= 0) {
                uint32_t op = (uint32_t)in[inpos + 1] |
                              ((uint32_t)in[inpos + 2] << 8) |
                              ((uint32_t)in[inpos + 3] << 16) |
                              ((uint32_t)in[inpos + 4] << 24);
                int bit = ((uint32_t)(op + 0x800000u) <= 0xffffffu) ? 1 : 0;
                bitlist[nbits++] = (uint16_t)((cx << 1) | bit);
                if (bit) {
                    uint32_t val = (op + (uint32_t)(inpos + 1) + base) & 0xFFFFFFu;
                    if (tab_append(&tabs[which], &tcnt[which], &tcap[which], val))
                        goto done;
                    inpos += 5;
                } else {
                    inpos += 1;
                }
            } else {
                inpos += 1;
            }
            outpos += 1;
        }
        memcpy(out + outpos, in + inpos, len - inpos);
        outpos += len - inpos;
        apos += outpos;
        static const int order[3] = {2, 1, 0};
        for (int oi = 0; oi < 3; oi++) {
            int ti = order[oi];
            for (size_t j = 0; j < tcnt[ti]; j++) {
                uint8_t dv[4];
                uint32_t v = tabs[ti][j];
                dv[0] = (uint8_t)v;
                dv[1] = (uint8_t)(v >> 8);
                dv[2] = (uint8_t)(v >> 16);
                dv[3] = 0;
                if (b_append(&b, &b_len, &b_cap, dv, 4))
                    goto done;
            }
        }
        for (int i = 0; i < 3; i++) {
            uint32_t raw = (uint32_t)tcnt[i] + 1u;
            int e = 31 - __builtin_clz(raw);
            filter_raw(&recs, &nrec, &crec, 5, (uint32_t)e);
            if (e)
                filter_raw(&recs, &nrec, &crec, e, raw ^ (1u << e));
        }
        for (size_t k = 0; k < nbits; k++) {
            int cx = bitlist[k] >> 1;
            int bit = bitlist[k] & 1;
            cmd_bit_write(inst_ctx, &recs, &nrec, &crec, cx, bit);
        }
        base += (uint32_t)len;
        if (chunk_a && chunk_push(&ca, &cb, &cn, &ccap, (uint32_t)apos, (uint32_t)b_len))
            goto done;
    }
    uint8_t *c = flush_recs(recs, nrec, c_n);
    if (!c)
        goto done;
    *c_out = c;
    *a_out = a;
    *a_n = apos;
    *b_out = b;
    *b_n = b_len;
    if (chunk_a) {
        *chunk_a = ca;
        *chunk_b = cb;
        *chunk_n = cn;
        ca = NULL;
        cb = NULL;
    }
    a = NULL;
    b = NULL;
    ret = 0;
done:
    if (ret != 0) {
        free(a);
        free(b);
    }
    free(ca);
    free(cb);
    free(recs);
    free(bitlist);
    for (int i = 0; i < 3; i++)
        free(tabs[i]);
    return ret;
}

uint8_t *encode_commands(uint32_t literal_count, const RepeatRec *reps, size_t nrep,
                         size_t *out_n) {
    uint8_t ctx[3][0x800];
    Rec *recs = NULL;
    size_t n = 0, cap = 0;
    memset(ctx, 0x80, sizeof ctx);
    cmd_write_value(ctx[0], &recs, &n, &cap, (uint32_t)nrep);
    cmd_write_value(ctx[0], &recs, &n, &cap, literal_count);
    uint32_t shift_ref = cmd_shift_ref(literal_count);
    uint64_t acc = 0;
    for (size_t i = 0; i < nrep; i++) {
        uint64_t r15 = reps[i].head;
        uint32_t edi = cmd_pack_shift(r15, shift_ref);
        uint64_t rel = r15 - acc;
        uint64_t hi = r15 >> edi;
        uint64_t f1 = hi - ((uint64_t)reps[i].src >> edi);
        uint64_t f2 = ((uint64_t)reps[i].len >> edi) - 1u;
        cmd_write_value(ctx[0], &recs, &n, &cap, (uint32_t)rel);
        cmd_write_value(ctx[1], &recs, &n, &cap, (uint32_t)f1);
        cmd_write_value(ctx[2], &recs, &n, &cap, (uint32_t)f2);
        acc = r15 + reps[i].len;
    }
    uint8_t *out = flush_recs(recs, n, out_n);
    free(recs);
    return out;
}

static uint64_t rep_hash_window(const uint8_t *p, size_t len) {
    uint64_t h = 0;
    for (size_t i = 0; i < len; i++)
        h = h * REP_B + p[i];
    return h;
}

int find_repeats(const uint8_t *data, size_t n, RepeatRec **out, size_t *out_n) {
    *out = NULL;
    *out_n = 0;
    if (n < 2u * REP_Q)
        return 0;
    size_t nsrc = n / REP_Q;
    size_t cap = 1024;
    while (cap < nsrc * 2)
        cap <<= 1;
    int32_t *bucket = malloc(cap * sizeof *bucket);
    int32_t *next = malloc(nsrc * sizeof *next);
    uint32_t *spos = malloc(nsrc * sizeof *spos);
    RepeatRec *reps = NULL;
    size_t nrep = 0, rcap = 0;
    if (!bucket || !next || !spos)
        goto oom;
    for (size_t i = 0; i < cap; i++)
        bucket[i] = -1;
    for (size_t k = 0; k < nsrc; k++) {
        uint32_t s = (uint32_t)(k * REP_Q);
        uint64_t hv = rep_hash_window(data + s, REP_Q);
        size_t b = (size_t)(hv & (cap - 1));
        spos[k] = s;
        next[k] = bucket[b];
        bucket[b] = (int32_t)k;
    }
    uint64_t pwr = 1;
    for (unsigned i = 0; i < REP_Q - 1; i++)
        pwr *= REP_B;
    uint64_t H = rep_hash_window(data, REP_Q);
    size_t h = 0;
    while (h + REP_Q <= n) {
        size_t b = (size_t)(H & (cap - 1));
        uint32_t src = 0;
        int found = 0;
        for (int32_t k = bucket[b]; k >= 0; k = next[k]) {
            uint32_t s = spos[k];
            if (s < h && memcmp(data + s, data + h, REP_Q) == 0) {
                src = s;
                found = 1;
                break;
            }
        }
        if (found) {
            size_t l = REP_Q;
            while (h + l < n && data[h + l] == data[src + l])
                l++;
            size_t len = l & ~(size_t)(REP_Q - 1);
            if (nrep == rcap) {
                size_t nc = rcap ? rcap * 2 : 16;
                RepeatRec *nr = realloc(reps, nc * sizeof *nr);
                if (!nr)
                    goto oom;
                reps = nr;
                rcap = nc;
            }
            reps[nrep].head = (uint32_t)h;
            reps[nrep].src = src;
            reps[nrep].len = (uint32_t)len;
            nrep++;
            h += len;
            if (h + REP_Q <= n)
                H = rep_hash_window(data + h, REP_Q);
        } else {
            h++;
            if (h + REP_Q <= n)
                H = (H - (uint64_t)data[h - 1] * pwr) * REP_B + data[h + REP_Q - 1];
        }
    }
    free(bucket);
    free(next);
    free(spos);
    *out = reps;
    *out_n = nrep;
    return 0;
oom:
    free(bucket);
    free(next);
    free(spos);
    free(reps);
    return -1;
}
