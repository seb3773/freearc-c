/*
 * cls-misa77.c - FreeArc-c CLS v0.11 plugin "misa77" wrapping misa77 v0.9.1
 *
 * Pure-C99 wrapper around misa77 (MIT, commit 5769bd9b08d8c76e9ce9dfc1b4c2b111d9d81ef6),
 * an LZ-based "write-once, read-many" codec optimized for extreme single-threaded
 * decompression throughput with constant compression memory and safe bounds-checked
 * decoding.
 *
 * Container: hardened M771 v1 (little-endian, IEEE 802.3 CRC-32 via ../cls_crc32.h,
 * double CRC-32 per record, incremental 256 KiB payload reader, REC_RAW fallback when
 * incompressible, strict trailing-data rejection after REC_END).
 *
 * NOTE: misa77 upstream format is pre-1.0 (0.9.1) and pinned to commit 5769bd9b.
 *
 * Options:
 *   l=1..6|11..13    Compression level (1..6 = pure LZ; 11..13 = LZ+Entropy; default 3)
 *                    Shortcut allowed as first token: 1..6, 11..13, l1..l6, l11..l13
 *   b=64k..64m       Streaming block size (default 4m)
 *
 * Thread safety: CLS_THREAD_SAFE = 1 (zero global mutable state, no internal threads).
 * Stream mode:   CLS_STREAM_MODE = 13 (STREAMING | BLOCK_SAFE | DETERMINISTIC).
 * Auto-probe:    CLS_PROBE returns CLS_ERROR_NOT_IMPLEMENTED (-2).
 */

#include "cls.h"
#include "../cls_crc32.h"
#include "misa77/misa77_c.h"

#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define M77_CLS_ID       "misa77.freearc-c"
#define M77_CLS_VERSION  "0.9.1"

#define M771_MAGIC       "M771"
#define M771_VERSION     1u
#define M771_HDR_SIZE    12u
#define M771_REC_SIZE    20u

#define REC_RAW          0x00u
#define REC_M77          0x01u
#define REC_END          0xFFu

#define MIN_BLOCK        (64u * 1024u)
#define MAX_BLOCK        (64u * 1024u * 1024u)
#define DEF_BLOCK        (4u * 1024u * 1024u)
#define DEF_LEVEL        3

#define IO_SLICE         (256u * 1024u)

#define M771_STREAM_MODE (CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC)

typedef struct M77Opts {
    int level;
    uint32_t block;
} M77Opts;

static inline uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline int valid_level(int l)
{
    return (l >= 1 && l <= 6) || (l >= 11 && l <= 13);
}

/* ---------------- Strict option parser ---------------- */

static int parse_uint_strict(const char *s, uint64_t *out)
{
    uint64_t v = 0;
    const char *p = s;
    if (!s || *p < '0' || *p > '9')
        return 0;
    if (*p == '0' && p[1] >= '0' && p[1] <= '9')
        return 0;
    while (*p >= '0' && *p <= '9') {
        unsigned d = (unsigned)(*p - '0');
        if (v > (UINT64_MAX - (uint64_t)d) / 10ULL)
            return 0;
        v = v * 10ULL + (uint64_t)d;
        p++;
    }
    if (*p != '\0')
        return 0;
    *out = v;
    return 1;
}

static int parse_size_strict(const char *s, uint64_t *out)
{
    uint64_t v = 0, mult = 1;
    const char *p = s;
    if (!s || *p < '0' || *p > '9')
        return 0;
    if (*p == '0' && p[1] >= '0' && p[1] <= '9')
        return 0;
    while (*p >= '0' && *p <= '9') {
        unsigned d = (unsigned)(*p - '0');
        if (v > (UINT64_MAX - (uint64_t)d) / 10ULL)
            return 0;
        v = v * 10ULL + (uint64_t)d;
        p++;
    }
    if (*p == 'k' || *p == 'K') {
        mult = 1024ULL;
        p++;
    } else if (*p == 'm' || *p == 'M') {
        mult = 1024ULL * 1024ULL;
        p++;
    }
    if (*p != '\0')
        return 0;
    if (v > UINT64_MAX / mult)
        return 0;
    *out = v * mult;
    return 1;
}

static int parse_opts(const char *param_str, M77Opts *o)
{
    char copy[CLS_MAX_PARAMSTR_SIZE];
    char *p;
    size_t plen;
    unsigned seen_l = 0, seen_b = 0;
    int first = 1;

    o->level = DEF_LEVEL;
    o->block = DEF_BLOCK;
    if (!param_str || *param_str == '\0')
        return 1;
    plen = strlen(param_str);
    if (plen >= sizeof(copy))
        return 0;
    memcpy(copy, param_str, plen + 1);
    p = copy;

    for (;;) {
        char *tok = p;
        char *colon;
        char *eq;
        int is_first = first;

        first = 0;
        if (*tok == '\0')
            return 0;
        colon = strchr(tok, ':');
        if (colon) {
            *colon = '\0';
            if (colon[1] == '\0')
                return 0; /* trailing ':' */
        }
        if (*tok == '\0')
            return 0; /* empty token */
        eq = strchr(tok, '=');
        if (!eq) {
            uint64_t lv = 0;
            const char *num = tok;
            if (!is_first)
                return 0;
            if (tok[0] == 'l' || tok[0] == 'L')
                num = tok + 1;
            if (!parse_uint_strict(num, &lv) || lv > 100 || !valid_level((int)lv))
                return 0;
            if (seen_l)
                return 0;
            seen_l = 1;
            o->level = (int)lv;
        } else {
            char *key = tok;
            char *val = eq + 1;
            uint64_t v = 0;
            *eq = '\0';
            if (strcmp(key, "l") == 0) {
                if (seen_l || !parse_uint_strict(val, &v) || v > 100 || !valid_level((int)v))
                    return 0;
                seen_l = 1;
                o->level = (int)v;
            } else if (strcmp(key, "b") == 0) {
                if (seen_b || !parse_size_strict(val, &v))
                    return 0;
                if (v < (uint64_t)MIN_BLOCK || v > (uint64_t)MAX_BLOCK)
                    return 0;
                seen_b = 1;
                o->block = (uint32_t)v;
            } else {
                return 0;
            }
        }
        if (!colon)
            break;
        p = colon + 1;
    }
    return 1;
}

static int load_opts(CLS_CALLBACK cb, void *inst, M77Opts *o)
{
    char raw[CLS_MAX_PARAMSTR_SIZE];
    int rc;
    memset(raw, 0, sizeof(raw));
    rc = cb(inst, CLS_GET_PARAMSTR, raw, (int)sizeof(raw));
    if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED)
        return rc;
    raw[sizeof(raw) - 1] = '\0';
    if (!parse_opts(raw, o))
        return CLS_ERROR_INVALID_COMPRESSOR;
    return CLS_OK;
}

static int publish_method(CLS_CALLBACK cb, void *inst, const M77Opts *o)
{
    char canon[64];
    int n, r;
    uint64_t cmem, dmem;
    uint64_t bound = misa77_compress_bound((uint64_t)o->block, o->level);

    if (bound == 0)
        return CLS_ERROR_INVALID_COMPRESSOR;
    n = snprintf(canon, sizeof(canon), "l=%d:b=%u", o->level, (unsigned)o->block);
    if (n <= 0 || (size_t)n >= sizeof(canon))
        return CLS_ERROR_GENERAL;

    r = cb(inst, CLS_SET_PARAMSTR, canon, 0);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;
    r = cb(inst, CLS_BLOCK, NULL, (int)o->block);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;

    /* Constant compressor workspace (~6 MiB for light/heavy, ~16 MiB headroom for entropy). */
    cmem = (uint64_t)o->block + bound + ((o->level >= 11) ? (16ULL << 20) : (6ULL << 20));
    dmem = (uint64_t)o->block * 2ULL + (2ULL << 20);
    if (cmem > (uint64_t)INT_MAX)
        cmem = (uint64_t)INT_MAX;
    if (dmem > (uint64_t)INT_MAX)
        dmem = (uint64_t)INT_MAX;

    r = cb(inst, CLS_MEMORY, NULL, (int)cmem);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;
    r = cb(inst, CLS_DECOMPRESSION_MEMORY, NULL, (int)dmem);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;
    r = cb(inst, CLS_EXPAND_DATA, NULL, 1);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;
    return CLS_OK;
}

/* ---------------- Trickle-safe CLS I/O ---------------- */

static int cls_write_all(CLS_CALLBACK cb, void *inst, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        int want, r;
        if (chunk > (size_t)IO_SLICE)
            chunk = (size_t)IO_SLICE;
        want = (int)chunk;
        r = cb(inst, CLS_FULL_WRITE, (void *)(buf + off), want);
        if (r < 0)
            return r;
        if (r == 0 || r > want)
            return CLS_ERROR_WRITE;
        off += (size_t)r;
    }
    return CLS_OK;
}

static int cls_read_full(CLS_CALLBACK cb, void *inst, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        size_t chunk = len - got;
        int want, r;
        if (chunk > (size_t)IO_SLICE)
            chunk = (size_t)IO_SLICE;
        want = (int)chunk;
        r = cb(inst, CLS_FULL_READ, buf + got, want);
        if (r < 0)
            return r;
        if (r == 0)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (r > want)
            return CLS_ERROR_READ;
        got += (size_t)r;
    }
    return CLS_OK;
}

static int cls_read_upto(CLS_CALLBACK cb, void *inst, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        size_t chunk = len - got;
        int want, r;
        if (chunk > (size_t)IO_SLICE)
            chunk = (size_t)IO_SLICE;
        want = (int)chunk;
        r = cb(inst, CLS_FULL_READ, buf + got, want);
        if (r < 0)
            return r;
        if (r == 0)
            break;
        if (r > want)
            return CLS_ERROR_READ;
        got += (size_t)r;
    }
    return (int)got;
}

/* Incremental anti-OOM payload reader: grows buffer in 256 KiB slices. */
static int read_payload_incremental(CLS_CALLBACK cb, void *inst, uint32_t pay_len,
                                    uint8_t **buf_io, size_t *cap_io)
{
    size_t got = 0;
    while (got < (size_t)pay_len) {
        size_t take = (size_t)pay_len - got;
        size_t need;
        int r;
        if (take > (size_t)IO_SLICE)
            take = (size_t)IO_SLICE;
        need = got + take;
        if (need > *cap_io) {
            size_t nc = *cap_io ? (*cap_io * 2u) : 0u;
            uint8_t *nb;
            if (nc < need)
                nc = need;
            if (nc > (size_t)pay_len)
                nc = (size_t)pay_len;
            nb = (uint8_t *)realloc(*buf_io, nc);
            if (!nb)
                return CLS_ERROR_NOT_ENOUGH_MEMORY;
            *buf_io = nb;
            *cap_io = nc;
        }
        r = cls_read_full(cb, inst, *buf_io + got, take);
        if (r != CLS_OK)
            return r;
        got += take;
    }
    return CLS_OK;
}

/* ---------------- M771 v1 container ---------------- */

static void put_rec_header(uint8_t h[M771_REC_SIZE], uint8_t kind, uint32_t raw_len,
                           uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc)
{
    h[0] = kind;
    h[1] = 0;
    h[2] = 0;
    h[3] = 0;
    wr_u32(h + 4, raw_len);
    wr_u32(h + 8, pay_len);
    wr_u32(h + 12, raw_crc);
    wr_u32(h + 16, pay_crc);
}

static int compress_stream(CLS_CALLBACK cb, void *inst, const M77Opts *o)
{
    uint8_t sh[M771_HDR_SIZE];
    uint8_t rh[M771_REC_SIZE];
    uint8_t *raw = NULL, *pay = NULL;
    uint64_t pay_cap = 0;
    uint64_t total = 0;
    uint32_t stream_crc = 0u;
    int rc;

    if (o->block < MIN_BLOCK || o->block > MAX_BLOCK || !valid_level(o->level))
        return CLS_ERROR_INVALID_COMPRESSOR;

    pay_cap = misa77_compress_bound((uint64_t)o->block, o->level);
    if (pay_cap == 0 || pay_cap > (uint64_t)SIZE_MAX)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;

    raw = (uint8_t *)malloc((size_t)o->block);
    pay = (uint8_t *)malloc((size_t)pay_cap);
    if (!raw || !pay) {
        rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
        goto done;
    }

    memcpy(sh, M771_MAGIC, 4);
    sh[4] = (uint8_t)M771_VERSION;
    sh[5] = 0;
    sh[6] = 0;
    sh[7] = 0;
    wr_u32(sh + 8, cls_crc32_ieee(0u, sh, 8));
    rc = cls_write_all(cb, inst, sh, sizeof(sh));
    if (rc != CLS_OK)
        goto done;

    for (;;) {
        int n = cls_read_upto(cb, inst, raw, (size_t)o->block);
        uint32_t raw_len, raw_crc;
        uint64_t cs;

        if (n < 0) {
            rc = n;
            goto done;
        }
        if (n == 0)
            break;

        raw_len = (uint32_t)n;
        raw_crc = cls_crc32_ieee(0u, raw, (size_t)raw_len);
        cs = misa77_compress(raw, (uint64_t)raw_len, pay, pay_cap, o->level);

        if (cs >= 8u && cs < (uint64_t)raw_len && cs <= (uint64_t)UINT32_MAX) {
            uint32_t pay_len = (uint32_t)cs;
            uint32_t pay_crc = cls_crc32_ieee(0u, pay, (size_t)pay_len);
            put_rec_header(rh, (uint8_t)REC_M77, raw_len, pay_len, raw_crc, pay_crc);
            rc = cls_write_all(cb, inst, rh, sizeof(rh));
            if (rc == CLS_OK)
                rc = cls_write_all(cb, inst, pay, (size_t)pay_len);
        } else {
            put_rec_header(rh, (uint8_t)REC_RAW, raw_len, raw_len, raw_crc, raw_crc);
            rc = cls_write_all(cb, inst, rh, sizeof(rh));
            if (rc == CLS_OK)
                rc = cls_write_all(cb, inst, raw, (size_t)raw_len);
        }
        if (rc != CLS_OK)
            goto done;

        total += (uint64_t)raw_len;
        stream_crc = cls_crc32_combine(stream_crc, raw_crc, (uint64_t)raw_len);
    }

    put_rec_header(rh, (uint8_t)REC_END,
                   (uint32_t)(total & 0xFFFFFFFFu),
                   (uint32_t)((total >> 32) & 0xFFFFFFFFu),
                   stream_crc, 0u);
    rc = cls_write_all(cb, inst, rh, sizeof(rh));

done:
    free(pay);
    free(raw);
    return rc;
}

static int decompress_stream(CLS_CALLBACK cb, void *inst)
{
    uint8_t sh[M771_HDR_SIZE];
    uint8_t rh[M771_REC_SIZE];
    uint8_t *pay = NULL, *out = NULL;
    size_t pay_cap = 0, out_cap = 0;
    uint64_t total = 0;
    uint32_t stream_crc = 0u;
    int rc;

    rc = cls_read_full(cb, inst, sh, sizeof(sh));
    if (rc != CLS_OK)
        return rc;
    if (memcmp(sh, M771_MAGIC, 4) != 0 || sh[4] != (uint8_t)M771_VERSION ||
        sh[5] != 0 || sh[6] != 0 || sh[7] != 0 ||
        rd_u32(sh + 8) != cls_crc32_ieee(0u, sh, 8)) {
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    for (;;) {
        uint8_t kind;
        uint32_t raw_len, pay_len, raw_crc, pay_crc;

        rc = cls_read_full(cb, inst, rh, sizeof(rh));
        if (rc != CLS_OK)
            goto done;
        if (rh[1] != 0 || rh[2] != 0 || rh[3] != 0) {
            rc = CLS_ERROR_BAD_COMPRESSED_DATA;
            goto done;
        }
        kind = rh[0];
        raw_len = rd_u32(rh + 4);
        pay_len = rd_u32(rh + 8);
        raw_crc = rd_u32(rh + 12);
        pay_crc = rd_u32(rh + 16);

        if (kind == REC_END) {
            uint64_t want = (uint64_t)raw_len | ((uint64_t)pay_len << 32);
            uint8_t extra = 0;
            int er;
            if (want != total || raw_crc != stream_crc || pay_crc != 0u) {
                rc = CLS_ERROR_BAD_COMPRESSED_DATA;
                goto done;
            }
            er = cb(inst, CLS_PARTIAL_READ, &extra, 1);
            if (er == CLS_ERROR_NOT_IMPLEMENTED)
                er = cb(inst, CLS_FULL_READ, &extra, 1);
            if (er < 0)
                rc = er;
            else if (er != 0)
                rc = CLS_ERROR_BAD_COMPRESSED_DATA;
            else
                rc = CLS_OK;
            goto done;
        }

        if (raw_len == 0u || raw_len > MAX_BLOCK) {
            rc = CLS_ERROR_BAD_COMPRESSED_DATA;
            goto done;
        }
        if (kind == REC_RAW) {
            if (pay_len != raw_len || pay_crc != raw_crc) {
                rc = CLS_ERROR_BAD_COMPRESSED_DATA;
                goto done;
            }
        } else if (kind == REC_M77) {
            /* Encoder always falls back to REC_RAW unless 8 <= pay_len < raw_len. */
            if (pay_len < 8u || pay_len >= raw_len) {
                rc = CLS_ERROR_BAD_COMPRESSED_DATA;
                goto done;
            }
        } else {
            rc = CLS_ERROR_BAD_COMPRESSED_DATA;
            goto done;
        }

        rc = read_payload_incremental(cb, inst, pay_len, &pay, &pay_cap);
        if (rc != CLS_OK)
            goto done;
        if (cls_crc32_ieee(0u, pay, (size_t)pay_len) != pay_crc) {
            rc = CLS_ERROR_BAD_COMPRESSED_DATA;
            goto done;
        }

        if (kind == REC_RAW) {
            rc = cls_write_all(cb, inst, pay, (size_t)raw_len);
            if (rc != CLS_OK)
                goto done;
        } else {
            uint64_t dec_sz = misa77_decompressed_size(pay);
            uint64_t out_need, got;
            if (dec_sz != (uint64_t)raw_len) {
                rc = CLS_ERROR_BAD_COMPRESSED_DATA;
                goto done;
            }
            out_need = misa77_decompressed_buffer_bound(dec_sz);
            if (out_need < (uint64_t)raw_len || out_need > (uint64_t)SIZE_MAX) {
                rc = CLS_ERROR_BAD_COMPRESSED_DATA;
                goto done;
            }
            if ((size_t)out_need > out_cap) {
                uint8_t *nb = (uint8_t *)realloc(out, (size_t)out_need);
                if (!nb) {
                    rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
                    goto done;
                }
                out = nb;
                out_cap = (size_t)out_need;
            }
            got = misa77_decompress(pay, (uint64_t)pay_len, out, out_need);
            if (got != (uint64_t)raw_len ||
                cls_crc32_ieee(0u, out, (size_t)raw_len) != raw_crc) {
                rc = CLS_ERROR_BAD_COMPRESSED_DATA;
                goto done;
            }
            rc = cls_write_all(cb, inst, out, (size_t)raw_len);
            if (rc != CLS_OK)
                goto done;
        }

        stream_crc = cls_crc32_combine(stream_crc, raw_crc, (uint64_t)raw_len);
        total += (uint64_t)raw_len;
    }

done:
    free(out);
    free(pay);
    return rc;
}

CLS_EXPORT int __cdecl ClsMain(int operation, CLS_CALLBACK callback, void *instance)
{
    M77Opts o;
    int rc;

    if (!callback)
        return CLS_ERROR_GENERAL;

    if (operation == CLS_INIT) {
        int r = callback(instance, CLS_ID, (void *)M77_CLS_ID, 0);
        if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
            return r;
        r = callback(instance, CLS_VERSION, (void *)M77_CLS_VERSION, 0);
        (void)callback(instance, CLS_DESC, (void *)"misa77 fast-decode LZ77 compressor (v0.9.1)", 0);
        (void)callback(instance, CLS_HELP, (void *)"Usage: -mmisa77[:l=1..6|11..13][:b=64k..64m]  (default l=3, b=4m)", 0);
        if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
            return r;
        r = callback(instance, CLS_THREAD_SAFE, NULL, 1);
        if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
            return r;
        r = callback(instance, CLS_STREAM_MODE, NULL, M771_STREAM_MODE);
        if (r == CLS_ERROR_NOT_IMPLEMENTED)
            return CLS_OK;
        return (r < 0) ? r : CLS_OK;
    }
    if (operation == CLS_DONE || operation == CLS_FLUSH)
        return CLS_OK;
    if (operation == CLS_PROBE)
        return CLS_ERROR_NOT_IMPLEMENTED;
    if (operation == CLS_PREPARE_METHOD) {
        rc = load_opts(callback, instance, &o);
        if (rc != CLS_OK)
            return rc;
        return publish_method(callback, instance, &o);
    }
    if (operation == CLS_COMPRESS) {
        rc = load_opts(callback, instance, &o);
        if (rc != CLS_OK)
            return rc;
        return compress_stream(callback, instance, &o);
    }
    if (operation == CLS_DECOMPRESS)
        return decompress_stream(callback, instance);
    return CLS_ERROR_NOT_IMPLEMENTED;
}

