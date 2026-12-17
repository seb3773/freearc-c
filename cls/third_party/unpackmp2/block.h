/*
 * block.h - internal interface for ".um2" block encoding/decoding.
 */
#ifndef UM2_BLOCK_H
#define UM2_BLOCK_H

#include "um2_internal.h"
#include "bytebuf.h"

typedef enum {
    UM2_BLK_OK = 0,
    UM2_BLK_NOT_BLOCK = 1,
    UM2_BLK_CORRUPT = 2,
    UM2_BLK_NOMEM = 3
} um2_blk_result;

/* Append one encoded block of count frames to out. Returns 1 on success. */
int um2_block_encode(um2_bytebuf *out, const um2_frame *frames, unsigned count);

/*
 * Try to decode a block at data[pos..len).
 * Returns UM2_BLK_NOT_BLOCK without touching out if this position is not a
 * block.  On UM2_BLK_OK, *consumed is the offset just after the block and the
 * decoded frames have been appended to out.
 */
um2_blk_result um2_block_decode(const uint8_t *data, size_t len, size_t pos,
                                unsigned fpb, size_t *consumed,
                                um2_bytebuf *out,
                                char *err, size_t err_cap);

#endif /* UM2_BLOCK_H */
