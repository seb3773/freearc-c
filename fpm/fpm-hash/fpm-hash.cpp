/*
 * fpm-hash - FreeArc Plugin Module (FPM) for streaming archive/volume sidecars
 *
 * Uses FPM_CAP_ARC_TAP (FPM_ARC_BYTES) to hash archive bytes in-flight as
 * volumes are written — zero second disk read, even for multi-GB archives.
 *
 * Supported algorithms (zero external dependencies):
 *   blake3 / b3               -> <archive>.b3      (b3sum / RapidCRC)
 *   sha256 / sha              -> <archive>.sha256  (sha256sum / RapidCRC)
 *   md5                       -> <archive>.md5     (md5sum / RSFV / RapidCRC / zhashgen)
 *   sfv / crc32 / crc         -> <archive>.sfv     (RSFV / QuickSFV / RapidCRC / NewCrc)
 *   xxh64 / xxh3-64           -> <archive>.xxh3    (xxhsum / NewCrc / zhashgen)
 *   xxh128 / xxh3-128 / xxh3  -> <archive>.xxh128  (xxh128sum; xxh3 kept as legacy alias)
 *
 * Options (passed via --fpm=hash:<opt1>,<opt2>...):
 *   alg=<list>      Single alg, '+'/'|'-separated list, or preset:
 *                   both=blake3+xxh128, repack=blake3+md5+sfv, all=all 6 (default: blake3)
 *   out=<path>      Explicit sidecar path (single algorithm)
 *   eol=lf|crlf     Line ending (default: lf)
 *   mode=gnu|bsd    '  ' (gnu) or ' *' (bsd binary) marker for non-SFV (default: gnu)
 *   stem=1|0        Override --checksum-stem for default sidecar name
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#endif

#define XXH_INLINE_ALL
#include "../../cls/third_party/xtool/xxhash/xxhash.h"
#include "../common/b3.h"
#include "../common/crc32.h"
#include "../common/fpm_util.h"
#include "../common/md5.h"
#include "../common/sha256.h"
#include "../fpm.h"

namespace {

using fpm_b3::B3Hasher;
using fpm_b3::to_hex;

enum AlgIdx {
  ALG_B3 = 0,
  ALG_SHA256 = 1,
  ALG_MD5 = 2,
  ALG_SFV = 3,
  ALG_XXH64 = 4,
  ALG_XXH128 = 5,
  ALG_COUNT = 6
};

static const unsigned MASK_B3 = 1u << ALG_B3;
static const unsigned MASK_SHA256 = 1u << ALG_SHA256;
static const unsigned MASK_MD5 = 1u << ALG_MD5;
static const unsigned MASK_SFV = 1u << ALG_SFV;
static const unsigned MASK_XXH64 = 1u << ALG_XXH64;
static const unsigned MASK_XXH128 = 1u << ALG_XXH128;
static const unsigned MASK_ALL = (1u << ALG_COUNT) - 1u;

struct AlgMeta {
  const char *name;
  const char *suffix;
  bool is_sfv;
};

static const AlgMeta kAlgMeta[ALG_COUNT] = {
    {"BLAKE3", ".b3", false},
    {"SHA-256", ".sha256", false},
    {"MD5", ".md5", false},
    {"SFV", ".sfv", true},
    {"XXH3-64", ".xxh3", false},
    {"XXH3-128", ".xxh128", false},
};

struct VolumeDigest {
  uint32_t volume_index;
  std::string hex[ALG_COUNT];
};

struct HashState {
  unsigned alg_mask;
  bool use_crlf;
  bool bsd_mode;
  std::string out_path;
  int stem_override; /* -1 = follow host --checksum-stem, 0 = off, 1 = on */
  bool active_vol;
  uint32_t cur_vol_index;
  uint64_t cur_vol_offset;
  uint64_t total_bytes;
  bool is_sfx;
  bool tap_gap_warned;
  B3Hasher b3;
  fpm_sha256::Sha256Hasher sha;
  fpm_md5::Md5Hasher md5;
  fpm_crc32::Crc32Hasher crc;
  XXH3_state_t xxh64;
  XXH3_state_t xxh128;
  std::vector<VolumeDigest> digests;

  HashState()
      : alg_mask(MASK_B3), use_crlf(false), bsd_mode(false), stem_override(-1),
        active_vol(false), cur_vol_index(0), cur_vol_offset(0),
        total_bytes(0), is_sfx(false), tap_gap_warned(false) {
    reset_hashers();
  }

  void reset_hashers() {
    b3.reset();
    sha.reset();
    md5.reset();
    crc.reset();
    XXH3_64bits_reset(&xxh64);
    XXH3_128bits_reset(&xxh128);
  }

  void reset_run() {
    active_vol = false;
    cur_vol_index = 0;
    cur_vol_offset = 0;
    total_bytes = 0;
    is_sfx = false;
    tap_gap_warned = false;
    digests.clear();
    reset_hashers();
  }
};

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
  if (g_st.alg_mask & MASK_B3) {
    uint8_t digest[32];
    char hex[65];
    g_st.b3.finalize(digest);
    to_hex(digest, 32, hex);
    vd.hex[ALG_B3] = hex;
  }
  if (g_st.alg_mask & MASK_SHA256) {
    uint8_t digest[32];
    char hex[65];
    g_st.sha.finalize(digest);
    to_hex(digest, 32, hex);
    vd.hex[ALG_SHA256] = hex;
  }
  if (g_st.alg_mask & MASK_MD5) {
    uint8_t digest[16];
    char hex[33];
    g_st.md5.finalize(digest);
    to_hex(digest, 16, hex);
    vd.hex[ALG_MD5] = hex;
  }
  if (g_st.alg_mask & MASK_SFV) {
    char hex[9];
    fpm_crc32::to_hex_upper(g_st.crc.finalize(), hex);
    vd.hex[ALG_SFV] = hex;
  }
  if (g_st.alg_mask & MASK_XXH64) {
    XXH64_canonical_t canon;
    XXH64_canonicalFromHash(&canon, XXH3_64bits_digest(&g_st.xxh64));
    char hex[17];
    to_hex(canon.digest, 8, hex);
    vd.hex[ALG_XXH64] = hex;
  }
  if (g_st.alg_mask & MASK_XXH128) {
    XXH128_canonical_t canon;
    XXH128_canonicalFromHash(&canon, XXH3_128bits_digest(&g_st.xxh128));
    char hex[33];
    to_hex(canon.digest, 16, hex);
    vd.hex[ALG_XXH128] = hex;
  }
  g_st.digests.push_back(vd);
  g_st.reset_hashers();
  g_st.active_vol = false;
}

static void trim_inplace(std::string &s) {
  while (!s.empty() && isspace((unsigned char)s[0]))
    s.erase(0, 1);
  while (!s.empty() && isspace((unsigned char)s[s.size() - 1]))
    s.erase(s.size() - 1, 1);
}

static std::string to_lower_copy(const std::string &s) {
  std::string out = s;
  for (size_t i = 0; i < out.size(); i++)
    out[i] = (char)tolower((unsigned char)out[i]);
  return out;
}

static unsigned alg_token_to_mask(const std::string &raw) {
  std::string v = to_lower_copy(raw);
  if (v == "blake3" || v == "b3")
    return MASK_B3;
  if (v == "sha256" || v == "sha")
    return MASK_SHA256;
  if (v == "md5")
    return MASK_MD5;
  if (v == "sfv" || v == "crc32" || v == "crc")
    return MASK_SFV;
  if (v == "xxh64" || v == "xxh3-64" || v == "xxh3_64")
    return MASK_XXH64;
  if (v == "xxh128" || v == "xxh3-128" || v == "xxh3_128" || v == "xxh3")
    return MASK_XXH128;
  if (v == "both")
    return MASK_B3 | MASK_XXH128;
  if (v == "repack")
    return MASK_B3 | MASK_MD5 | MASK_SFV;
  if (v == "all")
    return MASK_ALL;
  return 0u;
}

static bool parse_alg_list(const std::string &v, unsigned &mask_out) {
  unsigned mask = 0u;
  size_t pos = 0;
  while (pos < v.size()) {
    size_t sep = v.find_first_of("+|", pos);
    std::string part = (sep == std::string::npos) ? v.substr(pos)
                                                  : v.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? v.size() : sep + 1;
    trim_inplace(part);
    if (part.empty())
      continue;
    unsigned m = alg_token_to_mask(part);
    if (m == 0u)
      return false;
    mask |= m;
  }
  if (mask == 0u)
    return false;
  mask_out = mask;
  return true;
}

static int count_bits(unsigned m) {
  int c = 0;
  while (m) {
    c += (m & 1u) ? 1 : 0;
    m >>= 1;
  }
  return c;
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
      unsigned m = 0u;
      if (parse_alg_list(tok, m))
        st.alg_mask = m;
      else if (tok == "stem")
        st.stem_override = 1;
      else if (tok == "crlf")
        st.use_crlf = true;
      else if (tok == "lf")
        st.use_crlf = false;
      else if (tok == "bsd")
        st.bsd_mode = true;
      else if (tok == "gnu")
        st.bsd_mode = false;
      else
        return false;
      continue;
    }
    std::string k = to_lower_copy(tok.substr(0, eq));
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    if (k == "alg" || k == "algo") {
      unsigned m = 0u;
      if (!parse_alg_list(v, m))
        return false;
      st.alg_mask = m;
    } else if (k == "out" || k == "file") {
      st.out_path = v;
    } else if (k == "eol") {
      std::string lv = to_lower_copy(v);
      if (lv == "crlf" || lv == "win" || lv == "dos")
        st.use_crlf = true;
      else if (lv == "lf" || lv == "unix")
        st.use_crlf = false;
      else
        return false;
    } else if (k == "mode" || k == "fmt") {
      std::string lv = to_lower_copy(v);
      if (lv == "bsd" || lv == "bin" || lv == "binary")
        st.bsd_mode = true;
      else if (lv == "gnu" || lv == "text")
        st.bsd_mode = false;
      else
        return false;
    } else if (k == "stem") {
      bool b = false;
      if (!fpm_util::parse_strict_bool(v, b))
        return false;
      st.stem_override = b ? 1 : 0;
    } else {
      return false;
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
                          bool multivol, int alg, const HashState &st) {
  fpm_util::AtomicFile af;
  if (!af.open_temp(path, false))
    return false;
  FILE *fp = af.fp();
  const char *eol = st.use_crlf ? "\r\n" : "\n";
  const char mark = st.bsd_mode ? '*' : ' ';
  if (kAlgMeta[alg].is_sfv)
    fprintf(fp, "; Generated by FreeArc-c fpm-hash%s", eol);
  std::string bn = base_name_of(arc_path);
  for (size_t i = 0; i < st.digests.size(); i++) {
    const std::string &hex = st.digests[i].hex[alg];
    std::string vname = bn;
    if (multivol) {
      char suf[24];
      snprintf(suf, sizeof(suf), ".%03u", (unsigned)st.digests[i].volume_index);
      vname += suf;
    }
    if (kAlgMeta[alg].is_sfv)
      fprintf(fp, "%s %s%s", vname.c_str(), hex.c_str(), eol);
    else
      fprintf(fp, "%s %c%s%s", hex.c_str(), mark, vname.c_str(), eol);
  }
  return af.commit();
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
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.1.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"In-flight streaming BLAKE3 / SHA-256 / MD5 / SFV (CRC-32) / XXH3-64 / XXH3-128 volume sidecars",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=hash[:opt1,opt2,...]\n  alg=<list>          blake3|sha256|md5|sfv|xxh64|xxh128|both|repack|all\n  out=<path>          Explicit sidecar path (single alg / single volume)\n  eol=lf|crlf         Line endings (aliases: lf, crlf)\n  mode=gnu|bsd        Digest format marker (aliases: gnu, bsd)\n  stem=0|1            Override --checksum-stem", 0);
    callback(instance, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK | FPM_CAP_ARC_TAP);
    std::string param_str, perr;
    if (!fpm_util::get_param_str(callback, instance, 4096, param_str, perr) ||
        (!param_str.empty() && !parse_params(param_str.c_str(), g_st))) {
      callback(instance, FPM_CB_LOG,
               (void *)(!perr.empty()
                            ? perr.c_str()
                            : "invalid option (expected alg=blake3|sha256|md5|sfv|xxh64|xxh128|both|repack|all, eol=lf|crlf, mode=gnu|bsd)"),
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
    if (g_st.active_vol && ab->volume_index != g_st.cur_vol_index) {
      flush_current_volume(g_st);
      g_st.cur_vol_offset = 0;
    }
    if (!g_st.active_vol) {
      g_st.active_vol = true;
      g_st.cur_vol_index = ab->volume_index;
      g_st.cur_vol_offset = 0;
    }
    if (ab->offset != g_st.cur_vol_offset && !g_st.tap_gap_warned) {
      g_st.tap_gap_warned = true;
      callback(instance, FPM_CB_LOG,
               (void *)"non-contiguous archive byte stream in ARC_TAP",
               FPM_LOG_WARN);
    }
    g_st.cur_vol_offset = ab->offset + ab->len;
    const uint8_t *p = (const uint8_t *)ab->data;
    size_t len = (size_t)ab->len;
    if (g_st.alg_mask & MASK_B3)
      g_st.b3.update(p, len);
    if (g_st.alg_mask & MASK_SHA256)
      g_st.sha.update(p, len);
    if (g_st.alg_mask & MASK_MD5)
      g_st.md5.update(p, len);
    if (g_st.alg_mask & MASK_SFV)
      g_st.crc.update(p, len);
    if (g_st.alg_mask & MASK_XXH64)
      XXH3_64bits_update(&g_st.xxh64, ab->data, len);
    if (g_st.alg_mask & MASK_XXH128)
      XXH3_128bits_update(&g_st.xxh128, ab->data, len);
    g_st.total_bytes += ab->len;
    return FPM_OK;
  }

  case FPM_ARCHIVE_BEGIN: {
    HashState &g_st = states()[instance];
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz >= (int)sizeof(FpmArchiveInfo) && info)
      g_st.is_sfx = ((info->flags & FPM_ARC_FLAG_SFX) != 0);
    return FPM_OK;
  }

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
    if (s->total_packed_bytes > 0 && g_st.total_bytes != s->total_packed_bytes &&
        !g_st.is_sfx) {
      char wbuf[192];
      snprintf(wbuf, sizeof(wbuf),
               "tap coverage mismatch (hashed %llu B vs archive %llu B)",
               (unsigned long long)g_st.total_bytes,
               (unsigned long long)s->total_packed_bytes);
      callback(instance, FPM_CB_LOG, wbuf, FPM_LOG_WARN);
    }

    bool multivol = (s->volume_count > 1 || g_st.digests.size() > 1);
    bool single_alg = (count_bits(g_st.alg_mask) == 1);
    for (int i = 0; i < ALG_COUNT; i++) {
      if (!(g_st.alg_mask & (1u << i)))
        continue;
      std::string p = sidecar_path_for(callback, instance, s->archive_path,
                                       kAlgMeta[i].suffix, g_st, single_alg);
      if (!write_sidecar(p, s->archive_path, multivol, i, g_st)) {
        std::string err = std::string("failed to write ") + kAlgMeta[i].name +
                          " sidecar";
        callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
        g_st.reset_run();
        return FPM_ERROR_IO;
      }
      char msg[512];
      snprintf(msg, sizeof(msg),
               "wrote %s sidecar %s (%llu bytes hashed in-flight)",
               kAlgMeta[i].name, p.c_str(),
               (unsigned long long)g_st.total_bytes);
      callback(instance, FPM_CB_LOG, msg, FPM_LOG_INFO);
    }
    g_st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
