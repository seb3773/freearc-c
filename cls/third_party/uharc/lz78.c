/* UHARC 0.6 core 2 (LZ78, -mw, orders 2..7).
 *
 * Clean MSB-first variable-width LZ78 encoder/decoder.  The bitstream
 * mirrors the real UHARC 0.6 codec: 9-bit start, a one-bit literal shortcut
 * once the dictionary is large enough, complement-encoded upper codes, an
 * explicit reset code (0x100) and optional dictionary pruning in the
 * decoder.  No corpus-specific replay tables or plain-prefix hacks.
 */
#include "lz78.h"

#include <stdlib.h>
#include <string.h>

/* ---- LZ78 order selection (-md, input size) ---- */

uint8_t uha_lz78_select_order(uint32_t md_kb_cap, size_t usize)
{
    static const uint32_t tiers[] = {
        1, 2, 4, 8, 16, 32
    };
    uint32_t need_kb, i, cap = md_kb_cap ? md_kb_cap : 4096u;

    if (cap > 32u)
        cap = 32u;
    if (usize == 0)
        return UHA_ORDER_LZ78_MIN;

    need_kb = 1u;
    while (need_kb * 1024u < (uint32_t)usize && need_kb < cap)
        need_kb <<= 1;
    if (need_kb > cap)
        need_kb = cap;

    for (i = 0; i < sizeof(tiers) / sizeof(tiers[0]); i++) {
        if (need_kb <= tiers[i])
            return (uint8_t)(UHA_ORDER_LZ78_MIN + i);
    }
    return UHA_ORDER_LZ78_MAX;
}

/* ------------------------------------------------------------------ */
/* Encoder                                                             */
/* ------------------------------------------------------------------ */

#define LZ78_RESET_CODE 0x100u

typedef struct {
    uint8_t  *out;
    size_t    len;
    size_t    cap;
    int       err;
    unsigned  bitbuf;
    unsigned  bitcnt;

    unsigned  bits;
    unsigned  next_free;
    unsigned  maxbits;
    unsigned  limit;
    unsigned  flag;

    uint32_t *hkey;
    uint16_t *hval;
    uint16_t *hgen;
    uint32_t  hmask;
    uint16_t  gen;
} lz78_enc;

static void lz78_enc_byte(lz78_enc *e, unsigned b)
{
    if (e->err)
        return;
    if (e->len >= e->cap) {
        size_t ncap = e->cap ? e->cap * 2u : 1024u;
        uint8_t *p = (uint8_t *)realloc(e->out, ncap);
        if (!p) {
            e->err = 1;
            return;
        }
        e->out = p;
        e->cap = ncap;
    }
    e->out[e->len++] = (uint8_t)(b & 0xFFu);
}

static void lz78_enc_bits(lz78_enc *e, unsigned v, unsigned n)
{
    int i;

    for (i = (int)n - 1; i >= 0; i--) {
        e->bitbuf = (e->bitbuf << 1) | ((v >> (unsigned)i) & 1u);
        e->bitcnt++;
        if (e->bitcnt == 8u) {
            lz78_enc_byte(e, e->bitbuf & 0xFFu);
            e->bitbuf = 0;
            e->bitcnt = 0;
        }
    }
}

static void lz78_enc_flush(lz78_enc *e)
{
    if (e->bitcnt) {
        lz78_enc_byte(e, (e->bitbuf << (8u - e->bitcnt)) & 0xFFu);
        e->bitbuf = 0;
        e->bitcnt = 0;
    }
}

static void lz78_enc_hash_clear(lz78_enc *e)
{
    e->gen++;
    if (e->gen == 0) {
        memset(e->hgen, 0, ((size_t)e->hmask + 1u) * sizeof(uint16_t));
        e->gen = 1;
    }
}

static int lz78_enc_lookup(const lz78_enc *e, unsigned code, unsigned c,
                          unsigned *out)
{
    uint32_t key = ((uint32_t)code << 8) | c;
    uint32_t i = (key * 2654435761u) & e->hmask;

    for (;;) {
        if (e->hgen[i] != e->gen)
            return 0;
        if (e->hkey[i] == key) {
            *out = e->hval[i];
            return 1;
        }
        i = (i + 1u) & e->hmask;
    }
}

static void lz78_enc_insert(lz78_enc *e, unsigned code, unsigned c,
                            unsigned val)
{
    uint32_t key = ((uint32_t)code << 8) | c;
    uint32_t i = (key * 2654435761u) & e->hmask;

    for (;;) {
        if (e->hgen[i] != e->gen) {
            e->hgen[i] = e->gen;
            e->hkey[i] = key;
            e->hval[i] = (uint16_t)val;
            return;
        }
        if (e->hkey[i] == key) {
            e->hval[i] = (uint16_t)val;
            return;
        }
        i = (i + 1u) & e->hmask;
    }
}

/* Inverse of dec2_next_code: field with optional complement escape. */
static void lz78_enc_field(lz78_enc *e, unsigned v, unsigned width,
                           unsigned ncode, unsigned thresh)
{
    if (v + 1u < thresh) {
        lz78_enc_bits(e, v, width);
    } else if (v < (ncode >> 1)) {
        lz78_enc_bits(e, v, width);
        lz78_enc_bits(e, 0u, 1u);
    } else {
        lz78_enc_bits(e, ncode - 1u - v, width);
        lz78_enc_bits(e, 1u, 1u);
    }
}

/* Encode one code and update the encoder's copy of the decoder state. */
static void lz78_enc_code(lz78_enc *e, unsigned code)
{
    unsigned ncode = 1u << e->bits;
    unsigned thresh = ncode - (e->next_free + 1u);

    if (e->flag != 0 && e->bits != 9u) {
        if (code < 0x100u) {
            lz78_enc_bits(e, 0u, 1u);
            lz78_enc_bits(e, code, 8u);
            e->flag += 15u;
        } else {
            lz78_enc_bits(e, 1u, 1u);
            lz78_enc_field(e, code - 256u, e->bits - 1u, ncode, thresh);
            e->flag >>= 1;
        }
    } else {
        lz78_enc_field(e, code, e->bits - 1u, ncode, thresh);
        if (code < 0x100u && e->bits != 9u)
            e->flag = 1u;
    }
}

static void lz78_enc_after(lz78_enc *e, unsigned code)
{
    if (code == LZ78_RESET_CODE) {
        e->bits = 9u;
        e->next_free = 0x101u;
        e->flag = 0u;
        lz78_enc_hash_clear(e);
        return;
    }
    e->next_free++;
    if ((1u << e->bits) == e->next_free)
        e->bits++;
}

int uha_lz78_encode(const uint8_t *in, size_t in_len, uint8_t order,
                    const uint32_t *ends, int nfiles,
                    uint8_t **out, size_t *out_len)
{
    lz78_enc e;
    size_t i;
    unsigned cur, c, child;
    uint32_t hsz;

    (void)ends;
    (void)nfiles;

    if (!out || !out_len)
        return -2;
    *out = NULL;
    *out_len = 0;
    if (in_len == 0)
        return 0;
    if (!in || order < UHA_ORDER_LZ78_MIN || order > UHA_ORDER_LZ78_MAX)
        return -2;

    memset(&e, 0, sizeof(e));
    e.maxbits = (unsigned)order + 8u;
    e.limit = 1u << e.maxbits;
    hsz = 1u << 18;
    e.hkey = (uint32_t *)malloc((size_t)hsz * sizeof(uint32_t));
    e.hval = (uint16_t *)malloc((size_t)hsz * sizeof(uint16_t));
    e.hgen = (uint16_t *)calloc(hsz, sizeof(uint16_t));
    if (!e.hkey || !e.hval || !e.hgen) {
        free(e.hkey);
        free(e.hval);
        free(e.hgen);
        return -2;
    }
    e.hmask = hsz - 1u;
    e.gen = 1u;
    e.bits = 9u;
    e.next_free = 0x101u;
    e.flag = 0u;

    cur = (unsigned)in[0];
    i = 1;
    while (i < in_len && !e.err) {
        c = (unsigned)in[i];
        if (lz78_enc_lookup(&e, cur, c, &child)) {
            cur = child;
            i++;
            continue;
        }
        lz78_enc_code(&e, cur);
        lz78_enc_after(&e, cur);
        if (e.next_free >= e.limit - 1u) {
            lz78_enc_code(&e, LZ78_RESET_CODE);
            lz78_enc_after(&e, LZ78_RESET_CODE);
            cur = c;
            i++;
            continue;
        }
        if (e.next_free < e.limit)
            lz78_enc_insert(&e, cur, c, e.next_free);
        cur = c;
        i++;
    }
    if (!e.err)
        lz78_enc_code(&e, cur);
    lz78_enc_flush(&e);

    free(e.hkey);
    free(e.hval);
    free(e.hgen);
    if (e.err) {
        free(e.out);
        return -2;
    }
    *out = e.out;
    *out_len = e.len;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Decoder                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    unsigned char *tree;  /* 5-byte nodes: w0:u16, w2:u16, ch:u8 */
    unsigned char *tmp;   /* reversed parent-chain scratch */
    unsigned       b;
} lz78_dec;

static unsigned lz78_t16_get(const unsigned char *p)
{
    return (unsigned)p[0] | ((unsigned)p[1] << 8);
}

static void lz78_t16_set(unsigned char *p, unsigned v)
{
    p[0] = (unsigned char)(v & 0xFFu);
    p[1] = (unsigned char)((v >> 8) & 0xFFu);
}

static unsigned lz78_w0(const lz78_dec *d, unsigned i)
{
    return lz78_t16_get(d->tree + (size_t)i * 5u);
}

static void lz78_w0_set(lz78_dec *d, unsigned i, unsigned v)
{
    lz78_t16_set(d->tree + (size_t)i * 5u, v);
}

static unsigned lz78_w2(const lz78_dec *d, unsigned i)
{
    return lz78_t16_get(d->tree + (size_t)i * 5u + 2u);
}

static void lz78_w2_set(lz78_dec *d, unsigned i, unsigned v)
{
    lz78_t16_set(d->tree + (size_t)i * 5u + 2u, v);
}

static unsigned lz78_ch(const lz78_dec *d, unsigned i)
{
    return d->tree[(size_t)i * 5u + 4u];
}

static void lz78_ch_set(lz78_dec *d, unsigned i, unsigned v)
{
    d->tree[(size_t)i * 5u + 4u] = (unsigned char)(v & 0xFFu);
}

typedef struct {
    const uint8_t *in;
    size_t         in_len;
    size_t         in_pos;
    uint8_t       *out;
    size_t         out_len;
    size_t         out_pos;
    int            err;
    unsigned       bitbuf;
    unsigned       bitcnt;
} lz78_dec_io;

static unsigned lz78_dec_bits(lz78_dec_io *s, unsigned n)
{
    unsigned mask;

    if (s->err)
        return 0;
    if (n == 0)
        return 0;
    while (n > s->bitcnt) {
        if (s->in_pos >= s->in_len) {
            s->err = 3;
            return 0;
        }
        s->bitbuf = (s->bitbuf << 8) | (unsigned)s->in[s->in_pos++];
        s->bitcnt += 8;
    }
    s->bitcnt -= n;
    mask = (n >= 32u) ? 0xFFFFFFFFu : ((1u << n) - 1u);
    return (s->bitbuf >> s->bitcnt) & mask;
}

static void lz78_dec_emit1(lz78_dec_io *s, unsigned b)
{
    if (s->err)
        return;
    if (s->out_pos >= s->out_len) {
        s->err = 4;
        return;
    }
    s->out[s->out_pos++] = (uint8_t)(b & 0xFFu);
}

static void lz78_dec_fill(lz78_dec_io *s, unsigned long n, unsigned b)
{
    if (s->err)
        return;
    if (n > (unsigned long)(s->out_len - s->out_pos)) {
        s->err = 4;
        return;
    }
    memset(s->out + s->out_pos, (int)(b & 0xFFu), (size_t)n);
    s->out_pos += (size_t)n;
}

static void lz78_dec_copy(lz78_dec_io *s, unsigned long n,
                          const unsigned char *src)
{
    if (s->err)
        return;
    if (n > (unsigned long)(s->out_len - s->out_pos)) {
        s->err = 4;
        return;
    }
    memcpy(s->out + s->out_pos, src, (size_t)n);
    s->out_pos += (size_t)n;
}

/* Dictionary pruning used after the trie fills up. */
static void lz78_prune(lz78_dec *d, unsigned *pM)
{
    unsigned m = *pM;
    unsigned v0, i;

    if (m > 0) {
        v0 = m - 1;
        for (;;) {
            unsigned parent;

            if (v0 < 0x102u)
                break;
            parent = lz78_w2(d, v0);
            if (parent < d->b) {
                if (lz78_w0(d, parent) == 0x100u)
                    lz78_w0_set(d, parent, 0u);
            }
            if (lz78_w0(d, v0) == 0x100u) {
                lz78_w0_set(d, v0, 0u);
                if (v0 < m)
                    m = v0;
            } else {
                unsigned tmp;

                if (lz78_w0(d, v0) == 0u)
                    lz78_w0_set(d, v0, 0x100u);
                if (parent < d->b) {
                    if (lz78_w0(d, parent) == 0u)
                        lz78_w0_set(d, parent, 0x100u);
                    tmp = lz78_w0(d, parent);
                    lz78_w2_set(d, v0, tmp);
                    lz78_w0_set(d, parent, v0);
                }
            }
            if (v0 == 0)
                break;
            v0--;
        }
    }

    for (i = 0; i < 0x102u; i++) {
        if (lz78_w0(d, i) == 0u)
            lz78_w0_set(d, i, 0x100u);
    }

    i = 0;
    while (i < m) {
        unsigned cc = lz78_w0(d, i);

        if (cc != 0x100u && cc > m) {
            if (cc < d->b && m < d->b) {
                unsigned k;

                for (k = 0; k < 5u; k++)
                    d->tree[(size_t)m * 5u + k] =
                        d->tree[(size_t)cc * 5u + k];
                lz78_w0_set(d, i, m);
                lz78_w0_set(d, cc, 0u);
                do {
                    m++;
                } while (m < d->b && lz78_w0(d, m) != 0u);
            }
        }
        cc = lz78_w2(d, i);
        if (cc != 0x100u && cc > m) {
            if (cc < d->b && m < d->b) {
                unsigned k;

                for (k = 0; k < 5u; k++)
                    d->tree[(size_t)m * 5u + k] =
                        d->tree[(size_t)cc * 5u + k];
                lz78_w2_set(d, i, m);
                lz78_w0_set(d, cc, 0u);
                do {
                    m++;
                } while (m < d->b && lz78_w0(d, m) != 0u);
            }
        }
        i++;
        if (i >= d->b)
            break;
        if (m > d->b)
            break;
    }

    {
        unsigned res = 0;

        while (res < m) {
            unsigned cur = lz78_w0(d, res);
            unsigned guard = 0;

            lz78_w0_set(d, res, 0x100u);
            while (cur != 0x100u) {
                unsigned nxt;

                if (cur >= d->b)
                    break;
                nxt = lz78_w2(d, cur);
                lz78_w2_set(d, cur, res);
                cur = nxt;
                guard++;
                if (guard > d->b + 16u)
                    break;
            }
            res++;
        }
    }
    *pM = m;
}

static int lz78_decode_core(lz78_dec *d, lz78_dec_io *s)
{
    unsigned nextFree, prev, flag, bits, i;

    for (i = 0; i < 0x102u; i++) {
        lz78_w0_set(d, i, 0x100u);
        lz78_w2_set(d, i, 0x100u);
        lz78_ch_set(d, i, i);
    }
    nextFree = 0x101u;
    prev = 0x100u;
    flag = 0u;
    bits = 9u;

    while (s->out_pos < s->out_len && !s->err) {
        unsigned code, ncode, direct, sym, off, cur, rootb;

        ncode = 1u << bits;
        if (flag != 0u && bits != 9u) {
            if (lz78_dec_bits(s, 1u) != 0u) {
                unsigned v = lz78_dec_bits(s, bits - 1u);
                unsigned thresh = ncode - (nextFree + 1u);

                if (v + 1u >= thresh) {
                    if (lz78_dec_bits(s, 1u) != 0u)
                        v = (ncode - 1u) - v;
                }
                flag >>= 1;
                code = v + 256u;
            } else {
                code = lz78_dec_bits(s, 8u);
                flag += 15u;
            }
        } else {
            unsigned v = lz78_dec_bits(s, bits - 1u);
            unsigned thresh = ncode - (nextFree + 1u);

            if (v + 1u >= thresh) {
                if (lz78_dec_bits(s, 1u) != 0u)
                    v = (ncode - 1u) - v;
            }
            if (v < 0x100u && bits != 9u)
                flag = 1u;
            code = v;
        }
        if (s->err)
            break;

        if (code > nextFree)
            continue;
        if (code == LZ78_RESET_CODE) {
            for (i = 0; i < 0x102u; i++) {
                lz78_w0_set(d, i, 0x100u);
                lz78_w2_set(d, i, 0x100u);
                lz78_ch_set(d, i, i);
            }
            nextFree = 0x101u;
            prev = 0x100u;
            flag = 0u;
            bits = 9u;
            continue;
        }
        if (code == 0x101u) {
            unsigned long len;
            unsigned bval;

            if (lz78_dec_bits(s, 1u) != 0u)
                len = lz78_dec_bits(s, 8u);
            else if (lz78_dec_bits(s, 1u) != 0u)
                len = (unsigned long)lz78_dec_bits(s, 12u) + 0x100UL;
            else if (lz78_dec_bits(s, 1u) != 0u)
                len = (unsigned long)lz78_dec_bits(s, 16u) + 0x1100UL;
            else {
                unsigned lo = lz78_dec_bits(s, 16u);
                unsigned hi = lz78_dec_bits(s, 16u);

                len = (unsigned long)lo + ((unsigned long)hi << 16);
                len += 0x1100UL;
            }
            if (s->err)
                break;
            len += 0x100UL;
            bval = lz78_dec_bits(s, 8u);
            if (s->err)
                break;
            lz78_dec_fill(s, len, bval);
            continue;
        }

        direct = (code < nextFree || prev == 0x100u) ? 1u : 0u;
        sym = direct ? code : prev;

        off = d->b;
        cur = sym;
        while (lz78_w2(d, cur) != 0x100u) {
            unsigned pw;

            if (off == 0) {
                s->err = 7;
                break;
            }
            pw = lz78_w2(d, cur);
            if (pw >= d->b) {
                s->err = 7;
                break;
            }
            off--;
            d->tmp[off] = (unsigned char)lz78_ch(d, cur);
            cur = pw;
            if (cur >= d->b) {
                s->err = 7;
                break;
            }
        }
        if (s->err)
            break;
        rootb = lz78_ch(d, cur);
        if (off == d->b) {
            lz78_dec_emit1(s, rootb);
        } else {
            unsigned long ln;

            if (off == 0) {
                s->err = 7;
                break;
            }
            off--;
            d->tmp[off] = (unsigned char)rootb;
            ln = (unsigned long)(d->b - off);
            lz78_dec_copy(s, ln, d->tmp + off);
        }
        if (s->err)
            break;
        if (!direct)
            lz78_dec_emit1(s, rootb);
        if (s->err)
            break;
        if (prev != 0x100u) {
            unsigned idx = nextFree;

            if (idx < d->b) {
                lz78_w0_set(d, idx, 0x100u);
                lz78_ch_set(d, idx, rootb);
                lz78_w2_set(d, idx, prev);
            }
        }
        nextFree++;
        if ((1u << bits) == nextFree)
            bits++;
        prev = code;
        if (nextFree == d->b) {
            lz78_prune(d, &nextFree);
            while (bits > 1u && (1u << (bits - 1u)) >= nextFree)
                bits--;
            prev = 0x100u;
            if (nextFree > 0u)
                nextFree--;
        }
    }
    return s->err;
}

int uha_lz78_decode(const uint8_t *in, size_t in_len, uint8_t order,
                    uint32_t usize, const uint32_t *ends, int nfiles,
                    uint8_t *out, size_t out_cap)
{
    lz78_dec_io s;
    lz78_dec d;
    unsigned b;

    (void)ends;
    (void)nfiles;

    if (usize > out_cap)
        return -2;
    if (usize == 0)
        return 0;
    if (!in || !out)
        return -2;
    if (order < UHA_ORDER_LZ78_MIN || order > UHA_ORDER_LZ78_MAX)
        return -2;

    memset(&d, 0, sizeof(d));
    memset(&s, 0, sizeof(s));
    b = 1u << ((unsigned)order + 8u);
    d.b = b;
    d.tree = (unsigned char *)calloc((size_t)b, 5u);
    d.tmp = (unsigned char *)malloc((size_t)b);
    if (!d.tree || !d.tmp) {
        free(d.tree);
        free(d.tmp);
        return -2;
    }
    s.in = in;
    s.in_len = in_len;
    s.out = out;
    s.out_len = usize;
    if (lz78_decode_core(&d, &s) == 0 && s.out_pos == usize) {
        free(d.tree);
        free(d.tmp);
        return 0;
    }
    free(d.tree);
    free(d.tmp);
    return -1;
}

int uha_lz78_selftest(void)
{
    static const char text[] =
        "The quick brown fox jumps over the lazy dog. "
        "UHARC 0.6 LZ78 encoder round-trip regression test. "
        "Repeat this ordinary text to exercise dictionary lookups.\n";
    uint8_t *buf = NULL;
    size_t len, i;
    uint8_t order;

    for (order = UHA_ORDER_LZ78_MIN; order <= UHA_ORDER_LZ78_MAX; order++) {
        int mode;

        for (mode = 0; mode < 3; mode++) {
            uint32_t x = 123456789u;

            if (mode == 0) {
                len = (sizeof(text) - 1u) * 16u;
                buf = (uint8_t *)malloc(len);
                if (!buf)
                    return 1;
                for (i = 0; i < len; i++)
                    buf[i] = (uint8_t)text[i % (sizeof(text) - 1u)];
            } else if (mode == 1) {
                len = 20000u;
                buf = (uint8_t *)malloc(len);
                if (!buf)
                    return 1;
                for (i = 0; i < len; i++) {
                    x = x * 1103515245u + 12345u;
                    buf[i] = (uint8_t)(x >> 16);
                }
            } else {
                len = 4096u;
                buf = (uint8_t *)malloc(len);
                if (!buf)
                    return 1;
                for (i = 0; i < len; i++)
                    buf[i] = (uint8_t)("ABCDEFGHIJKLMNOP"[i & 15u]);
            }
            {
                uint8_t *enc = NULL, *dec;
                size_t elen = 0;

                if (uha_lz78_encode(buf, len, order, NULL, 0, &enc, &elen) != 0 ||
                    !enc || elen == 0) {
                    free(enc);
                    free(buf);
                    return 1;
                }
                dec = (uint8_t *)malloc(len);
                if (!dec) {
                    free(enc);
                    free(buf);
                    return 1;
                }
                if (uha_lz78_decode(enc, elen, order, (uint32_t)len,
                                    NULL, 0, dec, len) != 0 ||
                    memcmp(buf, dec, len) != 0) {
                    free(dec);
                    free(enc);
                    free(buf);
                    return 1;
                }
                free(dec);
                free(enc);
            }
            free(buf);
            buf = NULL;
        }
    }
    return 0;
}
