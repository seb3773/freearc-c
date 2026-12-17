#include "xtool_oodle.hpp"
#include <cstdio>

namespace xtool {

int oodle_codec_id(const std::string& name) {
  std::string n = to_lower(name);
  if (n == "lzna") return 7;
  if (n == "kraken") return 8;
  if (n == "mermaid") return 9;
  if (n == "selkie") return 11;
  if (n == "hydra") return 12;
  if (n == "leviathan") return 13;
  return 0;
}
const char* oodle_codec_name(int id) {
  switch (id) {
    case 7: return "lzna";
    case 8: return "kraken";
    case 9: return "mermaid";
    case 11: return "selkie";
    case 12: return "hydra";
    case 13: return "leviathan";
    default: return nullptr;
  }
}

OodleLib::~OodleLib() {
  if (handle_) close_dynamic_library(handle_);
  handle_ = nullptr;
}

static std::vector<std::string> oodle_candidates() {
  std::vector<std::string> names;
#ifdef _WIN32
  for (int v = 9; v >= 3; v--) {
    char b[64];
    snprintf(b, sizeof(b), "oo2core_%d_win64.dll", v);
    names.push_back(b);
  }
  for (int v = 9; v >= 3; v--) {
    char b[64];
    snprintf(b, sizeof(b), "oo2ext_%d_win64.dll", v);
    names.push_back(b);
  }
  names.push_back("oo2core_win64.dll");
  names.push_back("oo2core_mock.dll");
#else
  names.push_back("liboo2corelinux64.so");
  for (int v = 9; v >= 3; v--) {
    char b[64];
    snprintf(b, sizeof(b), "liboo2corelinux64.so.%d", v);
    names.push_back(b);
  }
  names.push_back("liboo2core_mock.so");
  names.push_back("liboo2coremock.so");
#endif
  return names;
}

bool OodleLib::load(const std::string& explicit_path, const std::vector<std::string>& dirs) {
  std::vector<std::string> paths;
  auto add_candidates_in_dir = [&](const std::string& d) {
    for (const auto& n : oodle_candidates()) {
      std::string p = path_join(d, n);
      if (file_exists(p)) paths.push_back(p);
    }
  };
  if (!explicit_path.empty()) {
    if (dir_exists(explicit_path)) {
      add_candidates_in_dir(explicit_path);
    } else if (file_exists(explicit_path)) {
      std::string p = explicit_path;
#ifdef _WIN32
      // LoadLibraryW already searches the executable directory and cwd.
#else
      // dlopen() does not search the current directory for names without '/'.
      if (p.find('/') == std::string::npos) p = "./" + p;
#endif
      paths.push_back(p);
    } else {
      return false; // explicit path must exist
    }
  } else {
    for (const auto& d : dirs) add_candidates_in_dir(d);
  }
  for (const auto& p : paths) {
    void* h = load_dynamic_library(p);
    if (!h) continue;
    check_version_ = (decltype(check_version_))lib_symbol(h, "Oodle_CheckVersion");
    decompress_ = (decltype(decompress_))lib_symbol(h, "OodleLZ_Decompress");
    if (!decompress_) {
      close_dynamic_library(h);
      continue;
    }
    handle_ = h;
    version_ = 0;
    if (check_version_) {
      uint32_t v = 0;
      check_version_(0, &v);
      version_ = (int)v;
    }
    compress_new_ = (decltype(compress_new_))lib_symbol(h, "OodleLZ_Compress");
    compress_old_ = compress_new_ ? nullptr
                                  : (decltype(compress_old_))lib_symbol(h, "OodleLZ_Compress");
    get_default_new_ = (decltype(get_default_new_))lib_symbol(h, "OodleLZ_CompressOptions_GetDefault");
    get_default_old_ = get_default_new_ ? nullptr
                                        : (decltype(get_default_old_))lib_symbol(h, "OodleLZ_CompressOptions_GetDefault");
    get_bound_new_ = (decltype(get_bound_new_))lib_symbol(h, "OodleLZ_GetCompressedBufferSizeNeeded");
    get_bound_old_ = get_bound_new_ ? nullptr
                                    : (decltype(get_bound_old_))lib_symbol(h, "OodleLZ_GetCompressedBufferSizeNeeded");
    scratch_bound_ = (decltype(scratch_bound_))lib_symbol(h, "OodleLZ_GetCompressScratchMemBound");
    new_api_ = ((version_ >> 16) >= 0x2E08) || (get_bound_new_ != nullptr && get_default_new_ != nullptr);
    return true;
  }
  return false;
}

size_t OodleLib::decompress(const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_size) {
  if (!decompress_) return 0;
  return decompress_(src, src_size, dst, dst_size, 0, 0, 0, nullptr, 0, nullptr, nullptr, nullptr, 0);
}

bool OodleLib::compress(int codec_id, int level, const uint8_t* src, size_t src_size,
                        std::vector<uint8_t>& out, int send_crc, int tradeoff, int dict_kb) {
  out.clear();
  if (!handle_ || !codec_id) return false;
  if (!compress_new_ && !compress_old_) return false;
  if (level < 1) level = 1;
  if (level > 9) level = 9;
  size_t bound = 0;
  if (get_bound_new_) bound = get_bound_new_(codec_id, src_size);
  else if (get_bound_old_) bound = get_bound_old_(src_size);
  if (bound < src_size + 1024) bound = src_size + src_size / 8 + 4096;
  out.resize(bound);
  if (compress_new_) {
    const void* opts = nullptr;
    OodleCompressOptions zeroopts;
    memset(&zeroopts, 0, sizeof(zeroopts));
    OodleCompressOptions local_opts;
    memset(&local_opts, 0, sizeof(local_opts));
    if (get_default_new_) {
      const void* d = get_default_new_(codec_id, level);
      if (d) {
        memcpy(&local_opts, d, sizeof(local_opts));
        opts = &local_opts;
      }
    }
    if (!opts) {
      opts = &zeroopts;
    } else if (opts != &zeroopts) {
      OodleCompressOptions* mut = const_cast<OodleCompressOptions*>((const OodleCompressOptions*)opts);
      if (send_crc >= 0) mut->sendQuantumCRCs = send_crc;
      if (tradeoff >= 0) mut->spaceSpeedTradeoffBytes = tradeoff;
      if (dict_kb >= 0) mut->dictionarySize = dict_kb * 1024;
    }
    void* scratch = nullptr;
    std::vector<uint8_t> scratch_vec;
    if (scratch_bound_) {
      size_t sb = scratch_bound_(codec_id, level, src_size, opts);
      if (sb > 0 && sb < (256u << 20)) {
        scratch_vec.resize(sb);
        scratch = scratch_vec.data();
      }
    }
    size_t r = compress_new_(codec_id, src, src_size, out.data(), level, opts, nullptr, nullptr,
                             scratch, scratch_vec.size());
    if (r == 0 || r > bound) {
      out.clear();
      return false;
    }
    out.resize(r);
    return true;
  }
  // Old 4-argument ABI.
  if (src_size > 0xFFFFFFFFull) return false;
  size_t r = compress_old_(codec_id, src, src_size, out.data());
  if (r == 0 || r > bound) {
    out.clear();
    return false;
  }
  out.resize(r);
  return true;
}

} // namespace xtool
