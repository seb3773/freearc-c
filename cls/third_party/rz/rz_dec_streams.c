#include "rz_dec_priv.h"
#include "rz_tables.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Literal stream (executable filter) and command stream readers. */

typedef struct {
    Dec d;
    size_t start;
} DStream;

static void dstream_free(DStream *s)
{
    if (s->d.win) {
        rolz_free(&s->d);
        free(s->d.win);
    }
    memset(s, 0, sizeof *s);
}

static int dstream_init(DStream *s, const RzPayload *blocks, size_t nblocks, size_t want)
{
    memset(s, 0, sizeof *s);
    if (!blocks || nblocks == 0)
        return -1;
    dec_init(&s->d, blocks, nblocks, want);
    if (!s->d.win)
        return -1;
    s->start = 0;
    return 0;
}

static int dstream_read(DStream *s, uint8_t *dst, size_t n)
{
    while (s->d.pos < s->start + n) {
        if (ensure_win(&s->d, 0x40000))
            return -1;
        int rc = step(&s->d);
        if (rc)
            return -1;
    }
    if (n)
        memcpy(dst, s->d.win + s->d.bias + s->start, n);
    s->start += n;
    return 0;
}

typedef struct {
    const uint8_t *p;
    size_t n;
    uint32_t r34, r38;
    int idx, loaded;
} Filt;

static inline uint16_t fword(const Filt *f, int i)
{
    if (i < 0 || (size_t)i >= f->n / 2)
        return 0;
    uint16_t v;
    memcpy(&v, f->p + (size_t)i * 2, 2);
    return v;
}

static void fload(Filt *f)
{
    int n = (int)(f->n / 2);
    f->r34 = ((uint32_t)fword(f, n - 1) << 16) | fword(f, n - 2);
    f->r38 = ((uint32_t)fword(f, n - 3) << 16) | fword(f, n - 4);
    f->idx = n - 4;
    f->loaded = 1;
}

static void frefill(Filt *f)
{
    if (!f->loaded || f->idx <= 0) {
        fload(f);
        return;
    }
    f->idx -= 1;
    f->r34 = (f->r34 << 16) | fword(f, f->idx);
}

static inline uint32_t fnorm(Filt *f)
{
    uint32_t t = f->r34;
    f->r34 = f->r38;
    f->r38 = t;
    if (f->r34 <= 0xFFFFu)
        frefill(f);
    return f->r34;
}

static uint32_t fgetbits(Filt *f, int n)
{
    if (n > 16) {
        uint32_t hi = fgetbits(f, n - 16);
        uint32_t lo = fgetbits(f, 16);
        return (hi << 16) | lo;
    }
    uint32_t code = fnorm(f);
    uint32_t val = code & ((1u << n) - 1u);
    f->r34 = code >> n;
    return val;
}

static int fbit(Filt *f, uint8_t *st)
{
    uint32_t code = fnorm(f);
    uint32_t thr;
    memcpy(&thr, DEC_RZ_CMD + 0x300 + (size_t)(*st) * 4, 4);
    uint32_t low = code & 0xFFFu;
    uint32_t split = code >> 12;
    if (thr > low) {
        f->r34 = thr * split + low;
        *st = DEC_RZ_CMD[(size_t)(*st) * 2 + 1];
        return 1;
    }
    f->r34 = code - thr * (split + 1u);
    *st = DEC_RZ_CMD[(size_t)(*st) * 2];
    return 0;
}

static inline uint32_t rd32le(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

int rz_decode_literal(const RzPayload *data_blocks, size_t ndata,
                      const RzPayload *table_blocks, size_t ntab,
                      const uint8_t *ctrl, size_t ctrl_n,
                      uint32_t literal_count, uint8_t **out,
                      char *err, size_t errn)
{
    *out = NULL;
    if (literal_count == 0)
        return 0;
    DStream A, B;
    memset(&A, 0, sizeof A);
    memset(&B, 0, sizeof B);
    uint8_t *lit = NULL, *chunk = NULL;
    int hasB = 0, ret = -1;
    if (dstream_init(&A, data_blocks, ndata, literal_count) != 0) {
        if (err && errn) snprintf(err, errn, "no compressed blocks");
        return -1;
    }
    if (ntab) {
        if (dstream_init(&B, table_blocks, ntab, literal_count) != 0)
            goto done;
        hasB = 1;
    }
    lit = malloc(literal_count);
    if (!lit)
        goto done;
    if (!ctrl || ctrl_n == 0) {
        /* Legacy/empty marker fallback: plain literal stream. */
        if (dstream_read(&A, lit, literal_count) != 0) {
            if (err && errn) snprintf(err, errn, "decode failed");
            goto done;
        }
        ret = 0;
        goto done;
    }
    chunk = malloc(65536);
    if (!chunk)
        goto done;
    Filt f;
    memset(&f, 0, sizeof f);
    f.p = ctrl;
    f.n = ctrl_n;
    uint8_t chunk_ctx = 0x80;
    uint8_t inst_ctx[0x120];
    memset(inst_ctx, 0x80, sizeof inst_ctx);
    uint32_t base = 0;
    size_t off = 0;
    while (off < literal_count) {
        size_t len = (size_t)literal_count - off;
        if (len > 65536)
            len = 65536;
        int bit = fbit(&f, &chunk_ctx);
        if (!bit) {
            if (dstream_read(&A, lit + off, len) != 0) {
                if (err && errn) snprintf(err, errn, "literal decode failed at %zu", off);
                goto done;
            }
            base += (uint32_t)len;
            off += len;
            continue;
        }
        uint32_t cnt[3];
        uint64_t total = 0;
        for (int i = 0; i < 3; i++) {
            uint32_t e = fgetbits(&f, 5);
            if (e > 24)
                goto corrupt;
            uint32_t raw = (1u << e) | (e ? fgetbits(&f, (int)e) : 0u);
            cnt[i] = raw - 1u;
            total += (uint64_t)cnt[i] * 4u;
        }
        if (total > len)
            goto corrupt;
        uint32_t bsize = (uint32_t)total;
        size_t alen = len - bsize;
        if (alen && dstream_read(&A, chunk, alen) != 0) {
            if (err && errn) snprintf(err, errn, "literal decode failed at %zu", off);
            goto done;
        }
        if (bsize && (!hasB || dstream_read(&B, chunk + alen, bsize) != 0)) {
            if (err && errn) snprintf(err, errn, "table decode failed at %zu", off);
            goto done;
        }
        uint8_t *dest = lit + off;
        size_t d2 = (size_t)cnt[2] * 4u;
        size_t d1 = (size_t)cnt[1] * 4u;
        const uint8_t *tabs[3];
        tabs[2] = chunk + alen;
        tabs[1] = chunk + alen + d2;
        tabs[0] = chunk + alen + d2 + d1;
        uint32_t tidx[3] = {0, 0, 0};
        if (len < 2)
            goto corrupt;
        dest[0] = chunk[0];
        dest[1] = chunk[1];
        size_t srcpos = 2, edi = 2;
        size_t limit = len >= 4 ? len - 4 : 0;
        while (edi < limit) {
            if (srcpos >= alen)
                goto corrupt;
            dest[edi] = chunk[srcpos++];
            uint32_t r8 = (uint32_t)edi + 1u;
            if (r8 > 9u) {
                const uint8_t *h = dest + edi - 9;
                uint16_t mz = (uint16_t)(h[0] | ((uint16_t)h[1] << 8));
                if (mz == 0x5a4du) {
                    uint16_t a2 = (uint16_t)(h[2] | ((uint16_t)h[3] << 8));
                    uint16_t a8 = (uint16_t)(h[8] | ((uint16_t)h[9] << 8));
                    if (a2 <= 0x200u && a8 <= 0x100u)
                        base = ~(uint32_t)edi;
                } else if (h[0] == 0x50 && h[1] == 0x45 && h[2] == 0 && h[3] == 0) {
                    uint16_t a6 = (uint16_t)(h[6] | ((uint16_t)h[7] << 8));
                    if (a6 <= 0x60u)
                        base = ~(uint32_t)edi;
                }
            }
            uint32_t w = (uint32_t)dest[edi - 2] |
                         ((uint32_t)dest[edi - 1] << 8) |
                         ((uint32_t)dest[edi] << 16);
            int which = -1, cx = 0;
            if ((w & 0x00FE0000u) == 0x00E80000u) {
                which = dest[edi] & 1;
                cx = dest[edi - 1];
            } else if ((w & 0x00F0FF00u) == 0x00800F00u) {
                which = 1;
                cx = 0x80 + dest[edi];
            } else if ((w & 0x00C7F0FBu) == 0x00058048u) {
                which = 2;
                cx = 0x90 + dest[edi - 1];
            }
            if (which >= 0) {
                int ib = fbit(&f, &inst_ctx[cx]);
                if (ib) {
                    if (tidx[which] >= cnt[which])
                        goto corrupt;
                    uint32_t tv = rd32le(tabs[which] + (size_t)tidx[which] * 4u);
                    tidx[which]++;
                    uint32_t op_pos = (uint32_t)edi + 1u;
                    if ((size_t)op_pos + 4 > len)
                        goto corrupt;
                    uint32_t v = tv - (op_pos + base);
                    int32_t sv = (int32_t)(v << 8) >> 8;
                    uint32_t uv = (uint32_t)sv;
                    dest[op_pos] = (uint8_t)uv;
                    dest[op_pos + 1] = (uint8_t)(uv >> 8);
                    dest[op_pos + 2] = (uint8_t)(uv >> 16);
                    dest[op_pos + 3] = (uint8_t)(uv >> 24);
                    edi += 5;
                } else {
                    edi += 1;
                }
            } else {
                edi += 1;
            }
        }
        if (edi > len)
            goto corrupt;
        size_t rem = len - edi;
        if (srcpos + rem != alen)
            goto corrupt;
        memcpy(dest + edi, chunk + srcpos, rem);
        for (int i = 0; i < 3; i++)
            if (tidx[i] != cnt[i])
                goto corrupt;
        base += (uint32_t)len;
        off += len;
    }
    ret = 0;
    goto done;

corrupt:
    if (err && errn) snprintf(err, errn, "filter stream corrupt");
done:
    free(chunk);
    dstream_free(&A);
    if (hasB) dstream_free(&B);
    if (ret == 0) {
        *out = lit;
    } else {
        free(lit);
    }
    return ret;
}

typedef struct {
    const uint8_t *p;
    size_t n;
    uint32_t r34, r38;
    int idx, loaded;
    uint8_t ctx[3][0x800];
} Cmd;

static inline uint16_t cmd_word(const Cmd *c, int i) {
    if (i < 0 || (size_t)i >= c->n / 2)
        return 0;
    uint16_t v;
    memcpy(&v, c->p + (size_t)i * 2, 2);
    return v;
}

static void cmd_load(Cmd *c) {
    int n = (int)(c->n / 2);
    c->r34 = ((uint32_t)cmd_word(c, n - 1) << 16) | cmd_word(c, n - 2);
    c->r38 = ((uint32_t)cmd_word(c, n - 3) << 16) | cmd_word(c, n - 4);
    c->idx = n - 4;
    c->loaded = 1;
}

static void cmd_refill(Cmd *c) {
    if (!c->loaded || c->idx <= 0) {
        cmd_load(c);
        return;
    }
    c->idx -= 1;
    c->r34 = (c->r34 << 16) | cmd_word(c, c->idx);
}

static uint32_t cmd_getbits(Cmd *c, int n) {
    if (n > 16)
        return (cmd_getbits(c, n - 16) << 16) | cmd_getbits(c, 16);
    uint32_t t = c->r34;
    c->r34 = c->r38;
    c->r38 = t;
    if (c->r34 <= 0xFFFFu)
        cmd_refill(c);
    uint32_t val = c->r34 & ((1u << n) - 1u);
    c->r34 >>= n;
    return val;
}

static int cmd_bit(Cmd *c, int which, int slot) {
    uint32_t t = c->r34;
    c->r34 = c->r38;
    c->r38 = t;
    if (c->r34 <= 0xFFFFu)
        cmd_refill(c);
    uint32_t code = c->r34;
    int ctx = c->ctx[which][slot];
    uint32_t thr;
    memcpy(&thr, DEC_RZ_CMD + 0x300 + ctx * 4, 4);
    uint32_t low = code & 0xFFFu;
    uint32_t split = code >> 12;
    if (thr > low) {
        c->r34 = thr * split + low;
        c->ctx[which][slot] = DEC_RZ_CMD[ctx * 2 + 1];
        return 1;
    }
    c->r34 = code - thr * (split + 1u);
    c->ctx[which][slot] = DEC_RZ_CMD[ctx * 2];
    return 0;
}

static uint32_t cmd_read(Cmd *c, int which) {
    uint32_t edi = 0x2000001u;
    for (;;) {
        int b = cmd_bit(c, which, (int)(edi & 0xFFFFu));
        edi = (edi << 1) | (uint32_t)b;
        if (edi & 0x80000000u)
            break;
    }
    int extra = (int)(edi & 0x3Fu);
    uint32_t acc = extra ? cmd_getbits(c, extra) : 0;
    return ((1u << extra) | acc) - 1u;
}

int rz_read_commands(const uint8_t *payload, size_t len, uint32_t *literal_count,
                     RzRepeat *recs, size_t rec_cap, size_t *rec_n,
                     char *err, size_t errn) {
    rz_tables_init();
    Cmd c;
    uint32_t count, acc = 0;
    memset(&c, 0, sizeof c);
    c.p = payload;
    c.n = len;
    memset(c.ctx, 0x80, sizeof c.ctx);
    count = cmd_read(&c, 0);
    *literal_count = cmd_read(&c, 0);
    uint32_t shift_ref = cmd_shift_ref(*literal_count);
    if (count > rec_cap) {
        if (err && errn)
            snprintf(err, errn, "too many repeat records");
        return -1;
    }
    for (uint32_t i = 0; i < count; i++) {
        uint64_t r15 = (uint64_t)cmd_read(&c, 0) + acc;
        uint32_t edi = cmd_pack_shift(r15, shift_ref);
        uint64_t hi = r15 >> edi;
        uint32_t f1 = cmd_read(&c, 1);
        uint64_t period = (hi - (uint64_t)f1) << edi;
        uint32_t f2 = cmd_read(&c, 2);
        uint64_t ext = ((uint64_t)f2 + 1u) << edi;
        if (r15 > 0xFFFFFFFFu || period > 0xFFFFFFFFu || ext > 0xFFFFFFFFu) {
            if (err && errn)
                snprintf(err, errn, "repeat record overflow");
            return -1;
        }
        recs[i].dist = (uint32_t)r15;
        recs[i].period = (uint32_t)period;
        recs[i].length = (uint32_t)ext;
        /* Oracle `0x40f15f`: acc for the next record is end of this repeat zone. */
        {
            uint64_t next_acc = r15 + ext;
            if (next_acc > 0xFFFFFFFFu) {
                if (err && errn)
                    snprintf(err, errn, "repeat record acc overflow");
                return -1;
            }
            acc = (uint32_t)next_acc;
        }
    }
    *rec_n = count;
    return 0;
}
