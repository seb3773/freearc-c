/*
 * um2.c - public stream compression/decompression loops for unpackmp2.
 *
 * The block codec lives in block.c, the growable buffer in bytebuf.c and the
 * shared error helpers in error.c.  Stream wrappers reconstructed from
 * cls-unpackmp2-x64.dll:
 *   compress loop   (0x1a420) -> um2_compress
 *   decompress loop (0x1a5c0) -> um2_decompress
 */
#include "um2_internal.h"
#include "block.h"
#include "bytebuf.h"
#include <stdlib.h>
#include <string.h>

static um2_status fail_oom(um2_bytebuf *ov, um2_frame *frames,
                           char *err, size_t err_cap)
{
    um2_buf_free(ov);
    free(frames);
    um2_set_error(err, err_cap, "Out of memory");
    return UM2_ERR_OUT_OF_MEMORY;
}

const char *um2_status_string(um2_status status)
{
    switch (status) {
    case UM2_OK: return "ok";
    case UM2_ERR_INVALID_ARGUMENT: return "invalid argument";
    case UM2_ERR_OUT_OF_MEMORY: return "out of memory";
    case UM2_ERR_CORRUPT_DATA: return "corrupt data";
    default: return "unknown error";
    }
}

um2_status um2_compress(const uint8_t *in, size_t in_len, unsigned fpb,
                        uint8_t **out, size_t *out_len,
                        char *err, size_t err_cap)
{
    um2_bytebuf ov;
    um2_frame *frames = NULL;
    size_t frame_cap = 0;
    size_t pos = 0;
    unsigned block_cap;

    if (!out || !out_len)
        return UM2_ERR_INVALID_ARGUMENT;
    *out = NULL;
    *out_len = 0;
    um2_clear_error(err, err_cap);
    if (!in && in_len != 0) {
        um2_set_error(err, err_cap, "Invalid argument");
        return UM2_ERR_INVALID_ARGUMENT;
    }
    if (in_len == 0)
        return UM2_OK;

    /*
     * The block count field is a u16.  The original DLL accepts larger fpb
     * values; capping the per-block frame count keeps the written stream valid.
     * fpb == 0 (accepted by the DLL) means no frame can enter a block, so all
     * bytes are emitted as literals.
     */
    block_cap = (fpb > UM2_MAX_BLOCK_FRAMES) ? UM2_MAX_BLOCK_FRAMES : fpb;

    ov.data = NULL;
    ov.len = 0;
    ov.cap = 0;

    while (pos < in_len) {
        unsigned count = 0;
        size_t p = pos;

        while (count < block_cap) {
            const uint8_t *h;
            uint32_t L;
            unsigned fs;
            um2_frame *fr;

            if (in_len - p < 4)
                break;
            h = in + p;
            if (!um2_header_valid(h))
                break;
            L = um2_rd32le(h);
            fs = um2_calc_frame_size(L);
            if (fs > UM2_FRAME_BUF || fs < 4 || (size_t)fs > in_len - p)
                break;

            if (count == frame_cap) {
                size_t ncap = frame_cap ? frame_cap * 2 : 16;
                um2_frame *nf;
                if (ncap > (size_t)block_cap)
                    ncap = block_cap;
                if (ncap <= count)
                    ncap = (size_t)count + 1;
                if (ncap > SIZE_MAX / sizeof(um2_frame))
                    return fail_oom(&ov, frames, err, err_cap);
                nf = (um2_frame *)realloc(frames, ncap * sizeof(um2_frame));
                if (!nf)
                    return fail_oom(&ov, frames, err, err_cap);
                frames = nf;
                frame_cap = ncap;
            }

            fr = &frames[count];
            memset(fr, 0, sizeof(*fr));
            um2_frame_set_header(fr, h);
            memcpy(fr->buf, in + p, fs);
            if (!um2_frame_parse(fr))
                break;
            if (!um2_frame_rebuild(fr))
                break;
            if (memcmp(fr->buf, in + p, fs) != 0)
                break;
            count++;
            p += fs;
        }

        if (count > 0) {
            if (!um2_block_encode(&ov, frames, count))
                return fail_oom(&ov, frames, err, err_cap);
            pos = p;
        } else {
            if (!um2_buf_put(&ov, in[pos]))
                return fail_oom(&ov, frames, err, err_cap);
            pos++;
        }
    }

    free(frames);
    if (ov.len == 0)
        um2_buf_free(&ov);
    *out = ov.data;
    *out_len = ov.len;
    return UM2_OK;
}

um2_status um2_decompress(const uint8_t *in, size_t in_len, unsigned fpb,
                          uint8_t **out, size_t *out_len,
                          char *err, size_t err_cap)
{
    um2_bytebuf ov;
    size_t pos = 0;

    if (!out || !out_len)
        return UM2_ERR_INVALID_ARGUMENT;
    *out = NULL;
    *out_len = 0;
    um2_clear_error(err, err_cap);
    if (!in && in_len != 0) {
        um2_set_error(err, err_cap, "Invalid argument");
        return UM2_ERR_INVALID_ARGUMENT;
    }
    if (in_len == 0)
        return UM2_OK;

    ov.data = NULL;
    ov.len = 0;
    ov.cap = 0;

    while (pos < in_len) {
        size_t consumed = 0;
        um2_blk_result r = um2_block_decode(in, in_len, pos, fpb,
                                            &consumed, &ov, err, err_cap);

        if (r == UM2_BLK_NOT_BLOCK) {
            if (!um2_buf_put(&ov, in[pos]))
                return fail_oom(&ov, NULL, err, err_cap);
            pos++;
        } else if (r == UM2_BLK_CORRUPT) {
            um2_buf_free(&ov);
            return UM2_ERR_CORRUPT_DATA;
        } else if (r == UM2_BLK_NOMEM) {
            return fail_oom(&ov, NULL, err, err_cap);
        } else {
            pos = consumed;
        }
    }

    if (ov.len == 0)
        um2_buf_free(&ov);
    *out = ov.data;
    *out_len = ov.len;
    return UM2_OK;
}

void um2_free(void *ptr)
{
    free(ptr);
}
