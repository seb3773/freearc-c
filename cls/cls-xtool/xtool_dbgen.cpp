// xtool-dbgen - standalone .xtl (XTD1) database generator for cls-xtool / xtool.
// Faithful C++17 port of DbgMain.pas + DbgUtils.pas (MIT).
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "zlib.h"

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <process.h>
#  include <shellapi.h>
#else
#  include <dirent.h>
#  include <sys/stat.h>
#  include <thread>
#  include <unistd.h>
#endif

namespace {

constexpr uint32_t kXtlMagic = 0x31445458u; // "XTD1"
constexpr uint32_t kMinSize1 = 256u;
constexpr uint64_t kMinSize2 = 65536u;
constexpr uint32_t kHashSize = 4u * 1024u * 1024u;
constexpr uint32_t kDefaultChunkSize = 16u * 1024u * 1024u;
constexpr uint32_t kMinChunkSize = 4u * 1024u * 1024u;
constexpr uint32_t kMaxChunkSize = 512u * 1024u * 1024u;

inline uint16_t ld16(const uint8_t* p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
inline uint32_t ld32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
inline void st32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}
inline void st64(uint8_t* p, uint64_t v) {
  st32(p, (uint32_t)v);
  st32(p + 4, (uint32_t)(v >> 32));
}
inline void append_u32(std::vector<uint8_t>& v, uint32_t x) {
  uint8_t b[4];
  st32(b, x);
  v.insert(v.end(), b, b + 4);
}
inline void append_u64(std::vector<uint8_t>& v, uint64_t x) {
  uint8_t b[8];
  st64(b, x);
  v.insert(v.end(), b, b + 8);
}

uint32_t crc32_calc(const uint8_t* data, size_t len, uint32_t seed = 0) {
  uLong c = (uLong)seed;
  size_t pos = 0;
  while (pos < len) {
    uInt n = (uInt)std::min<size_t>(len - pos, 1u << 30);
    c = crc32(c, data + pos, n);
    pos += n;
  }
  return (uint32_t)c;
}

std::string path_join(const std::string& a, const std::string& b) {
  if (a.empty()) return b;
  if (b.empty()) return a;
  char last = a.back();
  if (last == '/' || last == '\\') return a + b;
#ifdef _WIN32
  return a + "\\" + b;
#else
  return a + "/" + b;
#endif
}

#ifdef _WIN32
std::wstring utf8_to_wide(const std::string& s) {
  if (s.empty()) return std::wstring();
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), nullptr, 0);
  if (n <= 0) n = MultiByteToWideChar(CP_ACP, 0, s.data(), (int)s.size(), nullptr, 0);
  std::wstring w((size_t)n, L'\0');
  if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
  return w;
}
std::string wide_to_utf8(const wchar_t* s) {
  if (!s || !*s) return std::string();
  int n = WideCharToMultiByte(CP_UTF8, 0, s, -1, nullptr, 0, nullptr, nullptr);
  if (n <= 0) return std::string();
  std::string out((size_t)n - 1, '\0');
  WideCharToMultiByte(CP_UTF8, 0, s, -1, &out[0], n - 1, nullptr, nullptr);
  return out;
}
#endif

FILE* open_file_rb(const std::string& path) {
#ifdef _WIN32
  return _wfopen(utf8_to_wide(path).c_str(), L"rb");
#else
  return std::fopen(path.c_str(), "rb");
#endif
}
FILE* open_file_wb(const std::string& path) {
#ifdef _WIN32
  return _wfopen(utf8_to_wide(path).c_str(), L"wb");
#else
  return std::fopen(path.c_str(), "wb");
#endif
}

bool seek_abs(FILE* f, uint64_t off) {
#ifdef _WIN32
  return _fseeki64(f, (long long)off, SEEK_SET) == 0;
#else
  return fseeko(f, (off_t)off, SEEK_SET) == 0;
#endif
}

bool get_file_size_u64(const std::string& path, uint64_t& out) {
#ifdef _WIN32
  WIN32_FILE_ATTRIBUTE_DATA fad;
  if (!GetFileAttributesExW(utf8_to_wide(path).c_str(), GetFileExInfoStandard, &fad)) return false;
  if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
  out = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
  return true;
#else
  struct stat st;
  if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
  out = (uint64_t)st.st_size;
  return true;
#endif
}

bool is_dir_path(const std::string& path) {
#ifdef _WIN32
  DWORD a = GetFileAttributesW(utf8_to_wide(path).c_str());
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
#else
  struct stat st;
  return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

bool collect_files(const std::string& target, std::vector<std::string>& out) {
  uint64_t sz = 0;
  if (get_file_size_u64(target, sz)) {
    out.push_back(target);
    return true;
  }
  if (!is_dir_path(target)) return false;
  std::vector<std::string> stack = {target};
  while (!stack.empty()) {
    std::string cur = std::move(stack.back());
    stack.pop_back();
#ifdef _WIN32
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(utf8_to_wide(path_join(cur, "*")).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) continue;
    std::vector<std::string> subdirs, files;
    do {
      std::string nm = wide_to_utf8(fd.cFileName);
      if (nm == "." || nm == "..") continue;
      std::string p = path_join(cur, nm);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) subdirs.push_back(p);
      else files.push_back(p);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(files.begin(), files.end());
    std::sort(subdirs.begin(), subdirs.end());
    out.insert(out.end(), files.begin(), files.end());
    for (auto it = subdirs.rbegin(); it != subdirs.rend(); ++it) stack.push_back(*it);
#else
    DIR* d = opendir(cur.c_str());
    if (!d) continue;
    std::vector<std::string> subdirs, files;
    struct dirent* e;
    while ((e = readdir(d)) != nullptr) {
      if (!std::strcmp(e->d_name, ".") || !std::strcmp(e->d_name, "..")) continue;
      std::string p = path_join(cur, e->d_name);
      struct stat st;
      if (stat(p.c_str(), &st) != 0) continue;
      if (S_ISDIR(st.st_mode)) subdirs.push_back(p);
      else if (S_ISREG(st.st_mode)) files.push_back(p);
    }
    closedir(d);
    std::sort(files.begin(), files.end());
    std::sort(subdirs.begin(), subdirs.end());
    out.insert(out.end(), files.begin(), files.end());
    for (auto it = subdirs.rbegin(); it != subdirs.rend(); ++it) stack.push_back(*it);
#endif
  }
  return true;
}

bool parse_size_arg(const std::string& raw, uint32_t& out) {
  if (raw.empty()) return false;
  std::string s = raw;
  for (char& c : s) c = (char)std::tolower((unsigned char)c);
  if (s.size() >= 2 && s.back() == 'b') s.pop_back();
  uint64_t mult = 1;
  if (!s.empty()) {
    if (s.back() == 'k') { mult = 1024ull; s.pop_back(); }
    else if (s.back() == 'm') { mult = 1024ull * 1024ull; s.pop_back(); }
    else if (s.back() == 'g') { mult = 1024ull * 1024ull * 1024ull; s.pop_back(); }
  }
  if (s.empty()) return false;
  uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (uint64_t)(c - '0');
    if (v > 0xFFFFFFFFull) return false;
  }
  uint64_t total = v * mult;
  if (total == 0 || total > 0xFFFFFFFFull) return false;
  out = (uint32_t)total;
  return true;
}

bool parse_threads_arg(const std::string& raw, uint32_t hw, uint32_t& out) {
  if (raw.empty()) return false;
  std::string s = raw;
  bool pct = false;
  if (s.back() == 'p' || s.back() == 'P' || s.back() == '%') {
    pct = true;
    s.pop_back();
  }
  if (s.empty()) return false;
  uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + (uint64_t)(c - '0');
    if (v > 1000000ull) return false;
  }
  if (pct) {
    uint32_t t = (uint32_t)((v * (uint64_t)hw + 50) / 100);
    out = std::clamp<uint32_t>(t, 1, 64);
  } else {
    out = std::clamp<uint32_t>((uint32_t)v, 1, 64);
  }
  return true;
}

struct ScanSig {
  uint8_t tail_byte = 0;
  uint32_t crc_size = 0;
  uint32_t actual_size = 0;
  uint32_t crc1 = 0;
  uint32_t crc2 = 0;
};

struct HashBlock {
  uint32_t size = 0;
  uint32_t crc = 0;
};

struct EntryRec {
  int64_t position = 0;
  uint32_t old_size = 0;
  uint32_t new_size = 0;
  uint32_t depth_size = 0;
};

void print_help() {
  std::fprintf(stderr,
               "xtool-dbgen - XTD1 (.xtl) stream database generator for cls-xtool\n"
               "\n"
               "Usage:\n"
               "  xtool-dbgen [generate] [options] <extracted_streams> <original_data> <output.xtl>\n"
               "\n"
               "Options:\n"
               "  -m<codec>   codec chain to record (repeatable, e.g. -mzlib, -m\"xor:key/kraken:l8\")\n"
               "  -c<size>    scanning/CRC prefix range (default 16m, min 4m; accepts k/m/g)\n"
               "  -t<N>       worker threads (N or Np percentage; default 50p)\n"
               "  -h, --help  show this help\n");
}

} // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args;
#ifdef _WIN32
  int wargc = 0;
  LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  if (wargv && wargc > 0) {
    for (int i = 1; i < wargc; i++) args.push_back(wide_to_utf8(wargv[i]));
    LocalFree(wargv);
  } else {
    for (int i = 1; i < argc; i++) args.emplace_back(argv[i]);
  }
#else
  for (int i = 1; i < argc; i++) args.emplace_back(argv[i]);
#endif

  if (args.empty()) {
    print_help();
    return 1;
  }

  size_t idx = 0;
  if (args[0] == "generate") idx = 1;

  std::string method;
  uint32_t chunk_size = kDefaultChunkSize;
#ifdef _WIN32
  SYSTEM_INFO sysinfo;
  GetSystemInfo(&sysinfo);
  uint32_t hw = std::max<uint32_t>(1u, (uint32_t)sysinfo.dwNumberOfProcessors);
#else
  uint32_t hw = std::max(1u, std::thread::hardware_concurrency());
#endif
  uint32_t threads = std::clamp<uint32_t>(hw / 2, 1, 64);
  std::vector<std::string> positional;

  for (; idx < args.size(); idx++) {
    const std::string& a = args[idx];
    if (a == "-h" || a == "--help") {
      print_help();
      return 0;
    }
    if (a.size() >= 2 && a[0] == '-' && (a[1] == 'm' || a[1] == 'M')) {
      std::string val = a.substr(2);
      if (val.empty()) {
        if (idx + 1 >= args.size()) {
          std::fprintf(stderr, "Error: -m requires a codec value\n");
          return 1;
        }
        val = args[++idx];
      }
      for (char& ch : val)
        if (ch == ',') ch = ':';
      if (!method.empty()) method.push_back('+');
      method += val;
    } else if (a.size() >= 2 && a[0] == '-' && (a[1] == 'c' || a[1] == 'C')) {
      std::string val = a.substr(2);
      if (val.empty()) {
        if (idx + 1 >= args.size()) {
          std::fprintf(stderr, "Error: -c requires a size value\n");
          return 1;
        }
        val = args[++idx];
      }
      uint32_t sz = 0;
      if (!parse_size_arg(val, sz)) {
        std::fprintf(stderr, "Error: invalid chunk size '%s'\n", val.c_str());
        return 1;
      }
      chunk_size = std::clamp<uint32_t>(sz, kMinChunkSize, kMaxChunkSize);
    } else if (a.size() >= 2 && a[0] == '-' && (a[1] == 't' || a[1] == 'T')) {
      std::string val = a.substr(2);
      if (val.empty()) {
        if (idx + 1 >= args.size()) {
          std::fprintf(stderr, "Error: -t requires a thread count\n");
          return 1;
        }
        val = args[++idx];
      }
      if (!parse_threads_arg(val, hw, threads)) {
        std::fprintf(stderr, "Error: invalid thread count '%s'\n", val.c_str());
        return 1;
      }
    } else if (a[0] == '-') {
      std::fprintf(stderr, "Error: unknown option '%s'\n", a.c_str());
      return 1;
    } else {
      positional.push_back(a);
    }
  }

  if (positional.size() != 3 || method.empty()) {
    print_help();
    return 1;
  }

  const std::string& input1 = positional[0];
  const std::string& input2 = positional[1];
  const std::string& output_xtl = positional[2];

  std::vector<std::string> extracted_files, orig_files;
  if (!collect_files(input1, extracted_files)) {
    std::fprintf(stderr, "Error: extracted_streams path not found: %s\n", input1.c_str());
    return 1;
  }
  if (!collect_files(input2, orig_files)) {
    std::fprintf(stderr, "Error: original_data path not found: %s\n", input2.c_str());
    return 1;
  }

  // Index all extracted streams >= kMinSize1 (256 bytes) by 16-bit prefix.
  std::vector<std::vector<ScanSig>> buckets(65536);
  size_t indexed_streams = 0;
  uint32_t max_crc_size = 0;
  std::vector<uint8_t> buf(65536);

  for (const auto& fpath : extracted_files) {
    uint64_t fsize = 0;
    if (!get_file_size_u64(fpath, fsize)) continue;
    if (fsize < kMinSize1) {
      std::fprintf(stderr, "Skipped %s (Smaller than %u)\n", fpath.c_str(), kMinSize1);
      continue;
    }
    if (fsize > 0x7FFFFFFFull) {
      std::fprintf(stderr, "Skipped %s (Larger than 2 GiB)\n", fpath.c_str());
      continue;
    }
    FILE* f = open_file_rb(fpath);
    if (!f) {
      std::fprintf(stderr, "Error: cannot open extracted stream %s\n", fpath.c_str());
      return 1;
    }
    if (std::fread(buf.data(), 1, kMinSize1, f) != kMinSize1) {
      std::fclose(f);
      continue;
    }
    uint16_t key16 = ld16(buf.data());
    ScanSig sig;
    sig.tail_byte = buf[kMinSize1 - 1];
    sig.crc_size = kMinSize1;
    sig.actual_size = (uint32_t)fsize;
    sig.crc1 = crc32_calc(buf.data(), kMinSize1, 0);
    sig.crc2 = sig.crc1;
    while (sig.crc_size < chunk_size) {
      uint32_t want = (uint32_t)std::min<size_t>(chunk_size - sig.crc_size, buf.size());
      size_t got = std::fread(buf.data(), 1, want, f);
      if (got == 0) break;
      sig.crc_size += (uint32_t)got;
      sig.crc2 = crc32_calc(buf.data(), got, sig.crc2);
    }
    std::fclose(f);
    if (sig.crc_size > max_crc_size) max_crc_size = sig.crc_size;
    buckets[key16].push_back(sig);
    indexed_streams++;
  }

  if (indexed_streams == 0) {
    std::fprintf(stderr, "Error: no eligible extracted streams (>= %u bytes) in %s\n",
                 kMinSize1, input1.c_str());
    return 1;
  }

  // If output.xtl exists, validate magic and load existing content before appending.
  std::vector<uint8_t> out_bytes;
  uint64_t existing_sz = 0;
  if (get_file_size_u64(output_xtl, existing_sz)) {
    if (existing_sz < 4) {
      std::fprintf(stderr, "Error: existing output file is too small: %s\n", output_xtl.c_str());
      return 1;
    }
    FILE* ef = open_file_rb(output_xtl);
    if (!ef) {
      std::fprintf(stderr, "Error: cannot read existing output file: %s\n", output_xtl.c_str());
      return 1;
    }
    out_bytes.resize((size_t)existing_sz);
    size_t got = std::fread(out_bytes.data(), 1, out_bytes.size(), ef);
    std::fclose(ef);
    if (got != out_bytes.size() || ld32(out_bytes.data()) != kXtlMagic) {
      std::fprintf(stderr, "Error: existing output file is not a valid XTD1 (.xtl) database\n");
      return 1;
    }
  } else {
    append_u32(out_bytes, kXtlMagic);
  }

  size_t total_records = 0;
  size_t total_entries = 0;

  std::vector<uint8_t> hbuf(kHashSize);
  for (const auto& opath : orig_files) {
    uint64_t osize = 0;
    if (!get_file_size_u64(opath, osize)) continue;
    if (osize < kMinSize2) {
      std::fprintf(stderr, "Skipped %s (Smaller than %llu)\n", opath.c_str(),
                   (unsigned long long)kMinSize2);
      continue;
    }
    FILE* f = open_file_rb(opath);
    if (!f) {
      std::fprintf(stderr, "Error: cannot open original file %s\n", opath.c_str());
      return 1;
    }

    // Pass 1: build 4 MiB HashList and 64 KiB prefix signature/hash.
    uint32_t search_int1 = 0, search_int2 = 0, head_hash = 0;
    std::vector<HashBlock> hash_list;
    bool first_block = true;
    for (;;) {
      size_t got = std::fread(hbuf.data(), 1, kHashSize, f);
      if (got == 0) break;
      if (first_block) {
        if (got < kMinSize2) break;
        search_int1 = ld32(hbuf.data());
        search_int2 = ld32(hbuf.data() + kMinSize2 - 4);
        head_hash = crc32_calc(hbuf.data(), kMinSize2, 0);
        first_block = false;
      }
      HashBlock hb;
      hb.size = (uint32_t)got;
      hb.crc = crc32_calc(hbuf.data(), got, 0);
      hash_list.push_back(hb);
    }
    if (hash_list.empty()) {
      std::fclose(f);
      continue;
    }

    // Pass 2: windowed scan across the original file with overlap >= max_crc_size.
    if (!seek_abs(f, 0)) {
      std::fclose(f);
      std::fprintf(stderr, "Error: seek failed on %s\n", opath.c_str());
      return 1;
    }

    std::vector<EntryRec> matched_entries;
    std::vector<uint8_t> win;
    uint64_t win_base = 0;
    uint64_t last_stream_end = 0;

    for (;;) {
      size_t keep = win.size();
      win.resize(keep + (size_t)chunk_size);
      size_t got = std::fread(win.data() + keep, 1, (size_t)chunk_size, f);
      win.resize(keep + got);
      bool at_eof = (got == 0) || (win_base + win.size() >= osize);
      if (win.size() < kMinSize1) break;

      size_t scan_limit = 0;
      if (at_eof) {
        scan_limit = win.size() - kMinSize1 + 1;
      } else {
        size_t need_tail = std::max<size_t>(kMinSize1, max_crc_size);
        if (win.size() > need_tail) scan_limit = win.size() - need_tail;
      }

      if (scan_limit > 0) {
        uint32_t nthreads = (scan_limit >= 2u * 1024u * 1024u) ? threads : 1u;
        std::vector<std::vector<EntryRec>> per_thread(nthreads);
        auto scan_worker = [&](uint32_t tid, size_t lo, size_t hi) {
          std::vector<EntryRec>& local = per_thread[tid];
          const uint8_t* ptr = win.data();
          const size_t wlen = win.size();
          size_t pos = lo;
          while (pos < hi) {
            uint16_t key16 = ld16(ptr + pos);
            const auto& cand = buckets[key16];
            if (!cand.empty()) {
              uint8_t tail = ptr[pos + kMinSize1 - 1];
              bool have_crc1 = false;
              uint32_t c1 = 0;
              size_t remain = wlen - pos;
              bool hit = false;
              uint32_t skip = 0;
              for (const ScanSig& s : cand) {
                if (s.tail_byte != tail || s.crc_size > remain) continue;
                if (!have_crc1) {
                  c1 = crc32_calc(ptr + pos, kMinSize1, 0);
                  have_crc1 = true;
                }
                if (c1 != s.crc1) continue;
                uint32_t c2 = c1;
                if (s.crc_size > kMinSize1) {
                  c2 = crc32_calc(ptr + pos + kMinSize1, s.crc_size - kMinSize1, c1);
                }
                if (c2 == s.crc2) {
                  EntryRec er;
                  er.position = (int64_t)(win_base + pos);
                  er.old_size = s.actual_size;
                  er.new_size = 0;
                  er.depth_size = 0;
                  local.push_back(er);
                  skip = s.actual_size;
                  hit = true;
                  break;
                }
              }
              if (hit) {
                pos += skip;
                continue;
              }
            }
            pos++;
          }
        };

        if (nthreads == 1) {
          scan_worker(0, 0, scan_limit);
        } else {
#ifdef _WIN32
          struct TaskArg {
            decltype(&scan_worker) fn;
            uint32_t tid;
            size_t lo;
            size_t hi;
          };
          auto proc = [](void* p) -> unsigned __stdcall {
            auto* ta = reinterpret_cast<TaskArg*>(p);
            (*ta->fn)(ta->tid, ta->lo, ta->hi);
            return 0;
          };
          std::vector<TaskArg> targs(nthreads);
          std::vector<HANDLE> handles(nthreads, nullptr);
          for (uint32_t t = 0; t < nthreads; t++) {
            targs[t] = {&scan_worker, t, (scan_limit * t) / nthreads,
                        (scan_limit * (t + 1)) / nthreads};
            uintptr_t h = _beginthreadex(nullptr, 0, proc, &targs[t], 0, nullptr);
            if (h) handles[t] = (HANDLE)h;
            else scan_worker(t, targs[t].lo, targs[t].hi);
          }
          for (HANDLE h : handles) {
            if (h) {
              WaitForSingleObject(h, INFINITE);
              CloseHandle(h);
            }
          }
#else
          std::vector<std::thread> workers;
          workers.reserve(nthreads);
          for (uint32_t t = 0; t < nthreads; t++) {
            size_t lo = (scan_limit * t) / nthreads;
            size_t hi = (scan_limit * (t + 1)) / nthreads;
            workers.emplace_back(scan_worker, t, lo, hi);
          }
          for (auto& w : workers) w.join();
#endif
        }

        for (uint32_t t = 0; t < nthreads; t++) {
          for (const EntryRec& er : per_thread[t]) {
            if ((uint64_t)er.position < last_stream_end) continue;
            matched_entries.push_back(er);
            last_stream_end = (uint64_t)er.position + (uint64_t)er.old_size;
          }
        }
      }

      if (at_eof) break;
      if (scan_limit > 0) {
        size_t rem = win.size() - scan_limit;
        std::memmove(win.data(), win.data() + scan_limit, rem);
        win.resize(rem);
        win_base += scan_limit;
      }
    }
    std::fclose(f);

    if (!matched_entries.empty()) {
      append_u32(out_bytes, search_int1);
      append_u32(out_bytes, search_int2);
      append_u32(out_bytes, head_hash);
      append_u32(out_bytes, (uint32_t)hash_list.size());
      for (const auto& hb : hash_list) {
        append_u32(out_bytes, hb.size);
        append_u32(out_bytes, hb.crc);
      }
      append_u32(out_bytes, (uint32_t)method.size());
      out_bytes.insert(out_bytes.end(), method.begin(), method.end());
      append_u32(out_bytes, (uint32_t)matched_entries.size());
      for (const auto& e : matched_entries) {
        append_u64(out_bytes, (uint64_t)e.position);
        append_u32(out_bytes, e.old_size);
        append_u32(out_bytes, e.new_size);
        append_u32(out_bytes, e.depth_size);
      }
      total_records++;
      total_entries += matched_entries.size();
    }
  }

  if (total_entries > 0) {
    FILE* wf = open_file_wb(output_xtl);
    if (!wf) {
      std::fprintf(stderr, "Error: cannot write output file: %s\n", output_xtl.c_str());
      return 1;
    }
    if (std::fwrite(out_bytes.data(), 1, out_bytes.size(), wf) != out_bytes.size()) {
      std::fclose(wf);
      std::fprintf(stderr, "Error: failed writing %s\n", output_xtl.c_str());
      return 1;
    }
    std::fclose(wf);
    std::printf("Generated %s: %zu record(s), %zu stream entry(ies) [%s]\n",
                output_xtl.c_str(), total_records, total_entries, method.c_str());
  } else {
    std::fprintf(stderr, "No matching streams found in original_data.\n");
  }
  return 0;
}
