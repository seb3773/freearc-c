/*
 * lz6hc2.h - hc v2 block codec: the byte-aligned LZ block format of `lz6 --hc` since lz6 2.2.0
 * (format: lz6_HC2_format.md). Blocks are independent, at most LZ6HC2_MAXBLOCK bytes.
 *
 * This header does not change the hc v1 block API (lz6hc.h: LZ6_compress_HC_window, lz6.h:
 * LZ6_compress_fast_window, LZ6_decompress_safe, LZ6_compressBound): hc v1 blocks are still written
 * by those functions and still decoded by LZ6_decompress_safe. In a frame (lz6frame.h) hc v2 blocks
 * are selected with LZ6F_blockCodec_hc2.
 *
 * Reentrant: the decoder has no state; the encoder keeps everything in a caller-owned context
 * (one per thread). Output is identical on every platform for the same (level, input).
 */
#ifndef LZ6HC2_H_
#define LZ6HC2_H_

#if defined (__cplusplus)
extern "C" {
#endif

#define LZ6HC2_MIN_CLEVEL 1
#define LZ6HC2_MAX_CLEVEL 15
#define LZ6HC2_MAXBLOCK   (16 << 20)                 /* format limit: 16 MiB per block */
#define LZ6HC2_COMPRESSBOUND(n) ((n) + 16)           /* n <= LZ6HC2_MAXBLOCK */

/* Worst-case compressed size of an n-byte block (0 <= n <= LZ6HC2_MAXBLOCK), or 0 if n is out of range. */
int LZ6_compressBound_hc2(int srcSize);

typedef struct LZ6_hc2ctx_s LZ6_hc2ctx_t;
LZ6_hc2ctx_t* LZ6_createHC2(void);                   /* NULL if out of memory */
void LZ6_freeHC2(LZ6_hc2ctx_t* ctx);                 /* NULL-safe */

/* Compress srcSize bytes (0..LZ6HC2_MAXBLOCK) at level 1..15 (clamped) into dst.
 * Returns the compressed size (<= dstCapacity), or 0 if it does not fit in dstCapacity, srcSize is out of
 * range, or memory runs out. dstCapacity >= LZ6_compressBound_hc2(srcSize) always succeeds (barring memory).
 * The workspace grows on demand and is kept for the next call. For a 16 MiB block it is about
 * 38-42 MB at levels 1-7, 70 MB at 8, 78 MB at 9-12, 174 MB at 13 and 182 MB at 14-15
 * (less for smaller blocks: at 1 MiB, 19 MB at 13 and 27 MB at 14-15). */
int LZ6_compress_hc2(LZ6_hc2ctx_t* ctx, const char* src, char* dst, int srcSize, int dstCapacity, int level);

/* Decode one block of compressedSize bytes into dst. The block carries its own decoded size: it must be at
 * most dstCapacity. Returns the decoded size, or < 0 if the block is invalid or larger than dstCapacity.
 * Never reads outside [src, src + compressedSize) nor writes outside [dst, dst + decoded size), for any
 * input. Needs no output margin. */
int LZ6_decompress_hc2(const char* src, char* dst, int compressedSize, int dstCapacity);

/* Same, for a caller that knows the decoded size (a container that stores it): decodes exactly
 * decompressedSize bytes. Returns decompressedSize, or < 0 if the block is invalid or decodes to another size. */
int LZ6_decompress_hc2_exact(const char* src, char* dst, int compressedSize, int decompressedSize);

/* Decoded size of a block, from its header only (no validation of the rest), or < 0 if the header is
 * malformed or the size is above LZ6HC2_MAXBLOCK. */
int LZ6_getDecodedSize_hc2(const char* src, int compressedSize);

#if defined (__cplusplus)
}
#endif

#endif /* LZ6HC2_H_ */
