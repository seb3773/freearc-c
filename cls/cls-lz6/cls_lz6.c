/*
 * cls_lz6.c — FreeArc-c CLS v0.11 plugin "lz6" wrapping YadeWira/lz6 v2.5.0.
 *
 * Library-only: vendor/lz6 (MIT + BSD-2-Clause). No GPL programs/ sources.
 * Hardened LZ61 v1 container, CRC-32 before decode, trickle I/O, thread-safe.
 *
 * C99. No stdout/stderr. CLS_THREAD_SAFE = 1. No internal worker threads.
 */

#include "cls.h"
#include "lz6frame.h"
#include "entropy/lz6seq.h"

#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define CLS_EXPORT __declspec(dllexport)
#else
#include <pthread.h>
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define LZ6_CLS_ID       "lz6"
#define LZ6_CLS_VERSION  "2.5.0"

#define MIN_BLOCK        (64u * 1024u)
#define MAX_BLOCK        (64u * 1024u * 1024u)
#define DEF_BLOCK        (16u * 1024u * 1024u)
#define HC2_MAX_BLOCK    (16u * 1024u * 1024u)
#define MIN_MAXOUT       (64u * 1024u)
#define MAX_MAXOUT       (512u * 1024u * 1024u)
#define DEF_MAXOUT       (256u * 1024u * 1024u)
#define HARD_REC_CAP     (256u * 1024u * 1024u)
#define IO_SLICE         (256u * 1024u)

#define LZ61_VERSION     1u
#define REC_RAW          1u
#define REC_LZ6          2u
#define REC_END          0xFFu

#define MODE_LZ          0
#define MODE_SEQ         1
#define MODE_HC2         2

#define DEF_MODE         MODE_SEQ
#define DEF_LEVEL        13
#define DEF_CKSUM        0
#define DEF_VERIFY       1

typedef struct Lz6Opts {
    int mode;
    int level;
    uint32_t block;
    uint32_t maxout;
    LZ6F_blockSizeID_t bsid;
    uint32_t bs_bytes;
    int bs_explicit;
    int cksum;
    int verify;
} Lz6Opts;

/* -------------------------------------------------------------------------- */
/* Thread-safe LZ6_seq_init                                                   */
/* -------------------------------------------------------------------------- */

#ifdef _WIN32
static INIT_ONCE g_seq_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK seq_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)param;
    (void)ctx;
    LZ6_seq_init();
    return TRUE;
}

static void seq_init_once(void)
{
    InitOnceExecuteOnce(&g_seq_once, seq_init_cb, NULL, NULL);
}
#else
static pthread_once_t g_seq_once = PTHREAD_ONCE_INIT;

static void seq_init_cb(void)
{
    LZ6_seq_init();
}

static void seq_init_once(void)
{
    pthread_once(&g_seq_once, seq_init_cb);
}
#endif

#include "../cls_crc32.h"

/* -------------------------------------------------------------------------- */
/* CRC-32 IEEE 802.3 (slicing-by-8)                                           */
/* -------------------------------------------------------------------------- */

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n)
{
    return cls_crc32_acc(crc, p, n);
}

static uint32_t crc32_buf(const uint8_t *p, size_t n)
{
    return crc32_update(0xFFFFFFFFu, p, n) ^ 0xFFFFFFFFu;
}

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8);
}

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

static void wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* -------------------------------------------------------------------------- */
/* I/O: trickle-safe, exact propagation of negative callback codes            */
/* -------------------------------------------------------------------------- */

static int io_write_full(CLS_CALLBACK cb, void *inst, const uint8_t *buf, int n)
{
    int off = 0;
    if (n < 0)
        return CLS_ERROR_WRITE;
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

static int io_write_all(CLS_CALLBACK cb, void *inst, const uint8_t *buf, size_t len)
{
    size_t off = 0;
    while (off < len) {
        size_t chunk = len - off;
        int r;
        if (chunk > (size_t)IO_SLICE)
            chunk = (size_t)IO_SLICE;
        r = io_write_full(cb, inst, buf + off, (int)chunk);
        if (r < 0)
            return r;
        off += chunk;
    }
    return CLS_OK;
}

/* Read exactly n bytes. EOF before n -> CLS_ERROR_BAD_COMPRESSED_DATA.
 * Negative callback codes are returned unchanged. */
static int io_read_exact_incremental(CLS_CALLBACK cb, void *inst,
                                     uint8_t **buf_out, size_t n)
{
    size_t cap = (n < 65536u) ? n : 65536u;
    uint8_t *buf;
    size_t got = 0;

    if (cap == 0) {
        *buf_out = NULL;
        return CLS_OK;
    }
    buf = (uint8_t *)malloc(cap);
    if (!buf)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;

    while (got < n) {
        size_t want, space;
        int r;
        if (got == cap) {
            size_t ncap = (cap > n / 2u) ? n : cap * 2u;
            uint8_t *nb = (uint8_t *)realloc(buf, ncap);
            if (!nb) {
                free(buf);
                return CLS_ERROR_NOT_ENOUGH_MEMORY;
            }
            buf = nb;
            cap = ncap;
        }
        want = n - got;
        space = cap - got;
        if (want > space)
            want = space;
        if (want > 65536u)
            want = 65536u;
        r = cb(inst, CLS_PARTIAL_READ, buf + got, (int)want);
        if (r == CLS_ERROR_NOT_IMPLEMENTED)
            r = cb(inst, CLS_FULL_READ, buf + got, (int)want);
        if (r < 0) {
            free(buf);
            return r;
        }
        if (r == 0) {
            free(buf);
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
        if ((size_t)r > want) {
            free(buf);
            return CLS_ERROR_READ;
        }
        got += (size_t)r;
    }
    *buf_out = buf;
    return CLS_OK;
}

static int io_read_exact(CLS_CALLBACK cb, void *inst, uint8_t *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        size_t want = n - got;
        int r;
        if (want > (size_t)IO_SLICE)
            want = (size_t)IO_SLICE;
        r = cb(inst, CLS_FULL_READ, buf + got, (int)want);
        if (r < 0)
            return r;
        if (r == 0)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        if ((size_t)r > want)
            return CLS_ERROR_READ;
        got += (size_t)r;
    }
    return CLS_OK;
}

/* Read up to n bytes of uncompressed input. Returns bytes (0 = EOF) or <0. */
static int io_read_upto(CLS_CALLBACK cb, void *inst, uint8_t *buf, size_t n)
{
    size_t got = 0;
    while (got < n) {
        size_t want = n - got;
        int r;
        if (want > (size_t)IO_SLICE)
            want = (size_t)IO_SLICE;
        r = cb(inst, CLS_FULL_READ, buf + got, (int)want);
        if (r < 0)
            return r;
        if (r == 0)
            break;
        if ((size_t)r > want)
            return CLS_ERROR_READ;
        got += (size_t)r;
    }
    if (got > (size_t)INT_MAX)
        return CLS_ERROR_GENERAL;
    return (int)got;
}

/* -------------------------------------------------------------------------- */
/* Option parsing                                                             */
/* -------------------------------------------------------------------------- */

static void opts_default(Lz6Opts *o)
{
    o->mode = DEF_MODE;
    o->level = DEF_LEVEL;
    o->block = DEF_BLOCK;
    o->maxout = DEF_MAXOUT;
    o->bsid = LZ6F_max16MB;
    o->bs_bytes = DEF_BLOCK;
    o->bs_explicit = 0;
    o->cksum = DEF_CKSUM;
    o->verify = DEF_VERIFY;
}

static int parse_u64(const char *s, uint64_t *out)
{
    uint64_t v = 0;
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
    if (*p != '\0')
        return 0;
    *out = v;
    return 1;
}

static int parse_size(const char *s, uint64_t *out)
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

static int is_pow2_u64(uint64_t v)
{
    return v != 0 && (v & (v - 1ULL)) == 0;
}

static int block_size_ok(uint64_t v)
{
    if (v < (uint64_t)MIN_BLOCK || v > (uint64_t)MAX_BLOCK)
        return 0;
    if (is_pow2_u64(v))
        return 1;
    if ((v % (64ULL * 1024ULL)) == 0)
        return 1;
    return 0;
}

static LZ6F_blockSizeID_t bsid_from_bytes(uint32_t b)
{
    if (b <= 64u * 1024u)
        return LZ6F_max64KB;
    if (b <= 256u * 1024u)
        return LZ6F_max256KB;
    if (b <= 1u * 1024u * 1024u)
        return LZ6F_max1MB;
    if (b <= 4u * 1024u * 1024u)
        return LZ6F_max4MB;
    if (b <= 16u * 1024u * 1024u)
        return LZ6F_max16MB;
    return LZ6F_max64MB;
}

static int parse_bs_token(const char *s, uint32_t *bytes, LZ6F_blockSizeID_t *id)
{
    uint64_t v;
    if (!parse_size(s, &v))
        return 0;
    if (v == 64ULL * 1024ULL) {
        *bytes = 64u * 1024u;
        *id = LZ6F_max64KB;
        return 1;
    }
    if (v == 256ULL * 1024ULL) {
        *bytes = 256u * 1024u;
        *id = LZ6F_max256KB;
        return 1;
    }
    if (v == 1ULL * 1024ULL * 1024ULL) {
        *bytes = 1u * 1024u * 1024u;
        *id = LZ6F_max1MB;
        return 1;
    }
    if (v == 4ULL * 1024ULL * 1024ULL) {
        *bytes = 4u * 1024u * 1024u;
        *id = LZ6F_max4MB;
        return 1;
    }
    if (v == 16ULL * 1024ULL * 1024ULL) {
        *bytes = 16u * 1024u * 1024u;
        *id = LZ6F_max16MB;
        return 1;
    }
    if (v == 64ULL * 1024ULL * 1024ULL) {
        *bytes = 64u * 1024u * 1024u;
        *id = LZ6F_max64MB;
        return 1;
    }
    return 0;
}

static int parse_level_token(const char *s, int *out)
{
    const char *p = s;
    int neg = 0;
    long v = 0;
    if (!s || !*s)
        return 0;
    if (*p == '-') {
        neg = 1;
        p++;
    }
    if (*p < '0' || *p > '9')
        return 0;
    while (*p >= '0' && *p <= '9') {
        v = v * 10 + (*p - '0');
        if (v > 1000)
            return 0;
        p++;
    }
    if (*p != '\0')
        return 0;
    if (neg)
        v = -v;
    *out = (int)v;
    return 1;
}

static int level_ok_for_mode(int mode, int level)
{
    if (mode == MODE_SEQ)
        return (level == -2 || level == -1 || (level >= 1 && level <= 15));
    if (mode == MODE_HC2)
        return (level >= 1 && level <= 15);
    if (mode == MODE_LZ)
        return (level >= 0 && level <= 15);
    return 0;
}

static int parse_opts(const char *param_str, Lz6Opts *o)
{
    char copy[CLS_MAX_PARAMSTR_SIZE];
    char *p;
    unsigned seen_mode = 0, seen_l = 0, seen_b = 0, seen_bs = 0;
    unsigned seen_ck = 0, seen_mo = 0, seen_vf = 0;
    size_t plen;

    opts_default(o);
    if (!param_str)
        return 1;
    plen = strlen(param_str);
    if (plen >= sizeof(copy))
        return 0;
    memcpy(copy, param_str, plen + 1);
    p = copy;
    if (*p == '\0')
        goto finalize;

    for (;;) {
        char *tok = p;
        char *eq;
        char *key;
        char *val;
        int last;

        if (*p == '\0' || *p == ':')
            return 0;
        while (*p && *p != ':')
            p++;
        last = (*p == '\0');
        if (*p == ':') {
            *p = '\0';
            p++;
            if (*p == '\0')
                return 0; /* trailing ':' */
        }

        if (tok[0] == '\0')
            return 0;
        eq = strchr(tok, '=');
        if (!eq || eq == tok || eq[1] == '\0')
            return 0;
        *eq = '\0';
        key = tok;
        val = eq + 1;

        if (strcmp(key, "mode") == 0) {
            if (seen_mode)
                return 0;
            seen_mode = 1;
            if (strcmp(val, "seq") == 0)
                o->mode = MODE_SEQ;
            else if (strcmp(val, "hc2") == 0)
                o->mode = MODE_HC2;
            else if (strcmp(val, "lz") == 0)
                o->mode = MODE_LZ;
            else
                return 0;
        } else if (strcmp(key, "l") == 0) {
            int lv;
            if (seen_l)
                return 0;
            seen_l = 1;
            if (!parse_level_token(val, &lv))
                return 0;
            o->level = lv;
        } else if (strcmp(key, "b") == 0) {
            uint64_t v;
            if (seen_b)
                return 0;
            seen_b = 1;
            if (!parse_size(val, &v) || !block_size_ok(v))
                return 0;
            o->block = (uint32_t)v;
        } else if (strcmp(key, "bs") == 0) {
            if (seen_bs)
                return 0;
            seen_bs = 1;
            if (!parse_bs_token(val, &o->bs_bytes, &o->bsid))
                return 0;
            o->bs_explicit = 1;
        } else if (strcmp(key, "cksum") == 0) {
            uint64_t v;
            if (seen_ck)
                return 0;
            seen_ck = 1;
            if (!parse_u64(val, &v) || v > 1)
                return 0;
            o->cksum = (int)v;
        } else if (strcmp(key, "maxout") == 0) {
            uint64_t v;
            if (seen_mo)
                return 0;
            seen_mo = 1;
            if (!parse_size(val, &v) || v < (uint64_t)MIN_MAXOUT || v > (uint64_t)MAX_MAXOUT)
                return 0;
            o->maxout = (uint32_t)v;
        } else if (strcmp(key, "verify") == 0) {
            uint64_t v;
            if (seen_vf)
                return 0;
            seen_vf = 1;
            if (!parse_u64(val, &v) || v > 1)
                return 0;
            o->verify = (int)v;
        } else {
            return 0;
        }

        if (last)
            break;
    }

finalize:
    if (!level_ok_for_mode(o->mode, o->level))
        return 0;
    if (o->block > o->maxout)
        return 0;
    if (o->mode == MODE_HC2) {
        if (o->block > HC2_MAX_BLOCK)
            return 0;
        if (o->bs_explicit && o->bs_bytes > HC2_MAX_BLOCK)
            return 0;
    }
    if (!o->bs_explicit) {
        o->bsid = bsid_from_bytes(o->block);
        if (o->block <= 64u * 1024u)
            o->bs_bytes = 64u * 1024u;
        else if (o->block <= 256u * 1024u)
            o->bs_bytes = 256u * 1024u;
        else if (o->block <= 1u * 1024u * 1024u)
            o->bs_bytes = 1u * 1024u * 1024u;
        else if (o->block <= 4u * 1024u * 1024u)
            o->bs_bytes = 4u * 1024u * 1024u;
        else if (o->block <= 16u * 1024u * 1024u)
            o->bs_bytes = 16u * 1024u * 1024u;
        else
            o->bs_bytes = 64u * 1024u * 1024u;
        if (o->mode == MODE_HC2 && o->bs_bytes > HC2_MAX_BLOCK) {
            o->bs_bytes = HC2_MAX_BLOCK;
            o->bsid = LZ6F_max16MB;
        }
    }
    return 1;
}

static int load_opts(CLS_CALLBACK cb, void *inst, Lz6Opts *o)
{
    char params[CLS_MAX_PARAMSTR_SIZE];
    int r;
    memset(params, 0, sizeof(params));
    r = cb(inst, CLS_GET_PARAMSTR, params, (int)sizeof(params));
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;
    params[sizeof(params) - 1] = '\0';
    if (!parse_opts(params, o))
        return CLS_ERROR_INVALID_COMPRESSOR;
    return CLS_OK;
}

static void fmt_size(char *dst, size_t cap, uint32_t b)
{
    if ((b % (1024u * 1024u)) == 0)
        snprintf(dst, cap, "%um", (unsigned)(b / (1024u * 1024u)));
    else if ((b % 1024u) == 0)
        snprintf(dst, cap, "%uk", (unsigned)(b / 1024u));
    else
        snprintf(dst, cap, "%u", (unsigned)b);
}

static const char *mode_name(int mode)
{
    if (mode == MODE_HC2)
        return "hc2";
    if (mode == MODE_LZ)
        return "lz";
    return "seq";
}

static int clamp_int_u64(uint64_t v)
{
    if (v > (uint64_t)INT_MAX)
        return INT_MAX;
    return (int)v;
}

static uint64_t mem_seq(uint32_t block, int level)
{
    /* Conservative figures derived from lz6 CLI measurements (16 MiB / 64 MiB). */
    uint64_t mib;
    int wide = (block > 16u * 1024u * 1024u);
    if (level <= 6)
        mib = wide ? 513ULL : 152ULL;
    else if (level <= 11)
        mib = wide ? 847ULL : 319ULL;
    else if (level <= 13)
        mib = wide ? 962ULL : 347ULL;
    else
        mib = wide ? 982ULL : 381ULL;
    return mib * 1024ULL * 1024ULL + (uint64_t)block * 2ULL + 16ULL * 1024ULL * 1024ULL;
}

static uint64_t mem_hc2(int level)
{
    uint64_t mib;
    if (level <= 7)
        mib = 42ULL;
    else if (level == 8)
        mib = 70ULL;
    else if (level <= 12)
        mib = 78ULL;
    else if (level == 13)
        mib = 174ULL;
    else
        mib = 182ULL;
    return mib * 1024ULL * 1024ULL + 32ULL * 1024ULL * 1024ULL;
}

static int publish_method(CLS_CALLBACK cb, void *inst, const Lz6Opts *o)
{
    char canon[192], sb[24], sbs[24], smo[24];
    uint64_t mem, dmem;
    int r;

    fmt_size(sb, sizeof(sb), o->block);
    fmt_size(sbs, sizeof(sbs), o->bs_bytes);
    fmt_size(smo, sizeof(smo), o->maxout);
    snprintf(canon, sizeof(canon),
             "mode=%s:l=%d:b=%s:bs=%s:cksum=%d:maxout=%s:verify=%d",
             mode_name(o->mode), o->level, sb, sbs, o->cksum, smo, o->verify);
    r = cb(inst, CLS_SET_PARAMSTR, canon, (int)strlen(canon) + 1);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;

    if (o->mode == MODE_SEQ)
        mem = mem_seq(o->block, o->level);
    else if (o->mode == MODE_HC2)
        mem = mem_hc2(o->level) + (uint64_t)o->block * 2ULL;
    else
        mem = (uint64_t)o->block * 2ULL + 16ULL * 1024ULL * 1024ULL;

    dmem = (uint64_t)o->block * 2ULL + 16ULL * 1024ULL * 1024ULL;

    cb(inst, CLS_BLOCK, NULL, clamp_int_u64(o->block));
    cb(inst, CLS_MEMORY, NULL, clamp_int_u64(mem));
    cb(inst, CLS_DECOMPRESSION_MEMORY, NULL, clamp_int_u64(dmem));
    cb(inst, CLS_EXPAND_DATA, NULL, 1);
    cb(inst, CLS_DECOMPRESSOR_VERSION, NULL, 11);
    return CLS_OK;
}

/* -------------------------------------------------------------------------- */
/* LZ61 framing                                                               */
/* -------------------------------------------------------------------------- */

static int write_stream_header(CLS_CALLBACK cb, void *inst)
{
    uint8_t h[12];
    memcpy(h, "LZ61", 4);
    wr_u16(h + 4, (uint16_t)LZ61_VERSION);
    wr_u16(h + 6, 0);
    wr_u32(h + 8, crc32_buf(h, 8));
    return io_write_all(cb, inst, h, 12);
}

static int write_record_header(CLS_CALLBACK cb, void *inst, uint8_t kind,
                               uint8_t codec_flags, uint32_t raw_len,
                               uint32_t pay_len, uint32_t raw_crc, uint32_t pay_crc)
{
    uint8_t h[20];
    h[0] = kind;
    h[1] = codec_flags;
    wr_u16(h + 2, 0);
    wr_u32(h + 4, raw_len);
    wr_u32(h + 8, pay_len);
    wr_u32(h + 12, raw_crc);
    wr_u32(h + 16, pay_crc);
    return io_write_all(cb, inst, h, 20);
}

static uint8_t mode_flag(int mode)
{
    if (mode == MODE_SEQ)
        return 1;
    if (mode == MODE_HC2)
        return 2;
    return 0;
}

static void fill_prefs(LZ6F_preferences_t *prefs, const Lz6Opts *o, uint32_t raw_len)
{
    memset(prefs, 0, sizeof(*prefs));
    prefs->frameInfo.blockSizeID = o->bsid;
    prefs->frameInfo.blockMode = LZ6F_blockIndependent;
    prefs->frameInfo.contentChecksumFlag =
        o->cksum ? LZ6F_contentChecksumEnabled : LZ6F_noContentChecksum;
    prefs->frameInfo.contentSize = (unsigned long long)raw_len;
    if (o->mode == MODE_SEQ)
        prefs->frameInfo.blockCodec = LZ6F_blockCodec_seq;
    else if (o->mode == MODE_HC2)
        prefs->frameInfo.blockCodec = LZ6F_blockCodec_hc2;
    else
        prefs->frameInfo.blockCodec = LZ6F_blockCodec_lz;
    prefs->compressionLevel = o->level;
}

static int compress_chunk(CLS_CALLBACK cb, void *inst, const Lz6Opts *o,
                          const uint8_t *raw, uint32_t raw_len)
{
    LZ6F_preferences_t prefs;
    size_t bound, csize;
    uint8_t *comp = NULL;
    uint32_t raw_crc, pay_crc;
    int rc;

    if (raw_len == 0 || raw_len > o->maxout || raw_len > HARD_REC_CAP)
        return CLS_ERROR_BAD_COMPRESSED_DATA;

    raw_crc = crc32_buf(raw, raw_len);
    fill_prefs(&prefs, o, raw_len);
    bound = LZ6F_compressFrameBound((size_t)raw_len, &prefs);
    if (bound != 0 && bound <= (size_t)HARD_REC_CAP + 1024u * 1024u) {
        comp = (uint8_t *)malloc(bound);
        if (!comp)
            return CLS_ERROR_NOT_ENOUGH_MEMORY;
        csize = LZ6F_compressFrame(comp, bound, raw, (size_t)raw_len, &prefs);
        if (!LZ6F_isError(csize) && csize < (size_t)raw_len && csize <= (size_t)o->maxout) {
            pay_crc = crc32_buf(comp, csize);
            rc = write_record_header(cb, inst, REC_LZ6, mode_flag(o->mode),
                                     raw_len, (uint32_t)csize, raw_crc, pay_crc);
            if (rc == CLS_OK)
                rc = io_write_all(cb, inst, comp, csize);
            free(comp);
            return rc;
        }
        free(comp);
        comp = NULL;
    }

    pay_crc = raw_crc;
    rc = write_record_header(cb, inst, REC_RAW, 0, raw_len, raw_len, raw_crc, pay_crc);
    if (rc != CLS_OK)
        return rc;
    return io_write_all(cb, inst, raw, raw_len);
}

static int compress_stream(CLS_CALLBACK cb, void *inst, const Lz6Opts *o)
{
    uint8_t *chunk;
    int rc;

    seq_init_once();
    chunk = (uint8_t *)malloc(o->block);
    if (!chunk)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;

    rc = write_stream_header(cb, inst);
    if (rc != CLS_OK) {
        free(chunk);
        return rc;
    }

    for (;;) {
        int n = io_read_upto(cb, inst, chunk, o->block);
        if (n < 0) {
            free(chunk);
            return n;
        }
        if (n == 0)
            break;
        rc = compress_chunk(cb, inst, o, chunk, (uint32_t)n);
        if (rc != CLS_OK) {
            free(chunk);
            return rc;
        }
    }
    free(chunk);
    return write_record_header(cb, inst, REC_END, 0, 0, 0, 0, 0);
}

static int rec_limits_ok(uint32_t raw_len, uint32_t pay_len, const Lz6Opts *o)
{
    if (raw_len > o->maxout || pay_len > o->maxout)
        return 0;
    if (raw_len > HARD_REC_CAP || pay_len > HARD_REC_CAP)
        return 0;
    return 1;
}

static int decode_raw_record(CLS_CALLBACK cb, void *inst, const Lz6Opts *o,
                             uint32_t raw_len, uint32_t pay_len,
                             uint32_t raw_crc, uint32_t pay_crc)
{
    uint8_t *buf;
    uint32_t crc;
    int rc;

    if (raw_len == 0 || raw_len != pay_len || raw_crc != pay_crc)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (!rec_limits_ok(raw_len, pay_len, o))
        return CLS_ERROR_BAD_COMPRESSED_DATA;

    rc = io_read_exact_incremental(cb, inst, &buf, raw_len);
    if (rc != CLS_OK)
        return rc;
    crc = crc32_buf(buf, raw_len);
    if (crc != raw_crc) {
        free(buf);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    rc = io_write_all(cb, inst, buf, raw_len);
    free(buf);
    return rc;
}

static int decode_lz6_record(CLS_CALLBACK cb, void *inst, const Lz6Opts *o,
                             uint32_t raw_len, uint32_t pay_len,
                             uint32_t raw_crc, uint32_t pay_crc)
{
    uint8_t *pay = NULL;
    uint8_t *raw = NULL;
    uint32_t crc;
    int rc;
    LZ6F_decompressionContext_t dctx = NULL;
    size_t src_pos, dst_pos;
    LZ6F_errorCode_t cerr;

    if (raw_len == 0 || pay_len == 0)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (!rec_limits_ok(raw_len, pay_len, o))
        return CLS_ERROR_BAD_COMPRESSED_DATA;

    /* Read payload incrementally and verify pay_crc BEFORE any LZ6 decode
     * or raw allocation, so forged headers cannot force a 256 MiB malloc. */
    rc = io_read_exact_incremental(cb, inst, &pay, pay_len);
    if (rc != CLS_OK)
        return rc;
    crc = crc32_buf(pay, pay_len);
    if (crc != pay_crc) {
        free(pay);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    }

    raw = (uint8_t *)malloc(raw_len);
    if (!raw) {
        free(pay);
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }

    seq_init_once();
    cerr = LZ6F_createDecompressionContext(&dctx, LZ6F_VERSION);
    if (LZ6F_isError(cerr) || dctx == NULL) {
        free(pay);
        free(raw);
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
    }

    src_pos = 0;
    dst_pos = 0;
    for (;;) {
        size_t src_sz = (size_t)pay_len - src_pos;
        size_t dst_sz = (size_t)raw_len - dst_pos;
        size_t hint;
        if (dst_sz == 0 && src_sz == 0)
            break;
        hint = LZ6F_decompress(dctx, raw + dst_pos, &dst_sz,
                               pay + src_pos, &src_sz, NULL);
        if (LZ6F_isError(hint)) {
            LZ6F_freeDecompressionContext(dctx);
            free(pay);
            free(raw);
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
        src_pos += src_sz;
        dst_pos += dst_sz;
        if (hint == 0)
            break;
        if (src_sz == 0 && dst_sz == 0) {
            LZ6F_freeDecompressionContext(dctx);
            free(pay);
            free(raw);
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
        if (dst_pos > (size_t)raw_len || src_pos > (size_t)pay_len) {
            LZ6F_freeDecompressionContext(dctx);
            free(pay);
            free(raw);
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
    }
    LZ6F_freeDecompressionContext(dctx);
    free(pay);

    if (dst_pos != (size_t)raw_len || src_pos != (size_t)pay_len) {
        free(raw);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    crc = crc32_buf(raw, raw_len);
    if (crc != raw_crc) {
        free(raw);
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    }
    rc = io_write_all(cb, inst, raw, raw_len);
    free(raw);
    return rc;
}

static int decompress_stream(CLS_CALLBACK cb, void *inst, const Lz6Opts *o)
{
    uint8_t hdr[12];
    int rc;

    seq_init_once();
    rc = io_read_exact(cb, inst, hdr, 12);
    if (rc != CLS_OK)
        return rc;
    if (memcmp(hdr, "LZ61", 4) != 0)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (rd_u16(hdr + 4) != LZ61_VERSION)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (rd_u16(hdr + 6) != 0)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    if (rd_u32(hdr + 8) != crc32_buf(hdr, 8))
        return CLS_ERROR_BAD_COMPRESSED_DATA;

    for (;;) {
        uint8_t rh[20];
        uint8_t kind, codec_flags;
        uint16_t reserved;
        uint32_t raw_len, pay_len, raw_crc, pay_crc;

        rc = io_read_exact(cb, inst, rh, 20);
        if (rc != CLS_OK)
            return rc;
        kind = rh[0];
        codec_flags = rh[1];
        reserved = rd_u16(rh + 2);
        raw_len = rd_u32(rh + 4);
        pay_len = rd_u32(rh + 8);
        raw_crc = rd_u32(rh + 12);
        pay_crc = rd_u32(rh + 16);

        if (reserved != 0)
            return CLS_ERROR_BAD_COMPRESSED_DATA;

        if (kind == REC_END) {
            uint8_t extra;
            int er;
            if (codec_flags != 0 || raw_len != 0 || pay_len != 0 || raw_crc != 0 || pay_crc != 0)
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            er = cb(inst, CLS_FULL_READ, &extra, 1);
            if (er < 0)
                return er;
            if (er > 1)
                return CLS_ERROR_READ;
            if (er != 0)
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            return CLS_OK;
        }
        if (kind == REC_RAW) {
            if (codec_flags != 0)
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            rc = decode_raw_record(cb, inst, o, raw_len, pay_len, raw_crc, pay_crc);
            if (rc != CLS_OK)
                return rc;
        } else if (kind == REC_LZ6) {
            if ((codec_flags & (uint8_t)~0x03u) != 0)
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            rc = decode_lz6_record(cb, inst, o, raw_len, pay_len, raw_crc, pay_crc);
            if (rc != CLS_OK)
                return rc;
        } else {
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
    }
}

/* -------------------------------------------------------------------------- */
/* CLS entry                                                                  */
/* -------------------------------------------------------------------------- */

CLS_EXPORT int __cdecl ClsMain(int operation, CLS_CALLBACK callback, void *instance)
{
    Lz6Opts o;
    int rc;

    if (!callback)
        return CLS_ERROR_GENERAL;

    if (operation == CLS_INIT) {
        seq_init_once();
        callback(instance, CLS_ID, (void *)LZ6_CLS_ID, 0);
        callback(instance, CLS_VERSION, (void *)LZ6_CLS_VERSION, 0);
        (void)callback(instance, CLS_DESC, (void *)"LZ6 streaming lossless compressor", 0);
        (void)callback(instance, CLS_HELP, (void *)"Usage: -mlz6[:l=-2..15][:mode=seq|hc2|lz][:b=size][:maxout=size][:cksum=0|1][:verify=0|1]", 0);
        callback(instance, CLS_THREAD_SAFE, NULL, 1);
        rc = callback(instance, CLS_STREAM_MODE, NULL,
                      CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC);
        if (rc == CLS_ERROR_NOT_IMPLEMENTED)
            return CLS_OK;
        if (rc < 0)
            return rc;
        return CLS_OK;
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
    if (operation == CLS_DECOMPRESS) {
        rc = load_opts(callback, instance, &o);
        if (rc != CLS_OK)
            return rc;
        return decompress_stream(callback, instance, &o);
    }
    return CLS_ERROR_NOT_IMPLEMENTED;
}
