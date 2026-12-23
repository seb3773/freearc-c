/* Strict option parser, canonical parameter string and CLS_PREPARE_METHOD
 * publishing for cls-zxc. Accepted syntax: l=1..7, b=64k..64m (k/m suffix or
 * exact byte count), chk=0|1, plus first-token shortcuts 1..7 / l1..l7. */
#include "zxc1_format.h"

#include <limits.h>
#include <stdio.h>
#include <string.h>

/* Decimal integer, digits only, no sign, no leading zero (except "0"). */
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

/* Size: decimal integer with optional single k/K (KiB) or m/M (MiB) suffix. */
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

/* opt = key=value tokens separated by ':'; shortcut allowed as first token
 * only. Duplicates, unknown keys, empty tokens and malformed values fail. */
static int parse_opts(const char *param_str, ZxcOpts *o)
{
    char copy[CLS_MAX_PARAMSTR_SIZE];
    char *p;
    size_t plen;
    unsigned seen_l = 0, seen_b = 0, seen_chk = 0;
    int first = 1;

    o->level = DEF_LEVEL;
    o->block = DEF_BLOCK;
    o->chk = DEF_CHK;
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
            if (!is_first)
                return 0;
            if (tok[0] >= '1' && tok[0] <= '7' && tok[1] == '\0') {
                if (seen_l)
                    return 0;
                seen_l = 1;
                o->level = (int)(tok[0] - '0');
            } else if (tok[0] == 'l' && tok[1] >= '1' && tok[1] <= '7' && tok[2] == '\0') {
                if (seen_l)
                    return 0;
                seen_l = 1;
                o->level = (int)(tok[1] - '0');
            } else {
                return 0;
            }
        } else {
            char *key = tok;
            char *val = eq + 1;
            uint64_t v;
            *eq = '\0';
            if (*key == '\0' || *val == '\0')
                return 0;
            if (strcmp(key, "l") == 0) {
                if (seen_l)
                    return 0;
                seen_l = 1;
                if (!parse_uint_strict(val, &v) || v < 1 || v > 7)
                    return 0;
                o->level = (int)v;
            } else if (strcmp(key, "b") == 0) {
                if (seen_b)
                    return 0;
                seen_b = 1;
                if (!parse_size_strict(val, &v) || v < (uint64_t)MIN_BLOCK ||
                    v > (uint64_t)MAX_BLOCK)
                    return 0;
                o->block = (uint32_t)v;
            } else if (strcmp(key, "chk") == 0) {
                if (seen_chk)
                    return 0;
                seen_chk = 1;
                if (strcmp(val, "0") == 0)
                    o->chk = 0;
                else if (strcmp(val, "1") == 0)
                    o->chk = 1;
                else
                    return 0;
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

int zxc1_load_opts(CLS_CALLBACK cb, void *inst, ZxcOpts *o)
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
    if (b % (1024u * 1024u) == 0)
        snprintf(dst, cap, "%um", (unsigned)(b / (1024u * 1024u)));
    else if (b % 1024u == 0)
        snprintf(dst, cap, "%uk", (unsigned)(b / 1024u));
    else
        snprintf(dst, cap, "%u", (unsigned)b);
}

static int clamp_int_u64(uint64_t v)
{
    if (v > (uint64_t)INT_MAX)
        return INT_MAX;
    return (int)v;
}

static uint32_t next_pow2_u32(uint32_t v)
{
    v--;
    v |= v >> 1;
    v |= v >> 2;
    v |= v >> 4;
    v |= v >> 8;
    v |= v >> 16;
    return v + 1u;
}

uint32_t zxc1_block_param(const ZxcOpts *o)
{
    uint32_t seg = o->block < SEG_MAX ? o->block : SEG_MAX;
    return next_pow2_u32(seg); /* 64 KiB..2 MiB: valid ZXC_C_BLOCK_SIZE */
}

static int cb_optional(CLS_CALLBACK cb, void *inst, int op, int val)
{
    int r = cb(inst, op, NULL, val);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;
    return CLS_OK;
}

int zxc1_publish_method(CLS_CALLBACK cb, void *inst, const ZxcOpts *o)
{
    char canon[128], sb[24];
    uint32_t bparam = zxc1_block_param(o);
    uint64_t nseg = ((uint64_t)o->block + SEG_MAX - 1ULL) / SEG_MAX;
    uint64_t cctx_mem = (uint64_t)zxc_estimate_cctx_memory((size_t)bparam, o->level, 0);
    uint64_t dctx_mem = (uint64_t)zxc_static_dctx_workspace_size(ZXC_BLOCK_SIZE_MAX);
    uint64_t mem = 2ULL * o->block + nseg * 96ULL + cctx_mem + 65536ULL;
    uint64_t dmem = 2ULL * o->block + dctx_mem + 65536ULL;
    int r;

    fmt_size(sb, sizeof(sb), o->block);
    snprintf(canon, sizeof(canon), "l=%d:b=%s:chk=%d", o->level, sb, o->chk);
    r = cb(inst, CLS_SET_PARAMSTR, canon, (int)strlen(canon) + 1);
    if (r < 0 && r != CLS_ERROR_NOT_IMPLEMENTED)
        return r;

    r = cb_optional(cb, inst, CLS_BLOCK, clamp_int_u64(o->block));
    if (r != CLS_OK)
        return r;
    r = cb_optional(cb, inst, CLS_MEMORY, clamp_int_u64(mem));
    if (r != CLS_OK)
        return r;
    r = cb_optional(cb, inst, CLS_DECOMPRESSION_MEMORY, clamp_int_u64(dmem));
    if (r != CLS_OK)
        return r;
    r = cb_optional(cb, inst, CLS_EXPAND_DATA, 1);
    if (r != CLS_OK)
        return r;
    return CLS_OK;
}
