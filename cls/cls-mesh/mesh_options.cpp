/* Options and parameter-string parsing. */
#include "mesh_options.h"

#include <ctype.h>
#include <stdint.h>
#include <string.h>

#include <string>

#include "mesh_common.h"

namespace meshlp {

void init_default_opts(MeshOpts* o) {
  memset(o, 0, sizeof(*o));
  o->chunk_size = kDefaultChunkSize;
  o->enable_gltf = 1;
  o->enable_glb = 1;
  o->enable_unfold = 1;
  o->enable_encode = 1;
  o->verify_roundtrip = 1;
}

/* Raw layout options are complete when stride, count and mode are all given. */
bool raw_layout_active(const MeshOpts* o) {
  if (!o->has_count || !o->has_mode || o->count == 0) return 0;
  if (o->raw_mode == 1) return o->has_vtx;
  if (o->raw_mode == 2 || o->raw_mode == 3) return o->has_idx;
  return 0;
}

bool raw_layout_matches(const MeshOpts* o, uint64_t size) {
  uint64_t stride = 0;
  if (o->raw_mode == 1) {
    if (!o->has_vtx) return false;
    stride = o->vtx;
  } else if (o->raw_mode == 2 || o->raw_mode == 3) {
    if (!o->has_idx) return false;
    stride = o->idx;
  } else {
    return false;
  }
  if (o->count == 0 || stride == 0) return false;
  if (o->count > UINT64_MAX / stride) return false;
  return o->count * stride == size;
}

uint64_t raw_layout_target(const MeshOpts* o) {
  if (!raw_layout_active(o)) return 0;
  uint64_t stride = (o->raw_mode == 1) ? o->vtx : o->idx;
  if (stride == 0 || o->count == 0) return 0;
  if (o->count > kMaxFileBytes / stride) return 0;
  uint64_t target = o->count * stride;
  if (target == 0 || target > kMaxFileBytes) return 0;
  return target;
}

/* Text helpers and parameter parsing. */
static bool ascii_ieq(const char* a, const char* b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}

static bool parse_u64_size(const char* raw, uint64_t* out) {
  if (!raw || !isdigit((unsigned char)*raw)) return false;
  uint64_t val = 0;
  const char* p = raw;
  while (isdigit((unsigned char)*p)) {
    uint64_t d = (uint64_t)(*p - '0');
    if (val > (UINT64_MAX - d) / 10u) return false;
    val = val * 10u + d;
    p++;
  }
  uint64_t mult = 1u;
  if (*p != '\0') {
    if (ascii_ieq(p, "b"))
      mult = 1u;
    else if (ascii_ieq(p, "k") || ascii_ieq(p, "kb") || ascii_ieq(p, "kib"))
      mult = 1024u;
    else if (ascii_ieq(p, "m") || ascii_ieq(p, "mb") || ascii_ieq(p, "mib"))
      mult = 1024u * 1024u;
    else if (ascii_ieq(p, "g") || ascii_ieq(p, "gb") || ascii_ieq(p, "gib"))
      mult = 1024u * 1024u * 1024u;
    else
      return false;
  }
  if (val > UINT64_MAX / mult) return false;
  *out = val * mult;
  return true;
}

static bool parse_bool01(const char* v, int* out) {
  if (strcmp(v, "0") == 0 || ascii_ieq(v, "false") || ascii_ieq(v, "no") ||
      ascii_ieq(v, "off")) {
    *out = 0;
    return true;
  }
  if (strcmp(v, "1") == 0 || ascii_ieq(v, "true") || ascii_ieq(v, "yes") ||
      ascii_ieq(v, "on")) {
    *out = 1;
    return true;
  }
  return false;
}

bool parse_params(const char* raw, MeshOpts* opts) {
  init_default_opts(opts);
  if (!raw || !*raw) return true;

  std::string s(raw);
  size_t pos = 0;
  while (pos < s.size()) {
    size_t sep = s.find(':', pos);
    if (sep == std::string::npos) sep = s.size();
    std::string tok = s.substr(pos, sep - pos);
    pos = sep + 1;
    if (tok.empty()) continue;

    size_t eq = tok.find('=');
    if (eq == std::string::npos) return false;
    std::string key = tok.substr(0, eq);
    std::string val = tok.substr(eq + 1);
    if (key.empty() || val.empty()) return false;
    const char* k = key.c_str();
    const char* v = val.c_str();

    if (ascii_ieq(k, "b") || ascii_ieq(k, "block")) {
      uint64_t sz = 0;
      if (!parse_u64_size(v, &sz) || sz < kMinChunkSize || sz > kMaxChunkSize)
        return false;
      opts->chunk_size = (uint32_t)sz;
    } else if (ascii_ieq(k, "gltf")) {
      if (!parse_bool01(v, &opts->enable_gltf))
        return false;
    } else if (ascii_ieq(k, "glb")) {
      if (!parse_bool01(v, &opts->enable_glb))
        return false;
    } else if (ascii_ieq(k, "unfold")) {
      if (!parse_bool01(v, &opts->enable_unfold))
        return false;
    } else if (ascii_ieq(k, "encode")) {
      if (!parse_bool01(v, &opts->enable_encode))
        return false;
    } else if (ascii_ieq(k, "verify")) {
      if (!parse_bool01(v, &opts->verify_roundtrip))
        return false;
    } else if (ascii_ieq(k, "vtx")) {
      uint64_t n = 0;
      if (!parse_u64_size(v, &n) || n < 4 || n > 256 || (n % 4) != 0)
        return false;
      opts->has_vtx = 1;
      opts->vtx = (uint32_t)n;
    } else if (ascii_ieq(k, "idx")) {
      uint64_t n = 0;
      if (!parse_u64_size(v, &n) || (n != 2 && n != 4))
        return false;
      opts->has_idx = 1;
      opts->idx = (uint32_t)n;
    } else if (ascii_ieq(k, "count")) {
      uint64_t n = 0;
      if (!parse_u64_size(v, &n) || n == 0 || n > 0xFFFFFFFFull)
        return false;
      opts->has_count = 1;
      opts->count = n;
    } else if (ascii_ieq(k, "mode")) {
      if (ascii_ieq(v, "attr"))
        opts->raw_mode = 1;
      else if (ascii_ieq(v, "tri"))
        opts->raw_mode = 2;
      else if (ascii_ieq(v, "idx"))
        opts->raw_mode = 3;
      else
        return false;
      opts->has_mode = 1;
    } else {
      return false;
    }
  }
  return true;
}

}  // namespace meshlp
