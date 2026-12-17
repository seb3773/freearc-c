// cls-xtool - dynamic Oodle loader (no proprietary code in the repository).
#pragma once
#include "xtool_base.hpp"

namespace xtool {

struct OodleCompressOptions {
  int32_t verbosity;
  int32_t minMatchLen;
  int32_t seekChunkReset;
  int32_t seekChunkLen;
  uint32_t profile;
  int32_t dictionarySize;
  int32_t spaceSpeedTradeoffBytes;
  int32_t maxHuffmansPerChunk;
  int32_t sendQuantumCRCs;
  int32_t maxLocalDictionarySize;
  int32_t makeLongRangeMatcher;
  int32_t matchTableSizeLog2;
  int32_t jobify;
  void* jobifyUserPtr;
  int32_t farMatchMinLen;
  int32_t farMatchOffsetLog2;
  int32_t reserved[4];
};

int oodle_codec_id(const std::string& name); // lzna=7, kraken=8, ... 0 if unknown
const char* oodle_codec_name(int id);

class OodleLib {
 public:
  OodleLib() = default;
  ~OodleLib();
  OodleLib(const OodleLib&) = delete;
  OodleLib& operator=(const OodleLib&) = delete;

  // Search the explicit path (file or directory) and the given directories.
  bool load(const std::string& explicit_path, const std::vector<std::string>& dirs);
  bool loaded() const { return handle_ != nullptr && decompress_ != nullptr; }

  // Returns decompressed size, or 0 on failure.
  size_t decompress(const uint8_t* src, size_t src_size, uint8_t* dst, size_t dst_size);

  // Compresses with the given Oodle codec id and level (1..9). Returns false if the
  // library has no compress entry point or compression failed.
  bool compress(int codec_id, int level, const uint8_t* src, size_t src_size,
                std::vector<uint8_t>& out, int send_crc = -1, int tradeoff = -1,
                int dict_kb = -1);

 private:
  void* handle_ = nullptr;
  int version_ = 0;
  bool new_api_ = false;
  void* (*check_version_)(uint32_t, uint32_t*) = nullptr;
  size_t (*decompress_)(const void*, size_t, void*, size_t, int, int, int, const void*, size_t,
                        void*, void*, void*, size_t) = nullptr;
  size_t (*compress_new_)(int, const void*, size_t, void*, int, const void*, const void*, const void*,
                          void*, size_t) = nullptr;
  size_t (*compress_old_)(int, const void*, size_t, void*) = nullptr;
  void* (*get_default_new_)(int, int) = nullptr;
  void* (*get_default_old_)() = nullptr;
  size_t (*get_bound_new_)(int, size_t) = nullptr;
  size_t (*get_bound_old_)(size_t) = nullptr;
  size_t (*scratch_bound_)(int, int, size_t, const void*) = nullptr;
};

} // namespace xtool
