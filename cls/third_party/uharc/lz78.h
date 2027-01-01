#ifndef UHA_LZ78_H
#define UHA_LZ78_H

#include <stddef.h>
#include <stdint.h>

#include "uha.h"

/*
 * LZ78 (-mw), UHARC 0.6. Order header = 2..7 (-md1 .. -md32).
 *
 * Solid stream: one dictionary for the whole payload. ends[] / nfiles do
 * not reset the dictionary (UHARC does not reset it). The container splits
 * members after decompression in decode.c.
 *
 * *out of uha_lz78_encode is allocated with malloc() and must be freed by
 * the caller. Returns 0 on success, < 0 on failure.
 */

/* -md<KiB> (puissance de 2, plafond 32) + taille décompressée -> order 2..7. */
uint8_t uha_lz78_select_order(uint32_t md_kb_cap, size_t usize);

int uha_lz78_encode(const uint8_t *in, size_t in_len, uint8_t order,
                    const uint32_t *ends, int nfiles,
                    uint8_t **out, size_t *out_len);

int uha_lz78_decode(const uint8_t *in, size_t in_len, uint8_t order,
                    uint32_t usize, const uint32_t *ends, int nfiles,
                    uint8_t *out, size_t out_cap);

/* Internal regression test used by --selftest. Returns 0 on success. */
int uha_lz78_selftest(void);

#endif /* UHA_LZ78_H */
