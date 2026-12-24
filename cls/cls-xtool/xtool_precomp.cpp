// cls-xtool - PrecompEXE external CLI plugin engine.
#include "xtool_precomp.hpp"
#include "xtool_plugins.hpp"

#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <direct.h>
#else
#  include <unistd.h>
#endif

namespace xtool {
namespace {

constexpr uint32_t kPrecompExtMagic = 0x31584550u; // "PEX1"

bool path_is_abs(const std::string& p) {
  if (p.empty()) return false;
#ifdef _WIN32
  if (p.size() >= 3 && ((p[0] >= 'A' && p[0] <= 'Z') || (p[0] >= 'a' && p[0] <= 'z')) &&
      p[1] == ':' && (p[2] == '\\' || p[2] == '/'))
    return true;
  if (p.size() >= 2 && (p[0] == '\\' || p[0] == '/') && (p[1] == '\\' || p[1] == '/'))
    return true;
  return false;
#else
  return p[0] == '/';
#endif
}

std::string absolute_from_cwd(const std::string& p) {
  if (p.empty()) return p;
  if (path_is_abs(p)) return p;
  return path_join(current_dir(), p);
}

bool ensure_dir(const std::string& dir) {
  if (dir.empty() || dir_exists(dir)) return true;
#ifdef _WIN32
  std::wstring w = utf8_to_wide(dir);
  if (CreateDirectoryW(w.c_str(), nullptr)) return true;
  return GetLastError() == ERROR_ALREADY_EXISTS;
#else
  if (mkdir(dir.c_str(), 0755) == 0) return true;
  return errno == EEXIST && dir_exists(dir);
#endif
}

bool write_file_local(const std::string& path, const uint8_t* data, size_t len) {
#ifdef _WIN32
  std::wstring wp = utf8_to_wide(path);
  DWORD attr = GetFileAttributesW(wp.c_str());
  if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0)
    return false;
  FILE* f = _wfopen(wp.c_str(), L"wb");
  if (!f) return false;
  size_t off = 0;
  bool ok = true;
  while (off < len) {
    size_t n = fwrite(data + off, 1, len - off, f);
    if (n == 0) { ok = false; break; }
    off += n;
  }
  if (fclose(f) != 0) ok = false;
  return ok;
#else
  int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
  if (fd < 0) return false;
  size_t off = 0;
  bool ok = true;
  while (off < len) {
    ssize_t n = ::write(fd, data + off, len - off);
    if (n <= 0) {
      if (n < 0 && errno == EINTR) continue;
      ok = false;
      break;
    }
    off += (size_t)n;
  }
  if (::close(fd) != 0) ok = false;
  return ok;
#endif
}

bool remove_file_local(const std::string& path) {
#ifdef _WIN32
  return DeleteFileW(utf8_to_wide(path).c_str()) != 0;
#else
  return unlink(path.c_str()) == 0;
#endif
}

bool remove_dir_local(const std::string& dir) {
#ifdef _WIN32
  return RemoveDirectoryW(utf8_to_wide(dir).c_str()) != 0;
#else
  return rmdir(dir.c_str()) == 0;
#endif
}

bool is_safe_bare_filename(const std::string& s) {
  if (s.empty() || s == "." || s == "..") return false;
  for (unsigned char c : s) {
    if (c < 0x20 || c == '/' || c == '\\' || c == ':' || c == 0x7f) return false;
  }
  size_t tlen = s.size();
  while (tlen > 0 && (s[tlen - 1] == '.' || s[tlen - 1] == ' ')) tlen--;
  if (tlen == 0) return false;
#ifdef _WIN32
  if (tlen != s.size()) return false;
  std::string low = to_lower(s);
  size_t dot = low.find('.');
  std::string stem = (dot == std::string::npos) ? low : low.substr(0, dot);
  while (!stem.empty() && stem.back() == ' ') stem.pop_back();
  if (stem == "con" || stem == "prn" || stem == "aux" || stem == "nul" ||
      stem == "conin$" || stem == "conout$")
    return false;
  if (stem.size() == 4 && (stem.rfind("com", 0) == 0 || stem.rfind("lpt", 0) == 0) &&
      stem[3] >= '1' && stem[3] <= '9')
    return false;
#endif
  return true;
}

bool is_allowed_stream_exe_spec(const std::string& spec) {
  if (!is_safe_bare_filename(spec)) return false;
  if (spec[0] == '.') return false;
  std::string low = to_lower(spec);
#ifdef _WIN32
  if (low.size() > 4 && low.substr(low.size() - 4) == ".exe")
    low = low.substr(0, low.size() - 4);
#endif
  // Strip trailing .exe even on POSIX if archived from Windows, or disallow dangerous shells/interpreters/hosts.
  std::string stem = low;
  if (stem.size() > 4 && stem.substr(stem.size() - 4) == ".exe")
    stem = stem.substr(0, stem.size() - 4);
  static const char* const kBlocked[] = {
    "sh", "bash", "dash", "zsh", "ash", "ksh", "csh", "tcsh", "fish",
    "cmd", "powershell", "pwsh", "wscript", "cscript", "mshta", "rundll32",
    "regsvr32", "python", "python2", "python3", "perl", "ruby", "node", "nodejs",
    "php", "lua", "awk", "gawk", "mawk", "tar", "busybox", "env", "xargs",
    "find", "curl", "wget", "arc", "unarc", "xtool-dbgen"
  };
  for (const char* b : kBlocked) {
    if (stem == b) return false;
  }
  if (stem.rfind("python3.", 0) == 0 || stem.rfind("python2.", 0) == 0 ||
      stem.rfind("arc.", 0) == 0 || stem.rfind("unarc.", 0) == 0)
    return false;
  return true;
}

struct ScopedTempWorkdir {
  std::string dir;
  std::vector<std::string> cleanup_files;
  bool create() {
#ifdef _WIN32
    wchar_t tmp_base[MAX_PATH];
    DWORD n = GetTempPathW(MAX_PATH, tmp_base);
    if (n == 0 || n >= MAX_PATH) return false;
    wchar_t tmp_dir[MAX_PATH];
    if (GetTempFileNameW(tmp_base, L"xtp", 0, tmp_dir) == 0) return false;
    DeleteFileW(tmp_dir);
    if (!CreateDirectoryW(tmp_dir, nullptr)) return false;
    dir = wide_to_utf8(tmp_dir);
    return !dir.empty();
#else
    char tmpl[] = "/tmp/xtool_pexe_XXXXXX";
    char* d = mkdtemp(tmpl);
    if (!d) return false;
    dir = d;
    return true;
#endif
  }
  ~ScopedTempWorkdir() {
    for (const auto& f : cleanup_files) remove_file_local(f);
    if (!dir.empty()) remove_dir_local(dir);
  }
};

const PrecompExeConfig* find_local_ini_precomp(const IniDB* ini, const PrecompExeConfig& stream_cfg) {
  if (!ini) return nullptr;
  std::string target_name = to_lower(trim_str(stream_cfg.name));
  if (!target_name.empty()) {
    for (const auto& d : ini->precomp_exes) {
      for (const auto& n : d.names) {
        if (iequals(n, target_name)) return &d.cfg;
      }
    }
    for (const auto& st : ini->streams) {
      if (st.precomp_cfg && iequals(st.name, target_name))
        return st.precomp_cfg.get();
    }
    for (const auto& sl : ini->stream_lists) {
      if (sl.precomp_cfg && iequals(sl.name, target_name))
        return sl.precomp_cfg.get();
    }
  }
  std::string target_base = to_lower(path_basename(stream_cfg.exe_spec));
  if (!target_base.empty()) {
    for (const auto& d : ini->precomp_exes) {
      if (to_lower(path_basename(d.cfg.exe_spec)) == target_base) return &d.cfg;
    }
    for (const auto& st : ini->streams) {
      if (st.precomp_cfg && to_lower(path_basename(st.precomp_cfg->exe_spec)) == target_base)
        return st.precomp_cfg.get();
    }
    for (const auto& sl : ini->stream_lists) {
      if (sl.precomp_cfg && to_lower(path_basename(sl.precomp_cfg->exe_spec)) == target_base)
        return sl.precomp_cfg.get();
    }
  }
  return nullptr;
}

bool executable_ok(const std::string& path) {
  if (!file_exists(path)) return false;
#ifndef _WIN32
  return access(path.c_str(), X_OK) == 0;
#else
  return true;
#endif
}

std::string replace_all(std::string s, const std::string& from, const std::string& to) {
  if (from.empty()) return s;
  size_t p = 0;
  while ((p = s.find(from, p)) != std::string::npos) {
    s.replace(p, from.size(), to);
    p += to.size();
  }
  return s;
}

void append_u16(std::vector<uint8_t>& v, uint16_t x) {
  v.push_back((uint8_t)(x & 0xff));
  v.push_back((uint8_t)(x >> 8));
}
void append_str(std::vector<uint8_t>& v, const std::string& s) {
  size_t n = std::min<size_t>(s.size(), 65535);
  append_u16(v, (uint16_t)n);
  v.insert(v.end(), s.begin(), s.begin() + (long)n);
}
bool read_u16(const std::vector<uint8_t>& v, size_t& p, uint16_t& x) {
  if (p + 2 > v.size()) return false;
  x = (uint16_t)(v[p] | ((uint16_t)v[p + 1] << 8));
  p += 2;
  return true;
}
bool read_str(const std::vector<uint8_t>& v, size_t& p, std::string& s) {
  uint16_t n = 0;
  if (!read_u16(v, p, n)) return false;
  if (p + n > v.size()) return false;
  s.assign((const char*)v.data() + p, n);
  p += n;
  return true;
}

std::vector<uint8_t> serialize_ext(const PrecompExeConfig& cfg, uint32_t old_size) {
  std::vector<uint8_t> ext;
  append_le32(ext, kPrecompExtMagic);
  append_le32(ext, old_size);
  ext.push_back(cfg.mode[0]);
  ext.push_back(cfg.mode[1]);
  append_str(ext, cfg.name);
  append_str(ext, cfg.exe_path);
  append_str(ext, cfg.exe_spec);
  append_str(ext, cfg.workdir);
  append_str(ext, cfg.args[0]);
  append_str(ext, cfg.args[1]);
  append_str(ext, cfg.file_in[0]);
  append_str(ext, cfg.file_out[0]);
  append_str(ext, cfg.file_in[1]);
  append_str(ext, cfg.file_out[1]);
  return ext;
}

bool parse_ext(const std::vector<uint8_t>& ext, PrecompExeConfig& cfg, uint32_t& old_size) {
  cfg = PrecompExeConfig();
  old_size = 0;
  if (ext.size() < 12) return false;
  if (ld32(ext.data()) != kPrecompExtMagic) return false;
  old_size = ld32(ext.data() + 4);
  cfg.mode[0] = ext[8];
  cfg.mode[1] = ext[9];
  if (cfg.mode[0] > 1 || cfg.mode[1] > 1) return false;
  size_t p = 10;
  if (!read_str(ext, p, cfg.name)) return false;
  if (!read_str(ext, p, cfg.exe_path)) return false;
  if (!read_str(ext, p, cfg.exe_spec)) return false;
  if (!read_str(ext, p, cfg.workdir)) return false;
  if (!read_str(ext, p, cfg.args[0])) return false;
  if (!read_str(ext, p, cfg.args[1])) return false;
  if (!read_str(ext, p, cfg.file_in[0])) return false;
  if (!read_str(ext, p, cfg.file_out[0])) return false;
  if (!read_str(ext, p, cfg.file_in[1])) return false;
  if (!read_str(ext, p, cfg.file_out[1])) return false;
  if (p != ext.size()) return false;
  cfg.resolved = !cfg.exe_path.empty();
  return old_size > 0 || old_size == 0;
}

} // namespace

bool precomp_resolve_impl(PrecompExeConfig& cfg, const Options& opt,
                         const std::vector<std::string>& ini_dirs, bool trusted_ini) {
  if (cfg.exe_spec.empty()) return false;
  if (trusted_ini && cfg.resolved && executable_ok(cfg.exe_path)) return true;
  if (!trusted_ini && !is_allowed_stream_exe_spec(cfg.exe_spec)) return false;
  std::vector<std::string> dirs;
  auto add_dir = [&](const std::string& d) {
    if (d.empty()) return;
    for (const auto& e : dirs)
      if (e == d) return;
    dirs.push_back(d);
  };
  add_dir(cfg.source_dir);
  for (const auto& d : ini_dirs) add_dir(d);
  for (const auto& d : opt.plugin_dirs) add_dir(d);
  for (const auto& d : default_plugin_dirs(opt, trusted_ini)) add_dir(d);
  for (const auto& p : opt.ini_paths) add_dir(dir_exists(p) ? p : path_dirname(p));
  if (trusted_ini) add_dir(".");
  std::vector<std::string> names;
  names.push_back(cfg.exe_spec);
#ifdef _WIN32
  if (cfg.exe_spec.size() < 4 || !iequals(cfg.exe_spec.substr(cfg.exe_spec.size() - 4), ".exe"))
    names.push_back(cfg.exe_spec + ".exe");
#endif
  std::string found;
  if (trusted_ini) {
    for (const auto& name : names) {
      if (path_is_abs(name) || name.find('/') != std::string::npos ||
          name.find('\\') != std::string::npos) {
        if (executable_ok(name)) { found = absolute_from_cwd(name); break; }
      }
    }
  }
  if (found.empty()) {
    for (const auto& name : names) {
      if (!found.empty()) break;
      for (const auto& d : dirs) {
        std::string cand = path_join(d, name);
        if (executable_ok(cand)) { found = absolute_from_cwd(cand); break; }
      }
    }
  }
  if (found.empty()) {
    cfg.resolved = false;
    cfg.exe_path.clear();
    return false;
  }
  cfg.exe_path = found;
  if (trusted_ini) {
    // Resolve workdir: default = directory of the executable. A relative
    // PrecompWorkDir is resolved against the declaring .ini directory first.
    if (cfg.workdir.empty()) {
      cfg.workdir = path_dirname(cfg.exe_path);
      if (cfg.workdir.empty()) cfg.workdir = ".";
    } else if (!path_is_abs(cfg.workdir)) {
      std::string base = !cfg.source_dir.empty() ? absolute_from_cwd(cfg.source_dir)
                                                 : path_dirname(cfg.exe_path);
      cfg.workdir = absolute_from_cwd(path_join(base, cfg.workdir));
    }
    if (!ensure_dir(cfg.workdir)) {
      cfg.resolved = false;
      cfg.exe_path.clear();
      return false;
    }
  }
  cfg.resolved = true;
  return true;
}

bool precomp_resolve(PrecompExeConfig& cfg, const Options& opt,
                     const std::vector<std::string>& ini_dirs) {
  return precomp_resolve_impl(cfg, opt, ini_dirs, true);
}

bool has_unsafe_stream_args(const std::string& args) {
  if (args.empty()) return false;
  if (args.find("..") != std::string::npos) return true;
  if (args.find('/') != std::string::npos || args.find('\\') != std::string::npos) return true;
  return false;
}

void precomp_exec(const PrecompExeConfig& cfg, bool decode, const uint8_t* in, size_t in_len,
                  std::vector<uint8_t>& out, int64_t outsize_hint) {
  int di = decode ? 1 : 0;
  out.clear();
  if (!cfg.resolved || cfg.exe_path.empty() || !executable_ok(cfg.exe_path))
    fail(CLS_ERROR_GENERAL);
  std::string args = cfg.args[di];
  args = replace_all(args, "@@INSIZE@@", std::to_string(in_len));
  args = replace_all(args, "@@OUTSIZE@@", std::to_string(outsize_hint > 0 ? outsize_hint : 0));
  std::string workdir = cfg.workdir.empty() ? path_dirname(cfg.exe_path) : cfg.workdir;
  if (cfg.mode[di] == 0) {
    bool ok = host_exec_stdin_capture(cfg.exe_path, args, workdir, in, in_len, out);
    if (!ok) fail(CLS_ERROR_GENERAL);
    return;
  }
  // File mode: always stage data.in/data.out in a private per-call temp dir
  // so concurrent threads (CLS_THREAD_SAFE = 1) never clobber each other.
  std::string fin = cfg.file_in[di].empty() ? (decode ? "data.out" : "data.in") : cfg.file_in[di];
  std::string fout = cfg.file_out[di].empty() ? (decode ? "data.in" : "data.out") : cfg.file_out[di];
  args = replace_all(args, "@@IN@@", fin);
  args = replace_all(args, "@@OUT@@", fout);
  ScopedTempWorkdir tmp;
  std::string run_dir = workdir;
  if (!path_is_abs(fin) || !path_is_abs(fout)) {
    if (!tmp.create()) fail(CLS_ERROR_GENERAL);
    run_dir = tmp.dir;
  }
  std::string pin = path_is_abs(fin) ? fin : path_join(run_dir, fin);
  std::string pout = path_is_abs(fout) ? fout : path_join(run_dir, fout);
  if (!tmp.dir.empty()) {
    if (!path_is_abs(fin)) tmp.cleanup_files.push_back(pin);
    if (!path_is_abs(fout)) tmp.cleanup_files.push_back(pout);
  }
  if (!write_file_local(pin, in, in_len)) fail(CLS_ERROR_GENERAL);
  remove_file_local(pout);
  bool ok = host_exec_call(cfg.exe_path, args, run_dir);
  if (!ok) {
    remove_file_local(pin);
    remove_file_local(pout);
    fail(CLS_ERROR_GENERAL);
  }
  bool read_ok = read_file_bytes(pout, out);
  remove_file_local(pin);
  remove_file_local(pout);
  if (!read_ok) fail(CLS_ERROR_GENERAL);
}

bool precomp_stage_analyze(const StageSpec& spec, const uint8_t* in, size_t in_len, size_t& consumed,
                           std::vector<uint8_t>& unpacked, StageRecord& rec, std::vector<uint8_t>& ext,
                           const Options& opt) {
  consumed = 0;
  unpacked.clear();
  rec = StageRecord();
  ext.clear();
  if (!spec.precomp) fail(CLS_ERROR_GENERAL);
  PrecompExeConfig cfg = *spec.precomp;
  if (!precomp_resolve(cfg, opt, {})) fail(CLS_ERROR_GENERAL);
  std::vector<uint8_t> transformed;
  try {
    precomp_exec(cfg, false, in, in_len, transformed, 0);
  } catch (Error&) {
    fail(CLS_ERROR_GENERAL);
  }
  if (transformed.empty() || transformed.size() > kMaxStreamOut) fail(CLS_ERROR_GENERAL);
  // Validate that the CLI output is invertible (invalid output is a hard error,
  // never a silent fallback to a literal record).
  std::vector<uint8_t> restored;
  try {
    precomp_exec(cfg, true, transformed.data(), transformed.size(), restored, (int64_t)in_len);
  } catch (Error&) {
    fail(CLS_ERROR_GENERAL);
  }
  if (restored.size() != in_len || (in_len != 0 && memcmp(restored.data(), in, in_len) != 0))
    fail(CLS_ERROR_GENERAL);
  rec.codec = CID_PRECOMPEXE;
  rec.method = METH_DIRECT;
  rec.flags = 0;
  rec.param1 = 0;
  rec.param2 = 0;
  rec.ext_size = 0;
  ext = serialize_ext(cfg, (uint32_t)in_len);
  unpacked.swap(transformed);
  consumed = in_len;
  return true;
}

bool precomp_stage_reconstruct(const StageRecord& rec, const std::vector<uint8_t>& ext,
                               const std::vector<uint8_t>& cur, std::vector<uint8_t>& out,
                               const Options& opt, const IniDB* ini) {
  (void)rec;
  PrecompExeConfig stream_cfg;
  uint32_t old_size = 0;
  if (!parse_ext(ext, stream_cfg, old_size)) fail(CLS_ERROR_BAD_COMPRESSED_DATA);

  // Security (Option A): never execute an encoded absolute exe_path directly from
  // the stream. Prefer a matching local .ini config; otherwise resolve only a
  // bare safe exe_spec inside trusted directories and confine temp files.
  PrecompExeConfig cfg;
  ScopedTempWorkdir scoped_tmp;
  const PrecompExeConfig* local = find_local_ini_precomp(ini, stream_cfg);
  if (local) {
    cfg = *local;
    cfg.exe_path.clear();
    cfg.resolved = false;
    std::vector<std::string> ini_dirs = ini ? ini->ini_dirs : std::vector<std::string>{};
    if (!precomp_resolve_impl(cfg, opt, ini_dirs, true)) fail(CLS_ERROR_GENERAL);
  } else {
    cfg = stream_cfg;
    cfg.exe_path.clear();
    cfg.resolved = false;
    cfg.source_dir.clear();
    if (has_unsafe_stream_args(cfg.args[1]))
      fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    if (!precomp_resolve_impl(cfg, opt, ini ? ini->ini_dirs : std::vector<std::string>{}, false))
      fail(CLS_ERROR_GENERAL);
    if (cfg.mode[1] == 1) {
      if (cfg.file_in[1].empty()) cfg.file_in[1] = "data.out";
      if (cfg.file_out[1].empty()) cfg.file_out[1] = "data.in";
      if (!is_safe_bare_filename(cfg.file_in[1]) || !is_safe_bare_filename(cfg.file_out[1]))
        fail(CLS_ERROR_BAD_COMPRESSED_DATA);
    }
    if (!scoped_tmp.create()) fail(CLS_ERROR_GENERAL);
    cfg.workdir = scoped_tmp.dir;
    if (cfg.mode[1] == 1) {
      scoped_tmp.cleanup_files.push_back(path_join(cfg.workdir, cfg.file_in[1]));
      scoped_tmp.cleanup_files.push_back(path_join(cfg.workdir, cfg.file_out[1]));
    }
  }

  std::vector<uint8_t> res;
  try {
    precomp_exec(cfg, true, cur.data(), cur.size(), res, (int64_t)old_size);
  } catch (Error& e) {
    if (e.code == CLS_ERROR_GENERAL || e.code == CLS_ERROR_NOT_ENOUGH_MEMORY) throw;
    fail(CLS_ERROR_GENERAL);
  }
  if (res.size() != (size_t)old_size) fail(CLS_ERROR_GENERAL);
  out.swap(res);
  return true;
}

} // namespace xtool
