/* Whole-file size guard and deterministic LZMA1 size trial. */
#ifndef CLS_MESH_GUARD_H
#define CLS_MESH_GUARD_H

#include <stdint.h>

#include <vector>

namespace meshlp {

/* Whole-file statistics used by the size guard before emitting a MESH
 * record. meta_bytes is the fixed payload metadata (header, span tables and
 * 48-byte view records, including base64 container tables). */
struct TransformStats {
  bool has_unfold = false;
  bool is_raw_layout = false; /* explicit vtx=/idx= layout (trial only) */
  uint64_t meta_bytes = 0;
};

/* Single whole-file owner for the amended prompt size cap, applied to every
 * transform path (encode-only, unfolded views and explicit raw layout).
 * Fixed metadata must be <= 512 bytes. Encode-only glTF/GLB transforms must
 * also save at least 128 raw bytes versus the original file. Every candidate
 * (including explicit raw layout) is then checked with a deterministic
 * single-threaded LZMA1 size trial (8 MiB dictionary, normal parse, bt4,
 * fb32) and accepted only when the payload
 * trial is at most 64 bytes larger than the original trial, leaving margin
 * for the MSH1 framing inside +128 B. Otherwise the caller emits a raw copy. */
bool accept_transformed_payload(const uint8_t* orig, uint64_t orig_len,
                                const std::vector<uint8_t>& pay,
                                const TransformStats& stats);

}  // namespace meshlp

#endif /* CLS_MESH_GUARD_H */
