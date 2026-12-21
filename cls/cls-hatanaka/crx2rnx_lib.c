/****************************************************************************/
/*     program name : CRX2RNX  (library adaptation: crx2rnx_lib.c)          */
/*                                                                          */
/*     Program to recover the RINEX file from Compact RINEX file            */
/*     Created by Yuki HATANAKA / Geospatial Information Authority of Japan */
/*                                                                          */
/*     Copyright (c) 2007 Geospatial Information Authority of Japan. All rights reserved. */
/*                                                                          */
/*     Modified work (FreeArc-c CLS plugin "cls-hatanaka"):                 */
/*     This is a MODIFIED version of the official RNXCMP source crx2rnx.c   */
/*     (https://github.com/valgur/hatanaka.git, commit                      */
/*     1a206997dd049fc14c0a3b105aa2f2e765257249), made reentrant, in-memory,*/ 
/*     without stdio or exit().                                            */
/*       - all global/static mutable variables moved into a per-call heap   */
/*         state (reentrant, CLS_THREAD_SAFE = 1);                          */
/*       - stdin/stdout replaced by bounded in-memory readers/writers;      */
/*       - printf/sprintf replaced by bounded output helpers;               */
/*       - exit()/error_exit() replaced by an instance-local longjmp that   */
/*         never crosses ClsMain;                                           */
/*       - unbound strcpy/sprintf hardening, signed overflow checks and     */
/*         out-of-range guards for adversarial Compact RINEX input.         */
/*                                                                          */
/*     Based on official RNXCMP ver.4.1.0 (2021-12-22 / 2022-01-06).        */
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

#define PROGNAME "CRX2RNX"
#define MAXSAT    RNX_MAXSAT
#define MAXTYPE   RNX_MAXTYPE
#define MAXCLM    RNX_MAXCLM
#define MAX_BUFF_SIZE RNX_MAX_BUFF_SIZE
#define MAX_DIFF_ORDER RNX_MAX_DIFF_ORDER

#define EXIT_SUCCESS 0
#define EXIT_FAILURE 1
#define EXIT_WARNING 2

typedef struct clock_format {
    long u[MAX_DIFF_ORDER + 1];
    long l[MAX_DIFF_ORDER + 1];
} clock_format;

typedef struct data_format {
    long u[MAX_DIFF_ORDER + 1];
    long l[MAX_DIFF_ORDER + 1];
    int order;
    int arc_order;
} data_format;

typedef struct Crx2RnxState {
    clock_format clk1, clk0;
    data_format dy1[MAXSAT][MAXTYPE], dy0[MAXSAT][MAXTYPE];
    char flag1[MAXSAT][MAXTYPE * 2 + 1];
    char flag[MAXSAT][MAXTYPE * 2 + 1];

    int rinex_version;
    int crinex_version;
    int nsat;
    int ntype;
    int ntype_gnss[256];
    int ntype_record[MAXSAT];
    int clk_order;
    int clk_arc_order;
    char ep_top_from;
    char ep_top_to;
    long nl_count;
    int skip;
    int exit_status;

    RnxIo io;

    char line[MAXCLM];
    char sat_lst_old[MAXSAT * 3];
    int nsat1;
    char dline[MAXCLM];
    char dflag[MAXSAT][MAXTYPE * 2 + 1];

} Crx2RnxState;

static long chk_mul10(Crx2RnxState *s, long a)
{
    if (a > LONG_MAX / 10 || a < LONG_MIN / 10)
        rnx_io_error_exit(&s->io, 18);
    return a * 10;
}

/* CHOP_LF equivalent: strip "\n" and optional preceding "\r" */
static void chop_lf(char *q)
{
    char *p = strchr(q, '\n');
    if (p != NULL) {
        if (p > q && *(p - 1) == '\r')
            p--;
        *p = '\0';
    }
}

/* CHOP_BLANK equivalent: trim trailing spaces (never removes the first char) */
static char *chop_blank(char *q)
{
    char *p = strchr(q, '\0');
    if (p == q)
        return p;
    do {
        p--;
    } while (*p == ' ' && p > q);
    p++;
    *p = '\0';
    return p;
}

/* ====================================================================== */
/* Ported CRX2RNX functions                                               */
/* ====================================================================== */

static void header(Crx2RnxState *s);
static int  put_event_data(Crx2RnxState *s, char *dline, char *p_event);
static void skip_to_next(Crx2RnxState *s, char *dline);
static void process_clock(Crx2RnxState *s);
static void set_sat_table(Crx2RnxState *s, char *p_new, char *p_old, int nsat1, int *sattbl);
static void data(Crx2RnxState *s, char *p_sat_lst, int *sattbl, char dflag[][MAXTYPE * 2 + 1]);
static void repair(Crx2RnxState *s, char *dst, size_t cap, const char *ds);
static int  getdiff(Crx2RnxState *s, data_format *y, data_format *dy0, int i0, char *dflag);
static void putfield(Crx2RnxState *s, data_format *y, char *flag);
static void read_clock(Crx2RnxState *s, char *dline, long *yu, long *yl);
static void print_clock(Crx2RnxState *s, long yu, long yl, int shift_clk);
static int  read_chk_line(Crx2RnxState *s, char *line);
static void no_error_exit(Crx2RnxState *s);

static int read_chk_line(Crx2RnxState *s, char *line)
{
    char *p;
    s->nl_count++;
    if (rnx_io_fgets(&s->io, line, MAXCLM) == NULL)
        rnx_io_error_exit(&s->io, 8);
    if ((p = strchr(line, '\n')) == NULL) {
        if (rnx_io_getc(&s->io) == -1)
            rnx_io_error_exit(&s->io, 8);
        if (!s->skip)
            rnx_io_error_exit(&s->io, 13);
        return 1;
    }
    if (p > line && *(p - 1) == '\r')
        p--;
    *p = '\0';
    return 0;
}

static void header(Crx2RnxState *s)
{
    char line[MAXCLM];
    if (read_chk_line(s, line) == 1)
        rnx_io_error_exit(&s->io, 5);
    s->crinex_version = rnx_safe_atoi(line);
    if ((strncmp(&line[0], "1.0", 3) != 0 && strncmp(&line[0], "3.0", 3) != 0) ||
        strncmp(&line[60], "CRINEX VERS   / TYPE", 19) != 0)
        rnx_io_error_exit(&s->io, 5);
    if (read_chk_line(s, line) == 1)
        rnx_io_error_exit(&s->io, 8);
    if (read_chk_line(s, line) == 1)
        rnx_io_error_exit(&s->io, 8);
    chop_blank(line);
    rnx_io_out_printf(&s->io, "%s\n", line);
    if (strncmp(&line[60], "RINEX VERSION / TYPE", 20) != 0 ||
        (line[5] != '2' && line[5] != '3' && line[5] != '4'))
        rnx_io_error_exit(&s->io, 15);
    s->rinex_version = rnx_safe_atoi(line);

    do {
        read_chk_line(s, line);
        chop_blank(line);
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

static void read_clock(Crx2RnxState *s, char *dline, long *yu, long *yl)
{
    char *p, *s_end, *p1;
    int ovf = 0;

    p = dline;
    if (*p == '\0') {
        s->clk_order = -1;
    } else {
        if (*(p + 1) == '&') {
            s->clk_arc_order = rnx_safe_atoi(p);
            if (s->clk_arc_order > MAX_DIFF_ORDER || s->clk_arc_order < 0)
                rnx_io_error_exit(&s->io, 7);
            s->clk_order = -1;
            p += 2;
        }
        p1 = p;
        if (*p == '-')
            p1++;
        s_end = strchr(p1, '\0');
        if ((s_end - p1) < 9) {
            *yu = 0;
            *yl = rnx_safe_atol(p, &ovf);
            if (ovf)
                rnx_io_error_exit(&s->io, 7);
        } else {
            s_end -= 8;
            *yl = rnx_safe_atol(s_end, &ovf);
            if (ovf)
                rnx_io_error_exit(&s->io, 7);
            *s_end = '\0';
            *yu = rnx_safe_atol(p, &ovf);
            if (ovf)
                rnx_io_error_exit(&s->io, 7);
            if (*yu < 0) {
                if (*yl == LONG_MIN)
                    rnx_io_error_exit(&s->io, 7);
                *yl = -*yl;
            }
        }
    }
}

static void process_clock(Crx2RnxState *s)
{
    int i, j;
    if (s->clk_order < s->clk_arc_order) {
        s->clk_order++;
        if (s->clk_order > MAX_DIFF_ORDER)
            rnx_io_error_exit(&s->io, 7);
        for (i = 0, j = 1; i < s->clk_order; i++, j++) {
            s->clk1.u[j] = rnx_io_chk_add(&s->io, s->clk1.u[i], s->clk0.u[i]);
            s->clk1.l[j] = rnx_io_chk_add(&s->io, s->clk1.l[i], s->clk0.l[i]);
            s->clk1.u[j] = rnx_io_chk_add(&s->io, s->clk1.u[j], s->clk1.l[j] / 100000000);
            s->clk1.l[j] %= 100000000;
        }
    } else {
        if (s->clk_order > MAX_DIFF_ORDER)
            s->clk_order = MAX_DIFF_ORDER;
        for (i = 0, j = 1; i < s->clk_order; i++, j++) {
            s->clk1.u[j] = rnx_io_chk_add(&s->io, s->clk1.u[i], s->clk0.u[j]);
            s->clk1.l[j] = rnx_io_chk_add(&s->io, s->clk1.l[i], s->clk0.l[j]);
            s->clk1.u[j] = rnx_io_chk_add(&s->io, s->clk1.u[j], s->clk1.l[j] / 100000000);
            s->clk1.l[j] %= 100000000;
        }
    }
}

static int put_event_data(Crx2RnxState *s, char *dline, char *p_event)
{
    int i, n;

    do {
        dline[0] = s->ep_top_to;
        chop_blank(dline);
        rnx_io_out_printf(&s->io, "%s\n", dline);
        if (strlen(dline) > 29) {
            n = rnx_safe_atoi(p_event + 1);
            if (n < 0)
                n = 0;
            for (i = 0; i < n; i++) {
                read_chk_line(s, dline);
                chop_blank(dline);
                rnx_io_out_printf(&s->io, "%s\n", dline);
                if (strncmp(&dline[60], "# / TYPES OF OBSERV", 19) == 0 && dline[5] != ' ') {
                    s->ntype = rnx_safe_atoi(dline);
                    if (s->ntype > MAXTYPE || s->ntype < 0)
                        rnx_io_error_exit(&s->io, 16);
                } else if (strncmp(&dline[60], "SYS / # / OBS TYPES", 19) == 0) {
                    if (dline[0] != ' ') {
                        unsigned char gi = (unsigned char)dline[0];
                        s->ntype_gnss[gi] = rnx_safe_atoi(&dline[3]);
                        if (s->ntype_gnss[gi] > MAXTYPE || s->ntype_gnss[gi] < 0)
                            rnx_io_error_exit(&s->io, 16);
                    }
                }
            }
        }

        do {
            s->nl_count++;
            if (rnx_io_fgets(&s->io, dline, MAXCLM) == NULL)
                no_error_exit(s);
        } while (s->crinex_version >= 3 && dline[0] == '&');
        chop_lf(dline);

        if (dline[0] != s->ep_top_from || strlen(dline) < 29 ||
            !isdigit((unsigned char)*p_event)) {
            if (!s->skip)
                rnx_io_error_exit(&s->io, 9);
            return 1;
        }
    } while (*p_event != '0' && *p_event != '1');
    return 0;
}

static void skip_to_next(Crx2RnxState *s, char *dline)
{
    char *p;
    s->exit_status = EXIT_WARNING;
    if (s->rinex_version == 2) {
        p = dline + 3;
    } else {
        p = dline + 6;
    }

    do {
        s->nl_count++;
        if (rnx_io_fgets(&s->io, dline, MAXCLM) == NULL) {
            if (s->rinex_version == 2) {
                rnx_io_out_printf(&s->io, "%29d%3d\n%-60sCOMMENT\n", 4, 1,
                           "  *** Some epochs are skipped by CRX2RNX ***");
            } else {
                rnx_io_out_printf(&s->io, ">%31d%3d\n%-60sCOMMENT\n", 4, 1,
                           "  *** Some epochs are skipped by CRX2RNX ***");
            }
            no_error_exit(s);
        }
    } while (dline[0] != s->ep_top_from || strlen(dline) < 29 || *p != ' ' ||
             *(p + 3) != ' ' || *(p + 6) != ' ' || *(p + 9) != ' ' ||
             *(p + 12) != ' ' || *(p + 23) != ' ' || *(p + 24) != ' ' ||
             !isdigit((unsigned char)*(p + 25)));

    chop_lf(dline);
    if (s->rinex_version == 2) {
        rnx_io_out_printf(&s->io, "%29d%3d\n%-60sCOMMENT\n", 4, 1,
                   "  *** Some epochs are skipped by CRX2RNX ***");
    } else {
        rnx_io_out_printf(&s->io, ">%31d%3d\n%-60sCOMMENT\n", 4, 1,
                   "  *** Some epochs are skipped by CRX2RNX ***");
    }
}

static void set_sat_table(Crx2RnxState *s, char *p_new, char *p_old,
                          int nsat1, int *sattbl)
{
    int i, j;
    char *ps;

    if (s->rinex_version == 2) {
        for (i = 0; i < s->nsat; i++)
            s->ntype_record[i] = s->ntype;
    } else {
        for (i = 0, ps = p_new; i < s->nsat; i++, ps += 3) {
            s->ntype_record[i] = s->ntype_gnss[(unsigned char)*ps];
            if (s->ntype_record[i] < 0 || s->ntype_record[i] > MAXTYPE)
                rnx_io_error_exit(&s->io, 20);
        }
    }
    for (i = 0; i < s->nsat; i++, p_new += 3) {
        *sattbl = -1;
        for (j = 0, ps = p_old; j < nsat1; j++, ps += 3) {
            if (strncmp(p_new, ps, 3) == 0) {
                *sattbl = j;
                break;
            }
        }
        sattbl++;
    }
}

static void repair(Crx2RnxState *s, char *dst, size_t cap, const char *ds)
{
    char *start = dst;
    size_t off, remaining, dl, k;
    (void)s;

    for (; *dst != '\0' && *ds != '\0'; ds++, dst++) {
        if (*ds == ' ')
            continue;
        if (*ds == '&')
            *dst = ' ';
        else
            *dst = *ds;
    }
    if (*ds != '\0') {
        off = (size_t)(dst - start);
        remaining = (cap > off) ? cap - off : 0;
        dl = strlen(ds);
        if (dl > remaining)
            dl = remaining;
        for (k = 0; k < dl; k++)
            dst[k] = (ds[k] == '&') ? ' ' : ds[k];
        dst[dl] = '\0';
    }
}

static int getdiff(Crx2RnxState *s, data_format *y, data_format *dy0, int i0,
                   char *dflag)
{
    int j, length, ovf;
    char *p, *s1, *s2, *sxt;
    char line[MAXCLM];
    char *fields[MAXTYPE];

    if (read_chk_line(s, line) != 0)
        return 1;

    /* Bounded equivalent of the upstream field-splitting loop. */
    p = line;
    j = 0;
    while (j < s->ntype) {
        fields[j] = p;
        while (*p != '\0' && *p != ' ')
            p++;
        if (*p == ' ') {
            *p = '\0';
            p++;
            j++;
        } else {
            j++;
            while (j < s->ntype)
                fields[j++] = p;
            break;
        }
    }
    {
        size_t fl = strlen(p);
        size_t cap = (size_t)s->ntype * 2;
        if (fl > cap)
            fl = cap;
        memcpy(dflag, p, fl);
        dflag[fl] = '\0';
    }

    for (j = 0; j < s->ntype; j++, y++, dy0++) {
        s1 = fields[j];
        if (*s1 == '\0') {
            y->arc_order = -1;
            y->order = -1;
        } else {
            if (*(s1 + 1) == '&') {
                y->order = -1;
                y->arc_order = rnx_safe_atoi(s1);
                s1 += 2;
                if (y->arc_order > MAX_DIFF_ORDER || y->arc_order < 0)
                    rnx_io_error_exit(&s->io, 7);
            } else if (i0 < 0) {
                if (!s->skip)
                    rnx_io_error_exit(&s->io, 11);
                return 1;
            } else if (dy0->arc_order < 0) {
                if (!s->skip)
                    rnx_io_error_exit(&s->io, 12);
                return 1;
            } else {
                y->order = dy0->order;
                y->arc_order = dy0->arc_order;
            }
            length = (int)strlen(s1);
            if (*s1 == '-')
                length--;
            if (length < 6) {
                y->u[0] = 0;
                ovf = 0;
                y->l[0] = rnx_safe_atol(s1, &ovf);
                if (ovf)
                    rnx_io_error_exit(&s->io, 7);
            } else {
                s2 = s1 + strlen(s1);
                sxt = s2 - 5;
                ovf = 0;
                y->l[0] = rnx_safe_atol(sxt, &ovf);
                if (ovf)
                    rnx_io_error_exit(&s->io, 7);
                *sxt = '\0';
                y->u[0] = rnx_safe_atol(s1, &ovf);
                if (ovf)
                    rnx_io_error_exit(&s->io, 7);
                if (y->u[0] < 0) {
                    if (y->l[0] == LONG_MIN)
                        rnx_io_error_exit(&s->io, 7);
                    y->l[0] = -y->l[0];
                }
            }
        }
    }
    return 0;
}

static void putfield(Crx2RnxState *s, data_format *y, char *flag)
{
    int i = y->order;
    if (i < 0 || i > MAX_DIFF_ORDER)
        rnx_io_error_exit(&s->io, 17);

    if (y->u[i] < 0 && y->l[i] > 0) {
        y->u[i] = rnx_io_chk_add(&s->io, y->u[i], 1);
        y->l[i] -= 100000;
    } else if (y->u[i] > 0 && y->l[i] < 0) {
        y->u[i] = rnx_io_chk_sub(&s->io, y->u[i], 1);
        y->l[i] += 100000;
    }

    if (y->u[i] != 0) {
        rnx_io_buf_printf(&s->io, "%8ld %5.5ld%c%c", y->u[i], (y->l[i] < 0 ? -y->l[i] : y->l[i]),
                   *flag, *(flag + 1));
        if ((size_t)(s->io.p_buff - s->io.out_buff) < 8)
            rnx_io_error_exit(&s->io, 17);
        s->io.p_buff[-8] = s->io.p_buff[-7];
        s->io.p_buff[-7] = s->io.p_buff[-6];
        if (y->u[i] > 99999999 || y->u[i] < -9999999)
            rnx_io_error_exit(&s->io, 17);
    } else {
        rnx_io_buf_printf(&s->io, "         %5.5ld%c%c", (y->l[i] < 0 ? -y->l[i] : y->l[i]),
                   *flag, *(flag + 1));
        if ((size_t)(s->io.p_buff - s->io.out_buff) < 9)
            rnx_io_error_exit(&s->io, 17);
        if (s->io.p_buff[-7] != '0') {
            s->io.p_buff[-8] = s->io.p_buff[-7];
            s->io.p_buff[-7] = s->io.p_buff[-6];
            if (y->l[i] < 0)
                s->io.p_buff[-9] = '-';
        } else if (s->io.p_buff[-6] != '0') {
            s->io.p_buff[-7] = s->io.p_buff[-6];
            s->io.p_buff[-8] = (y->l[i] < 0) ? '-' : ' ';
        } else {
            s->io.p_buff[-7] = (y->l[i] < 0) ? '-' : ' ';
        }
    }
    s->io.p_buff[-6] = '.';
}

static void data(Crx2RnxState *s, char *p_sat_lst, int *sattbl,
                 char dflag[][MAXTYPE * 2 + 1])
{
    data_format *py1, *py0;
    int i, j, k, k1, *i0;
    char *p;

    for (i = 0, i0 = sattbl, p = p_sat_lst; i < s->nsat; i++, i0++, p += 3) {
        s->ntype = s->ntype_record[i];
        if (s->rinex_version >= 3) {
            if (rnx_io_buf_room(&s->io) < 3)
                rnx_io_error_exit(&s->io, 17);
            s->io.p_buff[0] = p[0];
            s->io.p_buff[1] = p[1];
            s->io.p_buff[2] = p[2];
            s->io.p_buff += 3;
        }
        if (*i0 < 0) {
            if (s->rinex_version >= 3) {
                s->flag[i][0] = '\0';
            } else {
                int width = s->ntype * 2;
                size_t fl;
                memcpy(s->flag[i], dflag[i], (size_t)width);
                s->flag[i][width] = '\0';
                fl = strlen(s->flag[i]);
                if (fl > (size_t)width)
                    fl = (size_t)width;
                memset(s->flag[i] + fl, ' ', (size_t)width - fl);
                s->flag[i][width] = '\0';
            }
        } else {
            int width = s->ntype * 2;
            memcpy(s->flag[i], s->flag1[*i0], (size_t)width);
            s->flag[i][width] = '\0';
        }
        repair(s, s->flag[i], (size_t)MAXTYPE * 2, dflag[i]);

        for (j = 0, py1 = s->dy1[i]; j < s->ntype; j++, py1++) {
            if (py1->arc_order >= 0) {
                int idx0 = (*i0 < 0) ? 0 : *i0;
                py0 = &s->dy0[idx0][j];
                if (py1->order < py1->arc_order) {
                    (py1->order)++;
                    if (py1->order > MAX_DIFF_ORDER)
                        rnx_io_error_exit(&s->io, 7);
                    for (k = 0, k1 = 1; k < py1->order; k++, k1++) {
                        py1->u[k1] = rnx_io_chk_add(&s->io, py1->u[k], py0->u[k]);
                        py1->l[k1] = rnx_io_chk_add(&s->io, py1->l[k], py0->l[k]);
                        py1->u[k1] = rnx_io_chk_add(&s->io, py1->u[k1], py1->l[k1] / 100000);
                        py1->l[k1] %= 100000;
                    }
                } else {
                    if (py1->order > MAX_DIFF_ORDER)
                        py1->order = MAX_DIFF_ORDER;
                    for (k = 0, k1 = 1; k < py1->order; k++, k1++) {
                        py1->u[k1] = rnx_io_chk_add(&s->io, py1->u[k], py0->u[k1]);
                        py1->l[k1] = rnx_io_chk_add(&s->io, py1->l[k], py0->l[k1]);
                        py1->u[k1] = rnx_io_chk_add(&s->io, py1->u[k1], py1->l[k1] / 100000);
                        py1->l[k1] %= 100000;
                    }
                }
                putfield(s, py1, &s->flag[i][j * 2]);
            } else {
                if (s->crinex_version == 1) {
                    if (rnx_io_buf_room(&s->io) < 16)
                        rnx_io_error_exit(&s->io, 17);
                    memset(s->io.p_buff, ' ', 16);
                    s->io.p_buff += 16;
                    *s->io.p_buff = '\0';
                    s->flag[i][j * 2] = s->flag[i][j * 2 + 1] = ' ';
                } else {
                    rnx_io_buf_printf(&s->io, "              %c%c", s->flag[i][j * 2], s->flag[i][j * 2 + 1]);
                }
            }
            if ((j + 1) == s->ntype || (s->rinex_version == 2 && (j + 1) % 5 == 0)) {
                while (s->io.p_buff > s->io.out_buff && s->io.p_buff[-1] == ' ')
                    s->io.p_buff--;
                rnx_io_buf_putc(&s->io, '\n');
            }
        }
    }
}

static void print_clock(Crx2RnxState *s, long yu, long yl, int shift_clk)
{
    char tmp[48];
    char *p_tmp, *p;
    int n, sgn;
    long val;
    size_t idx;

    if (yu < 0 && yl > 0) {
        yu = rnx_io_chk_add(&s->io, yu, 1);
        yl -= 100000000;
    } else if (yu > 0 && yl < 0) {
        yu = rnx_io_chk_sub(&s->io, yu, 1);
        yl += 100000000;
    }

    sgn = (yl < 0) ? -1 : 1;
    val = rnx_io_chk_add(&s->io, chk_mul10(s, yu), sgn);
    n = (int)rnx_fmt(tmp, sizeof tmp, "%.*ld", shift_clk + 1, val);
    if (n <= 0 || (size_t)n >= sizeof tmp)
        rnx_io_error_exit(&s->io, 17);
    n--;
    if (n < shift_clk)
        rnx_io_error_exit(&s->io, 17);
    p_tmp = &tmp[n];
    *p_tmp = '\0';
    p_tmp -= shift_clk;
    rnx_io_buf_printf(&s->io, "  .%s", p_tmp);
    if (n > shift_clk) {
        p_tmp--;
        idx = (size_t)(s->io.p_buff - s->io.out_buff);
        if (idx < (size_t)shift_clk + 3)
            rnx_io_error_exit(&s->io, 17);
        p = s->io.p_buff - shift_clk - 2;
        *p = *p_tmp;
        if (n > shift_clk + 1) {
            if (p - 1 < s->io.out_buff)
                rnx_io_error_exit(&s->io, 17);
            *(p - 1) = *(p_tmp - 1);
            if (n > shift_clk + 2)
                rnx_io_error_exit(&s->io, 17);
        }
    }
    rnx_io_buf_printf(&s->io, "%8.8ld\n", (yl < 0 ? -yl : yl));
}

static void no_error_exit(Crx2RnxState *s)
{
    rnx_io_exit(&s->io, s->exit_status == EXIT_WARNING ? RNX_ERR_WARNING : RNX_OK);
}

static void crx2rnx_body(Crx2RnxState *s)
{
    char *p;
    int i, j, *i0;
    size_t offset;
    char *p_event, *p_nsat, *p_satlst;
    int shift_clk;
    int n;
    int sattbl[MAXSAT];

    header(s);
    if (s->rinex_version == 2) {
        s->ep_top_from = '&';
        s->ep_top_to = ' ';
        p_event = &s->dline[28];
        p_nsat = &s->line[29];
        p_satlst = &s->line[32];
        shift_clk = 1;
        offset = 3;
    } else {
        s->ep_top_from = '>';
        s->ep_top_to = '>';
        p_event = &s->dline[31];
        p_nsat = &s->line[32];
        p_satlst = &s->line[41];
        shift_clk = 4;
        offset = 6;
    }

    while (rnx_io_fgets(&s->io, s->dline, MAXCLM) != NULL) {
        s->nl_count++;
        chop_lf(s->dline);
    SKIP:
        if (s->crinex_version == 3) {
            while (s->dline[0] == '&') {
                s->nl_count++;
                if (rnx_io_fgets(&s->io, s->dline, MAXCLM) == NULL)
                    no_error_exit(s);
                chop_lf(s->dline);
            }
        }
        if (s->dline[0] == s->ep_top_from) {
            s->dline[0] = s->ep_top_to;
            if (*p_event != '0' && *p_event != '1') {
                if (put_event_data(s, s->dline, p_event) != 0)
                    skip_to_next(s, s->dline);
                goto SKIP;
            }
            s->line[0] = '\0';
            s->nsat1 = 0;
        } else if (s->dline[0] == '\032') {
            no_error_exit(s);
        }
        repair(s, s->line, (size_t)MAXCLM - 1, s->dline);
        p = &s->line[offset];
        if (s->line[0] != s->ep_top_to || strlen(s->line) < (size_t)(26 + offset) ||
            *(p + 23) != ' ' || *(p + 24) != ' ' ||
            !isdigit((unsigned char)*(p + 25))) {
            skip_to_next(s, s->dline);
            goto SKIP;
        }
        chop_blank(s->line);

        s->nsat = rnx_safe_atoi(p_nsat);
        if (s->nsat > MAXSAT || s->nsat < 0)
            rnx_io_error_exit(&s->io, 6);

        set_sat_table(s, p_satlst, s->sat_lst_old, s->nsat1, sattbl);
        if (read_chk_line(s, s->dline) != 0) {
            skip_to_next(s, s->dline);
            goto SKIP;
        }
        read_clock(s, s->dline, s->clk1.u, s->clk1.l);
        for (i = 0, i0 = sattbl; i < s->nsat; i++, i0++) {
            int idx0 = (*i0 < 0) ? 0 : *i0;
            s->ntype = s->ntype_record[i];
            if (getdiff(s, s->dy1[i], s->dy0[idx0], *i0, s->dflag[i]) != 0) {
                skip_to_next(s, s->dline);
                goto SKIP;
            }
        }

        if (s->dline[0] != '\0')
            process_clock(s);
        s->io.p_buff = s->io.out_buff;

        if (s->rinex_version == 2) {
            if (s->clk_order >= 0) {
                rnx_io_buf_printf(&s->io, "%-68.68s", s->line);
                print_clock(s, s->clk1.u[s->clk_order], s->clk1.l[s->clk_order], shift_clk);
            } else {
                rnx_io_buf_printf(&s->io, "%.68s\n", s->line);
            }
            for (p = &s->line[68], n = s->nsat - 12; n > 0; n -= 12, p += 36)
                rnx_io_buf_printf(&s->io, "%32.s%.36s\n", " ", p);
        } else {
            if (s->clk_order >= 0) {
                rnx_io_buf_printf(&s->io, "%.41s", s->line);
                print_clock(s, s->clk1.u[s->clk_order], s->clk1.l[s->clk_order], shift_clk);
            } else {
                rnx_io_buf_printf(&s->io, "%.41s", s->line);
                s->io.p_buff = chop_blank(s->io.out_buff);
                rnx_io_buf_putc(&s->io, '\n');
            }
        }

        data(s, p_satlst, sattbl, s->dflag);

        *s->io.p_buff = '\0';
        rnx_io_out_append(&s->io, s->io.out_buff, (size_t)(s->io.p_buff - s->io.out_buff));

        s->nsat1 = s->nsat;
        s->clk0 = s->clk1;
        memcpy(s->sat_lst_old, p_satlst, (size_t)s->nsat * 3);
        for (i = 0; i < s->nsat; i++) {
            int width = s->ntype_record[i] * 2;
            if (width < 0)
                width = 0;
            if (width > MAXTYPE * 2)
                width = MAXTYPE * 2;
            memcpy(s->flag1[i], s->flag[i], (size_t)width);
            s->flag1[i][width] = '\0';
            for (j = 0; j < s->ntype_record[i]; j++)
                s->dy0[i][j] = s->dy1[i][j];
        }
    }
    no_error_exit(s);
}

int crx2rnx_mem(const unsigned char *in, size_t in_len,
                unsigned char **out, size_t *out_len,
                size_t max_out, int skip)
{
    Crx2RnxState *s;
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
            return RNX_ERR_FAIL;
    }

    s = (Crx2RnxState *)calloc(1, sizeof(*s));
    if (!s)
        return RNX_ERR_NOMEM;

    s->io.in.data = in;
    s->io.in.len = in_len;
    s->io.in.pos = 0;
    s->skip = skip;
    s->exit_status = EXIT_SUCCESS;
    s->clk_order = 0;
    s->clk_arc_order = 0;
    for (i = 0; i < 256; i++)
        s->ntype_gnss[i] = -1;

    if (rnx_memout_init(&s->io.out, 4096, max_out) != 0) {
        free(s);
        return RNX_ERR_NOMEM;
    }

    if (setjmp(s->io.jb) == 0) {
        crx2rnx_body(s);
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
