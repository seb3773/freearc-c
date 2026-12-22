/* meshoptimizer codec and filter wrappers (vendored v1.3). */
#ifndef CLS_MESH_CODEC_H
#define CLS_MESH_CODEC_H

#include <stddef.h>
#include <stdint.h>

#include <vector>

namespace meshlp {

bool view_bounds_ok(uint64_t raw_len, uint32_t stride, uint32_t count);

size_t vertex_encode_buf(const uint8_t* raw, uint64_t count, uint32_t stride,
                         int level, int version, std::vector<uint8_t>& out);
int vertex_decode_buf(const uint8_t* comp, size_t comp_len, uint64_t count,
                      uint32_t stride, std::vector<uint8_t>& out);

void load_indices(const uint8_t* raw, uint64_t count, uint32_t idx_size,
                  std::vector<uint32_t>& out);
size_t index_encode_buf(uint8_t mode, const uint32_t* idx, uint64_t count,
                        int version, std::vector<uint8_t>& out);
int index_decode_to_bytes(uint8_t mode, const uint8_t* comp, size_t comp_len,
                          uint64_t count, uint32_t idx_size, uint8_t* dst);

bool filter_allowed(int filter, int mode, uint64_t stride, int* is_color);
size_t apply_encode_filter(int filter, const uint8_t* raw, uint64_t count,
                           uint32_t stride, int fbits, int fmode,
                           std::vector<uint8_t>& filtered);
void apply_decode_filter(int filter, uint8_t* buf, uint64_t count,
                         uint32_t stride);
bool recover_filter(int filter, const uint8_t* raw, const uint8_t* filtered,
                    uint64_t count, uint32_t stride, int* fbits, int* fmode);

}  // namespace meshlp

#endif /* CLS_MESH_CODEC_H */
