/*
 * cls-mp12.c — FreeArc CLS v0.10 lossless MPEG-1/MPEG-2 Audio Layer I & II.
 *
 * The Layer I/II parser and context-mixed arithmetic coder are a C99 port of
 * the MIT-licensed PMPA engine (Copyright 2026 Yade Bravo / YadeWira):
 * pmpampeg.pas, pmpal12.pas, pmpamodel.pas, pmpaarith.pas, and the Layer I/II
 * path of pmpacodec.pas / pmpal3c.c. Layer III is not modelled.
 *
 * Mutable state lives in heap objects owned by the call. Lookup tables are
 * const. CLS_THREAD_SAFE = 1.
 */
#include "cls.h"

#define MP12_AMALGAM
#include "mp12_mpeg.c"
#include "mp12_codec.c"

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

#define MP12_VER 1u
#define MP12_F_RAW 0x01u
#define MP12_F_MODEL 0x02u
#define MP12_F_EOS 0x80u
#define MP12_MAX_BLOCK (64u * 1024u * 1024u)
#define MP12_MIN_BLOCK (64u * 1024u)
#define MP12_DEF_BLOCK (4u * 1024u * 1024u)

typedef struct mp12_opts {
    uint32_t block;
    int minrun;
    int verify;
    int force_raw;
} mp12_opts;

static uint32_t rd_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const uint8_t *p) {
    return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}

static void wr_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static void wr_u64(uint8_t *p, uint64_t v) {
    wr_u32(p, (uint32_t)v);
    wr_u32(p + 4, (uint32_t)(v >> 32));
}

#include "../cls_crc32.h"

static uint32_t crc32_acc(uint32_t crc, const uint8_t *p, size_t n) {
    return cls_crc32_acc(crc, p, n);
}

static uint32_t crc32_finish(uint32_t crc) { return crc ^ 0xFFFFFFFFu; }

static uint32_t crc32_of(const uint8_t *p, size_t n) { return crc32_finish(crc32_acc(0xFFFFFFFFu, p, n)); }

static int io_read(CLS_CALLBACK cb, void *inst, void *buf, int n) {
    int got = 0;
    uint8_t *p = (uint8_t *)buf;
    if (n < 0)
        return CLS_ERROR_READ;
    while (got < n) {
        int r = cb(inst, CLS_PARTIAL_READ, p + got, n - got);
        if (r < 0)
            return r;
        if (r == 0)
            break;
        if (r > n - got)
            return CLS_ERROR_READ;
        got += r;
    }
    return got;
}

static int io_exact(CLS_CALLBACK cb, void *inst, void *buf, int n) {
    int r = io_read(cb, inst, buf, n);
    if (r < 0)
        return r;
    if (r != n)
        return CLS_ERROR_BAD_COMPRESSED_DATA;
    return CLS_OK;
}

static int io_read_exact_incremental(CLS_CALLBACK cb, void *inst, uint8_t **out,
                                     uint32_t want) {
    static const uint32_t kInitCap = 64u * 1024u;
    static const uint32_t kSlice = 256u * 1024u;
    uint32_t cap = (want < kInitCap) ? want : kInitCap;
    uint8_t *buf = (uint8_t *)malloc(cap ? cap : 1u);
    uint32_t total = 0;
    if (!buf)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
    while (total < want) {
        uint32_t req;
        int r;
        if (total == cap) {
            uint32_t next_cap = (cap > want / 2u) ? want : (cap * 2u);
            uint8_t *nb = (uint8_t *)realloc(buf, next_cap);
            if (!nb) {
                free(buf);
                return CLS_ERROR_NOT_ENOUGH_MEMORY;
            }
            buf = nb;
            cap = next_cap;
        }
        req = cap - total;
        if (req > kSlice)
            req = kSlice;
        r = cb(inst, CLS_PARTIAL_READ, buf + total, (int)req);
        if (r == CLS_ERROR_NOT_IMPLEMENTED)
            r = cb(inst, CLS_FULL_READ, buf + total, (int)req);
        if (r < 0) {
            free(buf);
            return r;
        }
        if (r == 0) {
            free(buf);
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
        if ((uint32_t)r > req) {
            free(buf);
            return CLS_ERROR_READ;
        }
        total += (uint32_t)r;
    }
    *out = buf;
    return CLS_OK;
}

static int io_write(CLS_CALLBACK cb, void *inst, const void *buf, int n) {
    int off = 0;
    const uint8_t *p = (const uint8_t *)buf;
    if (n < 0)
        return CLS_ERROR_WRITE;
    while (off < n) {
        int r = cb(inst, CLS_FULL_WRITE, (void *)(p + off), n - off);
        if (r < 0)
            return r;
        if (r == 0 || r > n - off)
            return CLS_ERROR_WRITE;
        off += r;
    }
    return CLS_OK;
}

static int parse_size(const char *s, uint32_t lo, uint32_t hi, uint32_t *out) {
    char *end = NULL;
    unsigned long long v, bytes;
    if (!s || !isdigit((unsigned char)s[0]))
        return 0;
    errno = 0;
    v = strtoull(s, &end, 10);
    if (end == s || errno == ERANGE)
        return 0;
    bytes = v;
    if (*end == 'k') {
        end++;
        if (*end == 'b')
            end++;
        if (*end || bytes > (unsigned long long)hi / 1024ull)
            return 0;
        bytes *= 1024ull;
    } else if (*end == 'm') {
        end++;
        if (*end == 'b')
            end++;
        if (*end || bytes > (unsigned long long)hi / (1024ull * 1024ull))
            return 0;
        bytes *= 1024ull * 1024ull;
    } else if (*end == 'b') {
        end++;
        if (*end)
            return 0;
    } else if (*end != '\0') {
        return 0;
    }
    if (bytes < lo || bytes > hi)
        return 0;
    *out = (uint32_t)bytes;
    return 1;
}

static int parse_span(const char *s, uint32_t lo, uint32_t hi, uint32_t *out) {
    char *end = NULL;
    unsigned long v;
    if (!s || !isdigit((unsigned char)s[0]))
        return 0;
    errno = 0;
    v = strtoul(s, &end, 10);
    if (end == s || *end || errno == ERANGE || v < lo || v > hi)
        return 0;
    *out = (uint32_t)v;
    return 1;
}

static void opts_default(mp12_opts *o) {
    o->block = MP12_DEF_BLOCK;
    o->minrun = 3;
    o->verify = 1;
    o->force_raw = 0;
}

static int parse_opts(const char *param, mp12_opts *o) {
    char copy[CLS_MAX_PARAMSTR_SIZE];
    char *p;
    size_t plen;
    opts_default(o);
    if (!param || !param[0])
        return 1;
    plen = strlen(param);
    if (plen >= sizeof copy)
        return 0;
    memcpy(copy, param, plen + 1);
    for (p = copy; *p; p++)
        *p = (char)tolower((unsigned char)*p);
    p = copy;
    while (*p) {
        char *tok;
        uint32_t u = 0;
        while (*p == ':' || *p == ' ' || *p == '\t' || *p == ',')
            p++;
        if (!*p)
            break;
        tok = p;
        while (*p && *p != ':' && *p != ' ' && *p != '\t' && *p != ',')
            p++;
        if (*p)
            *p++ = '\0';
        if (tok[0] == '\0' || strcmp(tok, "mp12") == 0 || strcmp(tok, "cls-mp12") == 0)
            continue;
        if (strncmp(tok, "b=", 2) == 0 || strncmp(tok, "block=", 6) == 0) {
            const char *sv = strchr(tok, '=') + 1;
            if (!parse_size(sv, MP12_MIN_BLOCK, MP12_MAX_BLOCK, &o->block))
                return 0;
        } else if (strncmp(tok, "minrun=", 7) == 0) {
            if (!parse_span(tok + 7, 1, 16, &u))
                return 0;
            o->minrun = (int)u;
        } else if (strncmp(tok, "verify=", 7) == 0) {
            if (!parse_span(tok + 7, 0, 1, &u))
                return 0;
            o->verify = (int)u;
        } else if (strncmp(tok, "raw=", 4) == 0) {
            if (!parse_span(tok + 4, 0, 1, &u))
                return 0;
            o->force_raw = (int)u;
        } else if (strcmp(tok, "passthru") == 0 || strcmp(tok, "passthrough") == 0) {
            o->force_raw = 1;
        } else {
            return 0;
        }
    }
    return 1;
}

static int load_opts(CLS_CALLBACK cb, void *inst, mp12_opts *o) {
    char params[CLS_MAX_PARAMSTR_SIZE];
    int gr;
    memset(params, 0, sizeof params);
    gr = cb(inst, CLS_GET_PARAMSTR, params, (int)sizeof params);
    if (gr < 0 && gr != CLS_ERROR_NOT_IMPLEMENTED)
        return gr;
    params[sizeof params - 1] = '\0';
    if (!parse_opts(params, o))
        return CLS_ERROR_INVALID_COMPRESSOR;
    return CLS_OK;
}

static void fmt_size(char *dst, size_t n, uint32_t b) {
    if (b % (1024u * 1024u) == 0)
        snprintf(dst, n, "%um", b / (1024u * 1024u));
    else if (b % 1024u == 0)
        snprintf(dst, n, "%uk", b / 1024u);
    else
        snprintf(dst, n, "%u", b);
}

static void publish_method(CLS_CALLBACK cb, void *inst, const mp12_opts *o) {
    char buf[CLS_MAX_PARAMSTR_SIZE];
    char sz[32];
    int rc;
    fmt_size(sz, sizeof sz, o->block);
    snprintf(buf, sizeof buf, "b=%s:minrun=%d:verify=%d%s", sz, o->minrun, o->verify,
             o->force_raw ? ":raw=1" : "");
    rc = cb(inst, CLS_SET_PARAMSTR, buf, (int)sizeof buf);
    (void)rc;
    {
        uint64_t model = (uint64_t)mp12_model_bytes();
        uint64_t mem = (uint64_t)o->block * 3ull + model + 1024ull * 1024ull;
        uint64_t dmem = (uint64_t)o->block * 2ull + model + 65536ull;
        if (mem > 0x7FFFFFFFull)
            mem = 0x7FFFFFFFull;
        if (dmem > 0x7FFFFFFFull)
            dmem = 0x7FFFFFFFull;
        cb(inst, CLS_MEMORY, NULL, (int)mem);
        cb(inst, CLS_DECOMPRESSION_MEMORY, NULL, (int)dmem);
        cb(inst, CLS_BLOCK, NULL, (int)o->block);
        cb(inst, CLS_EXPAND_DATA, NULL, 1);
    }
}

static int write_eos(CLS_CALLBACK cb, void *inst, uint64_t total, uint32_t crc_state) {
    uint8_t rec[18];
    memcpy(rec, "MP12", 4);
    rec[4] = MP12_VER;
    rec[5] = MP12_F_EOS;
    wr_u64(rec + 6, total);
    wr_u32(rec + 14, crc32_finish(crc_state));
    return io_write(cb, inst, rec, 18);
}

static int compress_stream(CLS_CALLBACK cb, void *inst, const mp12_opts *o) {
    uint8_t *buf = (uint8_t *)malloc(o->block ? o->block : 1);
    uint64_t total = 0;
    uint32_t crc_state = 0xFFFFFFFFu;
    int rc = CLS_OK;
    if (!buf)
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
    for (;;) {
        int n = io_read(cb, inst, buf, (int)o->block);
        uint8_t hdr[14];
        uint32_t raw_crc;
        if (n < 0) {
            rc = n;
            break;
        }
        if (n == 0)
            break;
        if ((uint64_t)n > (uint64_t)UINT64_MAX - total) {
            rc = CLS_ERROR_GENERAL;
            break;
        }
        raw_crc = crc32_of(buf, (size_t)n);
        crc_state = cls_crc32_combine(crc_state ^ 0xFFFFFFFFu, raw_crc, (uint64_t)n) ^ 0xFFFFFFFFu;
        total += (uint32_t)n;
        memcpy(hdr, "MP12", 4);
        hdr[4] = MP12_VER;
        if (o->force_raw) {
            hdr[5] = MP12_F_RAW;
            wr_u32(hdr + 6, (uint32_t)n);
            wr_u32(hdr + 10, (uint32_t)n);
            rc = io_write(cb, inst, hdr, 14);
            if (rc < 0)
                break;
            rc = io_write(cb, inst, buf, n);
            if (rc < 0)
                break;
        } else {
            uint8_t *pay = NULL;
            size_t pay_n = 0;
            int mr = mp12_try_model(buf, (size_t)n, o->minrun, o->verify, &pay, &pay_n);
            if (mr < 0) {
                rc = CLS_ERROR_NOT_ENOUGH_MEMORY;
                break;
            }
            if (mr == 0 && pay && pay_n < (size_t)n && pay_n <= 0xFFFFFFFFu) {
                hdr[5] = MP12_F_MODEL;
                wr_u32(hdr + 6, (uint32_t)n);
                wr_u32(hdr + 10, (uint32_t)pay_n);
                rc = io_write(cb, inst, hdr, 14);
                if (rc == CLS_OK)
                    rc = io_write(cb, inst, pay, (int)pay_n);
                free(pay);
                if (rc < 0)
                    break;
            } else {
                free(pay);
                hdr[5] = MP12_F_RAW;
                wr_u32(hdr + 6, (uint32_t)n);
                wr_u32(hdr + 10, (uint32_t)n);
                rc = io_write(cb, inst, hdr, 14);
                if (rc < 0)
                    break;
                rc = io_write(cb, inst, buf, n);
                if (rc < 0)
                    break;
            }
        }
        {
            uint8_t cbuf[4];
            wr_u32(cbuf, raw_crc);
            rc = io_write(cb, inst, cbuf, 4);
            if (rc < 0)
                break;
        }
    }
    if (rc == CLS_OK)
        rc = write_eos(cb, inst, total, crc_state);
    free(buf);
    return rc;
}

static int decompress_stream(CLS_CALLBACK cb, void *inst) {
    uint64_t total = 0;
    uint32_t crc_state = 0xFFFFFFFFu;
    for (;;) {
        uint8_t pre[6];
        int rc = io_exact(cb, inst, pre, 6);
        uint32_t raw_len, pay_len, want_crc, got_crc;
        uint8_t lens[8], cbuf[4];
        uint8_t *pay, *raw;
        if (rc < 0)
            return rc;
        if (pre[0] != 'M' || pre[1] != 'P' || pre[2] != '1' || pre[3] != '2' || pre[4] != MP12_VER)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (pre[5] & MP12_F_EOS) {
            uint8_t tail[12];
            uint8_t extra;
            int er;
            if (pre[5] != MP12_F_EOS)
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            rc = io_exact(cb, inst, tail, 12);
            if (rc < 0)
                return rc;
            if (rd_u64(tail) != total || rd_u32(tail + 8) != crc32_finish(crc_state))
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            er = io_read(cb, inst, &extra, 1);
            if (er < 0)
                return er;
            if (er != 0)
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            return CLS_OK;
        }
        if (pre[5] != MP12_F_RAW && pre[5] != MP12_F_MODEL)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        rc = io_exact(cb, inst, lens, 8);
        if (rc < 0)
            return rc;
        raw_len = rd_u32(lens);
        pay_len = rd_u32(lens + 4);
        if (raw_len == 0 || raw_len > MP12_MAX_BLOCK || pay_len > MP12_MAX_BLOCK)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        if (pre[5] == MP12_F_RAW) {
            if (pay_len != raw_len)
                return CLS_ERROR_BAD_COMPRESSED_DATA;
        } else if (pay_len < 4 || pay_len > raw_len) {
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        }
        if ((uint64_t)raw_len > UINT64_MAX - total)
            return CLS_ERROR_BAD_COMPRESSED_DATA;
        pay = NULL;
        raw = NULL;
        rc = io_read_exact_incremental(cb, inst, &pay, pay_len);
        if (rc == CLS_OK)
            rc = io_exact(cb, inst, cbuf, 4);
        if (rc < 0) {
            free(pay);
            return rc;
        }
        if (pre[5] == MP12_F_MODEL) {
            raw = (uint8_t *)malloc(raw_len);
            if (!raw) {
                free(pay);
                return CLS_ERROR_NOT_ENOUGH_MEMORY;
            }
        }
        want_crc = rd_u32(cbuf);
        if (pre[5] == MP12_F_RAW) {
            got_crc = crc32_of(pay, pay_len);
            if (got_crc != want_crc) {
                free(pay);
                free(raw);
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            }
            rc = io_write(cb, inst, pay, (int)pay_len);
            if (rc == CLS_OK)
                crc_state = cls_crc32_combine(crc_state ^ 0xFFFFFFFFu, got_crc, (uint64_t)pay_len) ^ 0xFFFFFFFFu;
            free(pay);
            free(raw);
            if (rc < 0)
                return rc;
        } else {
            int dr = mp12_decode_model(pay, pay_len, raw, raw_len);
            free(pay);
            if (dr == -2) {
                free(raw);
                return CLS_ERROR_NOT_ENOUGH_MEMORY;
            }
            if (dr != 0) {
                free(raw);
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            }
            got_crc = crc32_of(raw, raw_len);
            if (got_crc != want_crc) {
                free(raw);
                return CLS_ERROR_BAD_COMPRESSED_DATA;
            }
            rc = io_write(cb, inst, raw, (int)raw_len);
            if (rc == CLS_OK)
                crc_state = cls_crc32_combine(crc_state ^ 0xFFFFFFFFu, got_crc, (uint64_t)raw_len) ^ 0xFFFFFFFFu;
            free(raw);
            if (rc < 0)
                return rc;
        }
        total += raw_len;
    }
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
    mp12_opts opts;
    int rc;
    switch (op) {
    case CLS_INIT:
        callback(instance, CLS_ID, (void *)"mp12.freearc", 0);
        callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
        (void)callback(instance, CLS_DESC, (void *)"Lossless MP1/MP2 audio stream expander", 0);
        (void)callback(instance, CLS_HELP, (void *)"Usage: -mmp12[:raw=0|1][:b=size][:verify=0|1]", 0);
        callback(instance, CLS_THREAD_SAFE, NULL, 1);
        return CLS_OK;
    case CLS_DONE:
    case CLS_FLUSH:
        return CLS_OK;
    case CLS_PREPARE_METHOD:
        rc = load_opts(callback, instance, &opts);
        if (rc != CLS_OK)
            return rc;
        publish_method(callback, instance, &opts);
        return CLS_OK;
    case CLS_COMPRESS:
        rc = load_opts(callback, instance, &opts);
        if (rc != CLS_OK)
            return rc;
        return compress_stream(callback, instance, &opts);
    case CLS_DECOMPRESS:
        rc = load_opts(callback, instance, &opts);
        if (rc != CLS_OK)
            return rc;
        return decompress_stream(callback, instance);
    default:
        return CLS_ERROR_NOT_IMPLEMENTED;
    }
}
