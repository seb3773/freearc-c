// cls-xtool - external _PrecompFuncs plugin host implementation.
#include "xtool_plugins.hpp"
#include "xtool_oodle.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <io.h>
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <poll.h>
#  include <signal.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

#define XXH_INLINE_ALL
#include "xxhash.h"

namespace xtool {

namespace {
thread_local PluginManager* tls_mgr = nullptr;
thread_local std::vector<uint8_t>* tls_exec_capture = nullptr;

std::string x_to_std(const XChar* s) {
  if (!s) return std::string();
#ifdef _WIN32
  return wide_to_utf8((const char16_t*)s);
#else
  return std::string(s);
#endif
}

void std_to_x(XPrecompStr& out, const std::string& s) {
  memset(&out, 0, sizeof(out));
#ifdef _WIN32
  std::wstring w = utf8_to_wide(s);
  size_t n = std::min<size_t>(w.size(), 255);
  for (size_t i = 0; i < n; i++) out.data[i] = (XChar)w[i];
#else
  size_t n = std::min<size_t>(s.size(), 255);
  memcpy(out.data, s.data(), n);
#endif
  out.data[n < 255 ? n : 255] = 0;
}

XPrecompStr make_xstr(const std::string& s) {
  XPrecompStr r;
  std_to_x(r, s);
  return r;
}

bool read_head_bytes(const std::string& path, std::vector<uint8_t>& out, size_t n) {
  out.clear();
#ifdef _WIN32
  FILE* f = _wfopen(utf8_to_wide(path).c_str(), L"rb");
#else
  FILE* f = fopen(path.c_str(), "rb");
#endif
  if (!f) return false;
  out.resize(n);
  size_t got = fread(out.data(), 1, n, f);
  fclose(f);
  out.resize(got);
  return got > 0;
}

#ifdef _WIN32
bool check_pe_x64(const std::string& path) {
  std::vector<uint8_t> h;
  if (!read_head_bytes(path, h, 4096)) return false;
  if (h.size() < 64 || h[0] != 'M' || h[1] != 'Z') return false;
  uint32_t pe = ld32(h.data() + 0x3C);
  if (pe + 6 > h.size()) return false;
  if (memcmp(h.data() + pe, "PE\0\0", 4) != 0) return false;
  uint16_t machine = ld16(h.data() + pe + 4);
  return machine == 0x8664; // AMD64 only; 32-bit 0x14c skipped cleanly
}
#else
bool check_elf_arch(const std::string& path) {
  std::vector<uint8_t> h;
  if (!read_head_bytes(path, h, 64)) return false;
  if (h.size() < 20) return false;
  if (!(h[0] == 0x7F && h[1] == 'E' && h[2] == 'L' && h[3] == 'F')) return false;
  if (h[4] != 2) return false; // 64-bit
  if (h[5] != 1) return false; // little-endian
  uint16_t machine = ld16(h.data() + 18);
#if defined(__x86_64__)
  return machine == 62;
#elif defined(__aarch64__)
  return machine == 183;
#else
  return false;
#endif
}
#endif

bool is_known_builtin_name(const std::string& n) {
  static const char* names[] = {"zlib", "deflate", "preflate", "reflate", "rawdeflate",
                                "gzip", "png", "lz4", "lz4hc", "lz4f", "zstd", "lzo",
                                "lzo1x", "lzo2a", "lzo1c", "gdeflate", "oodle", "lzna",
                                "kraken", "mermaid", "selkie", "hydra", "leviathan",
                                "unravel", "crilayla", "lz4dunia", "xor", "rc4", "aes",
                                "unity", "ue3", "ue4", "bsa", "skyrim", "hitman3",
                                "sr22", "spidey", "hpk", "anvil", "daysgone", "kakt",
                                "madness"};
  std::string l = to_lower(n);
  for (const char* x : names)
    if (l == x) return true;
  return false;
}

std::string build_plugin_command(const Options& opt, const std::vector<std::string>& codecs) {
  std::string cmd;
  auto matches = [&](const std::string& n) {
    for (const auto& c : codecs)
      if (iequals(c, n)) return true;
    return false;
  };
  auto append = [&](const std::string& group) {
    std::string g = trim_str(group);
    while (!g.empty() && g[0] == '-') g = g.substr(1);
    if (g.empty()) return;
    if (starts_with_ci(g, "m=")) g = g.substr(2);
    else if (starts_with_ci(g, "codecs=")) g = g.substr(7);
    else if (starts_with_ci(g, "codec=")) g = g.substr(6);
    g = trim_str(g);
    if (g.empty()) return;
    std::string name = g;
    size_t colon = name.find(':');
    if (colon != std::string::npos) name = name.substr(0, colon);
    name = to_lower(trim_str(name));
    if (!matches(name)) return;
    if (!cmd.empty()) cmd += '+';
    cmd += g;
  };
  // Top-level groups: split on '+' and whitespace/commas (colons belong to params).
  const std::string& ps = opt.param_string;
  size_t i = 0;
  while (i <= ps.size()) {
    size_t start = i;
    while (i < ps.size()) {
      char c = ps[i];
      if (c == '+' || c == ',' || c == ' ' || c == '\t' || c == ';') break;
      i++;
    }
    if (i > start) append(ps.substr(start, i - start));
    if (i >= ps.size()) break;
    i++;
  }
  for (const auto& t : opt.selected_names) {
    if (matches(to_lower(t))) {
      // Already covered by param_string in most cases; add if absent.
      std::string lowcmd = to_lower(cmd);
      if (lowcmd.find(to_lower(t)) == std::string::npos) {
        if (!cmd.empty()) cmd += '+';
        cmd += t;
      }
    }
  }
  return cmd;
}

FILE* fopen_utf8(const std::string& path, const char* mode) {
#ifdef _WIN32
  std::wstring wmode;
  for (const char* p = mode; *p; ++p) wmode.push_back((wchar_t)*p);
  return _wfopen(utf8_to_wide(path).c_str(), wmode.c_str());
#else
  return fopen(path.c_str(), mode);
#endif
}

bool find_file_in_dirs(const Options& opt, const std::string& name, std::string& found) {
  if (name.empty()) return false;
  if (file_exists(name)) { found = name; return true; }
  std::vector<std::string> dirs = default_plugin_dirs(opt);
  for (const auto& d : dirs) {
    std::string p = path_join(d, name);
    if (file_exists(p)) { found = p; return true; }
  }
  for (const auto& d : opt.ini_paths) {
    std::string dir = dir_exists(d) ? d : path_dirname(d);
    std::string p = path_join(dir, name);
    if (file_exists(p)) { found = p; return true; }
  }
  return false;
}

// ---------------- command parsing (PrecompUtils GetCodec/GetParam) ----------------
std::vector<std::string> split_str(const std::string& s, char sep) {
  std::vector<std::string> out;
  size_t p = 0;
  while (p <= s.size()) {
    size_t q = s.find(sep, p);
    if (q == std::string::npos) q = s.size();
    out.push_back(s.substr(p, q - p));
    if (q == s.size()) break;
    p = q + 1;
  }
  return out;
}

std::vector<std::string> cmd_methods(const std::string& cmd) {
  std::string first = cmd;
  size_t slash = cmd.find('/');
  if (slash != std::string::npos) first = cmd.substr(0, slash);
  if (first.empty()) return {};
  return split_str(first, '+');
}

bool resource_exists(PluginManager* m, const std::string& tok) {
  if (!m) return false;
  std::string base = path_basename(tok);
  for (const auto& rn : m->resource_names)
    if (iequals(rn, tok) || iequals(rn, base)) return true;
  return false;
}

// ---------------- callbacks ----------------
XPrecompStr XT_CALL cb_GetCodec(const XChar* Cmd, int Index, bool Param) {
  PluginManager* m = tls_mgr;
  if (!m || !Cmd || Index < 0) return make_xstr("");
  std::vector<std::string> ms = cmd_methods(x_to_std(Cmd));
  if ((size_t)Index >= ms.size()) return make_xstr("");
  std::vector<std::string> segs = split_str(ms[(size_t)Index], ':');
  if (segs.empty()) return make_xstr("");
  if (!Param) return make_xstr(segs[0]);
  std::string s = segs[0];
  for (size_t i = 1; i < segs.size(); i++) {
    if (!resource_exists(m, segs[i])) s += ":" + segs[i];
  }
  return make_xstr(s);
}

XPrecompStr XT_CALL cb_GetParam(const XChar* Cmd, int Index, const XChar* Param) {
  PluginManager* m = tls_mgr;
  if (!m || !Cmd || Index < 0) return make_xstr("");
  std::vector<std::string> ms = cmd_methods(x_to_std(Cmd));
  if ((size_t)Index >= ms.size()) return make_xstr("");
  std::vector<std::string> segs = split_str(ms[(size_t)Index], ':');
  std::string pref = Param ? x_to_std(Param) : std::string();
  if (pref.empty()) {
    std::string s;
    for (size_t i = 1; i < segs.size(); i++) {
      if (resource_exists(m, segs[i])) continue;
      if (!s.empty()) s += ":";
      s += segs[i];
    }
    if (s.empty()) s = " ";
    return make_xstr(s);
  }
  std::string lp = to_lower(pref);
  for (size_t i = 1; i < segs.size(); i++) {
    if (resource_exists(m, segs[i])) continue;
    std::string ls = to_lower(segs[i]);
    if (ls.size() >= lp.size() && ls.compare(0, lp.size(), lp) == 0) {
      std::string s = segs[i].substr(pref.size());
      if (s.empty()) s = " ";
      return make_xstr(s);
    }
  }
  return make_xstr("");
}

void XT_CALL cb_AddDepthStream(int Instance, int64_t Position, int OldSize, int NewSize,
                               const XChar* Codec, int Option, int Resource) {
  PluginManager* m = tls_mgr;
  if (!m) return;
  (void)Instance;
  m->depth_stream_pos = Position;
  m->depth_stream_old = OldSize;
  m->depth_stream_new = NewSize;
  m->depth_stream_codec = x_to_std(Codec);
  m->depth_stream_option = Option;
  m->depth_stream_resource = Resource;
  m->depth_stream_added = true;
}

void* XT_CALL cb_Allocator(int Index, int Size) {
  (void)Index;
  void* p = malloc(Size > 0 ? (size_t)Size : 1);
  if (tls_mgr && p) tls_mgr->allocs.push_back(p);
  return p;
}

int XT_CALL cb_Compress(const XChar* Codec, void* InBuff, int InSize, void* OutBuff, int OutSize,
                        void* DictBuff, int DictSize) {
  PluginManager* m = tls_mgr;
  if (!m || !m->opt || !Codec || !OutBuff || InSize < 0 || OutSize <= 0) return 0;
  std::string codec = x_to_std(Codec);
  size_t out_len = 0;
  if (!codec_compress_buffer(codec, (const uint8_t*)InBuff, (size_t)InSize, (uint8_t*)OutBuff,
                             (size_t)OutSize, out_len, (const uint8_t*)DictBuff,
                             DictSize > 0 ? (size_t)DictSize : 0, *m->opt, m->oodle))
    return 0;
  return (int)out_len;
}

int XT_CALL cb_Decompress(const XChar* Codec, void* InBuff, int InSize, void* OutBuff,
                          int OutSize, void* DictBuff, int DictSize) {
  PluginManager* m = tls_mgr;
  if (!m || !m->opt || !Codec || !OutBuff || InSize < 0 || OutSize <= 0) return 0;
  std::string codec = x_to_std(Codec);
  size_t out_len = 0;
  if (!codec_decompress_buffer(codec, (const uint8_t*)InBuff, (size_t)InSize, (uint8_t*)OutBuff,
                               (size_t)OutSize, out_len, (const uint8_t*)DictBuff,
                               DictSize > 0 ? (size_t)DictSize : 0, *m->opt, m->oodle))
    return 0;
  return (int)out_len;
}

bool XT_CALL cb_Encrypt(const XChar* Codec, void* InBuff, int InSize, void* KeyBuff, int KeySize) {
  if (!Codec || !InBuff || InSize < 0) return false;
  std::string codec = to_lower(x_to_std(Codec));
  uint8_t* data = (uint8_t*)InBuff;
  const uint8_t* key = (const uint8_t*)KeyBuff;
  size_t klen = KeySize > 0 ? (size_t)KeySize : 0;
  if (codec == "xor" || codec.rfind("xor", 0) == 0) {
    if (!key || klen == 0) return false;
    xor_apply(data, (size_t)InSize, key, klen);
    return true;
  }
  if (codec == "rc4" || codec.rfind("rc4", 0) == 0) {
    if (!key || klen == 0) return false;
    rc4_apply(data, (size_t)InSize, key, klen);
    return true;
  }
  if (codec == "aes" || codec.rfind("aes", 0) == 0) {
    if (!key || klen == 0) return false;
    return aes_apply(data, (size_t)InSize, key, klen, nullptr, 0, 0, false);
  }
  return false;
}

bool XT_CALL cb_Decrypt(const XChar* Codec, void* InBuff, int InSize, void* KeyBuff, int KeySize) {
  if (!Codec || !InBuff || InSize < 0) return false;
  std::string codec = to_lower(x_to_std(Codec));
  uint8_t* data = (uint8_t*)InBuff;
  const uint8_t* key = (const uint8_t*)KeyBuff;
  size_t klen = KeySize > 0 ? (size_t)KeySize : 0;
  if (codec == "xor" || codec.rfind("xor", 0) == 0) {
    if (!key || klen == 0) return false;
    xor_apply(data, (size_t)InSize, key, klen);
    return true;
  }
  if (codec == "rc4" || codec.rfind("rc4", 0) == 0) {
    if (!key || klen == 0) return false;
    rc4_apply(data, (size_t)InSize, key, klen);
    return true;
  }
  if (codec == "aes" || codec.rfind("aes", 0) == 0) {
    if (!key || klen == 0) return false;
    return aes_apply(data, (size_t)InSize, key, klen, nullptr, 0, 0, true);
  }
  return false;
}

bool XT_CALL cb_Hash(const XChar* Codec, void* InBuff, int InSize, void* HashBuff, int HashSize) {
  if (!Codec || !HashBuff || InSize < 0 || HashSize < 0) return false;
  std::string codec = to_lower(x_to_std(Codec));
  const uint8_t* data = (const uint8_t*)InBuff;
  size_t len = (size_t)InSize;
  std::vector<uint8_t> out;
  auto put_le = [&](uint64_t v, int bytes) {
    for (int i = 0; i < bytes; i++) out.push_back((uint8_t)(v >> (8 * i)));
  };
  if (codec == "crc32") {
    put_le(crc32_calc(data, len), 4);
  } else if (codec == "adler32") {
    put_le(adler32_calc(data, len), 4);
  } else if (codec == "xxh32") {
    put_le((uint64_t)XXH32(data, len, 0), 4);
  } else if (codec == "xxh64") {
    put_le(hash_xxh64(data, len), 8);
  } else if (codec == "xxh128" || codec == "xxh3_128" || codec == "xxh3") {
    uint8_t h[16];
    hash_xxh3_128(data, len, h);
    out.assign(h, h + 16);
  } else if (codec == "sha1") {
    uint8_t h[20];
    sha1_calc(data, len, h);
    out.assign(h, h + 20);
  } else if (codec == "md5") {
    uint8_t h[16];
    md5_calc(data, len, h);
    out.assign(h, h + 16);
  } else {
    return false;
  }
  if ((size_t)HashSize < out.size()) return false;
  memcpy(HashBuff, out.data(), out.size());
  return true;
}

int XT_CALL cb_EncodePatch(void* OldBuff, int OldSize, void* NewBuff, int NewSize, void* PatchBuff,
                           int PatchSize) {
  PluginManager* m = tls_mgr;
  if (!m || OldSize < 0 || NewSize < 0 || !PatchBuff || PatchSize <= 0) return -1;
  int lvl = m->opt ? m->opt->patch_level : 1;
  std::vector<uint8_t> patch;
  if (!make_zstd_patch((const uint8_t*)OldBuff, (size_t)OldSize, (const uint8_t*)NewBuff,
                       (size_t)NewSize, lvl, patch))
    return -1;
  if ((int)patch.size() > PatchSize) return -1;
  memcpy(PatchBuff, patch.data(), patch.size());
  return (int)patch.size();
}

int XT_CALL cb_DecodePatch(void* PatchBuff, int PatchSize, void* OldBuff, int OldSize,
                           void* NewBuff, int NewSize) {
  if (!PatchBuff || PatchSize <= 0 || OldSize < 0 || NewSize < 0) return 0;
  std::vector<uint8_t> diff;
  if (!zstd_decompress_simple((const uint8_t*)PatchBuff, (size_t)PatchSize, diff)) return 0;
  size_t n = (size_t)std::max(OldSize, NewSize);
  if (diff.size() != n) return 0;
  uint8_t* dst = (uint8_t*)NewBuff;
  const uint8_t* old = (const uint8_t*)OldBuff;
  for (int i = 0; i < NewSize; i++) {
    uint8_t o = (i < OldSize && old) ? old[i] : 0;
    dst[i] = (uint8_t)(o ^ diff[(size_t)i]);
  }
  return NewSize;
}

int XT_CALL cb_AddResource(const XChar* FileName) {
  PluginManager* m = tls_mgr;
  if (!m || !m->opt || !FileName) return -1;
  std::string name = x_to_std(FileName);
  std::string found;
  if (!find_file_in_dirs(*m->opt, name, found)) return -1;
  std::vector<uint8_t> data;
  if (!read_file_bytes(found, data)) return -1;
  m->resources.push_back(std::move(data));
  m->resource_names.push_back(path_basename(name));
  return (int)m->resources.size() - 1;
}

bool XT_CALL cb_GetResource(int ID, void* Data, int* Size) {
  PluginManager* m = tls_mgr;
  if (!m || !Size || ID < 0 || (size_t)ID >= m->resources.size()) return false;
  const auto& r = m->resources[(size_t)ID];
  if (!Data) {
    *Size = (int)r.size();
    return true;
  }
  if (*Size < (int)r.size()) return false;
  if (!r.empty()) memcpy(Data, r.data(), r.size());
  *Size = (int)r.size();
  return true;
}

int XT_CALL cb_AddResourceEx(void* Data, int Size) {
  PluginManager* m = tls_mgr;
  if (!m || Size < 0) return -1;
  std::vector<uint8_t> d;
  if (Data && Size > 0) d.assign((const uint8_t*)Data, (const uint8_t*)Data + Size);
  m->resources.push_back(std::move(d));
  m->resource_names.push_back("");
  return (int)m->resources.size() - 1;
}

bool XT_CALL cb_SearchBinary(void* SrcMem, intptr_t SrcPos, intptr_t SrcSize, void* SearchMem,
                             intptr_t SearchSize, intptr_t* ResultPos) {
  if (!SrcMem || !SearchMem || SrcSize < 0 || SearchSize <= 0 || !ResultPos) return false;
  if (SrcPos < 0) SrcPos = 0;
  if (SrcPos > SrcSize || SearchSize > SrcSize - SrcPos) return false;
  const uint8_t* s = (const uint8_t*)SrcMem;
  const uint8_t* pat = (const uint8_t*)SearchMem;
  size_t last = (size_t)(SrcSize - SearchSize);
  for (size_t i = (size_t)SrcPos; i <= last; i++) {
    if (s[i] == pat[0] && (SearchSize == 1 || memcmp(s + i, pat, (size_t)SearchSize) == 0)) {
      *ResultPos = (intptr_t)i;
      return true;
    }
  }
  return false;
}

void XT_CALL cb_SwapBinary(void* Source, void* Dest, intptr_t Size) {
  if (!Source || !Dest || Size <= 0) return;
  const uint8_t* s = (const uint8_t*)Source;
  uint8_t* d = (uint8_t*)Dest;
  for (intptr_t i = 0; i < Size; i++) d[Size - 1 - i] = s[i];
}
int8_t XT_CALL cb_Swap16(int8_t Value) { return Value; }
int32_t XT_CALL cb_Swap32(int32_t Value) {
  uint32_t v = (uint32_t)Value;
  return (int32_t)((v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24));
}
int64_t XT_CALL cb_Swap64(int64_t Value) {
  uint64_t v = (uint64_t)Value;
  uint64_t r = 0;
  for (int i = 0; i < 8; i++) r = (r << 8) | ((v >> (8 * i)) & 0xFFu);
  return (int64_t)r;
}

XHandle XT_CALL cb_FileOpen(const XChar* FileName, bool Create) {
  if (!FileName) return 0;
  std::string path = x_to_std(FileName);
  FILE* f = nullptr;
  if (Create) {
    f = fopen_utf8(path, "w+b");
  } else {
    f = fopen_utf8(path, "r+b");
    if (!f) f = fopen_utf8(path, "rb");
  }
  return (XHandle)(uintptr_t)f;
}
void XT_CALL cb_FileClose(XHandle Handle) {
  if (Handle) fclose((FILE*)(uintptr_t)Handle);
}
int64_t XT_CALL cb_FileSeek(XHandle Handle, int64_t Offset, int Origin) {
  if (!Handle) return -1;
  FILE* f = (FILE*)(uintptr_t)Handle;
  int whence = (Origin == 1) ? SEEK_CUR : (Origin == 2 ? SEEK_END : SEEK_SET);
#ifdef _WIN32
  if (_fseeki64(f, Offset, whence) != 0) return -1;
  return (int64_t)_ftelli64(f);
#else
  if (fseeko(f, (off_t)Offset, whence) != 0) return -1;
  return (int64_t)ftello(f);
#endif
}
int64_t XT_CALL cb_FileSize(XHandle Handle) {
  if (!Handle) return -1;
  FILE* f = (FILE*)(uintptr_t)Handle;
#ifdef _WIN32
  int64_t cur = _ftelli64(f);
  if (_fseeki64(f, 0, SEEK_END) != 0) return -1;
  int64_t sz = _ftelli64(f);
  _fseeki64(f, cur, SEEK_SET);
#else
  off_t cur = ftello(f);
  if (fseeko(f, 0, SEEK_END) != 0) return -1;
  off_t sz = ftello(f);
  fseeko(f, cur, SEEK_SET);
#endif
  return (int64_t)sz;
}
int XT_CALL cb_FileRead(XHandle Handle, void* Buffer, int Count) {
  if (!Handle || !Buffer || Count <= 0) return 0;
  return (int)fread(Buffer, 1, (size_t)Count, (FILE*)(uintptr_t)Handle);
}
int XT_CALL cb_FileWrite(XHandle Handle, void* Buffer, int Count) {
  if (!Handle || !Buffer || Count <= 0) return 0;
  return (int)fwrite(Buffer, 1, (size_t)Count, (FILE*)(uintptr_t)Handle);
}

XPrecompStr XT_CALL cb_IniRead(const XChar* Section, const XChar* Key, const XChar* Default,
                               const XChar* FileName) {
  std::string def = Default ? x_to_std(Default) : "";
  if (!Section || !Key || !FileName) return make_xstr(def);
  std::string sec = to_lower(x_to_std(Section));
  std::string key = to_lower(x_to_std(Key));
  std::string path = x_to_std(FileName);
  std::vector<uint8_t> raw;
  if (!read_file_bytes(path, raw)) return make_xstr(def);
  std::string text(raw.begin(), raw.end());
  std::string cur;
  size_t pos = 0;
  while (pos <= text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) nl = text.size();
    std::string line = trim_str(text.substr(pos, nl - pos));
    pos = nl + 1;
    if (line.empty() || line[0] == ';' || (line.size() >= 2 && line[0] == '/' && line[1] == '/'))
      continue;
    if (line[0] == '[' && line.find(']') != std::string::npos) {
      cur = to_lower(trim_str(line.substr(1, line.find(']') - 1)));
      continue;
    }
    if (cur != sec) continue;
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    if (to_lower(trim_str(line.substr(0, eq))) == key)
      return make_xstr(trim_str(line.substr(eq + 1)));
  }
  return make_xstr(def);
}

void XT_CALL cb_IniWrite(const XChar* Section, const XChar* Key, const XChar* Value,
                         const XChar* FileName) {
  if (!Section || !Key || !Value || !FileName) return;
  std::string sec_raw = trim_str(x_to_std(Section));
  std::string key_raw = trim_str(x_to_std(Key));
  std::string val = x_to_std(Value);
  std::string sec_l = to_lower(sec_raw);
  std::string key_l = to_lower(key_raw);
  std::string path = x_to_std(FileName);
  std::vector<uint8_t> raw;
  read_file_bytes(path, raw);
  std::string text(raw.begin(), raw.end());
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) nl = text.size();
    std::string line = text.substr(pos, nl - pos);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    lines.push_back(line);
    pos = nl + 1;
  }
  std::string cur;
  bool in_sec = false, done = false;
  size_t sec_end = lines.size();
  for (size_t i = 0; i < lines.size(); i++) {
    std::string t = trim_str(lines[i]);
    if (t.empty() || t[0] == ';') continue;
    if (t[0] == '[' && t.find(']') != std::string::npos) {
      if (in_sec) { sec_end = i; break; }
      cur = to_lower(trim_str(t.substr(1, t.find(']') - 1)));
      in_sec = (cur == sec_l);
      continue;
    }
    if (in_sec) {
      size_t eq = t.find('=');
      if (eq != std::string::npos && to_lower(trim_str(t.substr(0, eq))) == key_l) {
        lines[i] = key_raw + "=" + val;
        done = true;
        break;
      }
    }
  }
  if (!done) {
    if (in_sec) {
      lines.insert(lines.begin() + (long)sec_end, key_raw + "=" + val);
    } else {
      if (!lines.empty() && !lines.back().empty()) lines.push_back("");
      lines.push_back("[" + sec_raw + "]");
      lines.push_back(key_raw + "=" + val);
    }
  }
  std::string out;
  for (const auto& l : lines) { out += l; out += "\n"; }
  FILE* f = fopen_utf8(path, "wb");
  if (f) {
    fwrite(out.data(), 1, out.size(), f);
    fclose(f);
  }
}

static std::vector<std::string> split_cli_args(const std::string& s) {
  std::vector<std::string> args;
  std::string cur;
  bool in_arg = false;
  char quote = 0;
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (quote) {
      if (c == quote) {
        quote = 0;
      } else if (c == '\\' && quote == '"' && i + 1 < s.size() &&
                 (s[i + 1] == '"' || s[i + 1] == '\\')) {
        cur.push_back(s[++i]);
      } else {
        cur.push_back(c);
      }
    } else if (c == '"' || c == '\'') {
      quote = c;
      in_arg = true;
    } else if (c == '\\' && i + 1 < s.size() &&
               (s[i + 1] == '"' || s[i + 1] == '\'' || s[i + 1] == '\\' ||
                s[i + 1] == ' ' || s[i + 1] == '\t')) {
      cur.push_back(s[++i]);
      in_arg = true;
    } else if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      if (in_arg) { args.push_back(cur); cur.clear(); in_arg = false; }
    } else {
      cur.push_back(c);
      in_arg = true;
    }
  }
  if (in_arg) args.push_back(cur);
  return args;
}

#ifdef _WIN32
static void append_win32_arg(std::wstring& cmd, const std::wstring& arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
    cmd += arg;
    return;
  }
  cmd.push_back(L'"');
  for (size_t i = 0; i < arg.size(); i++) {
    size_t backslashes = 0;
    while (i < arg.size() && arg[i] == L'\\') {
      backslashes++;
      i++;
    }
    if (i == arg.size()) {
      cmd.append(backslashes * 2, L'\\');
      break;
    }
    if (arg[i] == L'"') {
      cmd.append(backslashes * 2 + 1, L'\\');
      cmd.push_back(L'"');
    } else {
      cmd.append(backslashes, L'\\');
      cmd.push_back(arg[i]);
    }
  }
  cmd.push_back(L'"');
}

static std::wstring build_win32_cmdline(const std::wstring& wexe, const std::string& args) {
  std::wstring wcmd;
  append_win32_arg(wcmd, wexe);
  if (!args.empty()) {
    for (const auto& tok : split_cli_args(args)) {
      wcmd.push_back(L' ');
      append_win32_arg(wcmd, utf8_to_wide(tok));
    }
  }
  return wcmd;
}
#endif

bool XT_CALL cb_Exec(const XChar* Executable, const XChar* CommandLine, const XChar* WorkDir) {
#ifdef _WIN32
  std::string exe = x_to_std(Executable);
  std::string args = CommandLine ? x_to_std(CommandLine) : "";
  std::string wd = WorkDir ? x_to_std(WorkDir) : "";
  std::wstring wexe = utf8_to_wide(exe);
  std::wstring wcmd = build_win32_cmdline(wexe, args);
  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof(si));
  memset(&pi, 0, sizeof(pi));
  si.cb = sizeof(si);
  std::vector<wchar_t> cmdbuf(wcmd.begin(), wcmd.end());
  cmdbuf.push_back(0);
  std::wstring wwd = utf8_to_wide(wd);
  LPCWSTR app_name = file_exists(exe) ? wexe.c_str() : nullptr;
  if (!CreateProcessW(app_name, cmdbuf.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr,
                      wd.empty() ? nullptr : wwd.c_str(), &si, &pi))
    return false;
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return code == 0;
#else
  std::string exe = x_to_std(Executable);
  std::string wd = WorkDir ? x_to_std(WorkDir) : "";
  std::vector<std::string> args;
  args.push_back(exe);
  if (CommandLine) {
    std::vector<std::string> extra = split_cli_args(x_to_std(CommandLine));
    args.insert(args.end(), extra.begin(), extra.end());
  }
  pid_t pid = fork();
  if (pid < 0) return false;
  if (pid == 0) {
    if (!wd.empty()) { if (chdir(wd.c_str()) != 0) _exit(127); }
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back((char*)a.c_str());
    argv.push_back(nullptr);
    execvp(exe.c_str(), argv.data());
    _exit(127);
  }
  int st = 0;
  pid_t w;
  do { w = waitpid(pid, &st, 0); } while (w < 0 && errno == EINTR);
  return w == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
#endif
}

bool XT_CALL cb_ExecStdin(const XChar* Executable, const XChar* CommandLine, const XChar* WorkDir,
                          void* InBuff, int InSize) {
  std::vector<uint8_t>* capture = tls_exec_capture;
  int in_size = InSize > 0 ? InSize : 0;
#ifdef _WIN32
  std::string exe = x_to_std(Executable);
  std::string args = CommandLine ? x_to_std(CommandLine) : "";
  std::string wd = WorkDir ? x_to_std(WorkDir) : "";
  std::wstring wexe = utf8_to_wide(exe);
  std::wstring wcmd = build_win32_cmdline(wexe, args);
  wchar_t wdbuf[4096];
  std::wstring wwd;
  if (!wd.empty()) {
    wchar_t full[4096];
    DWORD n = GetFullPathNameW(utf8_to_wide(wd).c_str(), 4096, full, nullptr);
    if (n > 0 && n < 4096) wwd.assign(full, n);
    else wwd = utf8_to_wide(wd);
  } else {
    DWORD n = GetCurrentDirectoryW(4096, wdbuf);
    if (n > 0 && n < 4096) wwd.assign(wdbuf, n);
  }
  if (wwd.empty()) return false;
  wchar_t tin[1024], tout[1024];
  if (!GetTempFileNameW(wwd.c_str(), L"xpi", 0, tin)) return false;
  if (!GetTempFileNameW(wwd.c_str(), L"xpo", 0, tout)) { DeleteFileW(tin); return false; }
  SECURITY_ATTRIBUTES sa;
  memset(&sa, 0, sizeof(sa));
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE hIn = CreateFileW(tin, GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                           FILE_ATTRIBUTE_TEMPORARY, nullptr);
  HANDLE hOut = CreateFileW(tout, GENERIC_READ | GENERIC_WRITE,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING,
                            FILE_ATTRIBUTE_TEMPORARY, nullptr);
  HANDLE hNull = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  bool ok = false;
  DWORD code = 1;
  if (hIn != INVALID_HANDLE_VALUE && hOut != INVALID_HANDLE_VALUE) {
    if (InBuff && in_size > 0) {
      const uint8_t* p = (const uint8_t*)InBuff;
      int left = in_size;
      while (left > 0) {
        DWORD chunk = (DWORD)std::min(left, 1 << 20);
        DWORD written = 0;
        if (!WriteFile(hIn, p, chunk, &written, nullptr) || written != chunk) break;
        p += written;
        left -= (int)written;
      }
    }
    SetFilePointer(hIn, 0, nullptr, FILE_BEGIN);
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = hIn;
    si.hStdOutput = hOut;
    si.hStdError = (hNull != INVALID_HANDLE_VALUE) ? hNull : GetStdHandle(STD_ERROR_HANDLE);
    std::vector<wchar_t> cmdbuf(wcmd.begin(), wcmd.end());
    cmdbuf.push_back(0);
    LPCWSTR app_name = file_exists(exe) ? wexe.c_str() : nullptr;
    if (CreateProcessW(app_name, cmdbuf.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                       wwd.c_str(), &si, &pi)) {
      WaitForSingleObject(pi.hProcess, INFINITE);
      GetExitCodeProcess(pi.hProcess, &code);
      CloseHandle(pi.hProcess);
      CloseHandle(pi.hThread);
      if (capture) {
        capture->clear();
        SetFilePointer(hOut, 0, nullptr, FILE_BEGIN);
        uint8_t buf[65536];
        for (;;) {
          DWORD got = 0;
          if (!ReadFile(hOut, buf, sizeof(buf), &got, nullptr) || got == 0) break;
          if (capture->size() < kMaxStreamOut + 1024) {
            size_t take = std::min<size_t>(got, kMaxStreamOut + 1024 - capture->size());
            capture->insert(capture->end(), buf, buf + take);
          }
        }
      }
      ok = (code == 0);
    }
  }
  if (hIn != INVALID_HANDLE_VALUE) CloseHandle(hIn);
  if (hOut != INVALID_HANDLE_VALUE) CloseHandle(hOut);
  if (hNull != INVALID_HANDLE_VALUE) CloseHandle(hNull);
  DeleteFileW(tin);
  DeleteFileW(tout);
  return ok;
#else
  std::string exe = x_to_std(Executable);
  std::string wd = WorkDir ? x_to_std(WorkDir) : "";
  std::vector<std::string> args;
  args.push_back(exe);
  if (CommandLine) {
    std::vector<std::string> extra = split_cli_args(x_to_std(CommandLine));
    args.insert(args.end(), extra.begin(), extra.end());
  }
  int pfd[2];
  if (pipe(pfd) != 0) return false;
  int opfd[2] = {-1, -1};
  if (capture && pipe(opfd) != 0) { close(pfd[0]); close(pfd[1]); return false; }
  pid_t pid = fork();
  if (pid < 0) {
    close(pfd[0]); close(pfd[1]);
    if (capture) { close(opfd[0]); close(opfd[1]); }
    return false;
  }
  if (pid == 0) {
    close(pfd[1]);
    if (!wd.empty()) { if (chdir(wd.c_str()) != 0) _exit(127); }
    dup2(pfd[0], 0);
    close(pfd[0]);
    if (capture) {
      close(opfd[0]);
      dup2(opfd[1], 1);
      close(opfd[1]);
    }
    std::vector<char*> argv;
    for (auto& a : args) argv.push_back((char*)a.c_str());
    argv.push_back(nullptr);
    execvp(exe.c_str(), argv.data());
    _exit(127);
  }
  close(pfd[0]);
  if (capture) close(opfd[1]);
  if (capture) capture->clear();
  auto set_nonblock = [](int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  };
  set_nonblock(pfd[1]);
  if (capture) set_nonblock(opfd[0]);
  struct sigaction ign, old;
  memset(&ign, 0, sizeof(ign));
  ign.sa_handler = SIG_IGN;
  sigemptyset(&ign.sa_mask);
  sigaction(SIGPIPE, &ign, &old);
  const uint8_t* src = (const uint8_t*)InBuff;
  size_t total = (size_t)in_size;
  size_t sent = 0;
  bool in_open = true;
  if (total == 0) { close(pfd[1]); in_open = false; }
  bool out_open = (capture != nullptr);
  const size_t cap = kMaxStreamOut + 1024;
  while (in_open || out_open) {
    struct pollfd fds[2];
    int nf = 0, idx_in = -1, idx_out = -1;
    if (in_open) {
      idx_in = nf;
      fds[nf].fd = pfd[1];
      fds[nf].events = POLLOUT;
      fds[nf].revents = 0;
      nf++;
    }
    if (out_open) {
      idx_out = nf;
      fds[nf].fd = opfd[0];
      fds[nf].events = POLLIN;
      fds[nf].revents = 0;
      nf++;
    }
    int pr = poll(fds, nf, 200);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) continue;
    if (idx_in >= 0 && (fds[idx_in].revents & (POLLOUT | POLLERR | POLLHUP))) {
      if (fds[idx_in].revents & (POLLERR | POLLHUP)) {
        close(pfd[1]);
        in_open = false;
      } else {
        ssize_t n = write(pfd[1], src + sent, total - sent);
        if (n > 0) {
          sent += (size_t)n;
          if (sent >= total) { close(pfd[1]); in_open = false; }
        } else if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
          close(pfd[1]);
          in_open = false;
        }
      }
    }
    if (idx_out >= 0 && (fds[idx_out].revents & (POLLIN | POLLHUP | POLLERR))) {
      uint8_t buf[65536];
      ssize_t n = read(opfd[0], buf, sizeof(buf));
      if (n > 0) {
        if (capture->size() < cap) {
          size_t take = std::min<size_t>((size_t)n, cap - capture->size());
          capture->insert(capture->end(), buf, buf + take);
        }
      } else if (n == 0) {
        close(opfd[0]);
        out_open = false;
      } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        close(opfd[0]);
        out_open = false;
      }
    }
  }
  if (in_open) close(pfd[1]);
  if (out_open) close(opfd[0]);
  int st = 0;
  pid_t w;
  do { w = waitpid(pid, &st, 0); } while (w < 0 && errno == EINTR);
  sigaction(SIGPIPE, &old, nullptr);
  return w == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
#endif
}

bool XT_CALL cb_ExecStdout(int, const XChar*, const XChar*, const XChar*, void*) { return false; }
bool XT_CALL cb_ExecStdio(int, const XChar*, const XChar*, const XChar*, void*, int, void*) {
  return false;
}
bool XT_CALL cb_ExecStdioSync(int, const XChar*, const XChar*, const XChar*, void*, int, void*) {
  return false;
}

XPrecompStr XT_CALL cb_GetDepthCodec(const XChar* Cmd) {
  if (!Cmd) return make_xstr("");
  std::string c = x_to_std(Cmd);
  size_t slash = c.find('/');
  if (slash == std::string::npos) return make_xstr("");
  return make_xstr(c.substr(slash + 1));
}

int XT_CALL cb_ReadFuture(int, intptr_t, void*, int) { return 0; }
void XT_CALL cb_LogScan1(const XChar*, int64_t, int, int) {}
void XT_CALL cb_LogScan2(const XChar*, int, int) {}
void XT_CALL cb_LogProcess(const XChar*, const XChar*, int, int, int, bool) {}
void XT_CALL cb_LogRestore(const XChar*, const XChar*, int, int, int, bool) {}
void XT_CALL cb_LogPatch1(int, int, int, bool) {}
void XT_CALL cb_LogPatch2(int, int, int, bool) {}

bool XT_CALL cb_AcceptPatch(int OldSize, int NewSize, int PatchSize) {
  PluginManager* m = tls_mgr;
  double tol = (m && m->opt) ? m->opt->diff_tolerance : 0.05;
  int base = std::max(OldSize, NewSize);
  if (base <= 0 || PatchSize < 0) return false;
  return (double)PatchSize <= tol * (double)base;
}

void XT_CALL cb_Transfer(int Instance, const XChar* Codec) {
  PluginManager* m = tls_mgr;
  if (!m) return;
  (void)Instance;
  m->transfers.push_back(Codec ? x_to_std(Codec) : "");
}

void* XT_CALL cb_Storage(int Instance, int* Size) {
  PluginManager* m = tls_mgr;
  if (!m) return nullptr;
  if (Instance < 0) Instance = 0;
  if ((size_t)Instance >= m->storage.size()) m->storage.resize((size_t)Instance + 1);
  auto& buf = m->storage[(size_t)Instance];
  if (Size) {
    if (*Size > 0 && buf.size() < (size_t)*Size) buf.resize((size_t)*Size);
    *Size = (int)buf.size();
  }
  return buf.empty() ? nullptr : buf.data();
}

void XT_CALL cb_Output(int Instance, const void* Buffer, int Size) {
  (void)Instance;
  PluginManager* m = tls_mgr;
  if (!m || !m->collector || !Buffer || Size <= 0) return;
  const uint8_t* p = (const uint8_t*)Buffer;
  m->collector->insert(m->collector->end(), p, p + Size);
}

void XT_CALL cb_Add(int Instance, LStrInfo1* Info, const XChar* Codec, const void* Reserved) {
  PluginManager* m = tls_mgr;
  (void)Instance;
  (void)Reserved;
  if (!m || !m->scan_out || !m->opt || !Info) return;
  if (Info->Position < 0 || Info->OldSize <= 0) return;
  size_t offset = (size_t)Info->Position;
  size_t oldsz = (size_t)Info->OldSize;
  if (offset > m->scan_len || oldsz > m->scan_len - offset) return;
  std::string cs = Codec ? x_to_std(Codec) : std::string();
  if (cs.empty()) {
    if (m->scan_plugin >= 0 && !m->plugins[(size_t)m->scan_plugin].codecs.empty())
      cs = m->plugins[(size_t)m->scan_plugin].codecs[0];
  }
  // Try builtin chain first.
  std::vector<std::string> parts;
  {
    size_t p = 0;
    while (p <= cs.size()) {
      size_t q = cs.find('/', p);
      if (q == std::string::npos) q = cs.size();
      std::string part = trim_str(cs.substr(p, q - p));
      if (!part.empty()) parts.push_back(part);
      if (q == cs.size()) break;
      p = q + 1;
    }
  }
  std::vector<StageSpec> stages;
  bool builtin_ok = !parts.empty();
  for (const auto& part : parts) {
    StageSpec sp;
    if (!parse_stage_string(part, sp, *m->opt, nullptr, nullptr)) {
      builtin_ok = false;
      break;
    }
    stages.push_back(std::move(sp));
  }
  Candidate c;
  c.offset = offset;
  c.old_size = oldsz;
  c.new_size = Info->NewSize;
  c.explicit_size = true;
  c.priority = 70;
  if (builtin_ok && !stages.empty()) {
    if (!stages.empty()) stages.back().new_size_hint = Info->NewSize;
    c.stages = std::move(stages);
    c.allow_new_eq_old = true;
  } else {
    std::string pname = cs;
    size_t colon = pname.find(':');
    if (colon != std::string::npos) pname = pname.substr(0, colon);
    pname = to_lower(trim_str(pname));
    if (pname.empty() && m->scan_plugin >= 0 && !m->plugins[(size_t)m->scan_plugin].codecs.empty())
      pname = m->plugins[(size_t)m->scan_plugin].codecs[0];
    StageSpec sp;
    sp.codec = CID_PLUGIN;
    sp.plugin_codec = pname;
    sp.param1 = Info->Option;
    sp.name = pname;
    c.stages.push_back(std::move(sp));
    c.new_size = Info->NewSize > 0 ? Info->NewSize : -1;
    c.allow_new_eq_old = true;
  }
  m->scan_out->push_back(std::move(c));
}

// ---------------- plugin loading ----------------
bool validate_plugin_file(const std::string& path) {
#ifdef _WIN32
  return check_pe_x64(path);
#else
  return check_elf_arch(path);
#endif
}

bool is_skipped_plugin_name(const std::string& base) {
  std::string b = to_lower(base);
#ifdef _WIN32
  if (b.size() < 4 || b.substr(b.size() - 4) != ".dll") return true;
  if (b.rfind("cls-", 0) == 0) return true;
  if (b == "unarc.dll" || b == "unarc64.dll") return true;
  if (b.rfind("oo2core", 0) == 0 || b.rfind("oo2ext", 0) == 0) return true;
  if (b.rfind("liboo2", 0) == 0) return true;
#else
  if (b.size() < 3 || b.substr(b.size() - 3) != ".so") return true;
  if (b.rfind("cls-", 0) == 0) return true;
  if (b == "libunarc.so") return true;
  if (b.rfind("liboo2core", 0) == 0) return true;
#endif
  return false;
}

} // namespace

void PluginManager::enter() {
  prev_tls = tls_mgr;
  tls_mgr = this;
  tls_active = true;
}
void PluginManager::leave() {
  tls_mgr = prev_tls;
  tls_active = false;
}

bool PluginManager::load(const Options& options, OodleLib* oodle_lib, bool for_decompress) {
  opt = &options;
  oodle = oodle_lib;
  // Fill host function table.
  memset(&funcs, 0, sizeof(funcs));
  funcs.Allocator = cb_Allocator;
  funcs.GetCodec = cb_GetCodec;
  funcs.GetParam = cb_GetParam;
  funcs.AddDepthStream = cb_AddDepthStream;
  funcs.Compress = cb_Compress;
  funcs.Decompress = cb_Decompress;
  funcs.Encrypt = cb_Encrypt;
  funcs.Decrypt = cb_Decrypt;
  funcs.Hash = cb_Hash;
  funcs.EncodePatch = cb_EncodePatch;
  funcs.DecodePatch = cb_DecodePatch;
  funcs.AddResource = cb_AddResource;
  funcs.GetResource = cb_GetResource;
  funcs.SearchBinary = cb_SearchBinary;
  funcs.SwapBinary = cb_SwapBinary;
  funcs.Swap16 = cb_Swap16;
  funcs.Swap32 = cb_Swap32;
  funcs.Swap64 = cb_Swap64;
  funcs.FileOpen = cb_FileOpen;
  funcs.FileClose = cb_FileClose;
  funcs.FileSeek = cb_FileSeek;
  funcs.FileSize = cb_FileSize;
  funcs.FileRead = cb_FileRead;
  funcs.FileWrite = cb_FileWrite;
  funcs.IniRead = cb_IniRead;
  funcs.IniWrite = cb_IniWrite;
  funcs.Exec = cb_Exec;
  funcs.ExecStdin = cb_ExecStdin;
  funcs.ExecStdout = cb_ExecStdout;
  funcs.ExecStdio = cb_ExecStdio;
  funcs.ExecStdioSync = cb_ExecStdioSync;
  funcs.GetDepthCodec = cb_GetDepthCodec;
  funcs.ReadFuture = cb_ReadFuture;
  funcs.LogScan1 = cb_LogScan1;
  funcs.LogScan2 = cb_LogScan2;
  funcs.LogProcess = cb_LogProcess;
  funcs.LogRestore = cb_LogRestore;
  funcs.LogPatch1 = cb_LogPatch1;
  funcs.LogPatch2 = cb_LogPatch2;
  funcs.AcceptPatch = cb_AcceptPatch;
  funcs.Transfer = cb_Transfer;
  funcs.Storage = cb_Storage;
  funcs.AddResourceEx = cb_AddResourceEx;

  std::vector<std::string> dirs = default_plugin_dirs(options, !for_decompress);
  std::set<std::string> seen_basenames;
  for (const auto& dir : dirs) {
    std::vector<std::string> files = list_directory(dir);
    for (const auto& f : files) {
      std::string base = path_basename(f);
      if (is_skipped_plugin_name(base)) continue;
      std::string lb = to_lower(base);
      if (seen_basenames.count(lb)) continue;
      seen_basenames.insert(lb);
      if (!validate_plugin_file(f)) continue;
      void* h = load_dynamic_library(f);
      if (!h) continue;
      LoadedPlugin p;
      p.handle = h;
      p.path = f;
      p.init = (XPrecompInitFn)lib_symbol(h, "PrecompInit");
      p.freefn = (XPrecompFreeFn)lib_symbol(h, "PrecompFree");
      p.codec = (XPrecompCodecFn)lib_symbol(h, "PrecompCodec");
      p.scan1 = (XPrecompScan1Fn)lib_symbol(h, "PrecompScan1");
      p.scan2 = (XPrecompScan2Fn)lib_symbol(h, "PrecompScan2");
      p.process = (XPrecompProcessFn)lib_symbol(h, "PrecompProcess");
      p.restore = (XPrecompRestoreFn)lib_symbol(h, "PrecompRestore");
      if (!p.init || !p.codec || !p.scan1) {
        close_dynamic_library(h);
        continue;
      }
      for (int idx = 0; idx < 64; idx++) {
        const XChar* n = p.codec(idx);
        if (!n) break;
        std::string s = trim_str(x_to_std(n));
        if (s.empty()) continue;
        if (is_known_builtin_name(s)) continue; // builtin priority
        p.codecs.push_back(to_lower(s));
      }
      if (p.codecs.empty()) {
        close_dynamic_library(h);
        continue;
      }
      p.command = build_plugin_command(options, p.codecs);
#ifdef _WIN32
      UINT old_mode = SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
#endif
      p.prev = nullptr;
      enter();
      XPrecompStr dummy;
      memset(&dummy, 0, sizeof(dummy));
      std::string cmd_utf8 = p.command;
#ifdef _WIN32
      std::wstring wcmd = utf8_to_wide(cmd_utf8);
      std::vector<char16_t> xcmd(wcmd.begin(), wcmd.end());
      xcmd.push_back(0);
      bool ok = p.init(xcmd.data(), 1, &funcs);
#else
      bool ok = p.init(cmd_utf8.c_str(), 1, &funcs);
#endif
      leave();
#ifdef _WIN32
      SetErrorMode(old_mode);
#endif
      if (!ok) {
        close_dynamic_library(h);
        continue;
      }
      p.initialized = true;
      int pidx = (int)plugins.size();
      plugins.push_back(std::move(p));
      for (const auto& cname : plugins.back().codecs) {
        PluginCodecRef ref;
        ref.plugin = pidx;
        ref.name = cname;
        ref.selected = false;
        codecs.push_back(ref);
      }
    }
  }
  return true;
}

void PluginManager::unload() {
  if (!plugins.empty()) {
    enter();
    for (auto& p : plugins) {
      if (p.initialized && p.freefn) p.freefn(&funcs);
    }
    leave();
  }
  for (auto& p : plugins) {
    if (p.handle) close_dynamic_library(p.handle);
  }
  plugins.clear();
  codecs.clear();
  for (void* a : allocs) free(a);
  allocs.clear();
}

int PluginManager::find_codec(const std::string& name) const {
  for (size_t i = 0; i < codecs.size(); i++)
    if (iequals(codecs[i].name, name)) return (int)i;
  return -1;
}

bool PluginManager::select_token(const std::string& token, bool& matched) {
  matched = false;
  std::string t = trim_str(token);
  if (t.empty()) return false;
  for (auto& c : codecs) {
    if (iequals(c.name, t)) {
      c.selected = true;
      matched = true;
    }
  }
  return matched;
}

bool PluginManager::any_selected() const {
  for (const auto& c : codecs)
    if (c.selected) return true;
  return false;
}

void PluginManager::scan_chunk(const uint8_t* data, size_t len, int depth,
                               std::vector<Candidate>& out) {
  if (!any_selected() || !opt) return;
  for (size_t pi = 0; pi < plugins.size(); pi++) {
    bool any = false;
    for (const auto& c : codecs)
      if (c.plugin == (int)pi && c.selected) any = true;
    if (!any) continue;
    auto& p = plugins[pi];
    scan_out = &out;
    scan_data = data;
    scan_len = len;
    scan_depth = depth;
    scan_plugin = (int)pi;
    depth_stream_added = false;
    enter();
    p.scan1(0, data, (intptr_t)len, (intptr_t)len, cb_Output, cb_Add, &funcs);
    leave();
    scan_out = nullptr;
    scan_data = nullptr;
    scan_plugin = -1;
  }
}

bool PluginManager::analyze_plugin(const Candidate& cand, const uint8_t* raw, size_t raw_len,
                                   std::vector<uint8_t>& unpacked, StageRecord& rec,
                                   std::vector<uint8_t>& ext, const Options& options,
                                   OodleLib* oodle_lib) {
  (void)options;
  (void)oodle_lib;
  if (cand.stages.empty() || cand.stages[0].codec != CID_PLUGIN) return false;
  const StageSpec& sp = cand.stages[0];
  std::string name = to_lower(sp.plugin_codec);
  int ci = find_codec(name);
  if (ci < 0) return false;
  int pi = codecs[(size_t)ci].plugin;
  if (pi < 0 || (size_t)pi >= plugins.size()) return false;
  auto& p = plugins[(size_t)pi];
  LStrInfo2 si;
  memset(&si, 0, sizeof(si));
  si.OldSize = (int32_t)raw_len;
  si.NewSize = cand.new_size > 0 ? (int32_t)cand.new_size : 0;
  si.Resource = 0;
  si.Option = (uint16_t)(sp.param1 & 0xFFFF);
  std::vector<uint8_t> new_input;
  if (!p.scan2) return false;
  collector = &new_input;
  enter();
  bool ok = p.scan2(0, raw, (intptr_t)raw_len, &si, cb_Output, &funcs);
  leave();
  collector = nullptr;
  if (!ok || new_input.size() > kMaxStreamOut) return false;
  si.NewSize = (int32_t)new_input.size();
  std::vector<uint8_t> pext;
  if (!p.process) return false;
  collector = &pext;
  enter();
  ok = p.process(0, raw, new_input.data(), &si, cb_Output, &funcs);
  leave();
  collector = nullptr;
  if (!ok) return false;
  // Build stage record and ext: [u16 name_len][u32 old_size][name][plugin ext]
  rec = StageRecord();
  rec.codec = CID_PLUGIN;
  rec.method = 0;
  rec.flags = 0;
  rec.param1 = sp.param1;
  rec.param2 = 0;
  ext.clear();
  uint8_t hdr[6];
  st16(hdr, (uint16_t)name.size());
  st32(hdr + 2, (uint32_t)raw_len);
  ext.insert(ext.end(), hdr, hdr + 6);
  ext.insert(ext.end(), name.begin(), name.end());
  ext.insert(ext.end(), pext.begin(), pext.end());
  unpacked = std::move(new_input);
  return true;
}

bool PluginManager::reconstruct_plugin(const StageRecord& rec, const std::vector<uint8_t>& ext,
                                       const std::vector<uint8_t>& cur, std::vector<uint8_t>& out,
                                       const Options& options) {
  (void)options;
  if (ext.size() < 6) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  uint16_t name_len = ld16(ext.data());
  uint32_t old_size = ld32(ext.data() + 2);
  if ((size_t)name_len + 6 > ext.size()) fail(CLS_ERROR_BAD_COMPRESSED_DATA);
  std::string name((const char*)ext.data() + 6, name_len);
  name = to_lower(name);
  int ci = find_codec(name);
  if (ci < 0) fail(CLS_ERROR_GENERAL);
  int pi = codecs[(size_t)ci].plugin;
  if (pi < 0 || (size_t)pi >= plugins.size()) fail(CLS_ERROR_GENERAL);
  auto& p = plugins[(size_t)pi];
  if (!p.restore) fail(CLS_ERROR_GENERAL);
  const uint8_t* pext = ext.data() + 6 + name_len;
  size_t pext_len = ext.size() - 6 - name_len;
  LStrInfo3 si;
  memset(&si, 0, sizeof(si));
  si.OldSize = (int32_t)old_size;
  si.NewSize = (int32_t)cur.size();
  si.ExtSize = (int32_t)pext_len;
  si.Resource = 0;
  si.Option = (uint16_t)(rec.param1 & 0xFFFF);
  out.clear();
  collector = &out;
  enter();
  bool ok = p.restore(0, cur.data(), pext_len ? pext : nullptr, si, cb_Output, &funcs);
  leave();
  collector = nullptr;
  if (!ok) return false;
  if (out.size() != (size_t)old_size) return false;
  return true;
}


// Public execution helpers used by the PrecompEXE engine. They go through the
// same cb_Exec / cb_ExecStdin implementations as external plugins, so argument
// splitting, WorkDir and exit-code checks are shared on POSIX and Win64.
#ifdef _WIN32
static std::u16string precomp_u16(const std::string& s) {
  std::wstring w = utf8_to_wide(s);
  return std::u16string(w.begin(), w.end());
}
#endif

bool host_exec_call(const std::string& exe, const std::string& args, const std::string& workdir) {
#ifdef _WIN32
  std::u16string xexe = precomp_u16(exe);
  std::u16string xargs = precomp_u16(args);
  std::u16string xwd = precomp_u16(workdir);
  return cb_Exec(xexe.c_str(), xargs.c_str(), xwd.c_str());
#else
  return cb_Exec(exe.c_str(), args.c_str(), workdir.c_str());
#endif
}

bool host_exec_stdin_capture(const std::string& exe, const std::string& args, const std::string& workdir,
                             const uint8_t* in, size_t in_len, std::vector<uint8_t>& out) {
  out.clear();
  tls_exec_capture = &out;
#ifdef _WIN32
  std::u16string xexe = precomp_u16(exe);
  std::u16string xargs = precomp_u16(args);
  std::u16string xwd = precomp_u16(workdir);
  bool ok = cb_ExecStdin(xexe.c_str(), xargs.c_str(), xwd.c_str(), (void*)in, (int)in_len);
#else
  bool ok = cb_ExecStdin(exe.c_str(), args.c_str(), workdir.c_str(), (void*)in, (int)in_len);
#endif
  tls_exec_capture = nullptr;
  return ok;
}

} // namespace xtool
