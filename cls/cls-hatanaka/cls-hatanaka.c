/*
 * cls-hatanaka.c - FreeArc-c CLS v0.11 plugin "hatanaka" (Compact RINEX).
 *
 * Wraps the adapted official RNXCMP rnx2crx / crx2rnx engines in a hardened,
 * self-verifying CRX1 v1 container.
 *
 * Copyright (c) 2007 Geospatial Information Authority of Japan. All rights reserved.
 * rnx2crx_lib.c and crx2rnx_lib.c are MODIFIED versions of the official
 * RNXCMP sources rnx2crx.c / crx2rnx.c (ver.4.1.0), from
 * https://github.com/valgur/hatanaka.git commit
 * 1a206997dd049fc14c0a3b105aa2f2e765257249.
 *
 * Reference: Hatanaka, Y. (2008), A Compression Format and Tools for GNSS
 * Observation Data, Bulletin of the Geospatial Information Authority of Japan,
 * 55, 21-30. https://www.gsi.go.jp/ENGLISH/Bulletin55.html
 *
 * C99, no stdio streams, no exit(), no mutable globals, CLS_THREAD_SAFE = 1.
 */
#include "cls.h"
#include "rnx_ctx.h"

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define HTK_ID        "hatanaka"
#define HTK_VERSION   "4.1.0-cls1"

#define MIN_BLOCK     (64u * 1024u)
#define MAX_BLOCK     (256u * 1024u * 1024u)
#define DEF_BLOCK     (16u * 1024u * 1024u)
#define MIN_MAXOUT    (1u * 1024u * 1024u)
#define MAX_MAXOUT    (512u * 1024u * 1024u)
#define DEF_MAXOUT    (256u * 1024u * 1024u)
#define IO_QUANTUM    (256u * 1024u)

#define CRX1_VERSION  1u
#define REC_RAW       0x00u
#define REC_CRX       0x01u
#define REC_END       0xFFu
#define FLAG_CRLF     0x01u

typedef struct HtkOpts {
    uint32_t block;
    uint32_t maxout;
    int skip;
    long ep;
    int crlf;
    int verify;
} HtkOpts;

#include "../cls_crc32.h"

/* ====================================================================== */
/* CRC32 (IEEE 802.3, slicing-by-8)                                       */
/* ====================================================================== */

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n)
{
    return cls_crc32_acc(crc, p, n);
}

static uint32_t crc32_buf(const uint8_t *p, size_t n)
{
    return crc32_update(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* ====================================================================== */
/* CLS callback I/O helpers (all negative codes propagated unchanged)     */
/* ====================================================================== */

static int io_write_full(CLS_CALLBACK cb, void *inst, const uint8_t *buf, int n)
{
    int off = 0;
    while (off < n) {
        int r = cb(inst, CLS_FULL_WRITE, (void *)(buf + off), n - off);
        if (r < 0)
            return r;
        if (r == 0 || r > n - off)
            return CLS_ERROR_WRITE;
        off += r;
    }
    return CLS_OK;
}

static int write_sliced(CLS_CALLBACK cb, void *inst, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        int r;
        if (chunk > IO_QUANTUM)
            chunk = IO_QUANTUM;
        r = io_write_full(cb, inst, buf + off, (int)chunk);
        if (r < 0)
            return r;
        off += chunk;
    }
    return CLS_OK;
}

/* Read up to n bytes, looping on partial reads; returns bytes read, 0 at EOF, or negative. */
static int io_read_upto(CLS_CALLBACK cb, void *inst, uint8_t *buf, int n)
{
    int got = 0;
    while (got < n) {
        int r = cb(inst, CLS_PARTIAL_READ, buf + got, n - got);
        if (r < 0)
            return r;
        if (r > n - got)
            return CLS_ERROR_READ;
        if (r == 0)
            break;
        got += r;
    }
    return got;
}

/* ====================================================================== */
/* Option parsing (strict)                                                */
/* ====================================================================== */

static void opts_default(HtkOpts *o)
{
    o->block = DEF_BLOCK;
    o->maxout = DEF_MAXOUT;
    o->skip = 0;
    o->ep = 0;
    o->crlf = 1;
    o->verify = 1;
}

static int parse_size(const char *s, uint64_t lo, uint64_t hi, uint32_t *out)
{
    uint64_t v = 0, mult = 1;
    const char *p = s;
    if (!s || !*s)
        return 0;
    if (*p < '0' || *p > '9')
        return 0;
    while (*p >= '0' && *p <= '9') {
        unsigned d = (unsigned)(*p - '0');
        if (v > (UINT64_MAX - d) / 10ULL)
            return 0;
        v = v * 10ULL + d;
        p++;
    }
    if (*p == '\0') {
        /* plain byte count */
    } else if (*p == 'k' || *p == 'm' || *p == 'g') {
        char c = *p++;
        mult = (c == 'k') ? 1024ULL : (c == 'm') ? (1024ULL * 1024ULL)
                                                 : (1024ULL * 1024ULL * 1024ULL);
        if (*p == 'b')
            p++;
        if (*p != '\0')
            return 0;
    } else {
        return 0;
    }
    if (v > UINT64_MAX / mult)
        return 0;
    v *= mult;
    if (v < lo || v > hi)
        return 0;
    *out = (uint32_t)v;
    return 1;
}

static int parse_bool01(const char *s, int *out)
{
    if (s[0] == '0' && s[1] == '\0') { *out = 0; return 1; }
    if (s[0] == '1' && s[1] == '\0') { *out = 1; return 1; }
    return 0;
}

static int parse_ep(const char *s, long *out)
{
    uint64_t v = 0;
    const char *p = s;
    if (!s || *p < '0' || *p > '9')
        return 0;
    while (*p >= '0' && *p <= '9') {
        unsigned d = (unsigned)(*p - '0');
        if (v > 100000000ULL)
            return 0;
        v = v * 10ULL + d;
        p++;
    }
    if (*p != '\0')
        return 0;
    if (v != 0 && (v < 10 || v > 1000000))
        return 0;
    *out = (long)v;
    return 1;
}

static int parse_opts(const char *param, HtkOpts *o)
{
    const char *p;
    opts_default(o);
    if (!param || !param[0])
        return 1;
    p = param;
    for (;;) {
        const char *ks = p, *eq, *vs;
        size_t klen, vlen;
        char key[16], val[32];

        while (*p && *p != ':' && *p != '=')
            p++;
        if (*p != '=')
            return 0;
        eq = p;
        klen = (size_t)(eq - ks);
        if (klen == 0 || klen >= sizeof key)
            return 0;
        p++;
        vs = p;
        while (*p && *p != ':')
            p++;
        vlen = (size_t)(p - vs);
        if (vlen == 0 || vlen >= sizeof val)
            return 0;
        memcpy(key, ks, klen);
        key[klen] = '\0';
        memcpy(val, vs, vlen);
        val[vlen] = '\0';

        if (strcmp(key, "b") == 0) {
            if (!parse_size(val, MIN_BLOCK, MAX_BLOCK, &o->block))
                return 0;
        } else if (strcmp(key, "maxout") == 0) {
            if (!parse_size(val, MIN_MAXOUT, MAX_MAXOUT, &o->maxout))
                return 0;
        } else if (strcmp(key, "skip") == 0) {
            if (!parse_bool01(val, &o->skip))
                return 0;
        } else if (strcmp(key, "ep") == 0) {
            if (!parse_ep(val, &o->ep))
                return 0;
        } else if (strcmp(key, "crlf") == 0) {
            if (!parse_bool01(val, &o->crlf))
                return 0;
        } else if (strcmp(key, "verify") == 0) {
            if (!parse_bool01(val, &o->verify))
                return 0;
        } else {
            return 0; /* unknown key */
        }

        if (*p == '\0')
            break;
        p++; /* skip ':' */
        if (*p == '\0')
            return 0; /* trailing ':' or empty parameter */
    }
    if (o->block > o->maxout)
        return 0; /* one chunk must fit in one decoded record (maxout) */
    return 1;
}

static int load_opts(CLS_CALLBACK cb, void *inst, HtkOpts *o)
{
    char params[CLS_MAX_PARAMSTR_SIZE];
    int r;
    memset(params, 0, sizeof params);
    r = cb(inst, CLS_GET_PARAMSTR, params, (int)sizeof params);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;
    params[sizeof params - 1] = '\0';
    if (!parse_opts(params, o))
        return CLS_ERROR_INVALID_COMPRESSOR;
    return CLS_OK;
}

static void fmt_size(char *dst, size_t cap, uint32_t b)
{
    if (b % (1024u * 1024u) == 0)
        rnx_fmt(dst, cap, "%ldm", (long)(b / (1024u * 1024u)));
    else if (b % 1024u == 0)
        rnx_fmt(dst, cap, "%ldk", (long)(b / 1024u));
    else
        rnx_fmt(dst, cap, "%ld", (long)b);
}

static int publish_method(CLS_CALLBACK cb, void *inst, const HtkOpts *o)
{
    char canon[160], sb[24], sm[24];
    uint64_t blk = o->block, mem, dmem;
    int r, blk_i;

    fmt_size(sb, sizeof sb, o->block);
    fmt_size(sm, sizeof sm, o->maxout);
    rnx_fmt(canon, sizeof canon, "b=%s:maxout=%s:skip=%d:ep=%ld:crlf=%d:verify=%d",
            sb, sm, o->skip, o->ep, o->crlf, o->verify);
    r = cb(inst, CLS_SET_PARAMSTR, canon, (int)strlen(canon) + 1);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;

    blk_i = (blk > (uint64_t)INT_MAX) ? INT_MAX : (int)blk;
    mem = blk * 4ULL + 16ULL * 1024ULL * 1024ULL;
    dmem = blk * 3ULL + 16ULL * 1024ULL * 1024ULL;
    cb(inst, CLS_BLOCK, NULL, blk_i);
    cb(inst, CLS_MEMORY, NULL, (int)(mem > (uint64_t)INT_MAX ? (uint64_t)INT_MAX : mem));
    cb(inst, CLS_DECOMPRESSION_MEMORY, NULL, (int)(dmem > (uint64_t)INT_MAX ? (uint64_t)INT_MAX : dmem));
    cb(inst, CLS_EXPAND_DATA, NULL, 1);
    return CLS_OK;
}

/* ====================================================================== */
/* CLS_PROBE                                                              */
/* ====================================================================== */

static int probe_confidence(const uint8_t *b, size_t n)
{
    static const char label[] = "RINEX VERSION / TYPE";
    size_t len = 0, tlen, i, m;
    int ver = 0, digits = 0;

    if (n == 0)
        return 0;
    while (len < n && b[len] != '\n' && b[len] != '\r')
        len++;
    tlen = len;
    while (tlen > 0 && b[tlen - 1] == ' ')
        tlen--;
    if (tlen < 21)
        return 0;
    if (b[20] != 'O')
        return 0;

    for (i = 0; i < tlen && i < 12; i++) {
        unsigned char c = b[i];
        if (c >= '0' && c <= '9') {
            if (digits < 2)
                ver = ver * 10 + (int)(c - '0');
            digits++;
        } else if (c == '.') {
            break;
        } else if (c == ' ' && digits == 0) {
            continue;
        } else {
            break;
        }
    }
    if (ver != 2 && ver != 3 && ver != 4)
        return 0;

    if (tlen >= 80) {
        if (memcmp(b + 60, label, 20) != 0)
            return 0;
    } else if (tlen > 60) {
        m = tlen - 60;
        if (m > 20)
            m = 20;
        if (m < 8)
            return 0;
        if (memcmp(b + 60, label, m) != 0)
            return 0;
    } else {
        return 0;
    }
    return 95;
}

static int do_probe(CLS_CALLBACK cb, void *inst)
{
    uint8_t buf[256];
    int got = 0;

    /* Accumulate PARTIAL_READ chunks (a host may return short reads) until
     * the first line is complete, 80 bytes are available, or EOF. */
    while (got < 256) {
        int r = cb(inst, CLS_PARTIAL_READ, buf + got, 256 - got);
        if (r == CLS_ERROR_NOT_IMPLEMENTED) {
            if (got == 0) {
                r = cb(inst, CLS_FULL_READ, buf, 256);
                if (r < 0)
                    return r;
                if (r > 256)
                    return CLS_ERROR_READ;
                got = r;
            }
            break;
        }
        if (r < 0)
            return r;
        if (r > 256 - got)
            return CLS_ERROR_READ;
        if (r == 0)
            break;
        got += r;
        if (got >= 80)
            break;
        if (memchr(buf, '\n', (size_t)got) != NULL ||
            memchr(buf, '\r', (size_t)got) != NULL)
            break;
    }
    return probe_confidence(buf, (size_t)got);
}

/* ====================================================================== */
/* CRLF helpers (pure-CRLF normalization/restoration)                     */
/* ====================================================================== */

static int is_pure_crlf(const uint8_t *p, size_t n, size_t *count)
{
    size_t i, c = 0;
    for (i = 0; i < n; i++) {
        if (p[i] == '\r') {
            if (i + 1 >= n || p[i + 1] != '\n')
                return 0;
            c++;
            i++;
        } else if (p[i] == '\n') {
            return 0; /* LF without CR */
        }
    }
    *count = c;
    return 1;
}

static void strip_crlf(const uint8_t *src, size_t n, uint8_t *dst, size_t *dst_len)
{
    size_t i, k = 0;
    for (i = 0; i < n; i++) {
        if (src[i] == '\r' && i + 1 < n && src[i + 1] == '\n')
            continue;
        dst[k++] = src[i];
    }
    *dst_len = k;
}

static int expand_crlf(const uint8_t *src, size_t n, size_t max, uint8_t **out, size_t *out_len)
{
    uint8_t *dst;
    size_t i, k = 0, nl = 0;
    for (i = 0; i < n; i++) {
        if (src[i] == '\n')
            nl++;
    }
    if (n + nl > max)
        return 1; /* exceeds output limit */
    dst = (uint8_t *)malloc(n + nl + 1);
    if (!dst)
        return -1;
    for (i = 0; i < n; i++) {
        if (src[i] == '\n') {
            dst[k++] = '\r';
            dst[k++] = '\n';
        } else {
            dst[k++] = src[i];
        }
    }
    *out = dst;
    *out_len = k;
    return 0;
}

/* ====================================================================== */
/* Chunk encoder                                                          */
/* ====================================================================== */

static int make_raw_record(const uint8_t *chunk, size_t n, uint8_t **pay, size_t *pay_len, uint8_t *kind)
{
    uint8_t *p = (uint8_t *)malloc(n ? n : 1);
    if (!p)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
    if (n)
        memcpy(p, chunk, n);
    *pay = p;
    *pay_len = n;
    *kind = REC_RAW;
    return CLS_OK;
}

static int encode_chunk(const uint8_t *chunk, size_t n, const HtkOpts *o,
                        uint8_t **pay, size_t *pay_len, uint8_t *kind)
{
    uint8_t *norm = NULL;
    const uint8_t *src = chunk;
    size_t src_len = n, crlf_count = 0, k;
    unsigned char *crx_buf = NULL;
    size_t crx_len = 0;
    int crlf_flag = 0, ok = 1, made = 0, rc, ret = CLS_OK;

    if (n == 0)
        return make_raw_record(chunk, n, pay, pay_len, kind);

    /* Reject any chunk containing NUL bytes for the RINEX path. */
    for (k = 0; k < n; k++) {
        if (chunk[k] == '\0')
            return make_raw_record(chunk, n, pay, pay_len, kind);
    }

    if (o->crlf && is_pure_crlf(chunk, n, &crlf_count) && crlf_count > 0) {
        norm = (uint8_t *)malloc(n);
        if (!norm)
            return CLS_ERROR_NOT_ENOUGH_MEMORY;
        strip_crlf(chunk, n, norm, &src_len);
        src = norm;
        crlf_flag = 1;
    }

    /* Cap output at raw size: a CRX record must be strictly smaller anyway. */
    rc = rnx2crx_mem(src, src_len, &crx_buf, &crx_len, n, o->ep, o->skip);
    if (rc == RNX_OK && crx_buf && crx_len > 0 && crx_len + 1 < n) {
        /* Always round-trip verify before emitting REC_CRX so padded/CRLF inputs
         * never produce undecodable archives when decode checks raw_crc (CLS-P1-02). */
        if (1) {
            unsigned char *back = NULL;
            size_t back_len = 0;
            int drc = crx2rnx_mem(crx_buf, crx_len, &back, &back_len, src_len, 0);
            if (drc != RNX_OK || !back) {
                ok = 0;
            } else if (crlf_flag) {
                uint8_t *ex = NULL;
                size_t ex_len = 0;
                int er = expand_crlf(back, back_len, n, &ex, &ex_len);
                if (er == -1)
                    ret = CLS_ERROR_NOT_ENOUGH_MEMORY;
                else if (er != 0 || ex_len != n || memcmp(ex, chunk, n) != 0)
                    ok = 0;
                free(ex);
            } else if (back_len != n || memcmp(back, chunk, n) != 0) {
                ok = 0;
            }
            free(back);
        }
        if (ret == CLS_OK && ok) {
            size_t pl = crx_len + 1;
            uint8_t *p = (uint8_t *)malloc(pl);
            if (!p) {
                ret = CLS_ERROR_NOT_ENOUGH_MEMORY;
            } else {
                p[0] = (uint8_t)(crlf_flag ? FLAG_CRLF : 0);
                memcpy(p + 1, crx_buf, crx_len);
                *pay = p;
                *pay_len = pl;
                *kind = REC_CRX;
                made = 1;
            }
        }
    }
    free(crx_buf);
    free(norm);
    if (ret != CLS_OK)
        return ret;
    if (made)
        return CLS_OK;
    return make_raw_record(chunk, n, pay, pay_len, kind);
}

/* ====================================================================== */
/* Stream compression                                                     */
/* ====================================================================== */

static void put_record_hdr(uint8_t rh[20], uint8_t kind, uint32_t raw_len,
                           uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc)
{
    rh[0] = kind;
    rh[1] = rh[2] = rh[3] = 0;
    wr_u32(rh + 4, raw_len);
    wr_u32(rh + 8, pay_len);
    wr_u32(rh + 12, raw_crc);
    wr_u32(rh + 16, pay_crc);
}

static int compress_stream(CLS_CALLBACK cb, void *inst, const HtkOpts *o)
{
    uint8_t *buf = NULL;
    uint8_t sh[12];
    uint32_t hcrc;
    int rc = CLS_OK;

    memcpy(sh, "CRX1", 4);
    sh[4] = CRX1_VERSION;
    sh[5] = 0;
    sh[6] = 0;
    sh[7] = 0;
    hcrc = crc32_buf(sh, 8);
    wr_u32(sh + 8, hcrc);
    rc = io_write_full(cb, inst, sh, (int)sizeof sh);
    if (rc < 0)
        return rc;

    buf = (uint8_t *)malloc(o->block ? o->block : 1);
    if (!buf)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;

    for (;;) {
        int n = io_read_upto(cb, inst, buf, (int)o->block);
        uint8_t *pay = NULL, kind = REC_RAW;
        size_t pay_len = 0;
        uint8_t rh[20];
        uint32_t raw_crc, pay_crc;
        if (n < 0) {
            rc = n;
            break;
        }
        if (n == 0)
            break;

        rc = encode_chunk(buf, (size_t)n, o, &pay, &pay_len, &kind);
        if (rc != CLS_OK)
            break;

        raw_crc = crc32_buf(buf, (size_t)n);
        pay_crc = crc32_buf(pay, pay_len);

        put_record_hdr(rh, kind, (uint32_t)n, (uint32_t)pay_len, raw_crc, pay_crc);
        rc = io_write_full(cb, inst, rh, (int)sizeof rh);
        if (rc == CLS_OK)
            rc = write_sliced(cb, inst, pay, pay_len);
        free(pay);
        if (rc < 0)
            break;
    }
    free(buf);
    if (rc < 0)
        return rc;

    {
        uint8_t rh[20];
        put_record_hdr(rh, REC_END, 0, 0, 0, 0);
        rc = io_write_full(cb, inst, rh, (int)sizeof rh);
    }
    return rc;
}

/* ====================================================================== */
/* Stream decompression                                                   */
/* ====================================================================== */

static int read_payload(CLS_CALLBACK cb, void *inst, uint32_t len, uint32_t *crc_out,
                        uint8_t **out, size_t *out_len)
{
    RnxMemOut mo;
    uint32_t remaining = len;
    uint32_t crc = 0xFFFFFFFFu;
    int rc = CLS_OK;

    if (rnx_memout_init(&mo, len < IO_QUANTUM ? (len ? len : 1) : IO_QUANTUM, (size_t)len) != 0)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;

    while (remaining > 0) {
        uint32_t chunk = remaining > IO_QUANTUM ? IO_QUANTUM : remaining;
        int r = rnx_memout_reserve(&mo, (size_t)chunk);
        int got;
        if (r == 1) { rc = CLS_ERROR_BAD_COMPRESSED_DATA; break; }
        if (r != 0) { rc = CLS_ERROR_NOT_ENOUGH_MEMORY; break; }
        got = io_read_upto(cb, inst, mo.data + mo.len, (int)chunk);
        if (got < 0) { rc = got; break; }
        if (got != (int)chunk) { rc = CLS_ERROR_BAD_COMPRESSED_DATA; break; }
        crc = crc32_update(crc, mo.data + mo.len, chunk);
        mo.len += chunk;
        remaining -= chunk;
    }
    if (rc != CLS_OK) {
        rnx_memout_free(&mo);
        return rc;
    }
    *out = mo.data;
    *out_len = mo.len;
    *crc_out = crc ^ 0xFFFFFFFFu;
    return CLS_OK;
}

static int map_rnx_err(int rnx_rc)
{
    if (rnx_rc == RNX_ERR_NOMEM)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
    return CLS_ERROR_BAD_COMPRESSED_DATA;
}

static int decode_raw_record(CLS_CALLBACK cb, void *inst, const HtkOpts *o,
                             uint32_t raw_len, uint32_t pay_len,
                             uint32_t raw_crc, uint32_t pay_crc)
{
    uint8_t *pay = NULL;
    size_t got_len = 0;
    uint32_t got_crc = 0;
    int rc;

    /* Sole owner of REC_RAW validation: header consistency, payload read,
     * then length/CRC32 checks before any output byte is written. */
    if (raw_len == 0 || raw_len != pay_len || raw_crc != pay_crc ||
        raw_len > o->maxout)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    rc = read_payload(cb, inst, pay_len, &got_crc, &pay, &got_len);
    if (rc != CLS_OK)
        return rc;
    if (got_len != (size_t)raw_len || got_crc != raw_crc) {
        free(pay);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    rc = write_sliced(cb, inst, pay, got_len);
    free(pay);
    return rc;
}

static int decode_crx_record(CLS_CALLBACK cb, void *inst, const HtkOpts *o,
                             uint32_t raw_len, uint32_t pay_len,
                             uint32_t raw_crc, uint32_t pay_crc)
{
    uint8_t flags;
    const uint8_t *crx;
    size_t crx_len, raw_got_len = 0, got_len = 0;
    uint32_t got_crc = 0;
    uint8_t *pay = NULL;
    unsigned char *raw_got = NULL;
    int rc;

    /* Sole owner of REC_CRX validation: header bounds, then payload read,
     * then pay_crc32 BEFORE any call to crx2rnx, CRLF expansion or output. */
    if (raw_len == 0 || raw_len > o->maxout || pay_len < 1 || pay_len > o->maxout)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    rc = read_payload(cb, inst, pay_len, &got_crc, &pay, &got_len);
    if (rc != CLS_OK)
        return rc;
    if (got_len != (size_t)pay_len || got_crc != pay_crc) {
        free(pay);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    flags = pay[0];
    if (flags & (uint8_t)~FLAG_CRLF) {
        free(pay);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    crx = pay + 1;
    crx_len = pay_len - 1;

    rc = crx2rnx_mem(crx, crx_len, &raw_got, &raw_got_len, (size_t)raw_len, 0);
    free(pay);
    if (rc != RNX_OK || !raw_got)
        return map_rnx_err(rc);

    if (flags & FLAG_CRLF) {
        uint8_t *ex = NULL;
        size_t ex_len = 0;
        int er = expand_crlf(raw_got, raw_got_len, (size_t)raw_len, &ex, &ex_len);
        free(raw_got);
        if (er == -1)
            return CLS_ERROR_NOT_ENOUGH_MEMORY;
        if (er != 0)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        raw_got = ex;
        raw_got_len = ex_len;
    }

    if (raw_got_len != (size_t)raw_len ||
        crc32_buf(raw_got, raw_got_len) != raw_crc) {
        free(raw_got);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    rc = write_sliced(cb, inst, raw_got, raw_got_len);
    free(raw_got);
    return rc;
}

static int decompress_stream(CLS_CALLBACK cb, void *inst, const HtkOpts *o)
{
    uint8_t sh[12];
    int got, rc;

    got = io_read_upto(cb, inst, sh, (int)sizeof sh);
    if (got < 0)
        return got;
    if (got != (int)sizeof sh)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (memcmp(sh, "CRX1", 4) != 0 || sh[4] != CRX1_VERSION || sh[5] != 0 ||
        sh[6] != 0 || sh[7] != 0)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (crc32_buf(sh, 8) != rd_u32(sh + 8))
        return CLS_ERROR_BAD_COMPRESSED_DATA;

    for (;;) {
        uint8_t rh[20];
        uint8_t kind;
        uint32_t raw_len, pay_len, raw_crc, pay_crc;

        got = io_read_upto(cb, inst, rh, (int)sizeof rh);
        if (got < 0)
            return got;
        if (got != (int)sizeof rh)
            return CLS_ERROR_BAD_COMPRESSED_DATA;

        kind = rh[0];
        if (rh[1] || rh[2] || rh[3])
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        raw_len = rd_u32(rh + 4);
        pay_len = rd_u32(rh + 8);
        raw_crc = rd_u32(rh + 12);
        pay_crc = rd_u32(rh + 16);

        if (kind == REC_END) {
            uint8_t extra;
            int er;
            if (raw_len || pay_len || raw_crc || pay_crc)
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
            if (er < 0)
                return er; /* propagate -9 and all other negative codes */
            if (er > 1)
                return CLS_ERROR_READ;
            if (er != 0)
                return CLS_ERROR_BAD_COMPRESSED_DATA; /* trailing garbage */
            return CLS_OK;
        } else if (kind == REC_RAW) {
            rc = decode_raw_record(cb, inst, o, raw_len, pay_len, raw_crc, pay_crc);
            if (rc < 0)
                return rc;
        } else if (kind == REC_CRX) {
            rc = decode_crx_record(cb, inst, o, raw_len, pay_len, raw_crc, pay_crc);
            if (rc < 0)
                return rc;
        } else {
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
    }
}

/* ====================================================================== */
/* CLS entry point                                                        */
/* ====================================================================== */

CLS_EXPORT int __cdecl ClsMain(int operation, CLS_CALLBACK callback, void *instance)
{
    HtkOpts o;
    int rc;

    if (operation == CLS_INIT) {
        if (!callback)
            return CLS_ERROR_GENERAL;
        callback(instance, CLS_ID, (void *)HTK_ID, 0);
        callback(instance, CLS_VERSION, (void *)HTK_VERSION, 0);
        (void)callback(instance, CLS_DESC, (void *)"Lossless GNSS RINEX <-> CRINEX Hatanaka codec", 0);
        (void)callback(instance, CLS_HELP, (void *)"Usage: -mhatanaka[:b=64k..256m][:maxout=1m..512m][:skip=0|1][:ep=N][:crlf=0|1][:verify=0|1]", 0);
        callback(instance, CLS_THREAD_SAFE, NULL, 1);
        rc = callback(instance, CLS_STREAM_MODE, NULL,
                      CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC);
        if (rc == CLS_ERROR_NOT_IMPLEMENTED)
            return CLS_OK;
        if (rc < 0)
            return rc;
        return CLS_OK;
    }
    if (operation == CLS_DONE || operation == CLS_FLUSH)
        return CLS_OK;
    if (operation == CLS_PROBE) {
        if (!callback)
            return CLS_ERROR_GENERAL;
        return do_probe(callback, instance);
    }
    if (operation == CLS_PREPARE_METHOD) {
        if (!callback)
            return CLS_ERROR_GENERAL;
        rc = load_opts(callback, instance, &o);
        if (rc != CLS_OK)
            return rc;
        return publish_method(callback, instance, &o);
    }
    if (operation == CLS_COMPRESS) {
        if (!callback)
            return CLS_ERROR_GENERAL;
        rc = load_opts(callback, instance, &o);
        if (rc != CLS_OK)
            return rc;
        return compress_stream(callback, instance, &o);
    }
    if (operation == CLS_DECOMPRESS) {
        if (!callback)
            return CLS_ERROR_GENERAL;
        rc = load_opts(callback, instance, &o);
        if (rc != CLS_OK)
            return rc;
        return decompress_stream(callback, instance, &o);
    }
    return CLS_ERROR_NOT_IMPLEMENTED;
}
