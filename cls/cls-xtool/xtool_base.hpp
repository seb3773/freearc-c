// cls-xtool - native C++17 port of xtool (MIT) for FreeArc CLS v0.10
// Common types, options, I/O, hashing, crypto and platform helpers.
#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>
#include <memory>
#include <algorithm>
#include <set>
#include <map>

#include "cls.h"

namespace xtool {

constexpr uint32_t kMinChunkSize = 4u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 64u * 1024u * 1024u;
constexpr uint32_t kDefaultChunkSize = 16u * 1024u * 1024u;
constexpr size_t kMaxStreamOut = 64u * 1024u * 1024u;   // per-stream decoded cap
constexpr size_t kDedupCacheCap = 256u * 1024u * 1024u; // decoder/encoder dedup cache policy

// Stage codec identifiers stored in the XTPK v1 container.
enum CodecId : uint8_t {
  CID_DEFLATE = 1, // raw/zlib/gzip/png deflate stream, wrap in flags[0:1]
  CID_LZ4F = 2,    // LZ4 frame (magic 0x184D2204)
  CID_LZ4B = 3,    // raw LZ4 block
  CID_ZSTD = 4,
  CID_LZO1X = 5,
  CID_GDEFLATE = 6,
  CID_OODLE = 7,
  CID_XOR = 8,
  CID_AES = 9,
  CID_RC4 = 10,
  CID_BSA = 11,     // prefix + raw LZ4 block + 4-byte trailer (embeds an LZ4B stage)
  CID_UNRAVEL = 12, // Unravel 64K independent LZ4 HC blocks
  CID_PLUGIN = 13,  // external _PrecompFuncs plugin protocol stream
  CID_PRECOMPEXE = 14, // external CLI PrecompEXE stream (Exec/ExecStdin)
  CID_CRILAYLA = 15,   // CRI Middleware CRILAYLA stream
  CID_LZ4DUNIA = 16,   // Dunia 2 engine LZ4 / 1-byte header LZ4 stream
  CID_LZO2A = 17,      // LZO2a-999 stream
  CID_LZO1C = 18,      // LZO1c-999 stream
  CID_MAX = CID_LZO1C
};

enum WrapKind : uint8_t { WRAP_RAW = 0, WRAP_ZLIB = 1, WRAP_GZIP = 2, WRAP_PNG = 3 };
enum MethodKind : uint8_t { METH_DIRECT = 0, METH_PREFLATE = 1, METH_PATCH = 2 };

// Per-stage reconstruction record (16 bytes, little-endian on disk).
struct StageRecord {
  uint8_t codec = 0;
  uint8_t method = 0;
  uint16_t flags = 0;
  uint32_t param1 = 0;
  uint32_t param2 = 0;
  uint32_t ext_size = 0;
};

struct Error {
  int code;
};
[[noreturn]] inline void fail(int code) { throw Error{code}; }

// ---------------- little/big endian helpers ----------------
inline uint16_t ld16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
inline uint32_t ld32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline uint64_t ld64(const uint8_t* p) {
  return (uint64_t)ld32(p) | ((uint64_t)ld32(p + 4) << 32);
}
inline void st16(uint8_t* p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
inline void st32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
inline void st64(uint8_t* p, uint64_t v) { st32(p, (uint32_t)v); st32(p + 4, (uint32_t)(v >> 32)); }
inline uint16_t bd16(const uint8_t* p) { return (uint16_t)((p[0] << 8) | p[1]); }
inline uint32_t bd32(const uint8_t* p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
inline uint64_t bd64(const uint8_t* p) { return ((uint64_t)bd32(p) << 32) | bd32(p + 4); }
inline void append_le32(std::vector<uint8_t>& v, uint32_t x) {
  uint8_t b[4]; st32(b, x); v.insert(v.end(), b, b + 4);
}
inline void append_le64(std::vector<uint8_t>& v, uint64_t x) {
  uint8_t b[8]; st64(b, x); v.insert(v.end(), b, b + 8);
}

// ---------------- PrecompEXE external CLI configuration ----------------
struct PrecompExeConfig {
  std::string name;
  std::string exe_spec;   // path/name as declared in the .ini
  std::string exe_path;   // resolved executable path (absolute when possible)
  std::string args[2];    // 0 = encode (pack), 1 = decode (restore)
  std::string file_in[2];
  std::string file_out[2];
  std::string workdir;    // resolved working directory
  std::string source_dir; // directory of the declaring .ini
  uint8_t mode[2] = {0, 0}; // 0 = stdin/stdout (ExecStdin), 1 = files (Exec)
  bool resolved = false;
};

// ---------------- options ----------------
struct Options {
  int depth = 1;
  uint32_t chunk_size = kDefaultChunkSize;
  bool dedup = false;
  double diff_tolerance = 0.05;
  int patch_level = 1;
  int threads = 0;

  std::string oodle_path;
  std::vector<std::string> plugin_dirs;
  std::vector<std::string> ini_paths;
  std::vector<std::string> db_paths;

  // Generic open-source codecs enabled for scanning.
  bool en_zlib = true;
  bool en_gzip = true;
  bool en_png = true;
  bool en_rawdeflate = true;
  bool en_preflate = true;
  bool en_lz4 = true;
  bool en_lz4hc = true;
  bool en_lz4f = true;
  bool en_zstd = true;
  bool en_lzo = true;
  bool en_gdeflate = true;
  bool en_crilayla = true;

  // Parser names enabled (unity, ue3, ue4, bsa/skyrim, hitman3, sr22, spidey, hpk,
  // unravel, anvil, daysgone, kakt, madness). Lowercase.
  std::set<std::string> parsers;
  bool default_set = true;

  // Bare tokens / m= names selected by the user (kept as written; matching is case-insensitive).
  std::vector<std::string> selected_names;
  bool any_bare = false;
  bool oodle_explicit = false;
  bool oodle_lib_available = false;

  bool has_ue4_key = false;
  std::vector<uint8_t> ue4_key;

  std::vector<std::string> raw_tokens; // tokens as given, for external plugin Command construction
  std::string param_string;            // original CLS param string
  std::vector<std::string> crypto_specs; // CLI crypto pre-scan specs (xor:.. etc.)
  std::set<std::string> selected_builtins; // canonical explicit builtin codec/parser names
};

// ---------------- I/O via CLS callbacks ----------------
class ClsIO {
 public:
  ClsIO(CLS_CALLBACK* cb, void* inst) : cb_(cb), inst_(inst) {}

  // Reads up to `want` bytes into out (partial reads are tolerated, even 1 byte).
  // Returns false only on I/O error (err set); eof is true when input ended.
  bool read_chunk(std::vector<uint8_t>& out, uint32_t want, int& err, bool& eof);

  // Writes all bytes or throws Error.
  void write_all(const uint8_t* data, size_t len);

 private:
  CLS_CALLBACK* cb_;
  void* inst_;
};

// ---------------- hashing / crypto ----------------
void hash_xxh3_128(const uint8_t* data, size_t len, uint8_t out[16]);
uint64_t hash_xxh64(const uint8_t* data, size_t len, uint64_t seed = 0);
uint32_t crc32_calc(const uint8_t* data, size_t len, uint32_t seed = 0);
uint32_t adler32_calc(const uint8_t* data, size_t len);
bool sha1_calc(const uint8_t* data, size_t len, uint8_t out[20]);
void md5_calc(const uint8_t* data, size_t len, uint8_t out[16]);

void xor_apply(uint8_t* data, size_t len, const uint8_t* key, size_t keylen);
void rc4_apply(uint8_t* data, size_t len, const uint8_t* key, size_t keylen);
// mode: 0 = ECB, 1 = CBC, 2 = CTR. Returns false on invalid key length / non-block size.
bool aes_apply(uint8_t* data, size_t len, const uint8_t* key, size_t keylen,
               const uint8_t* iv, size_t ivlen, int mode, bool decrypt);

// ---------------- misc helpers ----------------
std::string to_lower(std::string s);
std::string trim_str(const std::string& s);
bool iequals(const std::string& a, const std::string& b);
bool starts_with_ci(const std::string& s, const std::string& prefix);
bool hex_decode(const std::string& s, std::vector<uint8_t>& out, bool allow_prefix = true);
bool parse_u32(const std::string& s, uint32_t& out);
bool parse_size_arg(const std::string& s, uint32_t& out); // accepts plain, k/m suffix (e.g. 4m, 64k)
bool read_file_bytes(const std::string& path, std::vector<uint8_t>& out);
bool file_exists(const std::string& path);
bool dir_exists(const std::string& path);
std::string path_dirname(const std::string& path);
std::string path_basename(const std::string& path);
std::string path_stem(const std::string& path);
std::string path_join(const std::string& a, const std::string& b);
std::vector<std::string> list_directory(const std::string& dir);
std::string module_dir();
std::string exe_dir();
std::string current_dir();
std::vector<std::string> default_plugin_dirs(const Options& opt, bool include_cwd = true);
int parse_options(const std::string& param_str, Options& opt);

// Dynamic library wrapper (LoadLibraryW under Windows, dlopen under POSIX).
void* load_dynamic_library(const std::string& path);
void* lib_symbol(void* handle, const char* name);
void close_dynamic_library(void* handle);

// UTF-16 <-> UTF-8 (Win32 ABI strings)
#ifdef _WIN32
std::wstring utf8_to_wide(const std::string& s);
std::string wide_to_utf8(const wchar_t* s);
std::string wide_to_utf8(const char16_t* s);
std::wstring utf8_to_wide(const char* s);
#endif

} // namespace xtool
