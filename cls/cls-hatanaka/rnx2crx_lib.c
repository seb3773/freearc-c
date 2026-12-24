/****************************************************************************/
/*     program name : RNX2CRX  (library adaptation: rnx2crx_lib.c)          */
/*                                                                          */
/*     RINEX file compression program for UNIX/MS-DOS system.               */
/*     convert the RINEX format to Compact RINEX format                     */
/*     Created by Yuki HATANAKA / Geospatial Information Authority of Japan */
/*                                                                          */
/*     Copyright (c) 2007 Geospatial Information Authority of Japan. All rights reserved. */
/*                                                                          */
/*     Modified work (FreeArc-c CLS plugin "cls-hatanaka"):                 */
/*     This is a MODIFIED version of the official RNXCMP source rnx2crx.c   */
/*     (https://github.com/valgur/hatanaka.git, commit                      */
/*     1a206997dd049fc14c0a3b105aa2f2e765257249), made reentrant, in-memory,*/ 
/*     without stdio or exit().                                            */
/*       - all global/static mutable variables moved into a per-call heap   */
/*         state (reentrant, CLS_THREAD_SAFE = 1);                          */
/*       - stdin/stdout replaced by bounded in-memory readers/writers;      */
/*       - printf/sprintf/FLUSH_BUFF replaced by bounded output helpers;    */
/*       - exit()/error_exit() replaced by an instance-local longjmp that   */
/*         never crosses ClsMain;                                           */
/*       - system clock in "CRINEX PROG / DATE" replaced by a fixed date    */
/*         ("01-Jan-00 00:00") so encoding is deterministic;               */
/*       - unbound strcpy/sprintf hardening and signed overflow checks.     */
/*                                                                          */
/*     Based on official RNXCMP ver.4.1.0 (2021-12-16).                     */
/*     Reference: Hatanaka, Y. (2008), A Compression Format and Tools for   */
/*     GNSS Observation Data, Bulletin of the Geospatial Information        */
/*     Authority of Japan, 55, 21-30.                                       */
/*     https://www.gsi.go.jp/ENGLISH/Bulletin55.html                        */
/****************************************************************************/

#include <limits.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "rnx_ctx.h"

#define VERSION  "ver.4.1.0"

#define CRX_VERSION1 "1.0"    /* CRINEX version for RINEX 2.x */
#define CRX_VERSION2 "3.0"    /* CRINEX version for RINEX 3.x */
#define PROGNAME "RNX2CRX"
#define MAXSAT    RNX_MAXSAT
#define MAXTYPE   RNX_MAXTYPE
#define MAXCLM    RNX_MAXCLM
#define MAX_BUFF_SIZE RNX_MAX_BUFF_SIZE
#define ARC_ORDER RNX_ARC_ORDER

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#define EXIT_WARNING 2

/* ====================================================================== */
/* Shared bounded utilities                                               */
/* ====================================================================== */

int rnx_memout_init(RnxMemOut *o, size_t initial_cap, size_t max_limit)
{
    o->data = NULL;
    o->len = 0;
    o->cap = 0;
    o->max = max_limit;
    o->failed = 0;
    if (initial_cap > max_limit)
        initial_cap = max_limit;
    if (initial_cap == 0)
        initial_cap = 1;
    o->data = (unsigned char *)malloc(initial_cap);
    if (!o->data) {
        o->failed = 2;
        return -1;
    }
    o->cap = initial_cap;
    return 0;
}

int rnx_memout_reserve(RnxMemOut *o, size_t extra)
{
    size_t need, ncap;
    unsigned char *np;
    if (o->failed)
        return -1;
    if (extra > o->max - o->len) {
        o->failed = 1;
        return 1;
    }
    need = o->len + extra;
    if (need <= o->cap)
        return 0;
    /* Geometric growth (2x once >= 256 KiB) to avoid O(n^2) realloc copies. */
    if (o->cap < 262144u)
        ncap = o->cap + 262144u;
    else if (o->cap > o->max / 2u)
        ncap = o->max;
    else
        ncap = o->cap * 2u;
    if (ncap < need)
        ncap = need;
    if (ncap > o->max)
        ncap = o->max;
    if (ncap < need) {
        o->failed = 1;
        return 1;
    }
    np = (unsigned char *)realloc(o->data, ncap);
    if (!np) {
        o->failed = 2;
        return -1;
    }
    o->data = np;
    o->cap = ncap;
    return 0;
}

int rnx_memout_append(RnxMemOut *o, const void *p, size_t n)
{
    int r = rnx_memout_reserve(o, n);
    if (r != 0)
        return r;
    if (n)
        memcpy(o->data + o->len, p, n);
    o->len += n;
    return 0;
}

void rnx_memout_free(RnxMemOut *o)
{
    free(o->data);
    o->data = NULL;
    o->len = 0;
    o->cap = 0;
}

/* --- minimal bounded printf-like formatter (no stdio) ------------------- */

static void fmt_put(char *dst, size_t cap, size_t *pos, const char *s, size_t n)
{
    size_t p = *pos, i;
    for (i = 0; i < n; i++) {
        if (p + 1 < cap)
            dst[p] = s[i];
        p++;
    }
    *pos = p;
}

static void fmt_pad(char *dst, size_t cap, size_t *pos, char c, int n)
{
    int i;
    for (i = 0; i < n; i++) {
        if (*pos + 1 < cap)
            dst[*pos] = c;
        (*pos)++;
    }
}

size_t rnx_vfmt(char *dst, size_t cap, const char *fmt, va_list ap)
{
    size_t pos = 0;
    const char *f;
    if (cap == 0)
        return 0;
    for (f = fmt; *f; f++) {
        int left = 0, zero = 0, width = 0, prec = -1, lng = 0;
        char conv;
        if (*f != '%') {
            fmt_put(dst, cap, &pos, f, 1);
            continue;
        }
        f++;
        if (*f == '%') {
            fmt_put(dst, cap, &pos, "%", 1);
            continue;
        }
        for (;;) {
            if (*f == '-') { left = 1; f++; }
            else if (*f == '0') { zero = 1; f++; }
            else break;
        }
        if (*f == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left = 1; width = -width; }
            f++;
        } else {
            while (*f >= '0' && *f <= '9') { width = width * 10 + (*f - '0'); f++; }
        }
        if (*f == '.') {
            f++;
            if (*f == '*') {
                prec = va_arg(ap, int);
                f++;
                if (prec < 0) prec = -1;
            } else {
                prec = 0;
                while (*f >= '0' && *f <= '9') { prec = prec * 10 + (*f - '0'); f++; }
            }
        }
        if (*f == 'l') { lng = 1; f++; }
        conv = *f;
        if (conv == 's') {
            const char *str = va_arg(ap, const char *);
            size_t len = 0;
            int pad;
            if (!str) str = "";
            while (str[len] && (prec < 0 || len < (size_t)prec)) len++;
            pad = width - (int)len;
            if (!left) fmt_pad(dst, cap, &pos, ' ', pad);
            fmt_put(dst, cap, &pos, str, len);
            if (left) fmt_pad(dst, cap, &pos, ' ', pad);
        } else if (conv == 'c') {
            char ch = (char)va_arg(ap, int);
            int pad = width - 1;
            if (!left) fmt_pad(dst, cap, &pos, ' ', pad);
            fmt_put(dst, cap, &pos, &ch, 1);
            if (left) fmt_pad(dst, cap, &pos, ' ', pad);
        } else if (conv == 'd' || conv == 'u') {
            unsigned long uv;
            int neg = 0, nd = 0, zeros, i, k = 0, pad;
            char dig[32], num[48];
            if (conv == 'u') {
                uv = lng ? va_arg(ap, unsigned long) : (unsigned long)va_arg(ap, unsigned int);
            } else {
                long v = lng ? va_arg(ap, long) : (long)va_arg(ap, int);
                if (v < 0) { neg = 1; uv = 0UL - (unsigned long)v; }
                else uv = (unsigned long)v;
            }
            if (uv == 0) {
                if (prec != 0) dig[nd++] = '0';
            } else {
                while (uv) { dig[nd++] = (char)('0' + (int)(uv % 10UL)); uv /= 10UL; }
            }
            zeros = (prec > nd) ? prec - nd : 0;
            if (neg) num[k++] = '-';
            for (i = 0; i < zeros; i++) num[k++] = '0';
            for (i = nd - 1; i >= 0; i--) num[k++] = dig[i];
            pad = width - k;
            if (pad > 0 && !left && !zero) {
                fmt_pad(dst, cap, &pos, ' ', pad);
                pad = 0;
            }
            if (pad > 0 && zero && !left) {
                /* sign first, then zero padding */
                if (neg) {
                    fmt_put(dst, cap, &pos, "-", 1);
                    fmt_pad(dst, cap, &pos, '0', pad);
                    fmt_put(dst, cap, &pos, num + 1, (size_t)(k - 1));
                } else {
                    fmt_pad(dst, cap, &pos, '0', pad);
                    fmt_put(dst, cap, &pos, num, (size_t)k);
                }
                pad = 0;
            } else {
                fmt_put(dst, cap, &pos, num, (size_t)k);
            }
            if (pad > 0 && left)
                fmt_pad(dst, cap, &pos, ' ', pad);
        }
    }
    dst[pos < cap ? pos : cap - 1] = '\0';
    return pos;
}

size_t rnx_fmt(char *dst, size_t cap, const char *fmt, ...)
{
    va_list ap;
    size_t n;
    va_start(ap, fmt);
    n = rnx_vfmt(dst, cap, fmt, ap);
    va_end(ap);
    return n;
}

/* ====================================================================== */
/* RNX2CRX state                                                          */
/* ====================================================================== */

typedef struct clock_format {
    long u[ARC_ORDER + 1];
    long l[ARC_ORDER + 1];
} clock_format;

typedef struct data_format {
    long u[ARC_ORDER + 1];
    long l[ARC_ORDER + 1];
    int order;
} data_format;

typedef struct Rnx2CrxState {
    long ep_count;
    long ep_reset;
    long nl_count;
    int rinex_version;
    int nsat;
    int ntype;
    int ntype_gnss[256];
    int ntype_record[MAXSAT];
    int clk_order;
    int exit_status;
    int skip_strange_epoch;

    clock_format clk1, clk0;
    data_format dy0[MAXSAT][MAXTYPE], dy1[MAXSAT][MAXTYPE];
    char flag0[MAXSAT][MAXTYPE * 2 + 1];
    char flag[MAXSAT][MAXTYPE * 2 + 1];

    RnxIo io;
    char *top_buff;

    char oldline[MAXCLM];
    int nsat_old;

} Rnx2CrxState;

long rnx_safe_atol(const char *p, int *ovf)
{
    const char *q = p;
    unsigned long acc = 0;
    int neg = 0, any = 0;
    while (*q == ' ' || *q == '\t' || *q == '\n' || *q == '\r' || *q == '\v' || *q == '\f')
        q++;
    if (*q == '-') { neg = 1; q++; }
    else if (*q == '+') { q++; }
    while (*q >= '0' && *q <= '9') {
        unsigned d = (unsigned)(*q - '0');
        any = 1;
        if (acc > (ULONG_MAX - d) / 10UL) {
            *ovf = 1;
            return neg ? LONG_MIN : LONG_MAX;
        }
        acc = acc * 10UL + d;
        q++;
    }
    if (!any)
        return 0;
    if (neg) {
        if (acc > (unsigned long)LONG_MAX + 1UL) {
            *ovf = 1;
            return LONG_MIN;
        }
        return (long)(0UL - acc);
    }
    if (acc > (unsigned long)LONG_MAX) {
        *ovf = 1;
        return LONG_MAX;
    }
    return (long)acc;
}

int rnx_safe_atoi(const char *p)
{
    int ovf = 0;
    long v = rnx_safe_atol(p, &ovf);
    if (ovf || v > (long)INT_MAX) return INT_MAX;
    if (v < (long)INT_MIN) return INT_MIN;
    return (int)v;
}

static int in_eof(const Rnx2CrxState *s)
{
    return s->io.in.pos >= s->io.in.len;
}

static void rnx_flush_buff(Rnx2CrxState *s)
{
    size_t n = strlen(s->top_buff);
    if (n)
        rnx_io_out_append(&s->io, s->top_buff, n);
    s->io.p_buff = s->top_buff;
    *s->io.p_buff = '\0';
}

#define CLEAR_BUFF (*(s->io.p_buff = s->top_buff) = '\0')

/* ====================================================================== */
/* Ported RNX2CRX functions                                               */
/* ====================================================================== */

static void initialize_all(Rnx2CrxState *s, int count);
static void skip_to_next(Rnx2CrxState *s, char *p_line);
static int  read_chk_line(Rnx2CrxState *s, char *line);
static void no_error_exit(Rnx2CrxState *s);
static void header(Rnx2CrxState *s);
static int  get_next_epoch(Rnx2CrxState *s, char *p_line);
static void put_event_data(Rnx2CrxState *s, char *p_line);
static void read_clock(Rnx2CrxState *s, char *p_clock, int shift_clk);
static void process_clock(Rnx2CrxState *s);
static int  set_sat_table(Rnx2CrxState *s, char *p_new, char *p_old, int nsat_old, int *sattbl);
static int  read_more_sat(Rnx2CrxState *s, int n, char *p, char *base);
static void data(Rnx2CrxState *s, int *sattbl);
static char *strdiff(Rnx2CrxState *s, char *s1, char *s2, char *ds);
static int  ggetline(Rnx2CrxState *s, data_format *py1, char *flag, char *sat_id, int *ntype_rec);
static void read_value(Rnx2CrxState *s, char *p, long *pu, long *pl);
static void take_diff(Rnx2CrxState *s, data_format *py1, data_format *py0);
static void putdiff(Rnx2CrxState *s, long dddu, long dddl);
static void put_clock(Rnx2CrxState *s, long du, long dl, int c_order);

static int read_chk_line(Rnx2CrxState *s, char *line)
{
    char *p;
    s->nl_count++;
    if (rnx_io_fgets(&s->io, line, MAXCLM) == NULL)
        rnx_io_error_exit(&s->io, 11);
    if ((p = strchr(line, '\n')) == NULL) {
        if (rnx_io_getc(&s->io) == -1)
            rnx_io_error_exit(&s->io, 11);
        if (!s->skip_strange_epoch)
            rnx_io_error_exit(&s->io, 12);
        return 1;
    }
    if (p > line && *(p - 1) == '\r')
        p--;
    while (p > line && p[-1] == ' ')
        p--;
    *p = '\0';
    return 0;
}

static void header(Rnx2CrxState *s)
{
    char line[MAXCLM], line2[64];
    const char *timestring = "01-Jan-00 00:00"; /* fixed deterministic date */

    read_chk_line(s, line);
    if (strncmp(&line[60], "RINEX VERSION / TYPE", 20) != 0 ||
        strncmp(&line[20], "O", 1) != 0)
        rnx_io_error_exit(&s->io, 15);

    s->rinex_version = rnx_safe_atoi(line);
    if (s->rinex_version == 2) {
        rnx_io_out_printf(&s->io, "%-20.20s", CRX_VERSION1);
    } else if (s->rinex_version == 3 || s->rinex_version == 4) {
        rnx_io_out_printf(&s->io, "%-20.20s", CRX_VERSION2);
    } else {
        rnx_io_error_exit(&s->io, 15);
    }
    rnx_io_out_printf(&s->io, "%-40.40s%-20.20s\n", "COMPACT RINEX FORMAT", "CRINEX VERS   / TYPE");

    rnx_fmt(line2, sizeof line2, "%s %s", PROGNAME, VERSION);
    rnx_io_out_printf(&s->io, "%-40.40s%-20.20sCRINEX PROG / DATE\n", line2, timestring);
    rnx_io_out_printf(&s->io, "%s\n", line);
    do {
        read_chk_line(s, line);
        rnx_io_out_printf(&s->io, "%s\n", line);
        if (strncmp(&line[60], "# / TYPES OF OBSERV", 19) == 0 && line[5] != ' ') {
            s->ntype = rnx_safe_atoi(line);
            if (s->ntype > MAXTYPE || s->ntype < 0)
                rnx_io_error_exit(&s->io, 16);
        } else if (strncmp(&line[60], "SYS / # / OBS TYPES", 19) == 0) {
            if (line[0] != ' ') {
                unsigned char gi = (unsigned char)line[0];
                s->ntype_gnss[gi] = rnx_safe_atoi(&line[3]);
                if (s->ntype_gnss[gi] > MAXTYPE || s->ntype_gnss[gi] < 0)
                    rnx_io_error_exit(&s->io, 16);
            }
        }
    } while (strncmp(&line[60], "END OF HEADER", 13) != 0);
}

static void put_event_data(Rnx2CrxState *s, char *p_line)
{
    int i, n;
    char *p;

    if (s->rinex_version == 2) {
        if (*(p_line + 26) == '.')
            rnx_io_error_exit(&s->io, 6);
        rnx_io_out_printf(&s->io, "&%s\n", p_line + 1);
        if (strlen(p_line) > 29) {
            n = rnx_safe_atoi(p_line + 29);
            if (n < 0)
                n = 0;
            for (i = 0; i < n; i++) {
                read_chk_line(s, p_line);
                rnx_io_out_printf(&s->io, "%s\n", p_line);
                if (strncmp(p_line + 60, "# / TYPES OF OBSERV", 19) == 0 && p_line[5] != ' ') {
                    *s->flag[0] = '\0';
                    s->ntype = rnx_safe_atoi(p_line);
                    if (s->ntype > MAXTYPE || s->ntype < 0)
                        rnx_io_error_exit(&s->io, 16);
                }
            }
        }
    } else {
        if (strlen(p_line) < 35 || *(p_line + 29) == '.')
            rnx_io_error_exit(&s->io, 6);
        p = strchr(p_line + 35, '\0');
        while (p > p_line && *--p == ' ') {}
        *++p = '\0';
        rnx_io_out_printf(&s->io, "%s\n", p_line);
        n = rnx_safe_atoi(p_line + 32);
        if (n < 0)
            n = 0;
        for (i = 0; i < n; i++) {
            read_chk_line(s, p_line);
            rnx_io_out_printf(&s->io, "%s\n", p_line);
            if (strncmp(p_line + 60, "SYS / # / OBS TYPES", 19) == 0 && *p_line != ' ') {
                unsigned char gi = (unsigned char)*p_line;
                *s->flag[0] = '\0';
                s->ntype_gnss[gi] = rnx_safe_atoi(p_line + 3);
                if (s->ntype_gnss[gi] > MAXTYPE || s->ntype_gnss[gi] < 0)
                    rnx_io_error_exit(&s->io, 16);
            }
        }
    }
}

static int get_next_epoch(Rnx2CrxState *s, char *p_line)
{
    char *p;
    s->nl_count++;
    if (rnx_io_fgets(&s->io, p_line, MAXCLM) == NULL)
        return 0; /* EOF: normal end */

    if ((p = strchr(p_line, '\n')) == NULL) {
        if (*p_line == '\032')
            return 0; /* DOS EOF */
        if (*p_line != '\0' || !in_eof(s)) {
            if (!s->skip_strange_epoch)
                rnx_io_error_exit(&s->io, 12);
            skip_to_next(s, p_line);
            return 2;
        }
        s->exit_status = EXIT_WARNING;
        return 0;
    }
    if (p > p_line && *(p - 1) == '\r')
        p--;
    while (p > p_line && p[-1] == ' ')
        p--;
    *p = '\0';

    if (s->rinex_version == 2) {
        if (strlen(p_line) < 29 || *p_line != ' ' ||
            *(p_line + 27) != ' ' || !isdigit((unsigned char)*(p_line + 28)) ||
            (*(p_line + 29) != ' ' && !isdigit((unsigned char)*(p_line + 29)) &&
             *(p_line + 29) != '\0')) {
            if (!s->skip_strange_epoch)
                rnx_io_error_exit(&s->io, 6);
            if (*(p_line + 18) != '.')
                CLEAR_BUFF;
            skip_to_next(s, p_line);
            return 2;
        }
    } else {
        if (*p_line != '>') {
            if (!s->skip_strange_epoch)
                rnx_io_error_exit(&s->io, 6);
            CLEAR_BUFF;
            skip_to_next(s, p_line);
            return 2;
        }
        while (p < p_line + 41) *p++ = ' ';
        *p = '\0';
    }
    return 1;
}

static void skip_to_next(Rnx2CrxState *s, char *p_line)
{
    s->exit_status = EXIT_WARNING;

    if (s->rinex_version == 2) {
        do {
            read_chk_line(s, p_line);
        } while (strlen(p_line) < 29 || *p_line != ' ' || *(p_line + 3) != ' ' ||
                 *(p_line + 6) != ' ' || *(p_line + 9) != ' ' ||
                 *(p_line + 12) != ' ' || *(p_line + 15) != ' ' ||
                 *(p_line + 26) != ' ' || *(p_line + 27) != ' ' ||
                 !isdigit((unsigned char)*(p_line + 28)) ||
                 !isspace((unsigned char)*(p_line + 29)) ||
                 (strlen(p_line) > 68 && *(p_line + 70) != '.'));
    } else {
        do {
            read_chk_line(s, p_line);
        } while (*p_line != '>');
    }
    initialize_all(s, 0);
}

static void initialize_all(Rnx2CrxState *s, int count)
{
    strcpy(s->oldline, "&");
    s->clk_order = -1;
    s->nsat_old = 0;
    s->ep_count = count;
}

static void read_clock(Rnx2CrxState *s, char *p_clock, int shift_clk)
{
    char *p_dot, buf[64];
    size_t k;
    const char *q;
    int ovf = 0;

    p_dot = p_clock + 2;
    if (*p_dot != '.')
        rnx_io_error_exit(&s->io, 7);

    memmove(p_dot, p_dot + 1, (size_t)shift_clk);
    *(p_dot + shift_clk) = '.';

    /* equivalent of sscanf(p_clock, "%ld.%ld", &clk1.u[0], &clk1.l[0]) */
    q = p_clock;
    k = 0;
    while (*q == ' ' && k < sizeof buf - 1) { buf[k++] = *q; q++; }
    if ((*q == '-' || *q == '+') && k < sizeof buf - 1) { buf[k++] = *q; q++; }
    while (*q >= '0' && *q <= '9' && k < sizeof buf - 1) { buf[k++] = *q; q++; }
    buf[k] = '\0';
    s->clk1.u[0] = rnx_safe_atol(buf, &ovf);
    if (ovf)
        rnx_io_error_exit(&s->io, 7);
    s->clk1.l[0] = 0;
    if (*q == '.') {
        q++;
        k = 0;
        while (*q >= '0' && *q <= '9' && k < sizeof buf - 1) { buf[k++] = *q; q++; }
        buf[k] = '\0';
        s->clk1.l[0] = rnx_safe_atol(buf, &ovf);
        if (ovf)
            rnx_io_error_exit(&s->io, 7);
    }
    if (*p_clock == '-' || *(p_clock + 1) == '-')
        s->clk1.l[0] = -s->clk1.l[0];
    if (s->clk_order < ARC_ORDER)
        s->clk_order++;
    *p_clock = '\0';
}

static void process_clock(Rnx2CrxState *s)
{
    int i;
    for (i = 0; i < s->clk_order; i++) {
        s->clk1.u[i + 1] = rnx_io_chk_sub(&s->io, s->clk1.u[i], s->clk0.u[i]);
        s->clk1.l[i + 1] = rnx_io_chk_sub(&s->io, s->clk1.l[i], s->clk0.l[i]);
    }
}

static int set_sat_table(Rnx2CrxState *s, char *p_new, char *p_old,
                         int nsat_old, int *sattbl)
{
    int i, j;
    char *ps;

    for (i = 0; i < s->nsat; i++, p_new += 3) {
        *sattbl = -1;
        ps = p_old;
        for (j = 0; j < nsat_old; j++, ps += 3) {
            if (strncmp(p_new, ps, 3) == 0) {
                *sattbl = j;
                break;
            }
        }
        for (j = i + 1, ps = p_new + 3; j < s->nsat; j++, ps += 3) {
            if (strncmp(p_new, ps, 3) == 0) {
                if (!s->skip_strange_epoch)
                    rnx_io_error_exit(&s->io, 13);
                return 1;
            }
        }
        sattbl++;
    }
    return 0;
}

static int read_more_sat(Rnx2CrxState *s, int n, char *p, char *base)
{
    char line[MAXCLM];
    do {
        const char *src;
        size_t off, sl, maxcopy;
        p += 36;
        if (read_chk_line(s, line))
            return 1;
        if (line[2] == ' ') {
            src = &line[32];
        } else {
            src = &line[0];
        }
        off = (size_t)(p - base);
        if (off >= MAXCLM)
            return 1;
        maxcopy = (size_t)MAXCLM - 1 - off;
        sl = strlen(src);
        if (sl > maxcopy)
            sl = maxcopy;
        memcpy(p, src, sl);
        p[sl] = '\0';
        n -= 12;
    } while (n > 12);
    return 0;
}

static void take_diff(Rnx2CrxState *s, data_format *py1, data_format *py0)
{
    int k;
    py1->order = py0->order;
    if (py1->order < ARC_ORDER)
        (py1->order)++;
    if (py1->order < 0)
        py1->order = 0;
    if (py1->order > ARC_ORDER)
        py1->order = ARC_ORDER;
    if (py1->order > 0) {
        for (k = 0; k < py1->order; k++) {
            py1->u[k + 1] = rnx_io_chk_sub(&s->io, py1->u[k], py0->u[k]);
            py1->l[k + 1] = rnx_io_chk_sub(&s->io, py1->l[k], py0->l[k]);
        }
    }
}

static void putdiff(Rnx2CrxState *s, long dddu, long dddl)
{
    dddu = rnx_io_chk_add(&s->io, dddu, dddl / 100000);
    dddl %= 100000;
    if (dddu < 0 && dddl > 0) {
        dddu = rnx_io_chk_add(&s->io, dddu, 1);
        dddl -= 100000;
    } else if (dddu > 0 && dddl < 0) {
        dddu = rnx_io_chk_sub(&s->io, dddu, 1);
        dddl += 100000;
    }
    if (dddu == 0) {
        rnx_io_buf_printf(&s->io, "%ld", dddl);
    } else {
        rnx_io_buf_printf(&s->io, "%ld%5.5ld", dddu, (dddl < 0 ? -dddl : dddl));
    }
}

static void put_clock(Rnx2CrxState *s, long du, long dl, int c_order)
{
    du = rnx_io_chk_add(&s->io, du, dl / 100000000);
    dl %= 100000000;
    if (du < 0 && dl > 0) {
        du = rnx_io_chk_add(&s->io, du, 1);
        dl -= 100000000;
    } else if (du > 0 && dl < 0) {
        du = rnx_io_chk_sub(&s->io, du, 1);
        dl += 100000000;
    }
    if (c_order == 0)
        rnx_io_buf_printf(&s->io, "%d&", ARC_ORDER);
    if (du == 0) {
        rnx_io_buf_printf(&s->io, "%ld\n", dl);
    } else {
        rnx_io_buf_printf(&s->io, "%ld%8.8ld\n", du, (dl < 0 ? -dl : dl));
    }
}

static void data(Rnx2CrxState *s, int *sattbl)
{
    data_format *py1;
    int i, j, *i0;
    char *p;

    for (i = 0, i0 = sattbl; i < s->nsat; i++, i0++) {
        for (j = 0, py1 = s->dy1[i]; j < s->ntype_record[i]; j++, py1++) {
            if (py1->order >= 0) {
                if (*i0 < 0 || s->dy0[*i0][j].order == -1) {
                    py1->order = 0;
                    rnx_io_buf_printf(&s->io, "%d&", ARC_ORDER);
                } else {
                    take_diff(s, py1, &s->dy0[*i0][j]);
                    if (py1->u[py1->order] > 100000 || py1->u[py1->order] < -100000) {
                        py1->order = 0;
                        rnx_io_buf_printf(&s->io, "%d&", ARC_ORDER);
                    }
                }
                putdiff(s, py1->u[py1->order], py1->l[py1->order]);
            } else if (*i0 >= 0 && s->rinex_version == 2) {
                s->flag0[*i0][j * 2] = s->flag0[*i0][j * 2 + 1] = ' ';
            }
            if (j < s->ntype_record[i] - 1)
                rnx_io_buf_putc(&s->io, ' ');
        }
        rnx_io_buf_putc(&s->io, ' ');
        if (*i0 < 0) {
            if (s->rinex_version == 2) {
                s->io.p_buff = strdiff(s, "", s->flag[i], s->io.p_buff);
            } else {
                for (p = s->flag[i]; *p != '\0'; p++)
                    rnx_io_buf_putc(&s->io, (*p == ' ') ? '&' : *p);
                rnx_io_buf_putc(&s->io, '\n');
                *s->io.p_buff = '\0';
            }
        } else {
            s->io.p_buff = strdiff(s, s->flag0[*i0], s->flag[i], s->io.p_buff);
        }
    }
}

static char *strdiff(Rnx2CrxState *s, char *s1, char *s2, char *ds)
{
    for (; *s1 != '\0' && *s2 != '\0'; s2++) {
        char c;
        if (*s2 == *(s1++))
            c = ' ';
        else if (*s2 == ' ')
            c = '&';
        else
            c = *s2;
        if ((size_t)(ds - s->io.out_buff) >= MAX_BUFF_SIZE)
            rnx_io_exit(&s->io, RNX_ERR_FAIL);
        *ds++ = c;
    }
    while (*s1) {
        char c = (*s1++ != ' ') ? '&' : ' ';
        if ((size_t)(ds - s->io.out_buff) >= MAX_BUFF_SIZE)
            rnx_io_exit(&s->io, RNX_ERR_FAIL);
        *ds++ = c;
    }
    while (*s2) {
        if ((size_t)(ds - s->io.out_buff) >= MAX_BUFF_SIZE)
            rnx_io_exit(&s->io, RNX_ERR_FAIL);
        *ds++ = *s2++;
    }
    while (ds > s->io.out_buff + 1 && ds[-1] == ' ')
        ds--;
    if ((size_t)(ds - s->io.out_buff) + 2 > MAX_BUFF_SIZE)
        rnx_io_exit(&s->io, RNX_ERR_FAIL);
    *ds++ = '\n';
    *ds = '\0';
    return ds;
}

static int ggetline(Rnx2CrxState *s, data_format *py1, char *flag,
                    char *sat_id, int *ntype_rec)
{
    char line[MAXCLM], *p, *pmax, *p_1st_rec;
    int i, j, nfield, max_field;

    if (read_chk_line(s, line))
        return 1;
    if (s->rinex_version == 2) {
        max_field = 5;
        *ntype_rec = s->ntype;
        p_1st_rec = line;
    } else {
        max_field = s->ntype_gnss[(unsigned char)line[0]];
        *ntype_rec = max_field;
        if (max_field < 0) {
            if (!s->skip_strange_epoch)
                rnx_io_error_exit(&s->io, 21);
            return 1;
        }
        memcpy(sat_id, line, 3);
        p_1st_rec = line + 3;
    }
    if (*ntype_rec < 0 || *ntype_rec > MAXTYPE)
        rnx_io_error_exit(&s->io, 16);
    for (i = 0; i < *ntype_rec; i += max_field) {
        nfield = (*ntype_rec - i < max_field ? *ntype_rec - i : max_field);
        pmax = p_1st_rec + 16 * nfield;

        p = strchr(line, '\0');
        if (p < pmax) {
            while (p < pmax) *p++ = ' ';
            *p = '\0';
        } else {
            for (*p = ' '; p > pmax && *p == ' '; p--) {}
            if (p > pmax) {
                if (!s->skip_strange_epoch)
                    rnx_io_error_exit(&s->io, 9);
                return 1;
            }
        }

        for (j = 0, p = p_1st_rec; j < nfield; j++, p += 16, py1++) {
            if (*(p + 10) == '.') {
                *flag++ = *(p + 14);
                *flag++ = *(p + 15);
                *(p + 14) = '\0';
                read_value(s, p, &(py1->u[0]), &(py1->l[0]));
                py1->order = 0;
            } else if (strncmp(p, "              ", 14) == 0) {
                if (s->rinex_version == 2 && strncmp((p + 14), "  ", 2) != 0)
                    rnx_io_error_exit(&s->io, 20);
                *flag++ = *(p + 14);
                *flag++ = *(p + 15);
                py1->order = -1;
            } else {
                if (!s->skip_strange_epoch)
                    rnx_io_error_exit(&s->io, 10);
                return 1;
            }
        }
        if (i + max_field < *ntype_rec) {
            if (read_chk_line(s, line))
                return 1;
        }
    }
    *flag = '\0';
    return 0;
}

static void read_value(Rnx2CrxState *s, char *p, long *pu, long *pl)
{
    char f[16];
    char *p7, *p8, *p9;
    int ovf = 0;

    memcpy(f, p, 14);
    f[14] = '\0';
    p7 = f + 7;
    p8 = p7 + 1;
    p9 = p8 + 1;

    *(p9 + 1) = *p9;
    *p9 = *p8;
    *pl = rnx_safe_atol(p9, &ovf);
    if (ovf)
        rnx_io_error_exit(&s->io, 10);

    if (*p7 == ' ') {
        *pu = 0;
    } else if (*p7 == '-') {
        *pu = 0;
        if (*pl == LONG_MIN)
            rnx_io_error_exit(&s->io, 10);
        *pl = -*pl;
    } else {
        *p8 = '.';
        *pu = rnx_safe_atol(f, &ovf);
        if (ovf)
            rnx_io_error_exit(&s->io, 10);
        if (*pu < 0) {
            if (*pl == LONG_MIN)
                rnx_io_error_exit(&s->io, 10);
            *pl = -*pl;
        }
    }
}

static int rnx2crx_body(Rnx2CrxState *s)
{
    char newline[MAXCLM];
    char dummy[2] = {'\0', '\0'};
    char *p, *p_event, *p_nsat, *p_satlst, *p_satold, *p_clock;
    int sattbl[MAXSAT], i, j, shift_clk;

    header(s);
    if (s->rinex_version == 2) {
        p_event = &newline[28];
        p_nsat = &newline[29];
        p_satlst = &newline[32];
        p_satold = &s->oldline[32];
        p_clock = &newline[68];
        shift_clk = 1;
    } else {
        p_event = &newline[31];
        p_nsat = &newline[32];
        p_satlst = &newline[41];
        p_satold = &s->oldline[41];
        p_clock = &newline[41];
        shift_clk = 4;
    }

    for (CLEAR_BUFF;; rnx_flush_buff(s)) {
    SKIP:
        if (!get_next_epoch(s, newline))
            no_error_exit(s);

        dummy[0] = *p_event;
        dummy[1] = '\0';
        if (rnx_safe_atoi(dummy) > 1) {
            put_event_data(s, newline);
            initialize_all(s, 0);
            continue;
        }

        if (s->ep_reset > 0 && ++s->ep_count > s->ep_reset)
            initialize_all(s, 1);

        if (strchr(newline, '\0') > p_clock) {
            read_clock(s, p_clock, shift_clk);
        } else {
            s->clk_order = -1;
        }

        s->nsat = rnx_safe_atoi(p_nsat);
        if (s->nsat > MAXSAT || s->nsat < 0)
            rnx_io_error_exit(&s->io, 8);
        if (s->nsat > 12 && s->rinex_version == 2)
            read_more_sat(s, s->nsat, p_satlst, newline);

        for (i = 0, p = p_satlst; i < s->nsat; i++, p += 3) {
            if (ggetline(s, s->dy1[i], s->flag[i], p, &s->ntype_record[i])) {
                CLEAR_BUFF;
                s->exit_status = EXIT_WARNING;
                goto SKIP;
            }
        }
        *p = '\0';

        if (set_sat_table(s, p_satlst, p_satold, s->nsat_old, sattbl)) {
            CLEAR_BUFF;
            s->exit_status = EXIT_WARNING;
            continue;
        }

        s->io.p_buff = strdiff(s, s->oldline, newline, s->io.p_buff);
        if (s->clk_order > -1) {
            if (s->clk_order > 0)
                process_clock(s);
            put_clock(s, s->clk1.u[s->clk_order], s->clk1.l[s->clk_order], s->clk_order);
        } else {
            rnx_io_buf_putc(&s->io, '\n');
        }
        data(s, sattbl);
        *s->io.p_buff = '\0';

        s->nsat_old = s->nsat;
        memcpy(s->oldline, newline, strlen(newline) + 1);
        s->clk0 = s->clk1;
        for (i = 0; i < s->nsat; i++) {
            size_t fl = strlen(s->flag[i]);
            if (fl > (size_t)(MAXTYPE * 2))
                fl = MAXTYPE * 2;
            memcpy(s->flag0[i], s->flag[i], fl + 1);
            for (j = 0; j < s->ntype_record[i]; j++)
                s->dy0[i][j] = s->dy1[i][j];
        }
    }
    return 0;
}

static void no_error_exit(Rnx2CrxState *s)
{
    rnx_io_exit(&s->io, s->exit_status == EXIT_WARNING ? RNX_ERR_WARNING : RNX_OK);
}

int rnx2crx_mem(const unsigned char *in, size_t in_len,
                unsigned char **out, size_t *out_len,
                size_t max_out, long ep_reset, int skip_strange)
{
    Rnx2CrxState *s;
    int rc;
    size_t i;

    if (out) *out = NULL;
    if (out_len) *out_len = 0;
    if (!out || !out_len)
        return RNX_ERR_FAIL;
    if (!in && in_len)
        return RNX_ERR_FAIL;
    for (i = 0; i < in_len; i++) {
        if (in[i] == '\0')
            return RNX_ERR_FAIL; /* embedded NUL rejected */
    }

    s = (Rnx2CrxState *)calloc(1, sizeof(*s));
    if (!s)
        return RNX_ERR_NOMEM;

    s->top_buff = &s->io.out_buff[1];
    s->io.p_buff = s->top_buff;
    s->io.out_buff[0] = 'x';
    s->io.out_buff[1] = '\0';
    s->io.in.data = in;
    s->io.in.len = in_len;
    s->io.in.pos = 0;
    s->ep_reset = ep_reset;
    s->skip_strange_epoch = skip_strange;
    s->exit_status = EXIT_SUCCESS;
    s->clk_order = 0;
    s->nsat_old = 0;
    s->oldline[0] = '&';
    s->oldline[1] = '\0';
    for (i = 0; i < 256; i++)
        s->ntype_gnss[i] = -1;

    if (rnx_memout_init(&s->io.out, 4096, max_out) != 0) {
        free(s);
        return RNX_ERR_NOMEM;
    }

    if (setjmp(s->io.jb) == 0) {
        rnx2crx_body(s);
        rc = RNX_ERR_FAIL;
    } else {
        rc = s->io.jump_code;
    }

    if (rc == RNX_OK) {
        *out = s->io.out.data;
        *out_len = s->io.out.len;
        s->io.out.data = NULL;
    }
    rnx_memout_free(&s->io.out);
    free(s);
    return rc;
}
