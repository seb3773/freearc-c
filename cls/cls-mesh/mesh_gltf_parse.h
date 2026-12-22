/* GLB container and glTF JSON model parsing, accessor/view role analysis. */
#ifndef CLS_MESH_GLTF_PARSE_H
#define CLS_MESH_GLTF_PARSE_H

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "mesh_json.h"

namespace meshlp {

struct GlbInfo {
  size_t json_off;
  size_t json_len;
  bool has_bin;
  size_t bin_off;
  size_t bin_len;
};

bool parse_glb(const uint8_t* p, size_t len, GlbInfo* out);

struct BufInfo {
  int kind = 0; /* 0 unavailable, 1 embedded in file (GLB BIN), 2 base64 */
  uint64_t byteLength = 0;
  uint64_t file_off = 0;
  uint64_t text_off = 0;
  uint64_t text_len = 0;
  std::vector<uint8_t> data;
};

struct ExtInfo {
  int present = 0; /* 1 EXT, 2 KHR */
  int unsupported = 0;
  long long buffer = -1;
  long long byteOffset = 0;
  long long byteLength = -1;
  long long byteStride = -1;
  long long count = -1;
  int mode = -1;
  int filter = 0;
};

struct ViewInfo {
  long long buffer = -1;
  long long byteOffset = 0;
  long long byteLength = -1;
  long long byteStride = -1;
  ExtInfo ext;
};

struct ViewRole {
  int hasAttr = 0;
  int hasIndex = 0;
  int hasOther = 0;
  int attrStride = 0;
  bool attrStrideAmb = false;
  bool attrFloat = false;
  int idxSize = 0;
  bool idxBad = false;
  bool idxTri = true;
};

/* Parse buffers/bufferViews/accessors of a glTF root and compute per-view
 * roles. Returns false on malformed or unsupported structure. */
bool parse_gltf_model(const uint8_t* file, size_t json_off, int file_type,
                      bool has_bin, size_t bin_off, size_t bin_len,
                      const JVal& root, std::vector<BufInfo>& bufs,
                      std::vector<ViewInfo>& views,
                      std::vector<ViewRole>& vroles);

}  // namespace meshlp

#endif /* CLS_MESH_GLTF_PARSE_H */
