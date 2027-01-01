#ifndef RZ_H9_H
#define RZ_H9_H

#include <stddef.h>
#include <stdint.h>

/* Handler 9 (BMP24) context, owned by compress_bytes.  It latches onto the
 * first valid BMP24 header in the stream (at any offset), and is eligible
 * only on pixel triples of that image.  A nested valid header replaces the
 * active image; reaching its end disables handler 9 for the rest of the
 * stream.  h9_bmp_step() advances the context at every stream position in
 * order; stride 0 means the handler is not eligible at that position. */
typedef struct H9Ctx {
    int active;
    int signed_err;       /* stream starts with a valid BMP24 header */
    size_t start, end;    /* header offset and image end */
    uint32_t stride, off, image;
    uint8_t price_m[90112]; /* sequential pricing model copy */
} H9Ctx;

/* Optional emission sink for h9_block(); NULL runs cost-only simulation. */
typedef struct {
    void *ctx;
    void (*bit12)(void *ctx, int off, int value);
    void (*raw)(void *ctx, int bits, uint32_t value);
    void (*symbol)(void *ctx, int model, int sym, int width, uint32_t base);
} H9Sink;

void h9_ctx_init(H9Ctx *c, const uint8_t *init_model);
int h9_find_bmp(H9Ctx *c, const uint8_t *data, size_t n);
void h9_bmp_step(H9Ctx *c, const uint8_t *data, size_t n, size_t i);
uint32_t h9_bmp24_stride(const H9Ctx *c, size_t pos);
int h9_block(uint8_t *m, const uint8_t *data, size_t n, size_t pos, uint32_t stride,
             const H9Sink *sink, int signed_err, uint32_t *cost);

#endif
