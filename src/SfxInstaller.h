#pragma once

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <dirent.h>
#  include <errno.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <unistd.h>
#endif

struct SfxInstallerConfig {
  std::string title;
  std::string run_generic;
  std::string run_win;
  std::string run_unix;
  bool has_temp;
  bool use_temp;
  bool has_keep_temp;
  bool keep_temp;
  bool has_silent;
  int silent_val;

  SfxInstallerConfig()
      : has_temp(false),
        use_temp(true),
        has_keep_temp(false),
        keep_temp(false),
        has_silent(false),
        silent_val(0) {}
};

static inline std::string sfx_trim(const std::string &s) {
  size_t b = 0;
  while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n'))
    b++;
  size_t e = s.size();
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n'))
    e--;
  return s.substr(b, e - b);
}

static inline bool sfx_iequals(const std::string &a, const char *b) {
  size_t n = strlen(b);
  if (a.size() != n) return false;
  for (size_t i = 0; i < n; i++) {
    if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
  }
  return true;
}

static inline bool sfx_parse_bool01(const std::string &v, bool &out) {
  std::string t = sfx_trim(v);
  if (t == "1" || sfx_iequals(t, "true") || sfx_iequals(t, "yes") || sfx_iequals(t, "on")) {
    out = true;
    return true;
  }
  if (t == "0" || sfx_iequals(t, "false") || sfx_iequals(t, "no") || sfx_iequals(t, "off")) {
    out = false;
    return true;
  }
  return false;
}

static inline void sfx_parse_installer_comment(const char *comment, int cmtsize,
                                               SfxInstallerConfig &cfg) {
  if (!comment || cmtsize <= 0) return;
  std::string text(comment, (size_t)cmtsize);
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string::npos) nl = text.size();
    std::string line = sfx_trim(text.substr(pos, nl - pos));
    pos = nl + 1;
    if (line.empty() || line[0] == ';' || line[0] == '#') continue;
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = sfx_trim(line.substr(0, eq));
    std::string val = sfx_trim(line.substr(eq + 1));
    if (sfx_iequals(key, "title")) {
      cfg.title = val;
    } else if (sfx_iequals(key, "run")) {
      cfg.run_generic = val;
    } else if (sfx_iequals(key, "runwin") || sfx_iequals(key, "runwindows")) {
      cfg.run_win = val;
    } else if (sfx_iequals(key, "runlinux") || sfx_iequals(key, "rununix")) {
      cfg.run_unix = val;
    } else if (sfx_iequals(key, "temp")) {
      bool b = true;
      if (sfx_parse_bool01(val, b)) {
        cfg.has_temp = true;
        cfg.use_temp = b;
      }
    } else if (sfx_iequals(key, "keeptemp")) {
      bool b = false;
      if (sfx_parse_bool01(val, b)) {
        cfg.has_keep_temp = true;
        cfg.keep_temp = b;
      }
    } else if (sfx_iequals(key, "silent")) {
      int iv = atoi(val.c_str());
      if (iv >= 0 && iv <= 2) {
        cfg.has_silent = true;
        cfg.silent_val = iv;
      }
    }
  }
}

static inline std::vector<std::string> sfx_split_args(const std::string &cmd) {
  std::vector<std::string> out;
  std::string cur;
  bool in_single = false, in_double = false, have_tok = false;
  for (size_t i = 0; i < cmd.size(); i++) {
    char c = cmd[i];
    if (in_single) {
      if (c == '\'') in_single = false;
      else cur.push_back(c);
      have_tok = true;
    } else if (in_double) {
      if (c == '"') in_double = false;
#ifndef _WIN32
      else if (c == '\\' && i + 1 < cmd.size() && (cmd[i + 1] == '"' || cmd[i + 1] == '\\'))
        cur.push_back(cmd[++i]);
#endif
      else cur.push_back(c);
      have_tok = true;
    } else {
      if (c == ' ' || c == '\t') {
        if (have_tok) {
          out.push_back(cur);
          cur.clear();
          have_tok = false;
        }
      } else if (c == '\'') {
        in_single = true;
        have_tok = true;
      } else if (c == '"') {
        in_double = true;
        have_tok = true;
#ifndef _WIN32
      } else if (c == '\\' && i + 1 < cmd.size()) {
        cur.push_back(cmd[++i]);
        have_tok = true;
#endif
      } else {
        cur.push_back(c);
        have_tok = true;
      }
    }
  }
  if (have_tok) out.push_back(cur);
  return out;
}

#ifdef _WIN32
static inline std::wstring sfx_utf8_to_wide(const std::string &s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
  if (n <= 0) return L"";
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
  return w;
}

static inline std::string sfx_wide_to_utf8(const std::wstring &w) {
  if (w.empty()) return "";
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
  if (n <= 0) return "";
  std::string s((size_t)n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, NULL, NULL);
  return s;
}

static inline bool sfx_win_file_exists(const std::string &path) {
  std::wstring w = sfx_utf8_to_wide(path);
  if (w.empty()) return false;
  DWORD attr = GetFileAttributesW(w.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

static inline std::string sfx_join_path(const std::string &dir, const std::string &rel) {
  if (dir.empty() || dir == ".") return rel;
  char last = dir[dir.size() - 1];
  if (last == '\\' || last == '/') return dir + rel;
  return dir + "\\" + rel;
}

static inline void sfx_wipe_dir_win(const std::wstring &wdir) {
  if (wdir.size() < 4) return;
  if (wdir.size() <= 3 && wdir[1] == L':') return;
  std::wstring pattern = wdir;
  if (pattern[pattern.size() - 1] != L'\\' && pattern[pattern.size() - 1] != L'/')
    pattern += L'\\';
  pattern += L"*";

  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
      std::wstring child = wdir;
      if (child[child.size() - 1] != L'\\' && child[child.size() - 1] != L'/')
        child += L'\\';
      child += fd.cFileName;
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
          sfx_wipe_dir_win(child);
        }
        RemoveDirectoryW(child.c_str());
      } else {
        SetFileAttributesW(child.c_str(), FILE_ATTRIBUTE_NORMAL);
        DeleteFileW(child.c_str());
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  SetFileAttributesW(wdir.c_str(), FILE_ATTRIBUTE_NORMAL);
  RemoveDirectoryW(wdir.c_str());
}
#else
#pragma push_macro("stat")
#pragma push_macro("lstat")
#undef stat
#undef lstat
static inline bool sfx_posix_file_exists(const std::string &path) {
  struct stat st;
  return lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

static inline void sfx_posix_ensure_exec(const std::string &path) {
  struct stat st;
  if (lstat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) == 0) {
    chmod(path.c_str(), st.st_mode | 0755);
  }
}
#pragma pop_macro("lstat")
#pragma pop_macro("stat")

static inline std::string sfx_join_path(const std::string &dir, const std::string &rel) {
  if (dir.empty() || dir == ".") return rel;
  if (dir[dir.size() - 1] == '/') return dir + rel;
  return dir + "/" + rel;
}

static inline void sfx_wipe_dir_posix(const std::string &dir) {
  if (dir.empty() || dir == "/" || dir == "." || dir.size() < 4) return;
  DIR *dp = opendir(dir.c_str());
  if (!dp) return;
  struct dirent *ent;
  while ((ent = readdir(dp)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
    std::string child = sfx_join_path(dir, ent->d_name);
    struct stat st;
    if (lstat(child.c_str(), &st) != 0) continue;
    if (S_ISDIR(st.st_mode)) {
      sfx_wipe_dir_posix(child);
      rmdir(child.c_str());
    } else {
      unlink(child.c_str());
    }
  }
  closedir(dp);
  rmdir(dir.c_str());
}
#endif

static inline void sfx_wipe_dir(const std::string &dir) {
#ifdef _WIN32
  sfx_wipe_dir_win(sfx_utf8_to_wide(dir));
#else
  sfx_wipe_dir_posix(dir);
#endif
}

struct SfxInstallerState {
  SfxInstallerConfig cfg;
  bool active_run;
  bool wipe_after;
  std::string workdir;
  std::string resolved_cmd;
  bool explicit_cmd;

  SfxInstallerState() : active_run(false), wipe_after(false), explicit_cmd(false) {}
};

static SfxInstallerState g_sfx_inst;

static inline void sfx_installer_atexit_wipe(void) {
  if (g_sfx_inst.wipe_after && !g_sfx_inst.workdir.empty()) {
    std::string dir = g_sfx_inst.workdir;
    g_sfx_inst.workdir.clear();
    g_sfx_inst.wipe_after = false;
    sfx_wipe_dir(dir);
  }
}

static inline bool sfx_create_exclusive_tempdir(std::string &out_dir) {
#ifdef _WIN32
  wchar_t base[MAX_PATH] = {0};
  DWORD tlen = GetTempPathW(MAX_PATH, base);
  if (tlen == 0 || tlen >= MAX_PATH - 24) return false;
  unsigned long pid = (unsigned long)GetCurrentProcessId();
  ULONGLONG tick = GetTickCount64();
  for (unsigned attempt = 0; attempt < 256; attempt++) {
    wchar_t cand[MAX_PATH];
    _snwprintf(cand, MAX_PATH, L"%lsfreearc_%lu_%llu_%u",
               base, pid, (unsigned long long)(tick + attempt), attempt);
    cand[MAX_PATH - 1] = L'\0';
    if (CreateDirectoryW(cand, NULL)) {
      DWORD attr = GetFileAttributesW(cand);
      if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        RemoveDirectoryW(cand);
        continue;
      }
      int n = WideCharToMultiByte(CP_UTF8, 0, cand, -1, NULL, 0, NULL, NULL);
      if (n <= 0) { RemoveDirectoryW(cand); return false; }
      std::string u8((size_t)n, '\0');
      WideCharToMultiByte(CP_UTF8, 0, cand, -1, &u8[0], n, NULL, NULL);
      if (!u8.empty() && u8.back() == '\0') u8.pop_back();
      out_dir = u8;
      return true;
    }
  }
  return false;
#else
  const char *tmp = getenv("TMPDIR");
  if (!tmp || !*tmp) tmp = "/tmp";
  char tmpl[PATH_MAX];
  int n = snprintf(tmpl, sizeof(tmpl), "%s/freearc_inst_XXXXXX", tmp);
  if (n < 0 || (size_t)n >= sizeof(tmpl)) return false;
  char *d = mkdtemp(tmpl);
  if (!d) return false;
  out_dir = d;
  return true;
#endif
}

class SfxInstallerUI : public CUI {
public:
  bool AllowProcessing(char cmd, int silent, FILENAME arcname,
                       char *comment, int cmtsize, FILENAME _outdir) {
    g_sfx_inst = SfxInstallerState();
    std::string effective_out = _outdir ? _outdir : "";
    bool is_extract = (cmd == 'x' || cmd == 'e');

    if (is_extract) {
      sfx_parse_installer_comment(comment, cmtsize, g_sfx_inst.cfg);
      if (CurrentProcess && CurrentProcess->cmd) {
        COMMAND *c = CurrentProcess->cmd;
        bool want_temp = c->force_temp || (!c->user_set_outpath && g_sfx_inst.cfg.use_temp);
        if (want_temp) {
          std::string tmp_dir;
          if (!sfx_create_exclusive_tempdir(tmp_dir)) {
            fprintf(stderr, "ERROR: cannot create temporary installer directory\n");
            return FALSE;
          }
          effective_out = tmp_dir;
          g_sfx_inst.wipe_after = !(c->keep_temp || g_sfx_inst.cfg.keep_temp);
        } else {
          if (effective_out.empty()) effective_out = ".";
          g_sfx_inst.wipe_after = c->force_temp && !c->keep_temp;
        }
        if (c->silent == 0 && g_sfx_inst.cfg.has_silent) {
          silent = g_sfx_inst.cfg.silent_val;
          c->silent = silent;
        }
        c->yes = TRUE;
        c->no = FALSE;
      }
      g_sfx_inst.active_run = true;
      g_sfx_inst.workdir = effective_out;
      if (g_sfx_inst.wipe_after) {
        static bool sfx_atexit_reg = false;
        if (!sfx_atexit_reg) {
          sfx_atexit_reg = true;
          atexit(sfx_installer_atexit_wipe);
        }
      }
    }

    if (silent == 0 && is_extract && !g_sfx_inst.cfg.title.empty()) {
      cui_printf("Installer: %s\n", g_sfx_inst.cfg.title.c_str());
    }

    return CUI::AllowProcessing(cmd, silent, arcname, comment, cmtsize,
                                (FILENAME)effective_out.c_str());
  }
};

static inline std::string sfx_detect_default_installer(const std::string &dir) {
#ifdef _WIN32
  static const char *const kWinCandidates[] = {
      "setup.exe", "install.exe", "install.bat", "install.cmd"
  };
  for (size_t i = 0; i < sizeof(kWinCandidates) / sizeof(kWinCandidates[0]); i++) {
    if (sfx_win_file_exists(sfx_join_path(dir, kWinCandidates[i])))
      return kWinCandidates[i];
  }
#else
  static const char *const kUnixCandidates[] = {
      "install.sh", "setup.sh", "setup", "install"
  };
  for (size_t i = 0; i < sizeof(kUnixCandidates) / sizeof(kUnixCandidates[0]); i++) {
    if (sfx_posix_file_exists(sfx_join_path(dir, kUnixCandidates[i])))
      return std::string("./") + kUnixCandidates[i];
  }
#endif
  return "";
}

static inline int sfx_run_installer_command(const std::string &workdir,
                                            const std::string &raw_cmd,
                                            const std::vector<std::string> &extra_args,
                                            bool explicit_cmd) {
  std::vector<std::string> tokens = sfx_split_args(raw_cmd);
  if (tokens.empty()) return 0;
  for (size_t i = 0; i < extra_args.size(); i++) {
    tokens.push_back(extra_args[i]);
  }

  std::string prog = tokens[0];
#ifdef _WIN32
  std::string abs_prog = sfx_join_path(workdir, prog);
  if (sfx_win_file_exists(abs_prog)) {
    prog = abs_prog;
  } else if (explicit_cmd && prog.find('\\') == std::string::npos &&
             prog.find('/') == std::string::npos && prog.find(':') == std::string::npos) {
    /* Verify target exists either in workdir or via Windows search path (cmd/msiexec/powershell etc.) */
  }
  auto ends_with_ci = [](const std::string &s, const char *suf) {
    size_t sl = strlen(suf);
    if (s.size() < sl) return false;
    return sfx_iequals(s.substr(s.size() - sl), suf);
  };
  std::vector<std::string> argv_win;
  if (ends_with_ci(prog, ".bat") || ends_with_ci(prog, ".cmd")) {
    argv_win.push_back("cmd.exe");
    argv_win.push_back("/c");
    argv_win.push_back(prog);
  } else {
    argv_win.push_back(prog);
  }
  for (size_t i = 1; i < tokens.size(); i++) argv_win.push_back(tokens[i]);

  std::string cmdline;
  for (size_t i = 0; i < argv_win.size(); i++) {
    if (i > 0) cmdline.push_back(' ');
    const std::string &arg = argv_win[i];
    bool need_q = arg.empty() || arg.find_first_of(" \t\"") != std::string::npos;
    if (!need_q) {
      cmdline += arg;
    } else {
      cmdline.push_back('"');
      for (size_t j = 0; j < arg.size(); j++) {
        if (arg[j] == '"') cmdline += "\\\"";
        else cmdline.push_back(arg[j]);
      }
      cmdline.push_back('"');
    }
  }

  std::wstring wcmd = sfx_utf8_to_wide(cmdline);
  std::wstring wdir = sfx_utf8_to_wide(workdir);
  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  ZeroMemory(&si, sizeof(si));
  ZeroMemory(&pi, sizeof(pi));
  si.cb = sizeof(si);
  if (!CreateProcessW(NULL, &wcmd[0], NULL, NULL, FALSE, 0, NULL,
                      wdir.empty() ? NULL : wdir.c_str(), &si, &pi)) {
    fprintf(stderr, "ERROR: failed to launch installer '%s' (WinError %lu)\n",
            raw_cmd.c_str(), (unsigned long)GetLastError());
    return FREEARC_EXIT_ERROR;
  }
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD exit_code = 0;
  GetExitCodeProcess(pi.hProcess, &exit_code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return (int)exit_code;
#else
  std::string cand = sfx_join_path(workdir, prog);
  if (sfx_posix_file_exists(cand)) {
    sfx_posix_ensure_exec(cand);
    if (prog.find('/') == std::string::npos) {
      prog = "./" + prog;
    }
  } else if (explicit_cmd && prog.find('/') != std::string::npos && prog[0] != '/') {
    fprintf(stderr, "ERROR: installer executable not found: %s\n", cand.c_str());
    return FREEARC_EXIT_ERROR;
  }
  tokens[0] = prog;

  pid_t pid = fork();
  if (pid < 0) {
    fprintf(stderr, "ERROR: fork() failed launching installer (%s)\n", strerror(errno));
    return FREEARC_EXIT_ERROR;
  }
  if (pid == 0) {
    if (!workdir.empty() && workdir != "." && chdir(workdir.c_str()) != 0) {
      _exit(127);
    }
    std::vector<char *> exec_argv;
    for (size_t i = 0; i < tokens.size(); i++) {
      exec_argv.push_back((char *)tokens[i].c_str());
    }
    exec_argv.push_back(NULL);
    execvp(exec_argv[0], exec_argv.data());
    if (errno == ENOEXEC) {
      std::vector<char *> sh_argv;
      sh_argv.push_back((char *)"sh");
      for (size_t i = 0; i < tokens.size(); i++) sh_argv.push_back((char *)tokens[i].c_str());
      sh_argv.push_back(NULL);
      execv("/bin/sh", sh_argv.data());
    }
    fprintf(stderr, "ERROR: cannot execute '%s': %s\n", prog.c_str(), strerror(errno));
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return FREEARC_EXIT_ERROR;
  }
  if (WIFEXITED(status)) return WEXITSTATUS(status);
  if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
  return FREEARC_EXIT_ERROR;
#endif
}

static inline int sfx_installer_finalize(const COMMAND &command) {
  int rc = 0;
  if (g_sfx_inst.active_run && command.ok) {
    std::string chosen;
    bool is_explicit = false;
    if (!command.installer_run_override.empty()) {
      chosen = command.installer_run_override;
      is_explicit = true;
    } else {
#ifdef _WIN32
      if (!g_sfx_inst.cfg.run_win.empty()) { chosen = g_sfx_inst.cfg.run_win; is_explicit = true; }
#else
      if (!g_sfx_inst.cfg.run_unix.empty()) { chosen = g_sfx_inst.cfg.run_unix; is_explicit = true; }
#endif
      else if (!g_sfx_inst.cfg.run_generic.empty()) {
        chosen = g_sfx_inst.cfg.run_generic;
        is_explicit = true;
      } else {
        chosen = sfx_detect_default_installer(g_sfx_inst.workdir);
      }
    }

    if (!chosen.empty()) {
      rc = sfx_run_installer_command(g_sfx_inst.workdir, chosen,
                                     command.installer_extra_args, is_explicit);
    }
  }
  sfx_installer_atexit_wipe();
  return rc;
}
