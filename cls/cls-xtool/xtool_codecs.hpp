// cls-xtool - codec stage interface (analysis, decoding, reconstruction).
#pragma once
#include "xtool_base.hpp"

namespace xtool {

struct OodleLib;

struct StageSpec {
  uint8_t codec = 0;
  uint8_t flags = 0;   // deflate wrap (bits 0-1), aes mode (bits 0-1)
  uint32_t param1 = 0; // hint: deflate method id, lz4 level, zstd level, etc.
  uint32_t param2 = 0; // hint: oodle options / lz4f prefs
  int64_t new_size_hint = -1;
  std::vector<uint8_t> key, iv, dict;
  std::vector<uint8_t> bsa_prefix, bsa_trailer;
  std::string plugin_codec;
  std::shared_ptr<PrecompExeConfig> precomp;
  std::string name;
};

// A candidate sub-stream found by a scanner / parser / .ini record.
struct Candidate {
  size_t offset = 0;
  size_t old_size = 0;
  int64_t new_size = -1; // expected final unpacked size, -1 = unknown
  std::vector<StageSpec> stages; // outer -> inner
  bool infer_old_size = false;
  bool allow_new_eq_old = false;
  bool explicit_size = false;
  int priority = 0;
};

// ---------- deflate / zlib / gzip / png / preflate (xtool_deflate.cpp) ----------
struct DeflateProbeCtx {
  void* decompressor = nullptr;
  DeflateProbeCtx();
  ~DeflateProbeCtx();
  DeflateProbeCtx(const DeflateProbeCtx&) = delete;
  DeflateProbeCtx& operator=(const DeflateProbeCtx&) = delete;
};
bool deflate_decompress_raw(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out, size_t& consumed);
bool deflate_wrap_decode(uint8_t wrap, const uint8_t* in, size_t in_len, std::vector<uint8_t>& out,
                         size_t& consumed);
bool deflate_wrap_decode_fast(uint8_t wrap, const uint8_t* in, size_t in_len,
                              std::vector<uint8_t>& out, size_t& consumed, DeflateProbeCtx& ctx);
bool deflate_compress_method(uint32_t method, const uint8_t* in, size_t len, std::vector<uint8_t>& out);
void deflate_methods_schedule(std::vector<uint32_t>& schedule, bool full);
bool deflate_preflate_decode(const uint8_t* raw, size_t len, std::vector<uint8_t>& unpacked,
                             std::vector<uint8_t>& diff);
bool deflate_preflate_reencode(const std::vector<uint8_t>& diff, const std::vector<uint8_t>& unpacked,
                               std::vector<uint8_t>& raw);
bool deflate_wrap_extract(uint8_t wrap, const uint8_t* in, size_t in_len,
                          const std::vector<uint8_t>& unpacked, std::vector<uint8_t>& wrap_info,
                          size_t& raw_off, size_t& raw_len);
bool deflate_wrap_rebuild(uint8_t wrap, const std::vector<uint8_t>& wrap_info,
                          const std::vector<uint8_t>& raw, const std::vector<uint8_t>& unpacked,
                          std::vector<uint8_t>& out);
bool deflate_analyze(const StageSpec& spec, const uint8_t* in, size_t in_len, size_t& consumed,
                     std::vector<uint8_t>& unpacked, StageRecord& rec, std::vector<uint8_t>& ext,
                     const Options& opt);
bool deflate_reconstruct(const StageRecord& rec, const std::vector<uint8_t>& ext,
                         const std::vector<uint8_t>& cur, std::vector<uint8_t>& out, const Options& opt);
bool deflate_probe_raw_quick(const uint8_t* in, size_t in_len);
bool png_quick_check(const uint8_t* in, size_t in_len);

// ---------- GDeflate CPU (libdeflate GDeflate fork) ----------
bool gdeflate_stream_decode(const uint8_t* in, size_t in_len, size_t& consumed,
                            std::vector<uint8_t>& out);
bool gdeflate_stream_encode(const uint8_t* in, size_t in_len, int level, std::vector<uint8_t>& out);

// ---------- Unravel stream probe (used by generic scanner) ----------
bool unravel_probe_at(const uint8_t* in, size_t in_len, size_t& csize, size_t& dsize);

// ---------- CRILAYLA stream helpers (used by generic scanner / crypto pre-scan) ----------
bool crilayla_quick_check(const uint8_t* in, size_t in_len, size_t& stream_len, size_t& out_len);
bool crilayla_decode(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out, size_t& consumed);

// ---------- LZO1x stream probe (used by generic scanner) ----------
bool lzo_probe_stream(const uint8_t* in, size_t in_len, std::vector<uint8_t>& scratch,
                      size_t& dsize, size_t& csize);
bool lzo_probe_at(const uint8_t* in, size_t csize, std::vector<uint8_t>& scratch, size_t& dsize);

// ---------- Oodle stream structure scanner (PrecompOodle.GetOodleSI) ----------
bool oodle_get_si(const uint8_t* buff, size_t size, size_t& csize, size_t& dsize, int& group,
                  bool& has_crc);

// ---------- zstd helpers ----------
bool zstd_compress_ex(const uint8_t* in, size_t len, int level, bool checksum, bool content_size,
                      const uint8_t* dict, size_t dict_len, std::vector<uint8_t>& out);
bool zstd_decompress_stream(const uint8_t* in, size_t in_len, const uint8_t* dict, size_t dict_len,
                            std::vector<uint8_t>& out, size_t& consumed);
bool zstd_compress_simple(const uint8_t* in, size_t len, int level, std::vector<uint8_t>& out);
bool zstd_decompress_simple(const uint8_t* in, size_t in_len, std::vector<uint8_t>& out,
                            size_t max_out = kMaxStreamOut);

// ---------- XOR patch helpers ----------
bool make_zstd_patch(const uint8_t* orig, size_t orig_len, const uint8_t* recomp, size_t recomp_len,
                     int level, std::vector<uint8_t>& patch);
bool apply_zstd_patch(const uint8_t* patch, size_t patch_len, const uint8_t* recomp,
                      size_t recomp_len, size_t orig_len, std::vector<uint8_t>& out);

// ---------- stage dispatch (xtool_codecs.cpp) ----------
bool stage_decode(const StageSpec& spec, const uint8_t* in, size_t in_len, size_t& consumed,
                  std::vector<uint8_t>& out, const Options& opt, OodleLib* oodle);
bool stage_analyze(const StageSpec& spec, const uint8_t* in, size_t in_len, size_t& consumed,
                   std::vector<uint8_t>& unpacked, StageRecord& rec, std::vector<uint8_t>& ext,
                   const Options& opt, OodleLib* oodle);
bool stage_reconstruct(const StageRecord& rec, const std::vector<uint8_t>& ext,
                       const std::vector<uint8_t>& cur, std::vector<uint8_t>& out,
                       const Options& opt, OodleLib* oodle);
bool parse_stage_string(const std::string& codec_str, StageSpec& spec, const Options& opt,
                        std::vector<uint8_t>* resource_data_fallback = nullptr,
                        const std::map<std::string, std::vector<uint8_t>>* resources = nullptr);
bool codec_compress_buffer(const std::string& codec_str, const uint8_t* in, size_t in_len,
                           uint8_t* out, size_t out_cap, size_t& out_len, const uint8_t* dict,
                           size_t dict_len, const Options& opt, OodleLib* oodle);
bool codec_decompress_buffer(const std::string& codec_str, const uint8_t* in, size_t in_len,
                             uint8_t* out, size_t out_cap, size_t& out_len, const uint8_t* dict,
                             size_t dict_len, const Options& opt, OodleLib* oodle);

} // namespace xtool
