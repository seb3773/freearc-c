/*
 * nintendo_codec.h - Bit-exact Nintendo Yaz0 / Yay0 / MIO0 precompressor codec.
 * Optional explicit-only bonus formats: LZ10 (GBA/NDS/3DS) and LZ11.
 *
 * Pure C11, zero external dependencies, no global mutable state.
 *
 * The codec never re-encodes with a greedy matcher.  It parses an original
 * compressed block into:
 *   - raw payload bytes (uncompressed data, stored contiguously by the host)
 *   - a compact reconstruction recipe (original header bytes, flag tail bits,
 *     table padding gaps and a delta bit stream against a deterministic
 *     greedy predictor computed from the raw payload).
 *
 * The recipe is fully deterministic and lossless for any valid stream,
 * including non-canonical match lengths, skipped matches and arbitrary
 * reserved header bytes.
 */
#ifndef NINTENDO_CODEC_H
#define NINTENDO_CODEC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Format identifiers used in the NTD1 stream. */
#define NT_FMT_YAZ0 1u
#define NT_FMT_YAY0 2u
#define NT_FMT_MIO0 3u
#define NT_FMT_LZ10 10u /* optional, explicit fmt=lz10 only */
#define NT_FMT_LZ11 11u /* optional, explicit fmt=lz11 only */

/* Upper bound for the vendor alignment padding accepted in Yay0/MIO0 tables. */
#define NT_PAD_LIMIT 4096u

/* Minimal recipe sizes (fixed header part + stream mode byte). */
#define NT_RECIPE_MIN_YAZ0 14u
#define NT_RECIPE_MIN_YAY0 22u
#define NT_RECIPE_MIN_LZ 10u

/* Allocator callbacks.  The host decides how memory is obtained. */
typedef void *(*nt_alloc_fn)(void *ud, size_t n);
typedef void (*nt_free_fn)(void *ud, void *p);

typedef struct {
  nt_alloc_fn alloc;
  nt_free_fn freep;
  void *ud;
} NtMem;

typedef struct {
  uint8_t *data;
  size_t len;
  size_t cap;
} NtBuf;

/* Growable buffer helpers.  All memory comes from NtMem. */
int nt_buf_reserve(NtBuf *b, const NtMem *m, size_t need);
int nt_buf_append(NtBuf *b, const NtMem *m, const void *src, size_t n);
void nt_buf_free(NtBuf *b, const NtMem *m);

/* Resulting parsed block (raw + recipe are owned by the caller on take). */
typedef struct {
  uint8_t *raw;
  uint32_t raw_len;
  uint8_t *recipe;
  uint32_t recipe_len;
  uint32_t orig_len;
  uint32_t orig_crc;
  uint32_t raw_crc;
  uint32_t recipe_crc;
} NtBlock;

/* Incremental block parser. */
typedef struct NtParse NtParse;

enum {
  NT_STEP_NEED = 0,    /* more input required: *need_abs bytes from block start */
  NT_STEP_DONE = 1,    /* block parsed, raw + recipe ready                     */
  NT_STEP_INVALID = 2, /* candidate is not a valid block                      */
  NT_STEP_OOM = 3      /* allocation failure                                  */
};

int nt_parse_new(NtParse **out, uint8_t fmt, uint32_t max_raw, const NtMem *mem);
int nt_parse_step(NtParse *p, const uint8_t *src, size_t avail, size_t *need_abs);
void nt_parse_free(NtParse *p, const NtMem *mem);
int nt_parse_take(NtParse *p, NtBlock *out);

/* Format helpers shared with the host adapter. */
int nt_fmt_valid(uint8_t fmt);
uint32_t nt_fmt_recipe_min(uint8_t fmt);
const uint8_t *nt_fmt_magic(uint8_t fmt); /* 4-byte Yaz0/Yay0/MIO0 magic, else NULL */
uint8_t nt_fmt_type_byte(uint8_t fmt);   /* LZ10/LZ11 type byte, else 0 */
uint8_t nt_fmt_detect(const uint8_t *p4); /* Yaz0/Yay0/MIO0 magic -> fmt, else 0 */
int nt_fmt_magic_lead(uint8_t ch);        /* 1 if ch can start a table magic */

/* Rebuild the original compressed block from raw + recipe. */
enum {
  NT_REBUILD_OK = 0,
  NT_REBUILD_BAD = -1,
  NT_REBUILD_OOM = -2
};

int nt_rebuild(uint8_t fmt, const uint8_t *raw, size_t raw_len,
               const uint8_t *recipe, size_t recipe_len,
               uint32_t expected_orig_len, const NtMem *mem, NtBuf *out);

/* Compute the accepted range of compressed sizes for a raw length. */
int nt_orig_size_bounds(uint8_t fmt, uint32_t raw_len, uint64_t *min_len,
                        uint64_t *max_len);

#ifdef __cplusplus
}
#endif

#endif /* NINTENDO_CODEC_H */
