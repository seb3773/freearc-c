/*
 * bytebuf.c - growable byte buffer implementation.
 */
#include "bytebuf.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

int um2_buf_reserve(um2_bytebuf *b, size_t extra)
{
    size_t need, cap;
    uint8_t *p;

    if (extra > SIZE_MAX - b->len)
        return 0;
    need = b->len + extra;
    if (need <= b->cap)
        return 1;

    cap = b->cap ? b->cap : 256;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    p = (uint8_t *)realloc(b->data, cap);
    if (!p)
        return 0;
    b->data = p;
    b->cap = cap;
    return 1;
}

int um2_buf_put(um2_bytebuf *b, uint8_t byte)
{
    if (!um2_buf_reserve(b, 1))
        return 0;
    b->data[b->len++] = byte;
    return 1;
}

int um2_buf_write(um2_bytebuf *b, const void *src, size_t n)
{
    if (n == 0)
        return 1;
    if (!um2_buf_reserve(b, n))
        return 0;
    memcpy(b->data + b->len, src, n);
    b->len += n;
    return 1;
}

void um2_buf_free(um2_bytebuf *b)
{
    if (!b)
        return;
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}
