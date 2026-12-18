/* Layer I/II context-mixed arithmetic coder.
   Port of PMPA (MIT, Copyright 2026 Yade Bravo / YadeWira):
   pmpamodel.pas, pmpaarith.pas, pmpacodec.pas CodeL12*, pmpal3c.c pmpac_samples.
   32-bit wrap of the hashes is explicit uint32_t arithmetic. */
#include "mp12_codec.h"
#include "mp12_mpeg.h"
#include "mp12_tab.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    L_INPUTS = 7,
    L_SETS = 160,
    L_RATE = 6,
    W_MAX = 1 << 19,
    INIT_W = 6000,
    LIMIT_STRUCT = 127,
    LIMIT_BYTES = 60,
    V_LIMIT = 255,
    VT_BITS = 20
};

typedef struct ctr {
    uint16_t p;
    uint8_t n;
    uint8_t pad;
} ctr_t;

typedef struct model {
    int decoding;
    int error;
    uint32_t x1, x2, x;
    const uint8_t *in;
    size_t in_len, in_p;
    uint8_t *out;
    size_t out_n, out_cap, out_max;
    ctr_t kinds[7][8];
    ctr_t header[32][2][2];
    ctr_t free_same;
    ctr_t free_bits[16];
    ctr_t len_bits[64];
    ctr_t len_low[63];
    ctr_t crc_ok, l12_modelled, odd_code;
    ctr_t *bytes;
    ctr_t *fields_crc;
    ctr_t *fields_odd;
    ctr_t *slot;
    ctr_t *vt;
    uint32_t vt_mask;
    int32_t *w;
    mp12_l12 last;
    int hist;
    uint32_t last_header;
    int last_free;
    int prev_kind;
} model;

static int32_t asr32(int32_t v, int s) {
    if (s <= 0)
        return v;
    if (v >= 0)
        return v >> s;
    return (int32_t)(~((uint32_t) ~(uint32_t)v >> (unsigned)s));
}

static int bitlen_pos(int32_t v) {
    int r = 0;
    while (v > 0) {
        r++;
        v >>= 1;
    }
    return r;
}

static int32_t iabs32(int32_t n) {
    if (n >= 0)
        return n;
    if (n == INT32_MIN)
        return INT32_MAX;
    return -n;
}

static int min7(int v) { return v > 7 ? 7 : v; }

static int slog(int32_t v) {
    int b;
    int32_t a;
    if (v == 0)
        return 8;
    a = iabs32(v);
    b = bitlen_pos(a - 1) + 1;
    if (b > 8)
        b = 8;
    return v > 0 ? 8 + b : 8 - b;
}

static uint32_t hash2(uint32_t a, uint32_t b) {
    uint32_t r = (a * 0x9E3779B1u) ^ (b * 0x85EBCA77u);
    r ^= r >> 15;
    r *= 0xC2B2AE3Du;
    r ^= r >> 13;
    return r;
}

static uint32_t hash3(uint32_t a, uint32_t b, uint32_t c) { return hash2(hash2(a, b), c); }

static uint32_t hash4(uint32_t a, uint32_t b, uint32_t c, uint32_t d) {
    return hash2(hash2(hash2(a, b), c), d);
}

static int32_t squash_of(int32_t d) {
    if (d > 2047)
        return 4095;
    if (d < -2047)
        return 1;
    return MP12_SQUASH[d + 2047];
}

static void ctr_init(ctr_t *c) {
    c->p = 32768;
    c->n = 0;
    c->pad = 0;
}

static void ctr_init_n(ctr_t *c, size_t n) {
    size_t i;
    for (i = 0; i < n; i++)
        ctr_init(&c[i]);
}

static void counter_update(ctr_t *c, int bit, int limit) {
    int32_t target = bit ? 65535 : 0;
    int32_t diff = target - (int32_t)c->p;
    int32_t prod = (int32_t)((int64_t)diff * (int64_t)MP12_RECIP[c->n]);
    c->p = (uint16_t)((int32_t)c->p + asr32(prod, 10));
    if ((int)c->n < limit && c->n < 255)
        c->n++;
}

static void abit_update(ctr_t *a, int bit, int limit) {
    int32_t target = bit ? 65535 : 1;
    int64_t q = (int64_t)(target - (int32_t)a->p) * (int64_t)MP12_RECIPROCAL[a->n];
    int32_t dq = (q >= 0) ? (int32_t)(q >> 16) : (int32_t) - ((-q) >> 16);
    a->p = (uint16_t)((int32_t)a->p + dq);
    if ((int)a->n < limit && a->n < 255)
        a->n++;
}

static uint32_t split_iv(uint32_t x1, uint32_t x2, int p) {
    if (p < 1)
        p = 1;
    else if (p > 65535)
        p = 65535;
    return x1 + (uint32_t)(((uint64_t)(x2 - x1) * (uint32_t)p) >> 16);
}

static void emit_byte(model *m, uint8_t b) {
    if (m->error)
        return;
    if (m->out_n >= m->out_max) {
        m->error = 1;
        return;
    }
    if (m->out_n == m->out_cap) {
        size_t nc = m->out_cap ? m->out_cap * 2 : 4096;
        uint8_t *p;
        if (nc > m->out_max)
            nc = m->out_max;
        if (nc <= m->out_n) {
            m->error = 1;
            return;
        }
        p = (uint8_t *)realloc(m->out, nc);
        if (!p) {
            m->error = 1;
            return;
        }
        m->out = p;
        m->out_cap = nc;
    }
    m->out[m->out_n++] = b;
}

static void enc_bit(model *m, int bit, int p) {
    uint32_t xm;
    if (m->error)
        return;
    xm = split_iv(m->x1, m->x2, p);
    if (bit)
        m->x2 = xm;
    else
        m->x1 = xm + 1;
    while (((m->x1 ^ m->x2) & 0xFF000000u) == 0) {
        emit_byte(m, (uint8_t)(m->x2 >> 24));
        if (m->error)
            return;
        m->x1 <<= 8;
        m->x2 = (m->x2 << 8) | 255u;
    }
}

static uint32_t dec_byte(model *m) {
    uint32_t b = 0;
    if (m->in_p < m->in_len)
        b = m->in[m->in_p];
    m->in_p++;
    return b;
}

static int dec_bit(model *m, int p) {
    uint32_t xm = split_iv(m->x1, m->x2, p);
    int r;
    if (m->x <= xm) {
        r = 1;
        m->x2 = xm;
    } else {
        r = 0;
        m->x1 = xm + 1;
    }
    while (((m->x1 ^ m->x2) & 0xFF000000u) == 0) {
        m->x1 <<= 8;
        m->x2 = (m->x2 << 8) | 255u;
        m->x = (m->x << 8) | dec_byte(m);
    }
    return r;
}

static int model_code_p(model *m, int bit, int p) {
    if (m->error)
        return 0;
    if (m->decoding)
        return dec_bit(m, p);
    enc_bit(m, bit, p);
    return bit;
}

static int model_bit(model *m, int bit, ctr_t *a, int limit) {
    int r = model_code_p(m, bit, (int)a->p);
    abit_update(a, r, limit);
    return r;
}

static int32_t dot7(const int32_t *x, const int32_t *w) {
    int32_t r = 0;
    int i;
    for (i = 0; i < 7; i++)
        r += asr32((int32_t)((int64_t)x[i] * (int64_t)w[i]), 16);
    return r;
}

static void train7(const int32_t *x, int32_t *w, int32_t err) {
    int i;
    for (i = 0; i < 7; i++) {
        int32_t wi = w[i] + asr32((int32_t)((int64_t)x[i] * (int64_t)err), 14);
        if (wi > W_MAX)
            wi = W_MAX;
        else if (wi < -W_MAX)
            wi = -W_MAX;
        w[i] = wi;
    }
}

static int decide6(model *m, int bit, const uint32_t hs[6], int sel) {
    ctr_t *cp[6];
    int32_t x[7];
    int32_t pr, p, err;
    int i, r;
    int32_t *w;
    if (sel < 0 || sel >= L_SETS) {
        m->error = 1;
        return 0;
    }
    w = m->w + sel * L_INPUTS;
    for (i = 0; i < 6; i++) {
        cp[i] = &m->vt[hs[i] & m->vt_mask];
        x[i] = MP12_STRETCH[cp[i]->p >> 4];
    }
    x[6] = 256;
    pr = squash_of(dot7(x, w));
    p = pr * 16;
    if (p < 1)
        p = 1;
    else if (p > 65535)
        p = 65535;
    r = model_code_p(m, bit, (int)p);
    err = ((r << 12) - pr) * L_RATE;
    train7(x, w, err);
    for (i = 0; i < 6; i++)
        counter_update(cp[i], r, V_LIMIT);
    return r;
}

static int code_kind(model *m, int kind) {
    int node = 1, i, result;
    for (i = 2; i >= 0; i--) {
        int b = (kind >> i) & 1;
        if (m->prev_kind < 0 || m->prev_kind > 6 || node < 1 || node > 7) {
            m->error = 1;
            return -1;
        }
        node = node * 2 + model_bit(m, b, &m->kinds[m->prev_kind][node], LIMIT_STRUCT);
    }
    result = node - 8;
    if (result >= 0 && result <= 5)
        m->prev_kind = result;
    return result;
}

static uint32_t code_header(model *m, uint32_t h) {
    uint32_t result = 0;
    int same = 1, i;
    for (i = 31; i >= 0; i--) {
        int last = (int)((m->last_header >> i) & 1u);
        int b = model_bit(m, (int)((h >> i) & 1u), &m->header[i][last][same], LIMIT_STRUCT);
        result |= (uint32_t)b << i;
        if (b != last)
            same = 0;
    }
    m->last_header = result;
    return result;
}

static int code_free(model *m, int len) {
    int b = 0, i, result = 0;
    if (!m->decoding)
        b = (len == m->last_free);
    if (model_bit(m, b, &m->free_same, LIMIT_STRUCT) == 1)
        return m->last_free;
    for (i = 15; i >= 0; i--)
        result |= model_bit(m, (len >> i) & 1, &m->free_bits[i], LIMIT_STRUCT) << i;
    m->last_free = result;
    return result;
}

static int64_t code_length(model *m, int64_t v) {
    int n = 0, node = 1, i;
    int64_t result;
    if (!m->decoding)
        while (n < 63 && (v >> n) > 0)
            n++;
    for (i = 5; i >= 0; i--) {
        if (node < 1 || node > 63) {
            m->error = 1;
            return -1;
        }
        node = node * 2 + model_bit(m, (n >> i) & 1, &m->len_bits[node], LIMIT_STRUCT);
    }
    n = node - 64;
    if (n <= 0 || n > 63)
        return -1;
    result = 1;
    for (i = n - 2; i >= 0; i--) {
        if (i < 0 || i > 62) {
            m->error = 1;
            return -1;
        }
        result = result * 2 + model_bit(m, (int)((v >> i) & 1), &m->len_low[i], LIMIT_STRUCT);
    }
    return result;
}

static void code_bytes(model *m, uint8_t *d, int64_t first, int64_t len, int cls) {
    int prev = 0;
    int64_t i;
    if (first > 0)
        prev = d[first - 1];
    for (i = first; i < first + len; i++) {
        int x = m->decoding ? 0 : d[i];
        int node = 1, k;
        for (k = 7; k >= 0; k--) {
            int idx = ((cls * 256 + (prev * cls)) << 8) | node;
            node = node * 2 + model_bit(m, (x >> k) & 1, &m->bytes[idx], LIMIT_BYTES);
        }
        x = node - 256;
        if (m->decoding)
            d[i] = (uint8_t)x;
        prev = x;
    }
}

static int code_field(model *m, int v, int nbits, ctr_t *fields, int prev) {
    int result = 0, node = 1, same = 1, i;
    for (i = nbits - 1; i >= 0; i--) {
        int pb = (prev >> i) & 1;
        int ctx = (node < 256) ? node : 256 + i;
        int b = model_bit(m, (v >> i) & 1, &fields[((ctx * 2 + pb) * 2) + same], LIMIT_STRUCT);
        result = result * 2 + b;
        if (node < 256)
            node = node * 2 + b;
        if (b != pb)
            same = 0;
    }
    return result;
}

static void code_crc(model *m, uint8_t *d, size_t nbuf, int64_t pos, const mp12_hdr *hd, int bits) {
    int crc, stored, ok;
    if (!hd->has_crc)
        return;
    crc = mp12_mpeg_crc(mp12_header_at(d, nbuf, pos), d, nbuf, pos + 6, bits);
    stored = (d[pos + 4] << 8) | d[pos + 5];
    ok = model_bit(m, stored == crc, &m->crc_ok, LIMIT_STRUCT);
    if (ok == 1)
        stored = crc;
    else
        stored = code_field(m, m->decoding ? 0 : stored, 16, m->fields_crc, crc);
    if (m->decoding) {
        d[pos + 4] = (uint8_t)((stored >> 8) & 0xFF);
        d[pos + 5] = (uint8_t)(stored & 0xFF);
    }
}

static void code_frame_bits(model *m, uint8_t *d, size_t nbuf, int64_t first, int64_t a, int64_t b) {
    int64_t bit = a;
    (void)nbuf;
    while (bit < b) {
        int64_t at = first + (bit >> 3);
        int sh = 7 - (int)(bit & 7);
        int v;
        if (sh == 7 || bit == a)
            m->hist = 1;
        if (m->hist < 1 || m->hist >= 512) {
            m->error = 1;
            return;
        }
        if (at < 0 || (uint64_t)at >= nbuf) {
            m->error = 1;
            return;
        }
        v = (d[at] >> sh) & 1;
        v = model_bit(m, v, &m->slot[m->hist], LIMIT_BYTES);
        if (m->decoding && v == 1)
            d[at] = (uint8_t)(d[at] | (uint8_t)(1u << sh));
        m->hist = m->hist * 2 + v;
        bit++;
    }
}

static int code_l12_value(model *m, int v, int n, int sel, uint32_t c0, uint32_t c1, uint32_t c2,
                          uint32_t c3, uint32_t c4) {
    int bit, node = 1;
    for (bit = n - 1; bit >= 0; bit--) {
        uint32_t hs[6];
        int r;
        hs[0] = hash3(c0, (uint32_t)node, 1);
        hs[1] = hash3(c1, (uint32_t)node, 2);
        hs[2] = hash3(c2, (uint32_t)node, 3);
        hs[3] = hash3(c3, (uint32_t)node, 4);
        hs[4] = hash3(c4, (uint32_t)node, 5);
        hs[5] = hash3((uint32_t)sel, (uint32_t)node, 6);
        r = decide6(m, (v >> bit) & 1, hs, sel);
        node = node * 2 + r;
        if (node >= 65536)
            node = (node & 65535) | 65536;
    }
    return node - (1 << n);
}

static int l_field(model *m, int v, int nbits) {
    return code_field(m, v, nbits, m->fields_odd, 0);
}

static int l_d(model *m, const uint32_t c[5], int ci, int id, int prefix, int b) {
    uint32_t key = (uint32_t)((uint64_t)(id * 256 + prefix + 1) * 0x9E3779B1u);
    uint32_t hs[6];
    int i, use = id;
    for (i = 0; i < 5; i++)
        hs[i] = c[i] ^ key;
    hs[5] = ((uint32_t)ci * 7919u) ^ key;
    if (use > 3)
        use = 3;
    return decide6(m, b, hs, 32 + ci * 4 + use);
}

static int l_sample(model *m, int32_t x, const uint32_t c[5], int ci, int top) {
    int a = (int)iabs32(x);
    int L, maxL, bit, k, sg;
    if (l_d(m, c, ci, 0, 0, a > 0) == 0)
        return 0;
    sg = l_d(m, c, ci, 1, 0, x < 0);
    maxL = bitlen_pos(top);
    L = 1;
    while (L < maxL && l_d(m, c, ci, 2, L, bitlen_pos(a) > L) == 1)
        L++;
    k = 1;
    for (bit = L - 2; bit >= 0; bit--)
        k = k * 2 + l_d(m, c, ci, 3 + L, k & 255, (a >> bit) & 1);
    return sg ? -k : k;
}

static int before_at(const int32_t *smp, const int32_t *last, int n, int mid, int i, int k) {
    if (i - k >= 0) {
        int32_t s = smp[i - k];
        if (s < 0)
            return 0;
        return (int)(s - mid);
    }
    if (last)
        return (int)last[n + i - k];
    return 0;
}

static int code_samples(model *m, mp12_l12 *f, int ch, int sb, int n, int mid, int top, int ci,
                        int levels, int bits) {
    const int32_t *last = NULL;
    const int32_t *other = NULL;
    int other_mid = 0;
    int grouped = (f->layer == 2 && levels > 0);
    int i = 0;
    if (m->last.alloc[ch][sb] != 0)
        last = m->last.smp[ch][sb];
    if (ch == 1 && f->alloc[0][sb] != 0) {
        mp12_qclass qq;
        other = f->smp[0][sb];
        if (f->layer == 1) {
            if (f->alloc[0][sb] < 1 || f->alloc[0][sb] > 14)
                return 0;
            other_mid = (1 << f->alloc[0][sb]) - 1;
        } else {
            qq = mp12_qclass_of(f->table, sb, f->alloc[0][sb]);
            if (qq.levels > 0)
                other_mid = (qq.levels - 1) / 2;
            else if (qq.bits >= 1 && qq.bits <= 16)
                other_mid = (1 << (qq.bits - 1)) - 1;
            else
                return 0;
        }
    }
    while (i < n) {
        int x1, x2, xo, x;
        uint32_t c[5];
        if (grouped && (i % 3) == 0) {
            int odd;
            if (i + 2 >= n)
                return 0;
            odd = model_bit(m, f->smp[ch][sb][i + 1] < 0, &m->odd_code, LIMIT_STRUCT);
            if (odd) {
                int code = l_field(m, m->decoding ? 0 : f->smp[ch][sb][i], bits);
                if (levels > 0 && code < levels * levels * levels)
                    return 0;
                f->smp[ch][sb][i] = code;
                f->smp[ch][sb][i + 1] = -1;
                f->smp[ch][sb][i + 2] = -1;
                i += 3;
                continue;
            }
        }
        x1 = before_at(f->smp[ch][sb], last, n, mid, i, 1);
        x2 = before_at(f->smp[ch][sb], last, n, mid, i, 2);
        xo = 99;
        if (other && other[i] >= 0)
            xo = slog(other[i] - other_mid);
        c[0] = hash4((uint32_t)ci, (uint32_t)slog(x1), (uint32_t)slog(x2), 1);
        c[1] = hash4((uint32_t)ci, (uint32_t)slog(2 * x1 - x2), (uint32_t)(sb >> 2), 2);
        c[2] = hash4((uint32_t)ci, (uint32_t)sb, (uint32_t)min7((int)iabs32(x1)),
                     (uint32_t)min7((int)iabs32(x2)));
        c[3] = hash4((uint32_t)ci, (uint32_t)xo, (uint32_t)slog(x1), 4);
        c[4] = hash4((uint32_t)ci, (uint32_t)(f->scf[ch][sb][i * 3 / n] >> 2),
                     (uint32_t)min7((int)iabs32(x1)), 5);
        x = m->decoding ? 0 : (int)(f->smp[ch][sb][i] - mid);
        x = l_sample(m, x, c, ci, top);
        if (x + mid < 0 || x + mid > 2 * mid + 1 || (grouped && x + mid >= levels))
            return 0;
        f->smp[ch][sb][i] = x + mid;
        i++;
        if (m->error)
            return 0;
    }
    return 1;
}

static void save_last(model *m, const mp12_l12 *f) {
    int sb, ch, i, mid;
    m->last = *f;
    for (sb = 0; sb < f->sblimit; sb++) {
        for (ch = 0; ch < f->nch; ch++) {
            mp12_qclass q;
            if (f->alloc[ch][sb] == 0)
                continue;
            if (f->layer == 1) {
                mid = (1 << f->alloc[ch][sb]) - 1;
            } else {
                q = mp12_qclass_of(f->table, sb, f->alloc[ch][sb]);
                if (q.levels > 0)
                    mid = (q.levels - 1) / 2;
                else
                    mid = (1 << (q.bits - 1)) - 1;
            }
            for (i = 0; i < 36; i++) {
                if (f->smp[ch][sb][i] >= 0)
                    m->last.smp[ch][sb][i] = f->smp[ch][sb][i] - mid;
                else
                    m->last.smp[ch][sb][i] = 0;
            }
        }
    }
}

static int code_l12_fields(model *m, mp12_l12 *f) {
    int sb, ch, chs, i, nb, n, mid, top, ci;
    int lc = f->layer * 8 + (f->table + 1);
    for (sb = 0; sb < f->sblimit; sb++) {
        chs = (sb < f->bound) ? f->nch : 1;
        nb = (f->layer == 1) ? 4 : mp12_alloc_bits(f->table, sb);
        for (ch = 0; ch < chs; ch++) {
            int prev = m->last.alloc[ch][sb];
            int near = (sb > 0) ? f->alloc[ch][sb - 1] : 99;
            int other = (ch == 1) ? f->alloc[0][sb] : 99;
            int v = m->decoding ? 0 : f->alloc[ch][sb];
            f->alloc[ch][sb] = code_l12_value(m, v, nb, 0, hash3((uint32_t)lc, (uint32_t)sb, (uint32_t)prev),
                                              hash3((uint32_t)lc, (uint32_t)sb, (uint32_t)near),
                                              hash3((uint32_t)lc, (uint32_t)sb, (uint32_t)other),
                                              hash4((uint32_t)lc, (uint32_t)prev, (uint32_t)near, (uint32_t)other),
                                              hash3((uint32_t)lc, (uint32_t)sb, 0));
            if (f->layer == 1) {
                if (f->alloc[ch][sb] == 15)
                    return 0;
            } else if (f->alloc[ch][sb] != 0 &&
                       mp12_qclass_of(f->table, sb, f->alloc[ch][sb]).levels < 0) {
                return 0;
            }
        }
        if (chs < f->nch)
            f->alloc[1][sb] = f->alloc[0][sb];
    }
    if (f->layer == 2) {
        for (sb = 0; sb < f->sblimit; sb++) {
            for (ch = 0; ch < f->nch; ch++) {
                int near, v;
                if (f->alloc[ch][sb] == 0)
                    continue;
                near = (sb > 0) ? f->scfsi[ch][sb - 1] : 9;
                v = m->decoding ? 0 : f->scfsi[ch][sb];
                f->scfsi[ch][sb] = code_l12_value(
                    m, v, 2, 1, hash3((uint32_t)lc, (uint32_t)sb, (uint32_t)m->last.scfsi[ch][sb]),
                    hash3((uint32_t)lc, (uint32_t)sb, (uint32_t)near),
                    hash3((uint32_t)lc, (uint32_t)(100 + ch), (uint32_t)near),
                    hash4((uint32_t)lc, (uint32_t)m->last.scfsi[ch][sb], (uint32_t)near,
                          (uint32_t)f->alloc[ch][sb]),
                    hash3((uint32_t)lc, (uint32_t)sb, (uint32_t)f->alloc[ch][sb]));
            }
        }
    }
    for (sb = 0; sb < f->sblimit; sb++) {
        for (ch = 0; ch < f->nch; ch++) {
            if (f->alloc[ch][sb] == 0)
                continue;
            n = (f->layer == 1) ? 1 : 3;
            for (i = 0; i < n; i++) {
                int near, prev, other, v;
                if (f->layer == 2) {
                    int si = f->scfsi[ch][sb];
                    if (si == 1 && i == 1) {
                        f->scf[ch][sb][1] = f->scf[ch][sb][0];
                        continue;
                    }
                    if (si == 2 && i > 0) {
                        f->scf[ch][sb][i] = f->scf[ch][sb][0];
                        continue;
                    }
                    if (si == 3 && i == 2) {
                        f->scf[ch][sb][2] = f->scf[ch][sb][1];
                        continue;
                    }
                }
                if (i > 0)
                    near = f->scf[ch][sb][i - 1];
                else if (m->last.alloc[ch][sb] != 0)
                    near = m->last.scf[ch][sb][2];
                else
                    near = 99;
                prev = (sb > 0) ? f->scf[ch][sb - 1][i] : 99;
                other = (ch == 1 && f->alloc[0][sb] != 0) ? f->scf[0][sb][i] : 99;
                v = m->decoding ? 0 : f->scf[ch][sb][i];
                f->scf[ch][sb][i] = code_l12_value(
                    m, v, 6, 2, hash3((uint32_t)lc, (uint32_t)sb, (uint32_t)near),
                    hash3((uint32_t)lc, (uint32_t)prev, (uint32_t)near),
                    hash3((uint32_t)lc, (uint32_t)sb, (uint32_t)other),
                    hash4((uint32_t)lc, (uint32_t)near, (uint32_t)other, (uint32_t)i),
                    hash4((uint32_t)lc, (uint32_t)sb, (uint32_t)prev, (uint32_t)i));
            }
        }
    }
    for (sb = 0; sb < f->sblimit; sb++) {
        mp12_qclass q;
        chs = (sb < f->bound) ? f->nch : 1;
        q.levels = 0;
        q.bits = 0;
        for (ch = 0; ch < chs; ch++) {
            if (f->alloc[ch][sb] == 0)
                continue;
            if (f->layer == 1) {
                if (f->alloc[ch][sb] < 1 || f->alloc[ch][sb] > 14)
                    return 0;
                nb = f->alloc[ch][sb] + 1;
                n = 12;
                mid = (1 << (nb - 1)) - 1;
                top = mid + 1;
                ci = 15 + nb;
                q.levels = 0;
                q.bits = 0;
            } else {
                n = 36;
                q = mp12_qclass_of(f->table, sb, f->alloc[ch][sb]);
                if (q.levels > 0) {
                    mid = (q.levels - 1) / 2;
                    top = mid;
                    ci = q.levels / 4;
                } else if (q.bits >= 1 && q.bits <= 16) {
                    mid = (1 << (q.bits - 1)) - 1;
                    top = mid + 1;
                    ci = q.bits;
                } else {
                    return 0;
                }
            }
            if (!code_samples(m, f, ch, sb, n, mid, top, ci, q.levels, q.bits))
                return 0;
        }
        if (chs < f->nch)
            for (i = 0; i < 36; i++)
                f->smp[1][sb][i] = f->smp[0][sb][i];
    }
    if (m->error)
        return 0;
    save_last(m, f);
    return 1;
}

static int code_l12_frame(model *m, uint8_t *d, size_t nbuf, int64_t pos, int64_t len,
                          const mp12_hdr *hd) {
    mp12_l12 *f;
    int ok = 0;
    int first;
    if (len < 4 || pos < 0 || (uint64_t)pos + (uint64_t)len > nbuf)
        return 0;
    f = (mp12_l12 *)calloc(1, sizeof *f);
    if (!f) {
        m->error = 1;
        return 0;
    }
    if (!m->decoding)
        ok = mp12_parse_l12(d, nbuf, pos, len, hd, f);
    if (model_bit(m, ok, &m->l12_modelled, LIMIT_STRUCT) == 0) {
        code_bytes(m, d, pos + 4, len - 4, 0);
        free(f);
        return m->error ? 0 : 1;
    }
    first = 4 + (hd->has_crc ? 2 : 0);
    if (m->decoding) {
        memset(f, 0, sizeof *f);
        f->layer = hd->layer;
        f->nch = hd->channels;
        if (f->layer == 1) {
            f->sblimit = 32;
            f->table = -1;
        } else {
            mp12_l2_table(hd, len, &f->table, &f->sblimit);
        }
        f->bound = (hd->mode == 1) ? 4 * (hd->mode_ext + 1) : 32;
        if (f->bound > f->sblimit)
            f->bound = f->sblimit;
    }
    if (!code_l12_fields(m, f)) {
        free(f);
        return 0;
    }
    if (m->decoding) {
        uint8_t *body;
        int64_t nbits = 0;
        int j, nbytes;
        body = (uint8_t *)malloc((size_t)len + 8);
        if (!body) {
            free(f);
            m->error = 1;
            return 0;
        }
        if (!mp12_write_l12(f, body, (size_t)len + 8, &nbits) || nbits > (len - first) * 8) {
            free(body);
            free(f);
            return 0;
        }
        nbytes = (int)((nbits + 7) >> 3);
        for (j = 0; j < nbytes; j++)
            d[pos + first + j] = body[j];
        f->end_bit = first * 8 + (int)nbits;
        free(body);
        if (hd->has_crc && !mp12_parse_l12(d, nbuf, pos, len, hd, f)) {
            free(f);
            return 0;
        }
    }
    if (f->end_bit < 0 || (int64_t)f->end_bit > len * 8) {
        free(f);
        return 0;
    }
    code_crc(m, d, nbuf, pos, hd, f->crc_bits);
    code_frame_bits(m, d, nbuf, pos, f->end_bit, len * 8);
    free(f);
    return m->error ? 0 : 1;
}

static int code_block(model *m, uint8_t *d, size_t nbuf, const mp12_seg *segs, size_t nseg) {
    int64_t pos = 0;
    int64_t total = (int64_t)nbuf;
    size_t i = 0;
    while (pos < total) {
        int kind = 0;
        int64_t step = 0;
        if (!m->decoding) {
            if (i >= nseg)
                return 0;
            kind = segs[i].kind;
        }
        kind = code_kind(m, kind);
        if (kind != 0 && kind != 1)
            return 0;
        if (kind == 1) {
            mp12_hdr hd;
            uint32_t h = 0;
            int free_len = 0, len;
            if (!m->decoding) {
                if (segs[i].off != pos)
                    return 0;
                h = mp12_header_at(d, nbuf, pos);
            }
            h = code_header(m, h);
            if (!mp12_decode_header(h, &hd) || (hd.layer != 1 && hd.layer != 2))
                return 0;
            if (!m->decoding)
                free_len = (int)segs[i].len - hd.padding * hd.slot_bytes;
            if (hd.bitrate_index == 0)
                free_len = code_free(m, free_len);
            len = mp12_frame_length(&hd, free_len);
            if (len < mp12_min_frame(&hd) || (int64_t)len > total - pos)
                return 0;
            if (!m->decoding && len != (int)segs[i].len)
                return 0;
            if (m->decoding) {
                d[pos] = (uint8_t)(h >> 24);
                d[pos + 1] = (uint8_t)(h >> 16);
                d[pos + 2] = (uint8_t)(h >> 8);
                d[pos + 3] = (uint8_t)h;
            }
            if (!code_l12_frame(m, d, nbuf, pos, len, &hd))
                return 0;
            step = len;
        } else {
            int64_t rlen = 0;
            if (!m->decoding) {
                if (segs[i].off != pos)
                    return 0;
                rlen = segs[i].len;
            }
            rlen = code_length(m, rlen);
            if (rlen < 1 || rlen > total - pos)
                return 0;
            code_bytes(m, d, pos, rlen, 1);
            step = rlen;
        }
        pos += step;
        i++;
        if (m->error)
            return 0;
    }
    return m->error ? 0 : 1;
}

static void model_free(model *m) {
    if (!m)
        return;
    free(m->out);
    free(m->bytes);
    free(m->fields_crc);
    free(m->fields_odd);
    free(m->slot);
    free(m->vt);
    free(m->w);
    free(m);
}

static model *model_new(int decoding, const uint8_t *in, size_t in_len, size_t out_max) {
    model *m = (model *)calloc(1, sizeof *m);
    size_t i, nb, ns, nf;
    int k;
    if (!m)
        return NULL;
    m->decoding = decoding;
    m->prev_kind = 6;
    m->x1 = 0;
    m->x2 = 0xFFFFFFFFu;
    m->in = in;
    m->in_len = in_len;
    m->out_max = out_max;
    m->vt_mask = (1u << VT_BITS) - 1u;
    nb = 2u * 256u * 256u;
    nf = 512u * 2u * 2u;
    ns = 512;
    m->bytes = (ctr_t *)malloc(nb * sizeof(ctr_t));
    m->fields_crc = (ctr_t *)malloc(nf * sizeof(ctr_t));
    m->fields_odd = (ctr_t *)malloc(nf * sizeof(ctr_t));
    m->slot = (ctr_t *)malloc(ns * sizeof(ctr_t));
    m->vt = (ctr_t *)malloc(((size_t)1 << VT_BITS) * sizeof(ctr_t));
    m->w = (int32_t *)malloc((size_t)L_INPUTS * L_SETS * sizeof(int32_t));
    if (!m->bytes || !m->fields_crc || !m->fields_odd || !m->slot || !m->vt || !m->w) {
        model_free(m);
        return NULL;
    }
    ctr_init_n(m->bytes, nb);
    ctr_init_n(m->fields_crc, nf);
    ctr_init_n(m->fields_odd, nf);
    ctr_init_n(m->slot, ns);
    ctr_init_n(m->vt, (size_t)1 << VT_BITS);
    for (i = 0; i < (size_t)L_INPUTS * L_SETS; i++)
        m->w[i] = INIT_W;
    for (i = 0; i < 7; i++)
        for (k = 0; k < 8; k++)
            ctr_init(&m->kinds[i][k]);
    for (i = 0; i < 32; i++)
        for (k = 0; k < 2; k++) {
            ctr_init(&m->header[i][k][0]);
            ctr_init(&m->header[i][k][1]);
        }
    ctr_init(&m->free_same);
    for (i = 0; i < 16; i++)
        ctr_init(&m->free_bits[i]);
    for (i = 0; i < 64; i++)
        ctr_init(&m->len_bits[i]);
    for (i = 0; i < 63; i++)
        ctr_init(&m->len_low[i]);
    ctr_init(&m->crc_ok);
    ctr_init(&m->l12_modelled);
    ctr_init(&m->odd_code);
    if (decoding) {
        m->x = 0;
        for (k = 0; k < 4; k++)
            m->x = (m->x << 8) | dec_byte(m);
    }
    return m;
}

static int enc_finish(model *m) {
    int k;
    for (k = 0; k < 4; k++) {
        emit_byte(m, (uint8_t)(m->x1 >> 24));
        if (m->error)
            return 0;
        m->x1 <<= 8;
    }
    return 1;
}

MP12_API size_t mp12_model_bytes(void) {
    return sizeof(model) + ((size_t)1 << VT_BITS) * sizeof(ctr_t) + (2u * 256u * 256u) * sizeof(ctr_t) +
           2u * (512u * 4u) * sizeof(ctr_t) + 512u * sizeof(ctr_t) +
           (size_t)L_INPUTS * L_SETS * sizeof(int32_t) + (size_t)256 * 1024;
}

MP12_API int mp12_decode_model(const uint8_t *pay, size_t pay_len, uint8_t *raw, size_t raw_len) {
    model *m;
    int ok;
    if (raw_len == 0)
        return pay_len == 0 ? 0 : -1;
    if (!pay || pay_len < 4 || !raw)
        return -1;
    memset(raw, 0, raw_len);
    m = model_new(1, pay, pay_len, 0);
    if (!m)
        return -2;
    ok = code_block(m, raw, raw_len, NULL, 0);
    /* Every payload byte is part of the arithmetic stream. A decoder that
       stopped early would ignore a flipped tail; one that read past the
       buffer treated the missing bytes as zeros. */
    if (ok && m->in_p != m->in_len)
        ok = 0;
    model_free(m);
    return ok ? 0 : -1;
}

MP12_API int mp12_try_model(const uint8_t *in, size_t n, int minrun, int verify, uint8_t **pay,
                           size_t *pay_len) {
    mp12_seg *segs = NULL;
    size_t nseg = 0, i, frames = 0;
    model *m;
    int64_t cover = 0;
    uint8_t *work = NULL;
    int rc;
    *pay = NULL;
    *pay_len = 0;
    if (n == 0 || !in)
        return 1;
    if (mp12_scan(in, n, minrun, &segs, &nseg) != 0)
        return -1;
    for (i = 0; i < nseg; i++) {
        if (segs[i].off != cover || segs[i].len <= 0) {
            free(segs);
            return 1;
        }
        if (segs[i].kind == 1)
            frames++;
        cover += segs[i].len;
    }
    if (cover != (int64_t)n || frames == 0) {
        free(segs);
        return 1;
    }
    work = (uint8_t *)malloc(n);
    if (!work) {
        free(segs);
        return -1;
    }
    memcpy(work, in, n);
    m = model_new(0, NULL, 0, n);
    if (!m) {
        free(work);
        free(segs);
        return -1;
    }
    rc = code_block(m, work, n, segs, nseg);
    free(work);
    free(segs);
    if (!rc || m->error || !enc_finish(m) || m->out_n == 0 || m->out_n >= n) {
        model_free(m);
        return 1;
    }
    *pay = m->out;
    *pay_len = m->out_n;
    m->out = NULL;
    model_free(m);
    if (verify) {
        uint8_t *out = (uint8_t *)malloc(n);
        int bad;
        if (!out) {
            free(*pay);
            *pay = NULL;
            *pay_len = 0;
            return -1;
        }
        bad = mp12_decode_model(*pay, *pay_len, out, n) != 0 || memcmp(out, in, n) != 0;
        free(out);
        if (bad) {
            free(*pay);
            *pay = NULL;
            *pay_len = 0;
            return 1;
        }
    }
    return 0;
}

#if defined(MP12_TEST) && !defined(MP12_AMALGAM)
#include <stdio.h>

static int bit_at(const uint8_t *d, int64_t bit) {
    size_t at = (size_t)(bit >> 3);
    int sh = 7 - (int)(bit & 7);
    return (d[at] >> sh) & 1;
}

static int rewrite_ok(const uint8_t *d, size_t n, int minrun) {
    mp12_seg *segs = NULL;
    size_t nseg = 0, i;
    int bad = 0;
    if (mp12_scan(d, n, minrun, &segs, &nseg) != 0)
        return 0;
    for (i = 0; i < nseg && !bad; i++) {
        mp12_hdr hd;
        mp12_l12 f;
        uint8_t *body;
        int64_t nbits = 0, b;
        int first;
        if (segs[i].kind != 1)
            continue;
        if (!mp12_decode_header(mp12_header_at(d, n, segs[i].off), &hd)) {
            bad = 1;
            break;
        }
        if (!mp12_parse_l12(d, n, segs[i].off, segs[i].len, &hd, &f))
            continue;
        body = (uint8_t *)malloc((size_t)segs[i].len + 8);
        if (!body) {
            bad = 1;
            break;
        }
        first = 4 + (hd.has_crc ? 2 : 0);
        if (!mp12_write_l12(&f, body, (size_t)segs[i].len + 8, &nbits))
            bad = 1;
        for (b = 0; b < nbits && !bad; b++) {
            int64_t src = (segs[i].off + first) * 8 + b;
            if (bit_at(body, b) != bit_at(d, src))
                bad = 1;
        }
        free(body);
    }
    free(segs);
    return !bad;
}

int main(int argc, char **argv) {
    int i, fails = 0;
    for (i = 1; i < argc; i++) {
        FILE *fp = fopen(argv[i], "rb");
        uint8_t *buf, *pay = NULL;
        size_t n, pay_n = 0, got;
        int rc;
        if (!fp) {
            fprintf(stderr, "open %s\n", argv[i]);
            return 1;
        }
        fseek(fp, 0, SEEK_END);
        n = (size_t)ftell(fp);
        fseek(fp, 0, SEEK_SET);
        buf = (uint8_t *)malloc(n ? n : 1);
        if (!buf)
            return 1;
        got = n ? fread(buf, 1, n, fp) : 0;
        fclose(fp);
        if (got != n) {
            fprintf(stderr, "short read %s\n", argv[i]);
            return 1;
        }
        if (!rewrite_ok(buf, n, 3)) {
            fprintf(stderr, "REWRITE %s\n", argv[i]);
            fails++;
            free(buf);
            continue;
        }
        rc = mp12_try_model(buf, n, 3, 1, &pay, &pay_n);
        if (rc < 0) {
            fprintf(stderr, "OOM %s\n", argv[i]);
            fails++;
        } else if (rc == 1) {
            printf("RAW  %6zu  %s\n", n, argv[i]);
        } else {
            uint8_t *out = (uint8_t *)malloc(n);
            int bad = mp12_decode_model(pay, pay_n, out, n) != 0 || memcmp(out, buf, n) != 0;
            printf("%s %6zu -> %6zu  (%.1f%%)  %s\n", bad ? "BAD " : "OK  ", n, pay_n,
                   n ? (100.0 * (double)pay_n / (double)n) : 0.0, argv[i]);
            if (bad)
                fails++;
            free(out);
            free(pay);
        }
        free(buf);
    }
    return fails ? 1 : 0;
}
#endif
