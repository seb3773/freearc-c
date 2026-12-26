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
#include <map>
#include <string>
#include <vector>

#define XXH_INLINE_ALL
#include "../../cls/third_party/xtool/xxhash/xxhash.h"
#include "../common/b3.h"
#include "../fpm.h"

namespace {

using fpm_b3::B3Hasher;
using fpm_b3::to_hex;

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

/* Per-instance heap-allocated state (no static C++ destructor): safe when the
 * host invokes FPM_ARCHIVE_END from atexit() after dlopen'd __cxa_atexit
 * handlers have run, and isolates repeated --fpm=hash:... flags. */
static std::map<void *, HashState> *g_states = NULL;

static std::map<void *, HashState> &states() {
  if (!g_states)
    g_states = new std::map<void *, HashState>();
  return *g_states;
}

static void erase_state(void *instance) {
  if (!g_states)
    return;
  g_states->erase(instance);
  if (g_states->empty()) {
    delete g_states;
    g_states = NULL;
  }
}

static void flush_current_volume(HashState &g_st) {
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
    HashState &g_st = states()[instance];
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
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARC_BYTES: {
    HashState &g_st = states()[instance];
    const FpmArcBytes *ab = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &ab, 0);
    if (sz < (int)sizeof(FpmArcBytes) || !ab || !ab->data || ab->len == 0)
      return FPM_OK;
    if (g_st.active_vol && ab->volume_index != g_st.cur_vol_index)
      flush_current_volume(g_st);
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
    HashState &g_st = states()[instance];
    const FpmArchiveSummary *s = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &s, 0);
    if (sz < (int)sizeof(FpmArchiveSummary) || !s)
      return FPM_ERROR_INVALID_PARAM;
    if (s->exit_code != 0) {
      g_st.reset_run();
      return FPM_OK;
    }
    flush_current_volume(g_st);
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

