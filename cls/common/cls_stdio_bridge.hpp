/*
 * cls_stdio_bridge.hpp - Portable C++11 stdio bridge for FreeArc CLS v0.10 plugins
 *
 * Wraps any external CLI compressor/filter supporting stdin -> stdout streaming
 * into a 64-bit FreeArc CLS plugin (.so on Linux x86_64/ARM64, .dll on Win64)
 * with zero deadlocks (2-thread feeder/drainer pipeline) and clean early abort.
 *
 * Typical ~30-line plugin example:
 *
 *   #ifndef CLS_API_VERSION
#include "cls.h"
#endif
 *   #include "cls_stdio_bridge.hpp"
 *
 *   extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK cb, void *inst) {
 *     switch (op) {
 *       case CLS_INIT:
 *         cb(inst, CLS_ID, (void *)"cls.mytool", 0);
 *         cb(inst, CLS_VERSION, (void *)"1.0.0", 0);
 *         cb(inst, CLS_THREAD_SAFE, NULL, 1); // 0 if external tool is not MT-safe
 *         return CLS_OK;
 *       case CLS_DONE:
 *       case CLS_PREPARE_METHOD:
 *         return CLS_OK;
 *       case CLS_COMPRESS:
 *         return cls_bridge::run_stdio_filter(cb, inst, "mytool", {"-c"});
 *       case CLS_DECOMPRESS:
 *         return cls_bridge::run_stdio_filter(cb, inst, "mytool", {"-d"});
 *       default:
 *         return CLS_ERROR_NOT_IMPLEMENTED;
 *     }
 *   }
 */
#ifndef CLS_STDIO_BRIDGE_HPP
#define CLS_STDIO_BRIDGE_HPP

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

namespace cls_bridge {

struct StdioFilterConfig {
  const char *exe_name;
  const char *const *args; /* NULL-terminated CLI arguments (without argv[0]) */
  size_t buffer_size;      /* 0 -> default 65536 */
  bool silence_stderr;     /* true -> redirect child stderr to null device */

  StdioFilterConfig()
      : exe_name(NULL), args(NULL), buffer_size(65536), silence_stderr(false) {}
};

namespace detail {

inline void bridge_anchor() {}

inline std::string dir_of(const std::string &path) {
  size_t pos = path.find_last_of("\\/");
  if (pos == std::string::npos)
    return std::string();
#ifdef _WIN32
  if (pos == 2 && path.size() >= 3 && path[1] == ':')
    return path.substr(0, 3);
#endif
  if (pos == 0)
    return path.substr(0, 1);
  return path.substr(0, pos);
}

inline std::string join_path(const std::string &dir, const std::string &file) {
  if (dir.empty())
    return file;
  char last = dir[dir.size() - 1];
  if (last == '/' || last == '\\')
    return dir + file;
#ifdef _WIN32
  return dir + "\\" + file;
#else
  return dir + "/" + file;
#endif
}

inline bool has_path_sep(const char *s) {
  if (!s)
    return false;
  for (; *s; ++s) {
    if (*s == '/' || *s == '\\')
      return true;
  }
  return false;
}

#ifdef _WIN32

inline std::wstring utf8_to_wide(const std::string &s) {
  if (s.empty())
    return std::wstring();
  int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, NULL, 0);
  if (len <= 0)
    return std::wstring();
  std::wstring out((size_t)len, L'\0');
  if (MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &out[0], len) <= 0)
    return std::wstring();
  if (!out.empty() && out.back() == L'\0')
    out.pop_back();
  return out;
}

inline std::string wide_to_utf8(const wchar_t *w) {
  if (!w || !*w)
    return std::string();
  int len = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (len <= 0)
    return std::string();
  std::string out((size_t)len, '\0');
  if (WideCharToMultiByte(CP_UTF8, 0, w, -1, &out[0], len, NULL, NULL) <= 0)
    return std::string();
  if (!out.empty() && out.back() == '\0')
    out.pop_back();
  return out;
}

inline bool file_exists_win(const std::wstring &wpath) {
  DWORD attr = GetFileAttributesW(wpath.c_str());
  return (attr != INVALID_FILE_ATTRIBUTES) &&
         ((attr & FILE_ATTRIBUTE_DIRECTORY) == 0);
}

inline void append_win_arg(std::wstring &cmd, const std::wstring &arg) {
  if (!cmd.empty())
    cmd.push_back(L' ');
  bool need_quotes = arg.empty();
  for (size_t i = 0; i < arg.size() && !need_quotes; ++i) {
    if (arg[i] == L' ' || arg[i] == L'\t' || arg[i] == L'"')
      need_quotes = true;
  }
  if (!need_quotes) {
    cmd += arg;
    return;
  }
  cmd.push_back(L'"');
  size_t backslashes = 0;
  for (size_t i = 0; i < arg.size(); ++i) {
    wchar_t c = arg[i];
    if (c == L'\\') {
      backslashes++;
    } else if (c == L'"') {
      cmd.append(backslashes * 2 + 1, L'\\');
      cmd.push_back(L'"');
      backslashes = 0;
    } else {
      if (backslashes > 0) {
        cmd.append(backslashes, L'\\');
        backslashes = 0;
      }
      cmd.push_back(c);
    }
  }
  if (backslashes > 0)
    cmd.append(backslashes * 2, L'\\');
  cmd.push_back(L'"');
}

struct WinFeederState {
  CLS_CALLBACK *callback;
  void *instance;
  HANDLE pipe_write;
  uint8_t *buf;
  size_t buf_size;
  volatile LONG stop_requested;
  int read_err;
};

inline void ensure_win_spawn_lock(CRITICAL_SECTION **out_cs) {
  static volatile LONG cs_init = 0;
  static CRITICAL_SECTION cs;
  if (InterlockedCompareExchange(&cs_init, 0, 0) != 2) {
    if (InterlockedCompareExchange(&cs_init, 1, 0) == 0) {
      InitializeCriticalSection(&cs);
      InterlockedExchange(&cs_init, 2);
    } else {
      while (InterlockedCompareExchange(&cs_init, 0, 0) != 2)
        Sleep(0);
    }
  }
  *out_cs = &cs;
}

inline DWORD WINAPI win_feeder_thread(LPVOID param) {
  WinFeederState *st = (WinFeederState *)param;
  uint8_t *buf = st->buf;

  while (InterlockedCompareExchange(&st->stop_requested, 0, 0) == 0) {
    int n = st->callback(st->instance, CLS_PARTIAL_READ, buf,
                         (int)st->buf_size);
    if (n < 0) {
      st->read_err = n;
      break;
    }
    if (n == 0)
      break;

    size_t off = 0;
    while (off < (size_t)n &&
           InterlockedCompareExchange(&st->stop_requested, 0, 0) == 0) {
      DWORD written = 0;
      if (!WriteFile(st->pipe_write, buf + off, (DWORD)((size_t)n - off),
                     &written, NULL)) {
        DWORD err = GetLastError();
        if (err != ERROR_BROKEN_PIPE && err != ERROR_NO_DATA &&
            err != ERROR_OPERATION_ABORTED)
          st->read_err = CLS_ERROR_WRITE;
        goto done;
      }
      if (written == 0)
        goto done;
      off += (size_t)written;
    }
  }

done:
  if (st->pipe_write != INVALID_HANDLE_VALUE) {
    CloseHandle(st->pipe_write);
    st->pipe_write = INVALID_HANDLE_VALUE;
  }
  return 0;
}

#else /* POSIX */

inline bool file_exec_posix(const std::string &path) {
  struct stat st;
  if (stat(path.c_str(), &st) != 0 || S_ISDIR(st.st_mode))
    return false;
  return access(path.c_str(), X_OK) == 0;
}

inline int make_cloexec_pipe(int fds[2]) {
#if defined(__linux__)
  return pipe2(fds, O_CLOEXEC);
#else
  static pthread_mutex_t mtx = PTHREAD_MUTEX_INITIALIZER;
  pthread_mutex_lock(&mtx);
  int rc = pipe(fds);
  if (rc == 0) {
    fcntl(fds[0], F_SETFD, FD_CLOEXEC);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);
  }
  pthread_mutex_unlock(&mtx);
  return rc;
#endif
}

inline int write_all_posix(int fd, int stop_read_fd, const uint8_t *buf,
                           size_t len, const volatile int *stop_flag) {
  size_t off = 0;
  while (off < len) {
    if (stop_flag && __atomic_load_n(stop_flag, __ATOMIC_ACQUIRE) != 0)
      return 1;
    ssize_t w = write(fd, buf + off, len - off);
    if (w < 0) {
      if (errno == EINTR)
        continue;
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        struct pollfd pfds[2];
        pfds[0].fd = fd;
        pfds[0].events = POLLOUT;
        pfds[0].revents = 0;
        pfds[1].fd = stop_read_fd;
        pfds[1].events = POLLIN;
        pfds[1].revents = 0;
        int nfds = (stop_read_fd >= 0) ? 2 : 1;
        int pr = poll(pfds, (nfds_t)nfds, -1);
        if (pr < 0) {
          if (errno == EINTR)
            continue;
          return -1;
        }
        if ((stop_read_fd >= 0 && (pfds[1].revents & (POLLIN | POLLHUP))) ||
            (pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL))) {
          if (pfds[0].revents & POLLERR)
            return -1;
          return 1;
        }
        continue;
      }
      if (errno == EPIPE)
        return 1; /* child stopped reading */
      return -1;
    }
    if (w == 0)
      return -1;
    off += (size_t)w;
  }
  return 0;
}

struct PosixFeederState {
  CLS_CALLBACK *callback;
  void *instance;
  int pipe_write_fd;
  int stop_read_fd;
  uint8_t *buf;
  size_t buf_size;
  volatile int stop_requested;
  int read_err;
};

inline void *posix_feeder_thread(void *param) {
  PosixFeederState *st = (PosixFeederState *)param;

  sigset_t sigpipe_set;
  sigemptyset(&sigpipe_set);
  sigaddset(&sigpipe_set, SIGPIPE);
  pthread_sigmask(SIG_BLOCK, &sigpipe_set, NULL);

  uint8_t *buf = st->buf;
  while (__atomic_load_n(&st->stop_requested, __ATOMIC_ACQUIRE) == 0) {
    int n = st->callback(st->instance, CLS_PARTIAL_READ, buf,
                         (int)st->buf_size);
    if (n < 0) {
      st->read_err = n;
      break;
    }
    if (n == 0)
      break;

    int wr = write_all_posix(st->pipe_write_fd, st->stop_read_fd, buf,
                             (size_t)n, &st->stop_requested);
    if (wr != 0) {
      if (wr < 0)
        st->read_err = CLS_ERROR_WRITE;
      break;
    }
  }

  if (st->pipe_write_fd >= 0) {
    close(st->pipe_write_fd);
    st->pipe_write_fd = -1;
  }
  return NULL;
}

#endif /* _WIN32 / POSIX */

} /* namespace detail */

/* Return directory containing this plugin binary (.dll / .so). */
inline std::string get_self_module_dir() {
#ifdef _WIN32
  HMODULE hm = NULL;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          (LPCWSTR)&detail::bridge_anchor, &hm))
    return std::string();
  std::vector<wchar_t> buf(32768);
  DWORD len = GetModuleFileNameW(hm, &buf[0], (DWORD)buf.size() - 1);
  if (len == 0 || len >= (DWORD)buf.size())
    return std::string();
  buf[len] = L'\0';
  return detail::dir_of(detail::wide_to_utf8(&buf[0]));
#else
  Dl_info dl;
  if (dladdr((const void *)&detail::bridge_anchor, &dl) != 0 && dl.dli_fname &&
      dl.dli_fname[0]) {
    char resolved[PATH_MAX];
    if (realpath(dl.dli_fname, resolved) != NULL)
      return detail::dir_of(resolved);
    return detail::dir_of(dl.dli_fname);
  }
  return std::string();
#endif
}

/* Return directory containing the host executable (arc / unarc). */
inline std::string get_host_exe_dir() {
#ifdef _WIN32
  std::vector<wchar_t> buf(32768);
  DWORD len = GetModuleFileNameW(NULL, &buf[0], (DWORD)buf.size() - 1);
  if (len == 0 || len >= (DWORD)buf.size())
    return std::string();
  buf[len] = L'\0';
  return detail::dir_of(detail::wide_to_utf8(&buf[0]));
#else
  char resolved[PATH_MAX];
  ssize_t len = readlink("/proc/self/exe", resolved, sizeof(resolved) - 1);
  if (len > 0) {
    resolved[len] = '\0';
    return detail::dir_of(resolved);
  }
  return std::string();
#endif
}

/*
 * Resolve tool binary path:
 * 1) Explicit path as given
 * 2) Beside the CLS plugin (.dll/.so)
 * 3) Beside the host executable (arc/unarc)
 * 4) Fallback to bare exe_name (for PATH lookup)
 */
inline std::string resolve_tool_path(const char *exe_name) {
  if (!exe_name || !*exe_name)
    return std::string();

  std::vector<std::string> names;
  names.push_back(exe_name);
#ifdef _WIN32
  std::string sname(exe_name);
  if (sname.size() < 4 ||
      _stricmp(sname.c_str() + sname.size() - 4, ".exe") != 0) {
    names.push_back(sname + ".exe");
  }
#endif

  if (detail::has_path_sep(exe_name)) {
#ifdef _WIN32
    for (size_t i = 0; i < names.size(); ++i) {
      if (detail::file_exists_win(detail::utf8_to_wide(names[i])))
        return names[i];
    }
#else
    if (detail::file_exec_posix(exe_name))
      return std::string(exe_name);
#endif
    return std::string(exe_name);
  }

  std::vector<std::string> dirs;
  std::string mod_dir = get_self_module_dir();
  if (!mod_dir.empty())
    dirs.push_back(mod_dir);
  std::string host_dir = get_host_exe_dir();
  if (!host_dir.empty() && host_dir != mod_dir)
    dirs.push_back(host_dir);

  for (size_t d = 0; d < dirs.size(); ++d) {
    for (size_t n = 0; n < names.size(); ++n) {
      std::string cand = detail::join_path(dirs[d], names[n]);
#ifdef _WIN32
      if (detail::file_exists_win(detail::utf8_to_wide(cand)))
        return cand;
#else
      if (detail::file_exec_posix(cand))
        return cand;
#endif
    }
  }
  return std::string(exe_name);
}

inline int run_stdio_filter(CLS_CALLBACK callback, void *instance,
                            const StdioFilterConfig &cfg) {
  if (!callback || !cfg.exe_name || !*cfg.exe_name)
    return CLS_ERROR_INVALID_COMPRESSOR;

  size_t buf_size = cfg.buffer_size > 0 ? cfg.buffer_size : 65536;
  if (buf_size < 4096)
    buf_size = 4096;
  if (buf_size > (16u * 1024u * 1024u))
    buf_size = 16u * 1024u * 1024u;

  uint8_t *inbuf = (uint8_t *)malloc(buf_size);
  uint8_t *outbuf = (uint8_t *)malloc(buf_size);
  if (!inbuf || !outbuf) {
    free(inbuf);
    free(outbuf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  std::string resolved = resolve_tool_path(cfg.exe_name);

#ifdef _WIN32
  std::wstring wexe = detail::utf8_to_wide(resolved);
  if (wexe.empty()) {
    free(inbuf);
    free(outbuf);
    return CLS_ERROR_INVALID_COMPRESSOR;
  }

  std::wstring cmdline;
  detail::append_win_arg(cmdline, wexe);
  if (cfg.args) {
    for (size_t i = 0; cfg.args[i] != NULL; ++i)
      detail::append_win_arg(cmdline, detail::utf8_to_wide(cfg.args[i]));
  }
  std::vector<wchar_t> cmdbuf(cmdline.begin(), cmdline.end());
  cmdbuf.push_back(L'\0');

  HANDLE hInRead = INVALID_HANDLE_VALUE, hInWrite = INVALID_HANDLE_VALUE;
  HANDLE hOutRead = INVALID_HANDLE_VALUE, hOutWrite = INVALID_HANDLE_VALUE;
  HANDLE hErrNull = INVALID_HANDLE_VALUE;
  BOOL created = FALSE;
  DWORD spawn_err = 0;
  PROCESS_INFORMATION pi;
  ZeroMemory(&pi, sizeof(pi));

  CRITICAL_SECTION *spawn_cs = NULL;
  detail::ensure_win_spawn_lock(&spawn_cs);
  EnterCriticalSection(spawn_cs);

  SECURITY_ATTRIBUTES sa;
  ZeroMemory(&sa, sizeof(sa));
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  if (!CreatePipe(&hInRead, &hInWrite, &sa, 0) ||
      !SetHandleInformation(hInWrite, HANDLE_FLAG_INHERIT, 0)) {
    if (hInRead != INVALID_HANDLE_VALUE) CloseHandle(hInRead);
    if (hInWrite != INVALID_HANDLE_VALUE) CloseHandle(hInWrite);
    LeaveCriticalSection(spawn_cs);
    free(inbuf);
    free(outbuf);
    return CLS_ERROR_GENERAL;
  }

  if (!CreatePipe(&hOutRead, &hOutWrite, &sa, 0) ||
      !SetHandleInformation(hOutRead, HANDLE_FLAG_INHERIT, 0)) {
    CloseHandle(hInRead);
    CloseHandle(hInWrite);
    if (hOutRead != INVALID_HANDLE_VALUE) CloseHandle(hOutRead);
    if (hOutWrite != INVALID_HANDLE_VALUE) CloseHandle(hOutWrite);
    LeaveCriticalSection(spawn_cs);
    free(inbuf);
    free(outbuf);
    return CLS_ERROR_GENERAL;
  }

  HANDLE hErrTarget = GetStdHandle(STD_ERROR_HANDLE);
  if (cfg.silence_stderr) {
    hErrNull = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_WRITE | FILE_SHARE_READ,
                           &sa, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hErrNull != INVALID_HANDLE_VALUE)
      hErrTarget = hErrNull;
  }

  STARTUPINFOEXW siex;
  ZeroMemory(&siex, sizeof(siex));
  siex.StartupInfo.cb = sizeof(siex);
  siex.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  siex.StartupInfo.hStdInput = hInRead;
  siex.StartupInfo.hStdOutput = hOutWrite;
  siex.StartupInfo.hStdError = hErrTarget;

  HANDLE inheritable[3];
  DWORD n_inh = 0;
  inheritable[n_inh++] = hInRead;
  inheritable[n_inh++] = hOutWrite;
  if (hErrTarget != NULL && hErrTarget != INVALID_HANDLE_VALUE) {
    DWORD hflags = 0;
    if (GetHandleInformation(hErrTarget, &hflags) && (hflags & HANDLE_FLAG_INHERIT))
      inheritable[n_inh++] = hErrTarget;
  }

  SIZE_T attr_sz = 0;
  InitializeProcThreadAttributeList(NULL, 1, 0, &attr_sz);
  std::vector<uint8_t> attr_buf(attr_sz);
  LPPROC_THREAD_ATTRIBUTE_LIST attr_list =
      attr_sz ? (LPPROC_THREAD_ATTRIBUTE_LIST)&attr_buf[0] : NULL;
  bool attr_ok = attr_list &&
                 InitializeProcThreadAttributeList(attr_list, 1, 0, &attr_sz) &&
                 UpdateProcThreadAttribute(
                     attr_list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                     inheritable, n_inh * sizeof(HANDLE), NULL, NULL);
  if (attr_ok) {
    siex.lpAttributeList = attr_list;
    created = CreateProcessW(NULL, &cmdbuf[0], NULL, NULL, TRUE,
                             CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                             NULL, NULL, &siex.StartupInfo, &pi);
    spawn_err = created ? 0 : GetLastError();
  } else {
    siex.StartupInfo.cb = sizeof(STARTUPINFOW);
    created = CreateProcessW(NULL, &cmdbuf[0], NULL, NULL, TRUE,
                             CREATE_NO_WINDOW, NULL, NULL, &siex.StartupInfo,
                             &pi);
    spawn_err = created ? 0 : GetLastError();
  }
  if (attr_list)
    DeleteProcThreadAttributeList(attr_list);

  CloseHandle(hInRead);
  CloseHandle(hOutWrite);
  if (hErrNull != INVALID_HANDLE_VALUE)
    CloseHandle(hErrNull);
  LeaveCriticalSection(spawn_cs);

  if (!created) {
    CloseHandle(hInWrite);
    CloseHandle(hOutRead);
    free(inbuf);
    free(outbuf);
    return (spawn_err == ERROR_FILE_NOT_FOUND || spawn_err == ERROR_PATH_NOT_FOUND)
               ? CLS_ERROR_INVALID_COMPRESSOR
               : CLS_ERROR_GENERAL;
  }

  detail::WinFeederState feeder;
  feeder.callback = callback;
  feeder.instance = instance;
  feeder.pipe_write = hInWrite;
  feeder.buf = inbuf;
  feeder.buf_size = buf_size;
  feeder.stop_requested = 0;
  feeder.read_err = CLS_OK;

  HANDLE hFeeder =
      CreateThread(NULL, 0, detail::win_feeder_thread, &feeder, 0, NULL);
  if (!hFeeder) {
    CloseHandle(hInWrite);
    CloseHandle(hOutRead);
    TerminateProcess(pi.hProcess, 1);
    WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    free(inbuf);
    free(outbuf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int write_err = CLS_OK;
  for (;;) {
    DWORD avail = 0;
    if (!ReadFile(hOutRead, outbuf, (DWORD)buf_size, &avail, NULL)) {
      DWORD err = GetLastError();
      if (err != ERROR_BROKEN_PIPE)
        write_err = CLS_ERROR_READ;
      break;
    }
    if (avail == 0)
      break;
    int w = callback(instance, CLS_FULL_WRITE, outbuf, (int)avail);
    if (w != (int)avail) {
      write_err = (w < 0) ? w : CLS_ERROR_WRITE;
      break;
    }
  }

  CloseHandle(hOutRead);
  if (write_err != CLS_OK) {
    InterlockedExchange(&feeder.stop_requested, 1);
    TerminateProcess(pi.hProcess, 1);
    if (WaitForSingleObject(hFeeder, 200) == WAIT_TIMEOUT) {
      CancelSynchronousIo(hFeeder);
      WaitForSingleObject(hFeeder, INFINITE);
    }
  } else {
    WaitForSingleObject(hFeeder, INFINITE);
  }
  CloseHandle(hFeeder);

  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD exit_code = 0;
  GetExitCodeProcess(pi.hProcess, &exit_code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  free(inbuf);
  free(outbuf);

  if (write_err == CLS_ERROR_NO_MORE_DATA_REQUIRED)
    return CLS_ERROR_NO_MORE_DATA_REQUIRED;
  if (feeder.read_err != CLS_OK)
    return feeder.read_err;
  if (write_err != CLS_OK)
    return write_err;
  if (exit_code != 0)
    return CLS_ERROR_GENERAL;
  return CLS_OK;

#else /* POSIX */
  int in_pipe[2] = {-1, -1};
  int out_pipe[2] = {-1, -1};
  int stop_pipe[2] = {-1, -1};
  if (detail::make_cloexec_pipe(in_pipe) != 0) {
    free(inbuf);
    free(outbuf);
    return CLS_ERROR_GENERAL;
  }
  if (detail::make_cloexec_pipe(out_pipe) != 0) {
    close(in_pipe[0]);
    close(in_pipe[1]);
    free(inbuf);
    free(outbuf);
    return CLS_ERROR_GENERAL;
  }
  if (detail::make_cloexec_pipe(stop_pipe) != 0) {
    close(in_pipe[0]);
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(out_pipe[1]);
    free(inbuf);
    free(outbuf);
    return CLS_ERROR_GENERAL;
  }

  fcntl(stop_pipe[0], F_SETFL, fcntl(stop_pipe[0], F_GETFL, 0) | O_NONBLOCK);
  fcntl(stop_pipe[1], F_SETFL, fcntl(stop_pipe[1], F_GETFL, 0) | O_NONBLOCK);

  std::vector<std::string> argv_store;
  argv_store.push_back(resolved);
  if (cfg.args) {
    for (size_t i = 0; cfg.args[i] != NULL; ++i)
      argv_store.push_back(cfg.args[i]);
  }
  std::vector<char *> argv_ptrs;
  argv_ptrs.reserve(argv_store.size() + 1);
  for (size_t i = 0; i < argv_store.size(); ++i)
    argv_ptrs.push_back(&argv_store[i][0]);
  argv_ptrs.push_back(NULL);

  pid_t pid = fork();
  if (pid < 0) {
    close(in_pipe[0]);
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(out_pipe[1]);
    close(stop_pipe[0]);
    close(stop_pipe[1]);
    free(inbuf);
    free(outbuf);
    return CLS_ERROR_GENERAL;
  }

  if (pid == 0) {
    close(stop_pipe[0]);
    close(stop_pipe[1]);
    close(in_pipe[1]);
    close(out_pipe[0]);

    if (out_pipe[1] == STDIN_FILENO) {
      int nfd = fcntl(out_pipe[1], F_DUPFD_CLOEXEC, 3);
      if (nfd < 0)
        _exit(126);
      out_pipe[1] = nfd;
    }

    if (in_pipe[0] == STDIN_FILENO) {
      fcntl(STDIN_FILENO, F_SETFD, 0);
    } else {
      if (dup2(in_pipe[0], STDIN_FILENO) < 0)
        _exit(126);
      close(in_pipe[0]);
    }

    if (out_pipe[1] == STDOUT_FILENO) {
      fcntl(STDOUT_FILENO, F_SETFD, 0);
    } else {
      if (dup2(out_pipe[1], STDOUT_FILENO) < 0)
        _exit(126);
      close(out_pipe[1]);
    }

    if (cfg.silence_stderr) {
      int devnull = open("/dev/null", O_WRONLY);
      if (devnull >= 0) {
        if (devnull == STDERR_FILENO) {
          fcntl(STDERR_FILENO, F_SETFD, 0);
        } else {
          dup2(devnull, STDERR_FILENO);
          close(devnull);
        }
      }
    }
    execvp(resolved.c_str(), &argv_ptrs[0]);
    _exit(127);
  }

  close(in_pipe[0]);
  close(out_pipe[1]);
  fcntl(in_pipe[1], F_SETFL, fcntl(in_pipe[1], F_GETFL, 0) | O_NONBLOCK);

  detail::PosixFeederState feeder;
  feeder.callback = callback;
  feeder.instance = instance;
  feeder.pipe_write_fd = in_pipe[1];
  feeder.stop_read_fd = stop_pipe[0];
  feeder.buf = inbuf;
  feeder.buf_size = buf_size;
  feeder.stop_requested = 0;
  feeder.read_err = CLS_OK;

  pthread_t th;
  if (pthread_create(&th, NULL, detail::posix_feeder_thread, &feeder) != 0) {
    close(in_pipe[1]);
    close(out_pipe[0]);
    close(stop_pipe[0]);
    close(stop_pipe[1]);
    kill(pid, SIGTERM);
    for (int i = 0; i < 20; i++) {
      pid_t w = waitpid(pid, NULL, WNOHANG);
      if (w == pid || (w < 0 && errno != EINTR))
        break;
      poll(NULL, 0, 10);
    }
    kill(pid, SIGKILL);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {
    }
    free(inbuf);
    free(outbuf);
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  }

  int write_err = CLS_OK;
  for (;;) {
    ssize_t r = read(out_pipe[0], outbuf, buf_size);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      write_err = CLS_ERROR_READ;
      break;
    }
    if (r == 0)
      break;
    int w = callback(instance, CLS_FULL_WRITE, outbuf, (int)r);
    if (w != (int)r) {
      write_err = (w < 0) ? w : CLS_ERROR_WRITE;
      break;
    }
  }

  close(out_pipe[0]);
  if (write_err != CLS_OK) {
    __atomic_store_n(&feeder.stop_requested, 1, __ATOMIC_RELEASE);
    uint8_t wake = 1;
    ssize_t wr_wake = write(stop_pipe[1], &wake, 1);
    (void)wr_wake;
    kill(pid, SIGTERM);
  }

  pthread_join(th, NULL);
  close(stop_pipe[0]);
  close(stop_pipe[1]);

  int status = 0;
  if (write_err != CLS_OK) {
    bool reaped = false;
    for (int i = 0; i < 20; i++) {
      pid_t w = waitpid(pid, &status, WNOHANG);
      if (w == pid) {
        reaped = true;
        break;
      }
      if (w < 0 && errno != EINTR) {
        reaped = true;
        break;
      }
      poll(NULL, 0, 10);
    }
    if (!reaped) {
      kill(pid, SIGKILL);
      while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
      }
    }
  } else {
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
  }

  free(inbuf);
  free(outbuf);

  if (write_err == CLS_ERROR_NO_MORE_DATA_REQUIRED)
    return CLS_ERROR_NO_MORE_DATA_REQUIRED;
  if (feeder.read_err != CLS_OK)
    return feeder.read_err;
  if (write_err != CLS_OK)
    return write_err;
  if (!WIFEXITED(status))
    return CLS_ERROR_GENERAL;
  int ec = WEXITSTATUS(status);
  if (ec == 127)
    return CLS_ERROR_INVALID_COMPRESSOR;
  if (ec != 0)
    return CLS_ERROR_GENERAL;
  return CLS_OK;
#endif
}

inline int run_stdio_filter(CLS_CALLBACK callback, void *instance,
                            const char *exe_name,
                            const std::vector<std::string> &args,
                            size_t buffer_size = 65536,
                            bool silence_stderr = false) {
  std::vector<const char *> ptrs;
  ptrs.reserve(args.size() + 1);
  for (size_t i = 0; i < args.size(); ++i)
    ptrs.push_back(args[i].c_str());
  ptrs.push_back(NULL);

  StdioFilterConfig cfg;
  cfg.exe_name = exe_name;
  cfg.args = &ptrs[0];
  cfg.buffer_size = buffer_size;
  cfg.silence_stderr = silence_stderr;
  return run_stdio_filter(callback, instance, cfg);
}

} /* namespace cls_bridge */

#endif /* CLS_STDIO_BRIDGE_HPP */
