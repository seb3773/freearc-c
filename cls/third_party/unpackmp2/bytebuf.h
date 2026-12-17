/*
 * bytebuf.h - growable byte buffer used by the um2 stream and block codecs.
 */
#ifndef UM2_BYTEBUF_H
#define UM2_BYTEBUF_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *data;
    size_t len;
    size_t cap;
} um2_bytebuf;

int  um2_buf_reserve(um2_bytebuf *b, size_t extra);
int  um2_buf_put(um2_bytebuf *b, uint8_t byte);
int  um2_buf_write(um2_bytebuf *b, const void *src, size_t n);
void um2_buf_free(um2_bytebuf *b);

#endif /* UM2_BYTEBUF_H */
