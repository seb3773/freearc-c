/* Internal declarations for cls-zxc (CLS v0.11, ZXC1 v1 container).
 *
 * Modules:
 *   zxc1_opts.c      strict option parser, canonical params, method publishing
 *   zxc1_container.c ZXC1 v1 stream encoder/decoder (double CRC-32 via cls_crc32.h)
 *   cls_zxc.c        ClsMain glue (CLS_INIT/DONE/FLUSH/PROBE/PREPARE/...)
 *
 * cls_zxc.c includes the implementation modules as one translation unit
 * because cls.h defines const int CLS_* objects without extern.
 */
#ifndef ZXC1_FORMAT_H
#define ZXC1_FORMAT_H

#include "cls.h"
#include "../cls_crc32.h"
#include "zxc_buffer.h"
#include "zxc_constants.h"
#include "zxc_error.h"
#include "zxc_opts.h"

#include <stddef.h>
#include <stdint.h>

#define ZXC_CLS_ID       "zxc.freearc-c"
#define ZXC_CLS_VERSION  "1.0.0"

#define ZXC1_MAGIC       "ZXC1"
#define ZXC1_VERSION     1u

#define REC_RAW          0x00u
#define REC_ZXC          0x01u
#define REC_END          0xFFu

/* ZXC1 record size limits and defaults (bytes). */
#define MIN_BLOCK        (64u * 1024u)
#define MAX_BLOCK        (64u * 1024u * 1024u)
#define DEF_BLOCK        (4u * 1024u * 1024u)
#define DEF_LEVEL        3
#define DEF_CHK          0

/* One ZXC block holds at most ZXC_BLOCK_SIZE_MAX (2 MiB). */
#define SEG_MAX          ((uint32_t)ZXC_BLOCK_SIZE_MAX)

/* Callback slices stay far below INT_MAX. */
#define IO_SLICE         (256u * 1024u)

#define ZXC1_STREAM_MODE (CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC)

typedef struct ZxcOpts {
    int level;      /* 1..7 */
    uint32_t block; /* record size, MIN_BLOCK..MAX_BLOCK */
    int chk;        /* 0 or 1: zxc per-block rapidhash checksum */
} ZxcOpts;

/* Little-endian u32 I/O and shared slicing-by-8 IEEE 802.3 CRC-32 helpers. */
static inline uint32_t zxc1_rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void zxc1_wr_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t zxc1_crc32_update(uint32_t state, const uint8_t *p, size_t n)
{
    return cls_crc32_acc(state, p, n);
}

static inline uint32_t zxc1_crc32_buf(const uint8_t *p, size_t n)
{
    return cls_crc32_ieee(0u, p, n);
}

/* zxc1_opts.c */
uint32_t zxc1_block_param(const ZxcOpts *o);
int zxc1_load_opts(CLS_CALLBACK cb, void *inst, ZxcOpts *o);
int zxc1_publish_method(CLS_CALLBACK cb, void *inst, const ZxcOpts *o);

/* zxc1_container.c */
int zxc1_compress_stream(CLS_CALLBACK cb, void *inst, const ZxcOpts *o);
int zxc1_decompress_stream(CLS_CALLBACK cb, void *inst);

#endif /* ZXC1_FORMAT_H */
