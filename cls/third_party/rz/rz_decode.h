#ifndef RZ_DECODE_H
#define RZ_DECODE_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const uint8_t *payload;
    size_t len;
} RzPayload;

/* Incrementally inflate a single block until stop_fn(buf, len, ctx) returns
 * non-zero (1 = complete/found, <0 = error) or max_out bytes are produced.
 * Returns 0 on success (stop_fn returned 1), -1 otherwise. */
typedef int (*RzStopFn)(const uint8_t *buf, size_t len, void *ctx);

int rz_inflate_until(const RzPayload *blocks, size_t nblocks, size_t max_out,
                     RzStopFn stop_fn, void *stop_ctx,
                     uint8_t **out, size_t *out_n, char *err, size_t errn);

/* Inflate the solid literal stream and apply the x86 filter layer.
 * data_blocks: compressed filtered stream (type 4 blocks).
 * table_blocks: compressed filter tables (type 2 blocks, may be empty).
 * ctrl: filter control stream payload (type 3 block).
 * Produces literal_count reconstructed bytes. */
int rz_decode_literal(const RzPayload *data_blocks, size_t ndata,
                      const RzPayload *table_blocks, size_t ntab,
                      const uint8_t *ctrl, size_t ctrl_n,
                      uint32_t literal_count, uint8_t **out,
                      char *err, size_t errn);

typedef struct {
    uint32_t dist;    /* cumulative literal prefix end (oracle record +0) */
    uint32_t period;  /* repeat distance (oracle record +8); 0 => use dist */
    uint32_t length;  /* repeat extension in bytes (oracle record +0x10) */
} RzRepeat;

int rz_read_commands(const uint8_t *payload, size_t len, uint32_t *literal_count,
                     RzRepeat *recs, size_t rec_cap, size_t *rec_n,
                     char *err, size_t errn);

#endif
