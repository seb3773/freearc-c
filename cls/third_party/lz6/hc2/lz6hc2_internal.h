/* lz6hc2_internal.h: internal interface of the hc v2 block codec (lib/hc2/). Not installed, not part of the API: the
 * public functions are in lib/lz6hc2.h. Format: lz6_HC2_format.md.
 *
 * The size_t functions below are what the public int API wraps; they and the parameter interface are used by the
 * codec's own tests (bakeoff/hc2) and tuning tools. In the shared library they are hidden (LZ6HC2_HIDDEN). */
#ifndef LZ6HC2_INTERNAL_H
#define LZ6HC2_INTERNAL_H
#include <stddef.h>
#include "../lz6hc2.h"
#ifdef __cplusplus
extern "C" {
#endif

/* ELF and Mach-O shared libraries export only the public names (lz6hc2.h); PE (mingw) has no such attribute. */
#if defined(__GNUC__) && (defined(__ELF__) || defined(__APPLE__))
#  define LZ6HC2_HIDDEN __attribute__((visibility("hidden")))
#else
#  define LZ6HC2_HIDDEN
#endif

/* largest block, as size_t (lz6hc2.h: LZ6HC2_MAXBLOCK). A format limit (lz6_HC2_format.md section 1): the encoder
 * refuses larger inputs and the decoder rejects a larger n or osize. */
#define LZ6HC2_MAXBLOCK_U ((size_t)LZ6HC2_MAXBLOCK)

/* Worst-case compressed size of an n-byte block. */
LZ6HC2_HIDDEN size_t LZ6HC2_bound(size_t n);

/* Decode one block of cn bytes into exactly n bytes at dst. Returns n, or < 0 if the block is invalid. Never reads
 * outside [src, src + cn) and never writes outside [dst, dst + n), whatever the input. n > LZ6HC2_MAXBLOCK is an
 * error, so a valid result always fits in a 32-bit long. */
LZ6HC2_HIDDEN long LZ6HC2_decompress(const void* src, size_t cn, void* dst, size_t n);
/* Decoded size of a block, read from its header without decoding it; -1 if the header is malformed or the size is
 * above LZ6HC2_MAXBLOCK. A >= 0 result does not mean the block is valid. */
LZ6HC2_HIDDEN long LZ6HC2_decoded_size(const void* src, size_t cn);
/* Decodes the block into dst if its decoded size is at most cap. Returns the decoded size, or < 0. */
LZ6HC2_HIDDEN long LZ6HC2_decompress_cap(const void* src, size_t cn, void* dst, size_t cap);

/* Encoder context = the public LZ6_hc2ctx_t: workspace reused across calls, grows on demand. One per thread. */
typedef struct LZ6_hc2ctx_s LZ6HC2_cctx;
LZ6HC2_HIDDEN LZ6HC2_cctx* LZ6HC2_cctx_create(void);
LZ6HC2_HIDDEN void LZ6HC2_cctx_free(LZ6HC2_cctx* c);

/* Compress n bytes (n <= LZ6HC2_MAXBLOCK) at level 1..15 (clamped) into dst (cap >= LZ6HC2_bound(n) is always
 * enough). Returns the compressed size, or 0 on failure. Deterministic on every platform. */
LZ6HC2_HIDDEN size_t LZ6HC2_compress_ctx(LZ6HC2_cctx* c, int level, const void* src, size_t n, void* dst, size_t cap);

/* Tuning interface (experiments and tests; the level table is the supported interface). */
typedef struct {
    int strat;   /* 0 fast greedy (L1-3), 4 double-hash lazy (L4-8), 7 optimal on buckets (L9-12), 6 optimal on a binary tree (L13-15) */
    int hlog;    /* hash log */
    int clog;    /* chain / tree log (window of the tree finder; strat 7: buckets) */
    int depth;   /* search depth (strat 0: scan flags + 1; strat 4: skip cap) */
    int nice;    /* stop searching at this length */
    int accel;   /* skip acceleration */
    int lazy;    /* lazy steps */
    int pen;     /* optimal parser: per-sequence penalty, 1/16 byte (+ profile bits); strat 4: flags */
    int hmin;    /* hashed bytes (4..8) */
    int sblog;   /* stored sub-blocks: evaluation granularity 2^sblog bytes (10..24); 0 = never store sub-blocks */
    int rawrel;  /* a sub-block is stored raw unless LZ saves more than len*rawrel/256 + nseq*rawseq/16 bytes */
    int rawseq;
} LZ6HC2_params;
/* The parameters of a level (1..15). Returns 0, or -1 for a bad level. */
LZ6HC2_HIDDEN int LZ6HC2_level_params(int level, LZ6HC2_params* p);
/* Compress with explicit parameters (validated and clamped to safe ranges; a strat other than 0, 4, 6, 7 becomes 0). */
LZ6HC2_HIDDEN size_t LZ6HC2_compress_params(LZ6HC2_cctx* c, const LZ6HC2_params* p, const void* src, size_t n, void* dst, size_t cap);

#ifdef __cplusplus
}
#endif
#endif
