// cls-xtool - .xtl pattern/stream database loader and scanner (PrecompSearch port).
#pragma once
#include "xtool_base.hpp"
#include "xtool_codecs.hpp"
#include "xtool_ini.hpp"

namespace xtool {

constexpr uint32_t kXtlMagic = 0x31445458u; // "XTD1" ($31445458)
constexpr size_t kXtlMinSize1 = 256u;       // generator minimum stream size
constexpr size_t kXtlMinSize2 = 65536u;     // original container prefix hash window
constexpr size_t kXtlHashBlockSize = 4u * 1024u * 1024u;

struct XtlHashBlock {
  int32_t size = 0;
  uint32_t crc = 0;
};

struct XtlEntry {
  int64_t position = 0;
  int32_t old_size = 0;
  int32_t new_size = 0;
  int32_t depth_size = 0;
};

struct XtlRecord {
  uint32_t search_int1 = 0;
  uint32_t search_int2 = 0;
  uint32_t hash = 0;
  std::vector<XtlHashBlock> hash_list;
  std::string codec_str;
  std::vector<XtlEntry> entries;
  std::vector<StageSpec> stages;
  bool valid = false;
};

struct XtlFile {
  std::string path;
  std::string stem;
  bool explicitly_included = false;
  bool enabled = false;
  std::vector<XtlRecord> records;
};

struct XtlBucketRef {
  size_t file_idx = 0;
  size_t rec_idx = 0;
};

struct XtlDB {
  std::vector<XtlFile> files;
  std::vector<std::vector<XtlBucketRef>> buckets; // 65536 buckets keyed by low 16 bits of search_int1

  // Load explicit db= paths and auto-discover *.xtl files from plugin/ini directories.
  // Returns false if an explicit db= file/dir is missing or malformed.
  bool load(const Options& opt, const IniDB& ini);

  // Resolve stage codecs for enabled records and build 16-bit prefix buckets.
  // Returns false only if an explicitly referenced PrecompEXE fails resolution.
  bool finalize(const Options& opt, const IniDB& ini);

  // True if token matches an .xtl stem or basename.
  bool select_token(const std::string& tok, bool& matched);

  // Scan chunk bytes (at depth level 0) for matching XTD1 records and append Candidates.
  void scan_chunk(const uint8_t* data, size_t len, int level, std::vector<Candidate>& out) const;
};

} // namespace xtool

