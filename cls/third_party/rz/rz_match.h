#ifndef RZ_MATCH_H
#define RZ_MATCH_H

#include <stddef.h>
#include <stdint.h>

/* Maximum number of candidate (length, distance) pairs returned per position.
 * The legacy match generator emits at most 100 pairs (2 short prefixes plus
 * the 98-step chain walk). */
#define RZ_MATCH_CAND_MAX 136

/* Legacy match-list generator.
 *
 * MatchIndex reproduces the exact per-position candidate lists produced by
 * the legacy encoder: three hash tables (2-byte, 3-byte, 4-byte hash), a
 * binary-tree auxiliary chain indexed by stream position, a match window of
 * min(max(effective window, 1 MiB), max(round_up(n, 1024), 1 MiB)) and a
 * 98-step chain walk.  Positions must be requested in increasing order. */

#if defined(__GNUC__) || defined(__clang__)
#define RZ_MATCH_API __attribute__((visibility("hidden")))
#else
#define RZ_MATCH_API
#endif

typedef struct MatchIndex MatchIndex;

/* Build an empty generator for data[0..n).  `window` is the effective
 * archive window (0 derives it from n); both the window and the derived size
 * are floored to 1 MiB, and the generator limits hash sizing and candidate
 * distances to the smaller of the two while auxiliary links cover every
 * stream position.  Returns NULL on allocation failure. */
RZ_MATCH_API MatchIndex *match_index_create(const uint8_t *data, size_t n,
                                            uint32_t window);

/* Release all memory owned by the index.  NULL is accepted. */
RZ_MATCH_API void match_index_destroy(MatchIndex *mi);

/* Generate the candidate list for position i and advance the generator
 * state through position i.  Fills lens[] and dists[] (at most cap entries)
 * with strictly increasing match lengths and their distances, and returns
 * the number of entries stored. */
RZ_MATCH_API size_t match_index_candidates(MatchIndex *mi, size_t i,
                                           uint32_t *lens, uint32_t *dists,
                                           size_t cap);

#endif
