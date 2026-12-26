/*
 * fpm-hash - FreeArc Plugin Module (FPM) for streaming BLAKE3 & XXH3-128 sidecars
 *
 * Uses FPM_CAP_ARC_TAP (FPM_ARC_BYTES) to hash archive bytes in-flight as
 * volumes are written — zero second disk read, even for multi-GB archives.
 *
 * XXH3-128 reuses the vendored header-only xxhash.h in cls/third_party/.
 * BLAKE3 is a compact standalone spec-compliant C implementation.
 *
 * Options (passed via --fpm=hash:<opt1>,<opt2>...):
 *   alg=blake3|xxh128|both   Hash algorithm(s) (default: blake3)
 *   out=<path>               Explicit sidecar path (single algorithm)
 *   stem=1|0                 Override --checksum-stem for default sidecar name
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#define XXH_INLINE_ALL
#include "../../cls/third_party/xtool/xxhash/xxhash.h"
#include "../fpm.h"

namespace {

/* ==================== Minimal Spec-Compliant BLAKE3 ==================== */
static const uint32_t B3_IV[8] = {
    0x6A09E667u, 0xBB67AE85u, 0x3C6EF372u, 0xA54FF53Au,
    0x510E527Fu, 0x9B05688Cu, 0x1F83D9ABu, 0x5BE0CD19u};

static const uint8_t B3_MSG_PERM[16] = {2, 6, 3, 10, 7, 0, 4, 13,
                                        1, 11, 12, 5, 9, 14, 15, 8};

static const uint32_t B3_CHUNK_START = 1u << 0;
static const uint32_t B3_CHUNK_END = 1u << 1;
static const uint32_t B3_PARENT = 1u << 2;
static const uint32_t B3_ROOT = 1u << 3;
static const size_t B3_BLOCK_LEN = 64;
static const size_t B3_CHUNK_LEN = 1024;

static inline uint32_t b3_rotr(uint32_t x, unsigned n) {
  return (x >> n) | (x << (32u - n));
}

static inline uint32_t b3_load32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static inline void b3_store32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static inline void b3_g(uint32_t *s, size_t a, size_t b, size_t c, size_t d,
                        uint32_t mx, uint32_t my) {
  s[a] = s[a] + s[b] + mx;
  s[d] = b3_rotr(s[d] ^ s[a], 16);
  s[c] = s[c] + s[d];
  s[b] = b3_rotr(s[b] ^ s[c], 12);
  s[a] = s[a] + s[b] + my;
  s[d] = b3_rotr(s[d] ^ s[a], 8);
  s[c] = s[c] + s[d];
  s[b] = b3_rotr(s[b] ^ s[c], 7);
}

static void b3_round(uint32_t *s, const uint32_t *m) {
  b3_g(s, 0, 4, 8, 12, m[0], m[1]);
  b3_g(s, 1, 5, 9, 13, m[2], m[3]);
  b3_g(s, 2, 6, 10, 14, m[4], m[5]);
  b3_g(s, 3, 7, 11, 15, m[6], m[7]);
  b3_g(s, 0, 5, 10, 15, m[8], m[9]);
  b3_g(s, 1, 6, 11, 12, m[10], m[11]);
  b3_g(s, 2, 7, 8, 13, m[12], m[13]);
  b3_g(s, 3, 4, 9, 14, m[14], m[15]);
}

static void b3_compress(const uint32_t cv[8], const uint8_t block[64],
                        uint32_t block_len, uint64_t counter, uint32_t flags,
                        uint32_t out[16]) {
  uint32_t m[16];
  for (size_t i = 0; i < 16; i++)
    m[i] = b3_load32(block + i * 4);
  uint32_t s[16] = {cv[0], cv[1], cv[2], cv[3], cv[4], cv[5], cv[6], cv[7],
                    B3_IV[0], B3_IV[1], B3_IV[2], B3_IV[3],
                    (uint32_t)(counter & 0xFFFFFFFFu),
                    (uint32_t)(counter >> 32), block_len, flags};
  for (int r = 0; r < 7; r++) {
    b3_round(s, m);
    if (r < 6) {
      uint32_t perm[16];
      for (size_t i = 0; i < 16; i++)
        perm[i] = m[B3_MSG_PERM[i]];
      memcpy(m, perm, sizeof(m));
    }
  }
  for (size_t i = 0; i < 8; i++) {
    s[i] ^= s[i + 8];
    s[i + 8] ^= cv[i];
  }
  memcpy(out, s, sizeof(s));
}

struct B3Output {
  uint32_t cv[8];
  uint8_t block[64];
  uint32_t block_len;
  uint64_t counter;
  uint32_t flags;

  void chaining_value(uint32_t out[8]) const {
    uint32_t words[16];
    b3_compress(cv, block, block_len, counter, flags, words);
    memcpy(out, words, 8 * sizeof(uint32_t));
  }

  void root_digest(uint8_t out[32]) const {
    uint32_t words[16];
    b3_compress(cv, block, block_len, 0, flags | B3_ROOT, words);
    for (size_t i = 0; i < 8; i++)
      b3_store32(out + i * 4, words[i]);
  }
};

struct B3Hasher {
  uint32_t chunk_cv[8];
  uint64_t chunk_counter;
  uint8_t block[64];
  uint8_t block_len;
  uint8_t blocks_compressed;
  uint32_t cv_stack[54][8];
  uint8_t cv_stack_len;

  void reset() {
    memcpy(chunk_cv, B3_IV, sizeof(B3_IV));
    chunk_counter = 0;
    memset(block, 0, sizeof(block));
    block_len = 0;
    blocks_compressed = 0;
    cv_stack_len = 0;
  }

  size_t chunk_len() const {
    return (size_t)blocks_compressed * B3_BLOCK_LEN + (size_t)block_len;
  }

  uint32_t chunk_start_flag() const {
    return (blocks_compressed == 0) ? B3_CHUNK_START : 0u;
  }

  B3Output chunk_output() const {
    B3Output o;
    memcpy(o.cv, chunk_cv, sizeof(chunk_cv));
    memcpy(o.block, block, sizeof(block));
    o.block_len = block_len;
    o.counter = chunk_counter;
    o.flags = chunk_start_flag() | B3_CHUNK_END;
    return o;
  }

  static B3Output parent_output(const uint32_t left[8], const uint32_t right[8]) {
    B3Output o;
    memcpy(o.cv, B3_IV, sizeof(B3_IV));
    for (size_t i = 0; i < 8; i++) {
      b3_store32(o.block + i * 4, left[i]);
      b3_store32(o.block + (i + 8) * 4, right[i]);
    }
    o.block_len = (uint32_t)B3_BLOCK_LEN;
    o.counter = 0;
    o.flags = B3_PARENT;
    return o;
  }

  void add_chunk_cv(uint32_t new_cv[8], uint64_t total_chunks) {
    while ((total_chunks & 1u) == 0u) {
      uint32_t parent[8];
      B3Output po = parent_output(cv_stack[cv_stack_len - 1], new_cv);
      po.chaining_value(parent);
      memcpy(new_cv, parent, sizeof(parent));
      cv_stack_len--;
      total_chunks >>= 1;
    }
    memcpy(cv_stack[cv_stack_len], new_cv, 8 * sizeof(uint32_t));
    cv_stack_len++;
  }

  void update(const uint8_t *data, size_t len) {
    while (len > 0) {
      if (chunk_len() == B3_CHUNK_LEN) {
        uint32_t cv[8];
        chunk_output().chaining_value(cv);
        uint64_t total_chunks = chunk_counter + 1;
        add_chunk_cv(cv, total_chunks);
        memcpy(chunk_cv, B3_IV, sizeof(B3_IV));
        chunk_counter = total_chunks;
        memset(block, 0, sizeof(block));
        block_len = 0;
        blocks_compressed = 0;
      }
      size_t want = B3_CHUNK_LEN - chunk_len();
      size_t take = (len < want) ? len : want;
      while (take > 0) {
        if (block_len == B3_BLOCK_LEN) {
          uint32_t words[16];
          b3_compress(chunk_cv, block, (uint32_t)B3_BLOCK_LEN, chunk_counter,
                      chunk_start_flag(), words);
          memcpy(chunk_cv, words, sizeof(chunk_cv));
          blocks_compressed++;
          memset(block, 0, sizeof(block));
          block_len = 0;
        }
        size_t bw = B3_BLOCK_LEN - block_len;
        size_t bt = (take < bw) ? take : bw;
        memcpy(block + block_len, data, bt);
        block_len = (uint8_t)(block_len + bt);
        data += bt;
        take -= bt;
        len -= bt;
      }
    }
  }

  void finalize(uint8_t out[32]) const {
    B3Output o = chunk_output();
    uint8_t remaining = cv_stack_len;
    while (remaining > 0) {
      remaining--;
      uint32_t cv[8];
      o.chaining_value(cv);
      o = parent_output(cv_stack[remaining], cv);
    }
    o.root_digest(out);
  }
};

/* ==================== Plugin State & Sidecar Output ==================== */
struct VolumeDigest {
  uint32_t volume_index;
  std::string b3_hex;
  std::string xxh_hex;
};

struct HashState {
  bool do_blake3;
  bool do_xxh128;
  std::string out_path;
  int stem_override; /* -1 = follow host --checksum-stem, 0 = off, 1 = on */
  bool active_vol;
  uint32_t cur_vol_index;
  uint64_t total_bytes;
  B3Hasher b3;
  XXH3_state_t xxh;
  std::vector<VolumeDigest> digests;

  HashState()
      : do_blake3(true), do_xxh128(false), stem_override(-1),
        active_vol(false), cur_vol_index(0), total_bytes(0) {
    b3.reset();
    XXH3_128bits_reset(&xxh);
  }

  void reset_run() {
    active_vol = false;
    cur_vol_index = 0;
    total_bytes = 0;
    digests.clear();
    b3.reset();
    XXH3_128bits_reset(&xxh);
  }
};

static HashState g_st;

static void to_hex(const uint8_t *in, size_t n, char *out) {
  static const char h[] = "0123456789abcdef";
  for (size_t i = 0; i < n; i++) {
    out[i * 2] = h[(in[i] >> 4) & 0xF];
    out[i * 2 + 1] = h[in[i] & 0xF];
  }
  out[n * 2] = '\0';
}

static void flush_current_volume() {
  if (!g_st.active_vol)
    return;
  VolumeDigest vd;
  vd.volume_index = g_st.cur_vol_index;
  if (g_st.do_blake3) {
    uint8_t digest[32];
    char hex[65];
    g_st.b3.finalize(digest);
    to_hex(digest, 32, hex);
    vd.b3_hex = hex;
  }
  if (g_st.do_xxh128) {
    XXH128_hash_t h128 = XXH3_128bits_digest(&g_st.xxh);
    XXH128_canonical_t canon;
    XXH128_canonicalFromHash(&canon, h128);
    char hex[33];
    to_hex(canon.digest, 16, hex);
    vd.xxh_hex = hex;
  }
  g_st.digests.push_back(vd);
  g_st.b3.reset();
  XXH3_128bits_reset(&g_st.xxh);
  g_st.active_vol = false;
}

static void trim_inplace(std::string &s) {
  while (!s.empty() && isspace((unsigned char)s[0]))
    s.erase(0, 1);
  while (!s.empty() && isspace((unsigned char)s[s.size() - 1]))
    s.erase(s.size() - 1, 1);
}

static bool parse_bool(const std::string &v, bool fallback) {
  if (v == "1" || v == "true" || v == "yes" || v == "on")
    return true;
  if (v == "0" || v == "false" || v == "no" || v == "off")
    return false;
  return fallback;
}

static bool parse_params(const char *params, HashState &st) {
  if (!params || !*params)
    return true;
  std::string s(params);
  size_t pos = 0;
  while (pos < s.size()) {
    size_t sep = s.find_first_of(",;", pos);
    std::string tok = (sep == std::string::npos) ? s.substr(pos)
                                                 : s.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? s.size() : sep + 1;
    trim_inplace(tok);
    if (tok.empty())
      continue;
    size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      if (tok == "blake3" || tok == "b3") {
        st.do_blake3 = true;
        st.do_xxh128 = false;
      } else if (tok == "xxh128" || tok == "xxh3") {
        st.do_blake3 = false;
        st.do_xxh128 = true;
      } else if (tok == "both") {
        st.do_blake3 = true;
        st.do_xxh128 = true;
      } else if (tok == "stem") {
        st.stem_override = 1;
      }
      continue;
    }
    std::string k = tok.substr(0, eq);
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "alg" || k == "algo") {
      if (v == "blake3" || v == "b3") {
        st.do_blake3 = true;
        st.do_xxh128 = false;
      } else if (v == "xxh128" || v == "xxh3" || v == "xxh3-128") {
        st.do_blake3 = false;
        st.do_xxh128 = true;
      } else if (v == "both") {
        st.do_blake3 = true;
        st.do_xxh128 = true;
      } else {
        return false;
      }
    } else if (k == "out" || k == "file") {
      st.out_path = v;
    } else if (k == "stem") {
      st.stem_override = parse_bool(v, false) ? 1 : 0;
    }
  }
  return true;
}

static std::string base_name_of(const char *path) {
  if (!path || !*path)
    return "archive";
  std::string p(path);
  size_t sl = p.find_last_of("/\\");
  return (sl == std::string::npos) ? p : p.substr(sl + 1);
}

static std::string sidecar_path_for(FPM_CALLBACK cb, void *inst,
                                    const char *arc_path, const char *suffix,
                                    const HashState &st, bool allow_out) {
  if (allow_out && !st.out_path.empty())
    return st.out_path;
  if (st.stem_override < 0) {
    char buf[4096];
    strncpy(buf, suffix, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    int n = cb(inst, FPM_CB_GET_SIDECAR_PATH, buf, (int64_t)sizeof(buf));
    if (n > 0)
      return std::string(buf);
  }
  std::string base = (arc_path && *arc_path) ? arc_path : "archive";
  if (st.stem_override == 1) {
    size_t sl = base.find_last_of("/\\");
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && (sl == std::string::npos || dot > sl)) {
      std::string ext = base.substr(dot);
      if (ext.size() == 4 &&
          (ext[1] == 'a' || ext[1] == 'A') &&
          (ext[2] == 'r' || ext[2] == 'R') &&
          (ext[3] == 'c' || ext[3] == 'C')) {
        base.resize(dot);
      }
    }
  }
  return base + suffix;
}

static bool write_sidecar(const std::string &path, const char *arc_path,
                          bool multivol, bool is_b3,
                          const std::vector<VolumeDigest> &digests) {
  FILE *fp = fopen(path.c_str(), "wb");
  if (!fp)
    return false;
  std::string bn = base_name_of(arc_path);
  for (size_t i = 0; i < digests.size(); i++) {
    const std::string &hex = is_b3 ? digests[i].b3_hex : digests[i].xxh_hex;
    if (multivol)
      fprintf(fp, "%s  %s.%03u\n", hex.c_str(), bn.c_str(),
              (unsigned)digests[i].volume_index);
    else
      fprintf(fp, "%s  %s\n", hex.c_str(), bn.c_str());
  }
  int err = ferror(fp);
  fclose(fp);
  return err == 0;
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    g_st = HashState();
    callback(instance, FPM_CB_SET_ID, (void *)"hash", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"In-flight streaming BLAKE3 and XXH3-128 sidecar hashes",
             0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_ARC_TAP);
    char params[1024];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    if (n > 0 && !parse_params(params, g_st)) {
      callback(instance, FPM_CB_LOG,
               (void *)"unknown hash algorithm (expected blake3, xxh128, or both)",
               FPM_LOG_ERROR);
      return FPM_ERROR_INVALID_PARAM;
    }
    return FPM_OK;
  }

  case FPM_DONE:
    g_st.reset_run();
    return FPM_OK;

  case FPM_ARC_BYTES: {
    const FpmArcBytes *ab = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &ab, 0);
    if (sz < (int)sizeof(FpmArcBytes) || !ab || !ab->data || ab->len == 0)
      return FPM_OK;
    if (g_st.active_vol && ab->volume_index != g_st.cur_vol_index)
      flush_current_volume();
    if (!g_st.active_vol) {
      g_st.active_vol = true;
      g_st.cur_vol_index = ab->volume_index;
    }
    if (g_st.do_blake3)
      g_st.b3.update((const uint8_t *)ab->data, (size_t)ab->len);
    if (g_st.do_xxh128)
      XXH3_128bits_update(&g_st.xxh, ab->data, (size_t)ab->len);
    g_st.total_bytes += ab->len;
    return FPM_OK;
  }

  case FPM_ARCHIVE_BEGIN:
  case FPM_ENTRY:
    return FPM_OK;

  case FPM_ARCHIVE_END: {
    const FpmArchiveSummary *s = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &s, 0);
    if (sz < (int)sizeof(FpmArchiveSummary) || !s)
      return FPM_ERROR_INVALID_PARAM;
    if (s->exit_code != 0) {
      g_st.reset_run();
      return FPM_OK;
    }
    flush_current_volume();
    if (g_st.digests.empty())
      return FPM_OK;

    bool multivol = (s->volume_count > 1 || g_st.digests.size() > 1);
    bool single_alg = !(g_st.do_blake3 && g_st.do_xxh128);
    if (g_st.do_blake3) {
      std::string p = sidecar_path_for(callback, instance, s->archive_path,
                                       ".b3", g_st, single_alg);
      if (!write_sidecar(p, s->archive_path, multivol, true, g_st.digests)) {
        callback(instance, FPM_CB_LOG,
                 (void *)"failed to write BLAKE3 sidecar", FPM_LOG_ERROR);
        g_st.reset_run();
        return FPM_ERROR_IO;
      }
      char msg[512];
      snprintf(msg, sizeof(msg), "wrote BLAKE3 sidecar %s (%llu bytes hashed in-flight)",
               p.c_str(), (unsigned long long)g_st.total_bytes);
      callback(instance, FPM_CB_LOG, msg, FPM_LOG_INFO);
    }
    if (g_st.do_xxh128) {
      std::string p = sidecar_path_for(callback, instance, s->archive_path,
                                       ".xxh128", g_st, single_alg);
      if (!write_sidecar(p, s->archive_path, multivol, false, g_st.digests)) {
        callback(instance, FPM_CB_LOG,
                 (void *)"failed to write XXH3-128 sidecar", FPM_LOG_ERROR);
        g_st.reset_run();
        return FPM_ERROR_IO;
      }
      char msg[512];
      snprintf(msg, sizeof(msg), "wrote XXH3-128 sidecar %s (%llu bytes hashed in-flight)",
               p.c_str(), (unsigned long long)g_st.total_bytes);
      callback(instance, FPM_CB_LOG, msg, FPM_LOG_INFO);
    }
    g_st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}

