/*
 * error.c - shared error-message helpers for the um2 modules.
 */
#include "um2_internal.h"
#include <stdarg.h>
#include <stdio.h>

void um2_set_error(char *err, size_t err_cap, const char *fmt, ...)
{
    va_list ap;

    if (!err || err_cap == 0)
        return;
    va_start(ap, fmt);
    vsnprintf(err, err_cap, fmt, ap);
    va_end(ap);
    err[err_cap - 1] = '\0';
}

void um2_clear_error(char *err, size_t err_cap)
{
    if (err && err_cap)
        err[0] = '\0';
}
