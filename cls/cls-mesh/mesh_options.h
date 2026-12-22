/* Compressor options and parameter-string parsing. */
#ifndef CLS_MESH_OPTIONS_H
#define CLS_MESH_OPTIONS_H

#include <stdint.h>

namespace meshlp {

struct MeshOpts {
  uint32_t chunk_size;
  int enable_gltf;
  int enable_glb;
  int enable_unfold;
  int enable_encode;
  int verify_roundtrip;
  int has_vtx;
  uint32_t vtx;
  int has_idx;
  uint32_t idx;
  int has_count;
  uint64_t count;
  int has_mode;
  int raw_mode; /* 0 none, 1 attr, 2 tri, 3 idx */
};

void init_default_opts(MeshOpts* o);

/* Raw layout options are complete when stride, count and mode are all given. */
bool raw_layout_active(const MeshOpts* o);
bool raw_layout_matches(const MeshOpts* o, uint64_t size);
uint64_t raw_layout_target(const MeshOpts* o);

/* Returns false and leaves *opts partially written on invalid syntax/values. */
bool parse_params(const char* raw, MeshOpts* opts);

}  // namespace meshlp

#endif /* CLS_MESH_OPTIONS_H */
