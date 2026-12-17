/*
 * um2.h - portable reconstruction of the unpackmp2 MP2 transform engine.
 *
 * This is an independent, clean-room C implementation of the block
 * compression/decompression engine found in cls-unpackmp2-x64.dll.
 * It does not depend on FreeArc, CLS, or Windows.
 *
 * Purpose: interoperability and preservation of the ".um2" format.
 */
#ifndef UM2_H
#define UM2_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UM2_VERSION_STRING "1.0"
#define UM2_DEFAULT_FPB    4096u
#define UM2_MAX_BLOCK_FRAMES 65535u  /* count field is a 16-bit integer */

typedef enum {
    UM2_OK = 0,
    UM2_ERR_INVALID_ARGUMENT = 1,
    UM2_ERR_OUT_OF_MEMORY = 2,
    UM2_ERR_CORRUPT_DATA = 3
} um2_status;

const char *um2_status_string(um2_status status);

/*
 * Transform a raw byte stream into the unpackmp2 ".um2" stream.
 *
 * in       input bytes (may be NULL only when in_len == 0)
 * in_len   input length
 * fpb      frames per block, default 4096.  Like the original DLL, any
 *          unsigned value is accepted: 0 disables block packing (all bytes
 *          become literals), values above 65535 are allowed and the encoder
 *          caps each block at 65535 frames (the u16 count field limit).
 * out      receives a malloc'ed buffer (caller must free with um2_free)
 * out_len  receives the output length
 * err      optional error message buffer (may be NULL)
 * err_cap  size of err in bytes
 */
um2_status um2_compress(const uint8_t *in, size_t in_len, unsigned fpb,
                        uint8_t **out, size_t *out_len,
                        char *err, size_t err_cap);

/*
 * Transform a ".um2" stream back into the original raw byte stream.
 *
 * fpb is the largest block frame count accepted (the original DLL defaults
 * to 4096).  Every non-empty block with count > fpb is rejected; values up
 * to 65535 cover every valid 16-bit count, larger unsigned values accept all
 * counts too, and 0 rejects any non-empty block (as the DLL does).
 */
um2_status um2_decompress(const uint8_t *in, size_t in_len, unsigned fpb,
                          uint8_t **out, size_t *out_len,
                          char *err, size_t err_cap);

void um2_free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif /* UM2_H */
