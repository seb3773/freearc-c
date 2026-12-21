/*
 * rnx_ctx.h - shared declarations for the reentrant, in-memory RNXCMP engine.
 *
 * Derived from the official RNXCMP sources (rnx2crx.c / crx2rnx.c),
 * Copyright (c) 2007 Geospatial Information Authority of Japan. All rights reserved.
 * Modified work for FreeArc-c CLS: rnx2crx_lib.c and crx2rnx_lib.c are
 * MODIFIED versions of the official RNXCMP rnx2crx.c / crx2rnx.c (ver.4.1.0,
 * https://github.com/valgur/hatanaka.git commit
 * 1a206997dd049fc14c0a3b105aa2f2e765257249): reentrant (no mutable globals),
 * in-memory I/O, no stdio streams, no exit(), no longjmp across ClsMain.
 *
 * Reference: Hatanaka, Y. (2008), A Compression Format and Tools for GNSS
 * Observation Data, Bulletin of the Geospatial Information Authority of Japan,
 * 55, 21-30. https://www.gsi.go.jp/ENGLISH/Bulletin55.html
 */
#ifndef RNX_CTX_H
#define RNX_CTX_H

#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define RNX_MAXSAT          100
#define RNX_MAXTYPE         100
#define RNX_MAXCLM          2048
#define RNX_ARC_ORDER       3
#define RNX_MAX_DIFF_ORDER  5
#define RNX_MAX_BUFF_SIZE   204800

/* Internal status codes (negative, plugin-private; never confused with CLS codes) */
#define RNX_OK              0
#define RNX_ERR_FAIL        (-1)   /* generic conversion failure            */
#define RNX_ERR_WARNING     (-2)   /* upstream exit_status == EXIT_WARNING  */
#define RNX_ERR_NOMEM       (-3)   /* allocation failure                    */
#define RNX_ERR_OUTLIMIT    (-4)   /* max_out exceeded (anti-bomb)          */

/* Bounded memory input reader (replaces stdin / fgets) */
typedef struct RnxMemIn {
    const unsigned char *data;
    size_t len;
    size_t pos;
} RnxMemIn;

/* Bounded dynamic memory output (replaces stdout / printf / FLUSH_BUFF) */
typedef struct RnxMemOut {
    unsigned char *data;
    size_t len;
    size_t cap;
    size_t max;
    int failed;      /* 0 ok, 1 limit exceeded, 2 out of memory */
} RnxMemOut;

/* Shared per-stream I/O context embedded by both adapted engines.
 * Holds the bounded input reader, the bounded output buffer, the text
 * scratch buffer and the setjmp/longjmp target for uniform error unwinding. */
typedef struct RnxIo {
    RnxMemIn in;
    RnxMemOut out;
    char out_buff[RNX_MAX_BUFF_SIZE + 64];
    char *p_buff;
    jmp_buf jb;
    int jump_code;
} RnxIo;

/* Shared utilities (implemented once in rnx2crx_lib.c) */
int    rnx_memout_init(RnxMemOut *o, size_t initial_cap, size_t max_limit);
int    rnx_memout_reserve(RnxMemOut *o, size_t extra);
int    rnx_memout_append(RnxMemOut *o, const void *p, size_t n);
void   rnx_memout_free(RnxMemOut *o);
long   rnx_safe_atol(const char *p, int *ovf);
int    rnx_safe_atoi(const char *p);

/* Minimal bounded formatter (no stdio): %[-][0][width][.prec][l]s|d|u|c|% */
size_t rnx_vfmt(char *dst, size_t cap, const char *fmt, va_list ap);
size_t rnx_fmt(char *dst, size_t cap, const char *fmt, ...);

/* Adapted RNXCMP engines. Return RNX_OK or a negative RNX_ERR_* value.
 * On RNX_OK, *out must be released with free(). */
int rnx2crx_mem(const unsigned char *in, size_t in_len,
                unsigned char **out, size_t *out_len,
                size_t max_out, long ep_reset, int skip_strange);

int crx2rnx_mem(const unsigned char *in, size_t in_len,
                unsigned char **out, size_t *out_len,
                size_t max_out, int skip);

/* --- shared bounded I/O and error helpers (ordinary static inline) -----
 * Both adapted engines operate on an embedded RnxIo; these helpers implement
 * the bounded input/output, checked arithmetic and error unwinding once. */
static inline int rnx_in_getc(RnxMemIn *in)
{
    if (in->pos >= in->len)
        return -1;
    return in->data[in->pos++];
}

static inline char *rnx_in_fgets(RnxMemIn *in, char *buf, int size)
{
    size_t i = 0;
    if (size <= 0)
        return NULL;
    memset(buf, 0, (size_t)size);
    if (in->pos >= in->len)
        return NULL;
    while (i + 1 < (size_t)size && in->pos < in->len) {
        char c = (char)in->data[in->pos++];
        buf[i++] = c;
        if (c == '\n')
            break;
    }
    buf[i] = '\0';
    return buf;
}

static inline void rnx_io_exit(RnxIo *io, int code)
{
    io->jump_code = code;
    longjmp(io->jb, 1);
}

static inline void rnx_io_error_exit(RnxIo *io, int error_no)
{
    rnx_io_exit(io, -(100 + error_no));
}

static inline long rnx_io_chk_add(RnxIo *io, long a, long b)
{
    if ((b > 0 && a > LONG_MAX - b) || (b < 0 && a < LONG_MIN - b))
        rnx_io_error_exit(io, 18);
    return a + b;
}

static inline long rnx_io_chk_sub(RnxIo *io, long a, long b)
{
    if ((b < 0 && a > LONG_MAX + b) || (b > 0 && a < LONG_MIN + b))
        rnx_io_error_exit(io, 18);
    return a - b;
}

static inline int rnx_io_getc(RnxIo *io)
{
    return rnx_in_getc(&io->in);
}

static inline char *rnx_io_fgets(RnxIo *io, char *buf, int size)
{
    return rnx_in_fgets(&io->in, buf, size);
}

static inline size_t rnx_io_buf_room(const RnxIo *io)
{
    return (size_t)(io->out_buff + RNX_MAX_BUFF_SIZE - io->p_buff);
}

static inline void rnx_io_out_append(RnxIo *io, const char *p, size_t n)
{
    int r = rnx_memout_append(&io->out, p, n);
    if (r == 1)
        rnx_io_exit(io, RNX_ERR_OUTLIMIT);
    if (r != 0)
        rnx_io_exit(io, RNX_ERR_NOMEM);
}

static inline void rnx_io_out_printf(RnxIo *io, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    size_t n;
    va_start(ap, fmt);
    n = rnx_vfmt(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n >= sizeof tmp)
        rnx_io_exit(io, RNX_ERR_FAIL);
    rnx_io_out_append(io, tmp, n);
}

static inline void rnx_io_buf_putc(RnxIo *io, char c)
{
    if (rnx_io_buf_room(io) < 1)
        rnx_io_exit(io, RNX_ERR_FAIL);
    *io->p_buff++ = c;
    *io->p_buff = '\0';
}

static inline void rnx_io_buf_printf(RnxIo *io, const char *fmt, ...)
{
    char tmp[512];
    va_list ap;
    size_t n;
    va_start(ap, fmt);
    n = rnx_vfmt(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n >= sizeof tmp || n > rnx_io_buf_room(io))
        rnx_io_exit(io, RNX_ERR_FAIL);
    memcpy(io->p_buff, tmp, n + 1);
    io->p_buff += n;
}

#endif /* RNX_CTX_H */
