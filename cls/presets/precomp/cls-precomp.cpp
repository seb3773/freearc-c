/*
 * cls-precomp.cpp - CLS v0.10 external subprocess wrapper for `precomp` CLI.
 *
 * Unlike `stdin -> stdout` filters, `schnaader/precomp-cpp` requires random-access
 * `fseek`/`ftell` on input/output files and writes `~temp*.dat` scratch files in its
 * working directory. This wrapper spools the CLS stream into an isolated temporary
 * directory, runs `precomp` with `-cn -oout.pcf in.dat` / `-r -oout.dat in.pcf`,
 * accepts exit code 2 (RETURN_NOTHING_DECOMPRESSED) on compress, streams the result
 * back via CLS_FULL_WRITE, and cleans up the temp directory via RAII.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <atomic>
#include <string>
#include <vector>

#ifndef CLS_API_VERSION
#include "cls.h"
#endif

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define CLS_EXPORT __declspec(dllexport)
#else
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

namespace {

void bridge_anchor() {}

#ifdef _WIN32

std::wstring get_plugin_dir_win() {
  HMODULE hm = NULL;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&bridge_anchor), &hm) ||
      !hm) {
    return std::wstring();
  }
  wchar_t buf[32768];
  DWORD n = GetModuleFileNameW(hm, buf, 32768);
  if (n == 0 || n >= 32768) return std::wstring();
  std::wstring wpath(buf, n);
  size_t pos = wpath.find_last_of(L"\\/");
  if (pos == std::wstring::npos) return std::wstring();
  if (pos == 2 && wpath.size() >= 3 && wpath[1] == L':') return wpath.substr(0, 3);
  return wpath.substr(0, pos);
}

std::wstring resolve_precomp_win() {
  std::wstring dir = get_plugin_dir_win();
  if (!dir.empty()) {
    std::wstring cand = dir + L"\\precomp.exe";
    DWORD attr = GetFileAttributesW(cand.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY))
      return cand;
  }
  return L"precomp.exe";
}

struct TempDirGuard {
  std::wstring path;
  ~TempDirGuard() {
    if (path.empty()) return;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((path + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0) {
          DeleteFileW((path + L"\\" + fd.cFileName).c_str());
        }
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    RemoveDirectoryW(path.c_str());
  }
};

bool create_temp_dir_win(std::wstring &out) {
  wchar_t base[MAX_PATH];
  DWORD n = GetTempPathW(MAX_PATH, base);
  if (n == 0 || n >= MAX_PATH) return false;
  static std::atomic<unsigned long> seq{0};
  DWORD pid = GetCurrentProcessId();
  for (int attempt = 0; attempt < 64; ++attempt) {
    unsigned long id = ++seq;
    wchar_t cand[MAX_PATH + 64];
    swprintf(cand, MAX_PATH + 64, L"%lscls_precomp_%lu_%lu", base,
             static_cast<unsigned long>(pid), id);
    if (CreateDirectoryW(cand, NULL)) {
      out = cand;
      return true;
    }
  }
  return false;
}

bool run_precomp_win(const std::wstring &exe, const std::wstring &cwd,
                     const std::wstring &arg1, const std::wstring &arg2,
                     const std::wstring &arg3, int &exit_code) {
  std::wstring cmd = L"\"" + exe + L"\" " + arg1 + L" " + arg2 + L" " + arg3;
  std::vector<wchar_t> cmd_mut(cmd.begin(), cmd.end());
  cmd_mut.push_back(L'\0');

  SECURITY_ATTRIBUTES sa{};
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;
  HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);

  STARTUPINFOW si{};
  si.cb = sizeof(si);
  if (nul != INVALID_HANDLE_VALUE) {
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul;
    si.hStdOutput = nul;
    si.hStdError = nul;
  }

  PROCESS_INFORMATION pi{};
  BOOL ok = CreateProcessW(NULL, cmd_mut.data(), NULL, NULL,
                           nul != INVALID_HANDLE_VALUE ? TRUE : FALSE,
                           CREATE_NO_WINDOW, NULL, cwd.c_str(), &si, &pi);
  if (nul != INVALID_HANDLE_VALUE) CloseHandle(nul);
  if (!ok) return false;

  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  exit_code = static_cast<int>(code);
  return true;
}

#else

std::string dir_of(const std::string &path) {
  size_t pos = path.find_last_of("\\/");
  if (pos == std::string::npos) return std::string();
  if (pos == 0) return path.substr(0, 1);
  return path.substr(0, pos);
}

std::string join_path(const std::string &dir, const std::string &name) {
  if (dir.empty()) return name;
  if (dir.back() == '/') return dir + name;
  return dir + "/" + name;
}

std::string resolve_precomp_posix() {
  Dl_info info{};
  if (dladdr(reinterpret_cast<void *>(&bridge_anchor), &info) && info.dli_fname) {
    std::string dir = dir_of(info.dli_fname);
    if (!dir.empty()) {
      std::string cand = join_path(dir, "precomp");
      if (access(cand.c_str(), X_OK) == 0) return cand;
    }
  }
  return "precomp";
}

struct TempDirGuard {
  std::string path;
  ~TempDirGuard() {
    if (path.empty()) return;
    DIR *d = opendir(path.c_str());
    if (d) {
      struct dirent *ent;
      while ((ent = readdir(d)) != NULL) {
        if (strcmp(ent->d_name, ".") != 0 && strcmp(ent->d_name, "..") != 0) {
          unlink(join_path(path, ent->d_name).c_str());
        }
      }
      closedir(d);
    }
    rmdir(path.c_str());
  }
};

bool run_precomp_posix(const std::string &exe, const std::string &cwd,
                       const char *arg1, const char *arg2, const char *arg3,
                       int &exit_code) {
  pid_t pid = fork();
  if (pid < 0) return false;
  if (pid == 0) {
    if (chdir(cwd.c_str()) != 0) _exit(127);
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      dup2(devnull, STDOUT_FILENO);
      dup2(devnull, STDERR_FILENO);
      if (devnull > STDERR_FILENO) close(devnull);
    }
    const char *argv[] = {exe.c_str(), arg1, arg2, arg3, NULL};
    execvp(exe.c_str(), const_cast<char *const *>(argv));
    _exit(127);
  }
  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR) return false;
  }
  if (!WIFEXITED(status)) return false;
  exit_code = WEXITSTATUS(status);
  return true;
}

#endif

int run_precomp(CLS_CALLBACK callback, void *instance, bool compress) {
  static constexpr size_t kBufSize = 65536;
  std::vector<uint8_t> buf(kBufSize);

  /* Spool first read before creating temp dirs so 0-byte streams stay no-op. */
  int first_r = callback(instance, CLS_PARTIAL_READ, buf.data(),
                         static_cast<int>(buf.size()));
  if (first_r == CLS_ERROR_NO_MORE_DATA_REQUIRED) return CLS_ERROR_NO_MORE_DATA_REQUIRED;
  if (first_r < 0) return CLS_ERROR_READ;
  if (first_r == 0) return CLS_OK;

#ifdef _WIN32
  TempDirGuard tmp;
  if (!create_temp_dir_win(tmp.path)) return CLS_ERROR_GENERAL;
  std::wstring win_in = tmp.path + (compress ? L"\\in.dat" : L"\\in.pcf");
  std::wstring win_out = tmp.path + (compress ? L"\\out.pcf" : L"\\out.dat");
  FILE *fin = _wfopen(win_in.c_str(), L"wb");
#else
  const char *env_tmp = getenv("TMPDIR");
  std::string tmpl = std::string(env_tmp && *env_tmp ? env_tmp : "/tmp") +
                     "/cls_precomp_XXXXXX";
  std::vector<char> tmpl_mut(tmpl.begin(), tmpl.end());
  tmpl_mut.push_back('\0');
  char *created = mkdtemp(tmpl_mut.data());
  if (!created) return CLS_ERROR_GENERAL;
  TempDirGuard tmp{created};
  std::string posix_in = join_path(tmp.path, compress ? "in.dat" : "in.pcf");
  std::string posix_out = join_path(tmp.path, compress ? "out.pcf" : "out.dat");
  FILE *fin = fopen(posix_in.c_str(), "wb");
#endif
  if (!fin) return CLS_ERROR_WRITE;

  if (fwrite(buf.data(), 1, static_cast<size_t>(first_r), fin) !=
      static_cast<size_t>(first_r)) {
    fclose(fin);
    return CLS_ERROR_WRITE;
  }
  for (;;) {
    int r = callback(instance, CLS_PARTIAL_READ, buf.data(),
                     static_cast<int>(buf.size()));
    if (r == CLS_ERROR_NO_MORE_DATA_REQUIRED) {
      fclose(fin);
      return CLS_ERROR_NO_MORE_DATA_REQUIRED;
    }
    if (r < 0) {
      fclose(fin);
      return CLS_ERROR_READ;
    }
    if (r == 0) break;
    if (fwrite(buf.data(), 1, static_cast<size_t>(r), fin) !=
        static_cast<size_t>(r)) {
      fclose(fin);
      return CLS_ERROR_WRITE;
    }
  }
  if (fclose(fin) != 0) return CLS_ERROR_WRITE;

  int exit_code = -1;
#ifdef _WIN32
  std::wstring exe = resolve_precomp_win();
  bool ran = compress
                 ? run_precomp_win(exe, tmp.path, L"-cn", L"-oout.pcf", L"in.dat", exit_code)
                 : run_precomp_win(exe, tmp.path, L"-r", L"-oout.dat", L"in.pcf", exit_code);
  if (!ran) return CLS_ERROR_GENERAL;
  if (compress ? (exit_code != 0 && exit_code != 2) : (exit_code != 0))
    return CLS_ERROR_GENERAL;
  FILE *fout = _wfopen(win_out.c_str(), L"rb");
#else
  std::string exe = resolve_precomp_posix();
  bool ran = compress
                 ? run_precomp_posix(exe, tmp.path, "-cn", "-oout.pcf", "in.dat", exit_code)
                 : run_precomp_posix(exe, tmp.path, "-r", "-oout.dat", "in.pcf", exit_code);
  if (!ran) return CLS_ERROR_GENERAL;
  if (compress ? (exit_code != 0 && exit_code != 2) : (exit_code != 0))
    return CLS_ERROR_GENERAL;
  FILE *fout = fopen(posix_out.c_str(), "rb");
#endif
  if (!fout) return compress ? CLS_ERROR_GENERAL : CLS_ERROR_BAD_COMPRESSED_DATA;

  for (;;) {
    size_t n = fread(buf.data(), 1, buf.size(), fout);
    if (n > 0) {
      int w = callback(instance, CLS_FULL_WRITE, buf.data(), static_cast<int>(n));
      if (w < 0) {
        fclose(fout);
        return w; /* Preserves CLS_ERROR_NO_MORE_DATA_REQUIRED (-9). */
      }
      if (w != static_cast<int>(n)) {
        fclose(fout);
        return CLS_ERROR_WRITE;
      }
    }
    if (n < buf.size()) {
      int err = ferror(fout);
      fclose(fout);
      return err ? CLS_ERROR_READ : CLS_OK;
    }
  }
}

}  // namespace

extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback,
                                          void *instance) {
  switch (op) {
  case CLS_INIT:
    callback(instance, CLS_ID, (void *)"cls.precomp.cli", 0);
    callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
    callback(instance, CLS_THREAD_SAFE, NULL, 1);
    return CLS_OK;

  case CLS_DONE:
  case CLS_FLUSH:
    return CLS_OK;

  case CLS_PREPARE_METHOD:
    callback(instance, CLS_EXPAND_DATA, NULL, 1);
    return CLS_OK;

  case CLS_COMPRESS:
    return run_precomp(callback, instance, true);

  case CLS_DECOMPRESS:
    return run_precomp(callback, instance, false);

  default:
    return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
