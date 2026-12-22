/* glTF/GLB parsing and lossless view transforms. */
#ifndef CLS_MESH_TRANSFORM_H
#define CLS_MESH_TRANSFORM_H

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "mesh_guard.h"
#include "mesh_options.h"

namespace meshlp {

bool try_transform_gltf(const uint8_t* file, size_t file_len,
                        const MeshOpts& opts, int file_type, size_t json_off,
                        size_t json_len, bool has_bin, size_t bin_off,
                        size_t bin_len, std::vector<uint8_t>& pay_out,
                        TransformStats* stats_out);

bool try_transform_raw(const uint8_t* data, size_t len, const MeshOpts& opts,
                       std::vector<uint8_t>& pay_out,
                       TransformStats* stats_out = nullptr);

}  // namespace meshlp

#endif /* CLS_MESH_TRANSFORM_H */
