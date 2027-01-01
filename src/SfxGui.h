#pragma once

#include <ctype.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#ifdef _WIN32
#  include <windows.h>
#  include <commctrl.h>
#  include <shlobj.h>
#else
#  if defined(__has_include)
#    if __has_include(<X11/Xlib.h>) && __has_include(<X11/Xutil.h>) && __has_include(<X11/keysym.h>)
#      include <X11/Xlib.h>
#      include <X11/Xutil.h>
#      include <X11/keysym.h>
#      define SFX_HAVE_X11_HEADERS 1
#    endif
#  endif
#  ifndef SFX_HAVE_X11_HEADERS
/* Minimal ABI-compatible X11 types/constants for dlopen("libX11.so.6") without libx11-dev */
typedef struct _XDisplay Display;
typedef struct _XGC *GC;
typedef struct _XGCValues XGCValues;
typedef unsigned long XID;
typedef XID Window;
typedef XID Colormap;
typedef XID Drawable;
typedef XID Font;
typedef XID KeySym;
typedef unsigned long Atom;
typedef int Bool;
typedef int Status;
typedef struct {
  unsigned long pixel;
  unsigned short red, green, blue;
  char flags;
  char pad;
} XColor;
typedef struct {
  long flags;
  int x, y, width, height;
  int min_width, min_height, max_width, max_height;
  int width_inc, height_inc;
  struct { int x, y; } min_aspect, max_aspect;
  int base_width, base_height, win_gravity;
} XSizeHints;
typedef struct {
  void *ext_data;
  Font fid;
  unsigned direction;
  unsigned min_char_or_byte2;
  unsigned max_char_or_byte2;
  unsigned min_byte1;
  unsigned max_byte1;
  Bool all_chars_exist;
  unsigned default_char;
  int n_properties;
  void *properties;
  struct { short lbearing, rbearing, width, ascent, descent; unsigned short attributes; } min_bounds, max_bounds;
  void *per_char;
  int ascent, descent;
} XFontStruct;
typedef struct {
  int type;
  unsigned long serial;
  Bool send_event;
  Display *display;
  Window window, root, subwindow;
  unsigned long time;
  int x, y, x_root, y_root;
  unsigned int state, keycode;
  Bool same_screen;
} XKeyEvent;
typedef struct {
  int type;
  unsigned long serial;
  Bool send_event;
  Display *display;
  Window window, root, subwindow;
  unsigned long time;
  int x, y, x_root, y_root;
  unsigned int state, button;
  Bool same_screen;
} XButtonEvent;
typedef struct {
  int type;
  unsigned long serial;
  Bool send_event;
  Display *display;
  Window window;
  int x, y, width, height, count;
} XExposeEvent;
typedef struct {
  int type;
  unsigned long serial;
  Bool send_event;
  Display *display;
  Window window;
  Atom message_type;
  int format;
  union { char b[20]; short s[10]; long l[5]; } data;
} XClientMessageEvent;
typedef union _XEvent {
  int type;
  XKeyEvent xkey;
  XButtonEvent xbutton;
  XExposeEvent xexpose;
  XClientMessageEvent xclient;
  long pad[24];
} XEvent;
typedef struct _XComposeStatus {
  void *compose_ptr;
  int chars_matched;
} XComposeStatus;
#    ifndef False
#      define False 0
#    endif
#    ifndef DoRed
#      define DoRed   (1 << 0)
#      define DoGreen (1 << 1)
#      define DoBlue  (1 << 2)
#    endif
#    ifndef PMinSize
#      define PMinSize (1L << 4)
#      define PMaxSize (1L << 5)
#    endif
#    ifndef KeyPressMask
#      define KeyPressMask        (1L << 0)
#      define ButtonPressMask     (1L << 2)
#      define ExposureMask        (1L << 15)
#      define StructureNotifyMask (1L << 17)
#    endif
#    ifndef KeyPress
#      define KeyPress      2
#      define ButtonPress   4
#      define Expose        12
#      define ClientMessage 33
#    endif
#    ifndef NoSymbol
#      define NoSymbol 0L
#    endif
#    ifndef XK_BackSpace
#      define XK_BackSpace 0xff08
#      define XK_Return    0xff0d
#      define XK_Escape    0xff1b
#      define XK_KP_Enter  0xff8d
#    endif
#  endif
#  include <dlfcn.h>
#  include <errno.h>
#  include <poll.h>
#  include <pthread.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <time.h>
#  include <unistd.h>
#endif

extern FILE *g_logfile;

enum SfxGuiPhase {
  SFX_GUI_INIT = 0,
  SFX_GUI_SETUP,
  SFX_GUI_EXTRACTING,
  SFX_GUI_DONE
};

enum SfxModalKind {
  SFX_MODAL_NONE = 0,
  SFX_MODAL_PASSWORD,
  SFX_MODAL_OVERWRITE
};

struct SfxGuiBridge {
  bool gui_active;
  SfxGuiPhase phase;
  SfxModalKind modal;
  bool window_closed;
  bool cancel_requested;
  bool setup_accepted;
  bool worker_done;
  bool worker_ok;
  bool overwrite_all;

  std::string title;
  std::string arc_display;
  std::string dest_dir;
  std::string status_text;
  std::string error_text;
  std::string current_file;
  uint64_t arc_total_bytes;
  uint64_t arc_start_pos;
  bool has_start_pos;
  uint64_t arc_cur_bytes;
  uint64_t last_tick_ms;

  int modal_attempt;
  std::string modal_prompt;
  std::string modal_input;
  int modal_answer;
  bool modal_ready;

  jmp_buf worker_jmp;
  bool worker_jmp_ready;
  std::string pwd_storage;

#ifdef _WIN32
  CRITICAL_SECTION cs;
  HANDLE ev_setup_done;
  HANDLE ev_modal_done;
  HWND hwnd_main;
#else
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int wake_pipe[2];
#endif

  SfxGuiBridge()
      : gui_active(false),
        phase(SFX_GUI_INIT),
        modal(SFX_MODAL_NONE),
        window_closed(false),
        cancel_requested(false),
        setup_accepted(false),
        worker_done(false),
        worker_ok(false),
        overwrite_all(false),
        arc_total_bytes(0),
        arc_start_pos(0),
        has_start_pos(false),
        arc_cur_bytes(0),
        last_tick_ms(0),
        modal_attempt(0),
        modal_answer('n'),
        modal_ready(false),
        worker_jmp_ready(false) {
#ifdef _WIN32
    InitializeCriticalSection(&cs);
    ev_setup_done = CreateEventW(NULL, TRUE, FALSE, NULL);
    ev_modal_done = CreateEventW(NULL, FALSE, FALSE, NULL);
    hwnd_main = NULL;
#else
    pthread_mutex_init(&mu, NULL);
    pthread_cond_init(&cv, NULL);
    wake_pipe[0] = -1;
    wake_pipe[1] = -1;
#endif
  }

  ~SfxGuiBridge() {
#ifdef _WIN32
    if (ev_setup_done) CloseHandle(ev_setup_done);
    if (ev_modal_done) CloseHandle(ev_modal_done);
    DeleteCriticalSection(&cs);
#else
    if (wake_pipe[0] >= 0) close(wake_pipe[0]);
    if (wake_pipe[1] >= 0) close(wake_pipe[1]);
    pthread_cond_destroy(&cv);
    pthread_mutex_destroy(&mu);
#endif
  }

  void lock() {
#ifdef _WIN32
    EnterCriticalSection(&cs);
#else
    pthread_mutex_lock(&mu);
#endif
  }

  void unlock() {
#ifdef _WIN32
    LeaveCriticalSection(&cs);
#else
    pthread_mutex_unlock(&mu);
#endif
  }
};

static SfxGuiBridge g_sfx_gui;

static inline uint64_t sfx_gui_now_ms(void) {
#ifdef _WIN32
  return (uint64_t)GetTickCount64();
#else
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
#endif
}

static inline std::string sfx_gui_basename(const char *path) {
  if (!path) return "archive";
  const char *p = path;
  const char *last = p;
  while (*p) {
    if (*p == '/' || *p == '\\') last = p + 1;
    p++;
  }
  return *last ? std::string(last) : std::string(path);
}

static inline std::string sfx_gui_default_outdir(const char *hint) {
  if (hint && hint[0] && strcmp(hint, ".") != 0) {
    return std::string(hint);
  }
#ifdef _WIN32
  wchar_t wbuf[MAX_PATH];
  DWORD n = GetCurrentDirectoryW(MAX_PATH, wbuf);
  if (n > 0 && n < MAX_PATH) {
    int ulen = WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)n, NULL, 0, NULL, NULL);
    if (ulen > 0) {
      std::string out((size_t)ulen, '\0');
      WideCharToMultiByte(CP_UTF8, 0, wbuf, (int)n, &out[0], ulen, NULL, NULL);
      return out;
    }
  }
  return ".";
#else
  char buf[PATH_MAX];
  if (getcwd(buf, sizeof(buf)) != NULL) {
    return std::string(buf);
  }
  return ".";
#endif
}

#ifdef _WIN32
static inline std::wstring sfx_g_widen(const std::string &s) {
  if (s.empty()) return L"";
  int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), NULL, 0);
  if (n <= 0) return L"";
  std::wstring w((size_t)n, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], n);
  return w;
}

static inline std::string sfx_g_narrow(const std::wstring &w) {
  if (w.empty()) return "";
  int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), NULL, 0, NULL, NULL);
  if (n <= 0) return "";
  std::string s((size_t)n, '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), &s[0], n, NULL, NULL);
  return s;
}

static const UINT WM_SFX_WAKE = WM_APP + 42;
static inline void sfx_gui_notify_ui(void) {
  if (g_sfx_gui.hwnd_main) {
    PostMessageW(g_sfx_gui.hwnd_main, WM_SFX_WAKE, 0, 0);
  }
}
#else
static inline void sfx_gui_notify_ui(void) {
  if (g_sfx_gui.wake_pipe[1] >= 0) {
    char b = 1;
    ssize_t r = write(g_sfx_gui.wake_pipe[1], &b, 1);
    (void)r;
  }
}
#endif

void freearc_gui_check_fail(const char *msg) {
  if (!msg) msg = "ERROR: extraction failed";
  if (g_logfile) {
    fprintf(g_logfile, "\n%s\n", msg);
    fflush(g_logfile);
  }
  g_sfx_gui.lock();
  bool active = g_sfx_gui.gui_active;
  if (active && g_sfx_gui.error_text.empty()) {
    g_sfx_gui.error_text = msg;
  }
  g_sfx_gui.unlock();
  if (!active) {
#ifdef _WIN32
    UINT cp = GetConsoleOutputCP();
    if (cp == CP_UTF8 || cp == 0) {
      printf("\n%s", msg);
    } else {
      char *oem = (char *)malloc(strlen(msg) * 2 + 16);
      if (oem) {
        utf8_to_oem((char *)msg, oem);
        printf("\n%s", oem);
        free(oem);
      } else {
        printf("\n%s", msg);
      }
    }
#else
    printf("\n%s", msg);
#endif
  }
}

class SfxGuiUI : public CUI {
public:
  bool AllowProcessing(char cmd, int silent, FILENAME arcname,
                       char *comment, int cmtsize, FILENAME _outdir) {
    g_sfx_gui.lock();
    bool active = g_sfx_gui.gui_active;
    g_sfx_gui.unlock();
    if (!active) {
      return CUI::AllowProcessing(cmd, silent, arcname, comment, cmtsize, _outdir);
    }

    if (CurrentProcess && CurrentProcess->cmd) {
      COMMAND *c = CurrentProcess->cmd;
      c->silent = 1; /* Suppress stdout console noise while GUI runs */
      g_sfx_gui.lock();
      g_sfx_gui.overwrite_all = (c->yes != 0);
      g_sfx_gui.dest_dir = sfx_gui_default_outdir(_outdir);
      g_sfx_gui.arc_display = sfx_gui_basename(arcname);
      if (cmtsize > 0 && comment) {
        std::string cmt(comment, (size_t)cmtsize);
        size_t nl = cmt.find('\n');
        if (nl != std::string::npos) cmt.resize(nl);
        while (!cmt.empty() && (cmt[cmt.size() - 1] == '\r' || cmt[cmt.size() - 1] == ' '))
          cmt.resize(cmt.size() - 1);
        if (!cmt.empty() && cmt[0] != ';') g_sfx_gui.title = cmt;
      }
      if (g_sfx_gui.title.empty()) {
        g_sfx_gui.title = "FreeArc-c Self-Extracting Archive";
      }
      g_sfx_gui.status_text = "Ready to extract.";
      g_sfx_gui.phase = SFX_GUI_SETUP;
      g_sfx_gui.unlock();
    }

    sfx_gui_notify_ui();

#ifdef _WIN32
    WaitForSingleObject(g_sfx_gui.ev_setup_done, INFINITE);
    g_sfx_gui.lock();
    bool accepted = g_sfx_gui.setup_accepted && !g_sfx_gui.cancel_requested;
    std::string chosen_dir = g_sfx_gui.dest_dir;
    bool ow_all = g_sfx_gui.overwrite_all;
    g_sfx_gui.phase = SFX_GUI_EXTRACTING;
    g_sfx_gui.status_text = accepted ? "Preparing extraction..." : "Cancelled.";
    g_sfx_gui.unlock();
#else
    g_sfx_gui.lock();
    while (g_sfx_gui.phase == SFX_GUI_SETUP && !g_sfx_gui.window_closed && !g_sfx_gui.cancel_requested) {
      pthread_cond_wait(&g_sfx_gui.cv, &g_sfx_gui.mu);
    }
    bool accepted = g_sfx_gui.setup_accepted && !g_sfx_gui.cancel_requested && !g_sfx_gui.window_closed;
    std::string chosen_dir = g_sfx_gui.dest_dir;
    bool ow_all = g_sfx_gui.overwrite_all;
    g_sfx_gui.phase = SFX_GUI_EXTRACTING;
    g_sfx_gui.status_text = accepted ? "Preparing extraction..." : "Cancelled.";
    g_sfx_gui.unlock();
#endif

    if (!accepted) {
      return FALSE;
    }

    if (chosen_dir.empty()) chosen_dir = ".";
    if (CurrentProcess && CurrentProcess->cmd) {
      CurrentProcess->cmd->clean_outpath_storage = chosen_dir;
      CurrentProcess->cmd->outpath.setname((char *)CurrentProcess->cmd->clean_outpath_storage.c_str());
      if (ow_all) {
        CurrentProcess->cmd->yes = TRUE;
        CurrentProcess->cmd->no = FALSE;
      }
    }
    sfx_gui_notify_ui();
    return CUI::AllowProcessing(cmd, 1, arcname, comment, cmtsize, (FILENAME)chosen_dir.c_str());
  }

  void BeginProgress(uint64 totalBytes) {
    g_sfx_gui.lock();
    bool active = g_sfx_gui.gui_active;
    if (active) {
      g_sfx_gui.arc_total_bytes = totalBytes;
      g_sfx_gui.arc_cur_bytes = 0;
      g_sfx_gui.has_start_pos = false;
    }
    g_sfx_gui.unlock();
    if (active) sfx_gui_notify_ui();
  }

  bool ProgressRead(uint64 readBytes) {
    g_sfx_gui.lock();
    bool active = g_sfx_gui.gui_active;
    bool cancel = g_sfx_gui.cancel_requested;
    bool notify = false;
    if (active) {
      if (!g_sfx_gui.has_start_pos) {
        g_sfx_gui.arc_start_pos = readBytes;
        g_sfx_gui.has_start_pos = true;
      }
      g_sfx_gui.arc_cur_bytes = readBytes;
      uint64_t now = sfx_gui_now_ms();
      if (now - g_sfx_gui.last_tick_ms >= 50ULL) {
        g_sfx_gui.last_tick_ms = now;
        notify = true;
      }
    }
    g_sfx_gui.unlock();
    if (cancel) return FALSE;
    if (notify) sfx_gui_notify_ui();
    return TRUE;
  }

  bool ProgressWrite(uint64 writtenBytes) {
    (void)writtenBytes;
    g_sfx_gui.lock();
    bool cancel = g_sfx_gui.cancel_requested;
    g_sfx_gui.unlock();
    return cancel ? FALSE : TRUE;
  }

  bool ProgressFile(bool isdir, const char *operation, FILENAME filename, uint64 filesize) {
    g_sfx_gui.lock();
    bool active = g_sfx_gui.gui_active;
    bool cancel = g_sfx_gui.cancel_requested;
    bool notify = false;
    if (active) {
      g_sfx_gui.current_file = filename ? filename : "";
      g_sfx_gui.status_text = std::string(operation ? operation : "Extracting") + " " + g_sfx_gui.current_file;
      uint64_t now = sfx_gui_now_ms();
      if (now - g_sfx_gui.last_tick_ms >= 40ULL) {
        g_sfx_gui.last_tick_ms = now;
        notify = true;
      }
    }
    g_sfx_gui.unlock();
    if (!active) return CUI::ProgressFile(isdir, operation, filename, filesize);
    if (cancel) return FALSE;
    if (notify) sfx_gui_notify_ui();
    return TRUE;
  }

  void EndProgress(COMMAND *cmd) {
    g_sfx_gui.lock();
    bool active = g_sfx_gui.gui_active;
    if (active) {
      g_sfx_gui.arc_cur_bytes = g_sfx_gui.arc_total_bytes;
      g_sfx_gui.status_text = "Extraction completed successfully.";
    }
    g_sfx_gui.unlock();
    if (active) sfx_gui_notify_ui();
    else CUI::EndProgress(cmd);
  }

  char AskOverwrite(FILENAME filename, uint64 size, time_t modified) {
    (void)modified;
    g_sfx_gui.lock();
    bool active = g_sfx_gui.gui_active;
    g_sfx_gui.unlock();
    if (!active) return CUI::AskOverwrite(filename, size, modified);

    char msg[1024];
    snprintf(msg, sizeof(msg), "Overwrite existing file?\n%s (%llu bytes)",
             filename ? filename : "", (unsigned long long)size);

    g_sfx_gui.lock();
    if (g_sfx_gui.cancel_requested) {
      g_sfx_gui.unlock();
      return 'q';
    }
    g_sfx_gui.modal = SFX_MODAL_OVERWRITE;
    g_sfx_gui.modal_prompt = msg;
    g_sfx_gui.modal_input.clear();
    g_sfx_gui.modal_answer = 'n';
    g_sfx_gui.modal_ready = false;
    g_sfx_gui.unlock();
    sfx_gui_notify_ui();

#ifdef _WIN32
    WaitForSingleObject(g_sfx_gui.ev_modal_done, INFINITE);
    g_sfx_gui.lock();
    int ans = g_sfx_gui.modal_answer;
    g_sfx_gui.modal = SFX_MODAL_NONE;
    g_sfx_gui.unlock();
#else
    g_sfx_gui.lock();
    while (!g_sfx_gui.modal_ready && !g_sfx_gui.window_closed && !g_sfx_gui.cancel_requested) {
      pthread_cond_wait(&g_sfx_gui.cv, &g_sfx_gui.mu);
    }
    int ans = g_sfx_gui.window_closed ? 'q' : g_sfx_gui.modal_answer;
    g_sfx_gui.modal = SFX_MODAL_NONE;
    g_sfx_gui.unlock();
#endif
    return (char)ans;
  }

  int AskPassword(char *buf, int bufsize, int attempt) {
    g_sfx_gui.lock();
    bool active = g_sfx_gui.gui_active;
    g_sfx_gui.unlock();
    if (!active || !buf || bufsize <= 0) return 'n';

    g_sfx_gui.lock();
    if (g_sfx_gui.cancel_requested) {
      g_sfx_gui.unlock();
      return 'q';
    }
    g_sfx_gui.modal = SFX_MODAL_PASSWORD;
    g_sfx_gui.modal_attempt = attempt;
    g_sfx_gui.modal_prompt = (attempt > 0)
                                 ? "Wrong password. Please enter archive password:"
                                 : "Archive is encrypted. Enter password:";
    g_sfx_gui.modal_input.clear();
    g_sfx_gui.modal_answer = 'n';
    g_sfx_gui.modal_ready = false;
    g_sfx_gui.unlock();
    sfx_gui_notify_ui();

#ifdef _WIN32
    WaitForSingleObject(g_sfx_gui.ev_modal_done, INFINITE);
    g_sfx_gui.lock();
    int ans = g_sfx_gui.modal_answer;
    if (ans == 'y') {
      size_t n = g_sfx_gui.modal_input.size();
      if (n >= (size_t)bufsize) n = (size_t)bufsize - 1;
      memcpy(buf, g_sfx_gui.modal_input.data(), n);
      buf[n] = '\0';
    }
    g_sfx_gui.modal = SFX_MODAL_NONE;
    g_sfx_gui.unlock();
#else
    g_sfx_gui.lock();
    while (!g_sfx_gui.modal_ready && !g_sfx_gui.window_closed && !g_sfx_gui.cancel_requested) {
      pthread_cond_wait(&g_sfx_gui.cv, &g_sfx_gui.mu);
    }
    int ans = g_sfx_gui.window_closed ? 'q' : g_sfx_gui.modal_answer;
    if (ans == 'y') {
      size_t n = g_sfx_gui.modal_input.size();
      if (n >= (size_t)bufsize) n = (size_t)bufsize - 1;
      memcpy(buf, g_sfx_gui.modal_input.data(), n);
      buf[n] = '\0';
    }
    g_sfx_gui.modal = SFX_MODAL_NONE;
    g_sfx_gui.unlock();
#endif
    return ans;
  }

  void Abort(COMMAND *cmd, int errcode) {
    g_sfx_gui.lock();
    bool can_jmp = g_sfx_gui.gui_active && g_sfx_gui.worker_jmp_ready;
    if (can_jmp) {
      if (g_sfx_gui.error_text.empty()) {
        g_sfx_gui.error_text = g_sfx_gui.cancel_requested
                                   ? "Extraction cancelled by user."
                                   : "Extraction failed.";
      }
      g_sfx_gui.worker_jmp_ready = false;
    }
    g_sfx_gui.unlock();
    if (can_jmp) {
      if (CurrentProcess)
        CurrentProcess->cleanup_after_abort(errcode);
      longjmp(g_sfx_gui.worker_jmp, 1);
    }
    CUI::Abort(cmd, errcode);
  }
};

extern SfxGuiUI UI;

int sfx_gui_ask_password(int attempt) {
  char buf[1024];
  buf[0] = '\0';
  int act = UI.AskPassword(buf, (int)sizeof(buf), attempt);
  if (act == 'y') {
    g_sfx_gui.pwd_storage = buf;
    volatile char *vb = (volatile char *)buf;
    for (size_t bi = 0; bi < sizeof(buf); bi++) vb[bi] = 0;
    SetArchivePassword((char *)g_sfx_gui.pwd_storage.c_str());
    return 'y';
  }
  {
    volatile char *vb = (volatile char *)buf;
    for (size_t bi = 0; bi < sizeof(buf); bi++) vb[bi] = 0;
  }
  return (act == 'q') ? 'q' : 'n';
}

static inline void sfx_gui_wipe_secrets() {
  g_sfx_gui.lock();
  if (!g_sfx_gui.pwd_storage.empty()) {
    volatile char *p = (volatile char *)&g_sfx_gui.pwd_storage[0];
    for (size_t i = 0; i < g_sfx_gui.pwd_storage.size(); i++) p[i] = 0;
    g_sfx_gui.pwd_storage.clear();
  }
  if (!g_sfx_gui.modal_input.empty()) {
    volatile char *p = (volatile char *)&g_sfx_gui.modal_input[0];
    for (size_t i = 0; i < g_sfx_gui.modal_input.size(); i++) p[i] = 0;
    g_sfx_gui.modal_input.clear();
  }
  g_sfx_gui.unlock();
}

struct SfxWorkerArg {
  COMMAND *cmd;
};

static inline void sfx_gui_run_worker_body(COMMAND *cmd) {
  g_sfx_gui.lock();
  g_sfx_gui.worker_jmp_ready = true;
  g_sfx_gui.unlock();

  if (setjmp(g_sfx_gui.worker_jmp) == 0) {
    PROCESS(cmd, &UI);
    g_sfx_gui.lock();
    g_sfx_gui.worker_jmp_ready = false;
    g_sfx_gui.worker_ok = (cmd->ok != FALSE);
    if (!cmd->ok && g_sfx_gui.error_text.empty()) {
      g_sfx_gui.error_text = g_sfx_gui.cancel_requested
                                 ? "Extraction cancelled by user."
                                 : "Extraction cancelled.";
    }
    g_sfx_gui.unlock();
  } else {
    cmd->ok = FALSE;
    CurrentProcess = NULL;
    sfx_embed_cls_cleanup();
    g_sfx_gui.lock();
    g_sfx_gui.worker_jmp_ready = false;
    g_sfx_gui.worker_ok = false;
    g_sfx_gui.unlock();
  }

  g_sfx_gui.lock();
  g_sfx_gui.phase = SFX_GUI_DONE;
  g_sfx_gui.worker_done = true;
  if (g_sfx_gui.worker_ok) {
    if (g_sfx_gui.status_text.empty()) {
      g_sfx_gui.status_text = "Extraction completed successfully.";
    }
  } else if (!g_sfx_gui.error_text.empty()) {
    g_sfx_gui.status_text = g_sfx_gui.error_text;
  }
  g_sfx_gui.unlock();
  sfx_gui_notify_ui();
}

#ifdef _WIN32
enum {
  IDC_DEST_EDIT = 1001,
  IDC_BROWSE_BTN = 1002,
  IDC_OVERWRITE_CHK = 1003,
  IDC_PROGRESS_BAR = 1004,
  IDC_EXTRACT_BTN = 1005,
  IDC_CANCEL_BTN = 1006,
  IDC_HEADER_LBL = 1007,
  IDC_ARCHIVE_LBL = 1008,
  IDC_STATUS_LBL = 1009,
  IDC_PWD_EDIT = 2001,
  IDC_PWD_OK = 2002,
  IDC_PWD_CANCEL = 2003,
  IDC_OW_YES = 2101,
  IDC_OW_ALL = 2102,
  IDC_OW_NO = 2103,
  IDC_OW_SKIP = 2104,
  IDC_OW_CANCEL = 2105
};

static HFONT g_win_font = NULL;
static HFONT g_win_font_bold = NULL;

struct SfxWinPwdDlgState {
  bool done;
  int ans;
  std::string text;
  HWND edit;
};

static LRESULT CALLBACK sfx_win_pwd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  SfxWinPwdDlgState *st = (SfxWinPwdDlgState *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  switch (msg) {
    case WM_CREATE: {
      CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
      st = (SfxWinPwdDlgState *)cs->lpCreateParams;
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);
      g_sfx_gui.lock();
      std::wstring wprompt = sfx_g_widen(g_sfx_gui.modal_prompt);
      g_sfx_gui.unlock();

      HWND hLbl = CreateWindowExW(0, L"STATIC", wprompt.c_str(),
                                  WS_CHILD | WS_VISIBLE, 14, 12, 340, 32,
                                  hwnd, NULL, cs->hInstance, NULL);
      st->edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_PASSWORD | ES_AUTOHSCROLL,
                                 14, 48, 340, 24, hwnd, (HMENU)(INT_PTR)IDC_PWD_EDIT,
                                 cs->hInstance, NULL);
      HWND hOk = CreateWindowExW(0, L"BUTTON", L"OK",
                                 WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                 186, 84, 80, 26, hwnd, (HMENU)(INT_PTR)IDC_PWD_OK,
                                 cs->hInstance, NULL);
      HWND hCancel = CreateWindowExW(0, L"BUTTON", L"Cancel",
                                     WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                     274, 84, 80, 26, hwnd, (HMENU)(INT_PTR)IDC_PWD_CANCEL,
                                     cs->hInstance, NULL);
      if (g_win_font) {
        SendMessageW(hLbl, WM_SETFONT, (WPARAM)g_win_font, TRUE);
        SendMessageW(st->edit, WM_SETFONT, (WPARAM)g_win_font, TRUE);
        SendMessageW(hOk, WM_SETFONT, (WPARAM)g_win_font, TRUE);
        SendMessageW(hCancel, WM_SETFONT, (WPARAM)g_win_font, TRUE);
      }
      SetFocus(st->edit);
      return 0;
    }
    case WM_COMMAND: {
      int id = LOWORD(wp);
      if (id == IDC_PWD_OK || id == IDOK) {
        if (st && st->edit) {
          int len = GetWindowTextLengthW(st->edit);
          std::wstring wb((size_t)len + 1u, L'\0');
          if (len > 0) GetWindowTextW(st->edit, &wb[0], len + 1);
          wb.resize((size_t)len);
          st->text = sfx_g_narrow(wb);
        }
        if (st) { st->ans = 'y'; st->done = true; }
        DestroyWindow(hwnd);
        return 0;
      }
      if (id == IDC_PWD_CANCEL || id == IDCANCEL) {
        if (st) { st->ans = 'q'; st->done = true; }
        DestroyWindow(hwnd);
        return 0;
      }
      break;
    }
    case WM_CLOSE:
      if (st) { st->ans = 'q'; st->done = true; }
      DestroyWindow(hwnd);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

struct SfxWinOwDlgState {
  bool done;
  int ans;
};

static LRESULT CALLBACK sfx_win_ow_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  SfxWinOwDlgState *st = (SfxWinOwDlgState *)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
  switch (msg) {
    case WM_CREATE: {
      CREATESTRUCTW *cs = (CREATESTRUCTW *)lp;
      st = (SfxWinOwDlgState *)cs->lpCreateParams;
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)st);
      g_sfx_gui.lock();
      std::wstring wprompt = sfx_g_widen(g_sfx_gui.modal_prompt);
      g_sfx_gui.unlock();

      HWND hLbl = CreateWindowExW(0, L"STATIC", wprompt.c_str(),
                                  WS_CHILD | WS_VISIBLE, 14, 14, 412, 48,
                                  hwnd, NULL, cs->hInstance, NULL);
      struct BtnSpec { int id; const wchar_t *txt; int x; bool def; };
      static const BtnSpec kBtns[] = {
          {IDC_OW_YES, L"Yes", 14, true},
          {IDC_OW_ALL, L"Yes to All", 96, false},
          {IDC_OW_NO, L"No", 186, false},
          {IDC_OW_SKIP, L"Skip All", 268, false},
          {IDC_OW_CANCEL, L"Cancel", 350, false},
      };
      for (size_t i = 0; i < sizeof(kBtns) / sizeof(kBtns[0]); i++) {
        HWND hb = CreateWindowExW(0, L"BUTTON", kBtns[i].txt,
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP |
                                      (kBtns[i].def ? BS_DEFPUSHBUTTON : BS_PUSHBUTTON),
                                  kBtns[i].x, 74, 76, 26, hwnd, (HMENU)(INT_PTR)kBtns[i].id,
                                  cs->hInstance, NULL);
        if (g_win_font) SendMessageW(hb, WM_SETFONT, (WPARAM)g_win_font, TRUE);
      }
      if (g_win_font) SendMessageW(hLbl, WM_SETFONT, (WPARAM)g_win_font, TRUE);
      return 0;
    }
    case WM_COMMAND: {
      int id = LOWORD(wp);
      if (st) {
        if (id == IDC_OW_YES || id == IDOK) { st->ans = 'y'; st->done = true; DestroyWindow(hwnd); }
        else if (id == IDC_OW_ALL) { st->ans = 'a'; st->done = true; DestroyWindow(hwnd); }
        else if (id == IDC_OW_NO) { st->ans = 'n'; st->done = true; DestroyWindow(hwnd); }
        else if (id == IDC_OW_SKIP) { st->ans = 's'; st->done = true; DestroyWindow(hwnd); }
        else if (id == IDC_OW_CANCEL || id == IDCANCEL) { st->ans = 'q'; st->done = true; DestroyWindow(hwnd); }
      }
      return 0;
    }
    case WM_CLOSE:
      if (st) { st->ans = 'q'; st->done = true; }
      DestroyWindow(hwnd);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

static void sfx_win_run_modal(HWND parent, SfxModalKind kind) {
  HINSTANCE hi = GetModuleHandleW(NULL);
  EnableWindow(parent, FALSE);
  RECT pr;
  GetWindowRect(parent, &pr);

  if (kind == SFX_MODAL_PASSWORD) {
    SfxWinPwdDlgState st = {false, 'q', "", NULL};
    int w = 376, h = 152;
    int x = pr.left + ((pr.right - pr.left) - w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - h) / 2;
    HWND hd = CreateWindowExW(WS_EX_DLGMODALFRAME, L"FreeArcSfxPwdWnd", L"Archive Password",
                              WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                              x, y, w, h, parent, NULL, hi, &st);
    MSG m;
    while (!st.done && IsWindow(hd) && GetMessageW(&m, NULL, 0, 0) > 0) {
      if (!IsDialogMessageW(hd, &m)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
      }
    }
    g_sfx_gui.lock();
    g_sfx_gui.modal_input = st.text;
    g_sfx_gui.modal_answer = st.ans;
    g_sfx_gui.unlock();
  } else if (kind == SFX_MODAL_OVERWRITE) {
    SfxWinOwDlgState st = {false, 'n'};
    int w = 448, h = 142;
    int x = pr.left + ((pr.right - pr.left) - w) / 2;
    int y = pr.top + ((pr.bottom - pr.top) - h) / 2;
    HWND hd = CreateWindowExW(WS_EX_DLGMODALFRAME, L"FreeArcSfxOwWnd", L"Confirm File Replace",
                              WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
                              x, y, w, h, parent, NULL, hi, &st);
    MSG m;
    while (!st.done && IsWindow(hd) && GetMessageW(&m, NULL, 0, 0) > 0) {
      if (!IsDialogMessageW(hd, &m)) {
        TranslateMessage(&m);
        DispatchMessageW(&m);
      }
    }
    g_sfx_gui.lock();
    g_sfx_gui.modal_answer = st.ans;
    g_sfx_gui.unlock();
  }

  EnableWindow(parent, TRUE);
  SetForegroundWindow(parent);
  SetEvent(g_sfx_gui.ev_modal_done);
}

static void sfx_win_sync_ui(HWND hwnd) {
  static SfxGuiPhase prev_phase = SFX_GUI_INIT;
  g_sfx_gui.lock();
  SfxGuiPhase ph = g_sfx_gui.phase;
  SfxModalKind modal = g_sfx_gui.modal;
  std::string title = g_sfx_gui.title;
  std::string arc = g_sfx_gui.arc_display;
  std::string dest = g_sfx_gui.dest_dir;
  std::string status = g_sfx_gui.status_text;
  bool ow = g_sfx_gui.overwrite_all;
  bool ok = g_sfx_gui.worker_ok;
  uint64_t total = g_sfx_gui.arc_total_bytes;
  uint64_t cur = g_sfx_gui.arc_cur_bytes;
  uint64_t start_p = g_sfx_gui.arc_start_pos;
  bool has_sp = g_sfx_gui.has_start_pos;
  g_sfx_gui.unlock();

  if (modal != SFX_MODAL_NONE) {
    sfx_win_run_modal(hwnd, modal);
    g_sfx_gui.lock();
    ph = g_sfx_gui.phase;
    status = g_sfx_gui.status_text;
    g_sfx_gui.unlock();
  }

  if (ph != prev_phase) {
    SetWindowTextW(GetDlgItem(hwnd, IDC_HEADER_LBL), sfx_g_widen(title).c_str());
    SetWindowTextW(GetDlgItem(hwnd, IDC_ARCHIVE_LBL),
                   sfx_g_widen("Archive: " + arc).c_str());
    if (ph == SFX_GUI_SETUP) {
      SetWindowTextW(GetDlgItem(hwnd, IDC_DEST_EDIT), sfx_g_widen(dest).c_str());
      SendMessageW(GetDlgItem(hwnd, IDC_OVERWRITE_CHK), BM_SETCHECK,
                   ow ? BST_CHECKED : BST_UNCHECKED, 0);
      EnableWindow(GetDlgItem(hwnd, IDC_DEST_EDIT), TRUE);
      EnableWindow(GetDlgItem(hwnd, IDC_BROWSE_BTN), TRUE);
      EnableWindow(GetDlgItem(hwnd, IDC_OVERWRITE_CHK), TRUE);
      EnableWindow(GetDlgItem(hwnd, IDC_EXTRACT_BTN), TRUE);
      SetWindowTextW(GetDlgItem(hwnd, IDC_CANCEL_BTN), L"Cancel");
    } else if (ph == SFX_GUI_EXTRACTING) {
      EnableWindow(GetDlgItem(hwnd, IDC_DEST_EDIT), FALSE);
      EnableWindow(GetDlgItem(hwnd, IDC_BROWSE_BTN), FALSE);
      EnableWindow(GetDlgItem(hwnd, IDC_OVERWRITE_CHK), FALSE);
      EnableWindow(GetDlgItem(hwnd, IDC_EXTRACT_BTN), FALSE);
      SetWindowTextW(GetDlgItem(hwnd, IDC_CANCEL_BTN), L"Cancel");
    } else if (ph == SFX_GUI_DONE) {
      EnableWindow(GetDlgItem(hwnd, IDC_DEST_EDIT), FALSE);
      EnableWindow(GetDlgItem(hwnd, IDC_BROWSE_BTN), FALSE);
      EnableWindow(GetDlgItem(hwnd, IDC_OVERWRITE_CHK), FALSE);
      EnableWindow(GetDlgItem(hwnd, IDC_EXTRACT_BTN), FALSE);
      SetWindowTextW(GetDlgItem(hwnd, IDC_CANCEL_BTN), L"Close");
      SendMessageW(GetDlgItem(hwnd, IDC_PROGRESS_BAR), PBM_SETPOS, ok ? 1000 : 0, 0);
    }
    prev_phase = ph;
  }

  SetWindowTextW(GetDlgItem(hwnd, IDC_STATUS_LBL), sfx_g_widen(status).c_str());
  if (ph == SFX_GUI_EXTRACTING && total > 0) {
    uint64_t denom = (has_sp && total > start_p) ? (total - start_p) : total;
    uint64_t num = (has_sp && cur > start_p) ? (cur - start_p) : cur;
    if (num > denom) num = denom;
    int pos = (denom > 0) ? (int)((num * 1000ULL) / denom) : 0;
    SendMessageW(GetDlgItem(hwnd, IDC_PROGRESS_BAR), PBM_SETPOS, pos, 0);
  }
}

static LRESULT CALLBACK sfx_win_main_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_CREATE: {
      HINSTANCE hi = ((CREATESTRUCTW *)lp)->hInstance;
      HWND hHdr = CreateWindowExW(0, L"STATIC", L"FreeArc-c Self-Extracting Archive",
                                  WS_CHILD | WS_VISIBLE, 16, 12, 450, 22,
                                  hwnd, (HMENU)(INT_PTR)IDC_HEADER_LBL, hi, NULL);
      HWND hArc = CreateWindowExW(0, L"STATIC", L"Loading archive...",
                                  WS_CHILD | WS_VISIBLE, 16, 36, 450, 18,
                                  hwnd, (HMENU)(INT_PTR)IDC_ARCHIVE_LBL, hi, NULL);
      HWND hLbl = CreateWindowExW(0, L"STATIC", L"Extract to:",
                                  WS_CHILD | WS_VISIBLE, 16, 66, 450, 18,
                                  hwnd, NULL, hi, NULL);
      HWND hEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", L"",
                                   WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                   16, 86, 356, 24, hwnd, (HMENU)(INT_PTR)IDC_DEST_EDIT, hi, NULL);
      HWND hBrw = CreateWindowExW(0, L"BUTTON", L"Browse...",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                  380, 85, 86, 26, hwnd, (HMENU)(INT_PTR)IDC_BROWSE_BTN, hi, NULL);
      HWND hChk = CreateWindowExW(0, L"BUTTON", L"Overwrite existing files",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                  16, 120, 260, 20, hwnd, (HMENU)(INT_PTR)IDC_OVERWRITE_CHK, hi, NULL);
      HWND hBar = CreateWindowExW(0, PROGRESS_CLASSW, NULL,
                                  WS_CHILD | WS_VISIBLE, 16, 150, 450, 20,
                                  hwnd, (HMENU)(INT_PTR)IDC_PROGRESS_BAR, hi, NULL);
      SendMessageW(hBar, PBM_SETRANGE, 0, MAKELPARAM(0, 1000));
      HWND hSt = CreateWindowExW(0, L"STATIC", L"Initializing...",
                                 WS_CHILD | WS_VISIBLE | SS_PATHELLIPSIS, 16, 178, 450, 18,
                                 hwnd, (HMENU)(INT_PTR)IDC_STATUS_LBL, hi, NULL);
      HWND hExt = CreateWindowExW(0, L"BUTTON", L"Extract",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                                  286, 206, 86, 28, hwnd, (HMENU)(INT_PTR)IDC_EXTRACT_BTN, hi, NULL);
      HWND hCan = CreateWindowExW(0, L"BUTTON", L"Cancel",
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                                  380, 206, 86, 28, hwnd, (HMENU)(INT_PTR)IDC_CANCEL_BTN, hi, NULL);

      EnableWindow(hEdit, FALSE);
      EnableWindow(hBrw, FALSE);
      EnableWindow(hChk, FALSE);
      EnableWindow(hExt, FALSE);

      HWND ctrls[] = {hHdr, hArc, hLbl, hEdit, hBrw, hChk, hSt, hExt, hCan};
      for (size_t i = 0; i < sizeof(ctrls) / sizeof(ctrls[0]); i++) {
        HFONT f = (i == 0 && g_win_font_bold) ? g_win_font_bold : g_win_font;
        if (f) SendMessageW(ctrls[i], WM_SETFONT, (WPARAM)f, TRUE);
      }
      return 0;
    }
    case WM_SFX_WAKE:
      sfx_win_sync_ui(hwnd);
      return 0;
    case WM_COMMAND: {
      int id = LOWORD(wp);
      if (id == IDC_BROWSE_BTN) {
        BROWSEINFOW bi;
        ZeroMemory(&bi, sizeof(bi));
        bi.hwndOwner = hwnd;
        bi.lpszTitle = L"Select destination folder:";
        bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE | BIF_EDITBOX;
        PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
        if (pidl) {
          wchar_t path[MAX_PATH];
          if (SHGetPathFromIDListW(pidl, path)) {
            SetWindowTextW(GetDlgItem(hwnd, IDC_DEST_EDIT), path);
          }
          CoTaskMemFree(pidl);
        }
        return 0;
      }
      if (id == IDC_EXTRACT_BTN || id == IDOK) {
        g_sfx_gui.lock();
        SfxGuiPhase ph = g_sfx_gui.phase;
        g_sfx_gui.unlock();
        if (ph == SFX_GUI_SETUP) {
          HWND hEd = GetDlgItem(hwnd, IDC_DEST_EDIT);
          int len = GetWindowTextLengthW(hEd);
          std::wstring wb((size_t)len + 1u, L'\0');
          if (len > 0) GetWindowTextW(hEd, &wb[0], len + 1);
          wb.resize((size_t)len);
          bool ow = (SendMessageW(GetDlgItem(hwnd, IDC_OVERWRITE_CHK), BM_GETCHECK, 0, 0) == BST_CHECKED);
          g_sfx_gui.lock();
          g_sfx_gui.dest_dir = sfx_g_narrow(wb);
          g_sfx_gui.overwrite_all = ow;
          g_sfx_gui.setup_accepted = true;
          g_sfx_gui.unlock();
          SetEvent(g_sfx_gui.ev_setup_done);
        }
        return 0;
      }
      if (id == IDC_CANCEL_BTN || id == IDCANCEL) {
        g_sfx_gui.lock();
        SfxGuiPhase ph = g_sfx_gui.phase;
        bool done = g_sfx_gui.worker_done;
        if (!done) {
          g_sfx_gui.cancel_requested = true;
          g_sfx_gui.setup_accepted = false;
        }
        g_sfx_gui.unlock();
        if (done) {
          DestroyWindow(hwnd);
        } else if (ph == SFX_GUI_SETUP) {
          SetEvent(g_sfx_gui.ev_setup_done);
          DestroyWindow(hwnd);
        } else {
          SetEvent(g_sfx_gui.ev_modal_done);
        }
        return 0;
      }
      break;
    }
    case WM_CLOSE:
      SendMessageW(hwnd, WM_COMMAND, MAKEWPARAM(IDC_CANCEL_BTN, BN_CLICKED), 0);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI sfx_win_worker_thread(LPVOID p) {
  SfxWorkerArg *wa = (SfxWorkerArg *)p;
  sfx_gui_run_worker_body(wa->cmd);
  return 0;
}

static inline int sfx_gui_main_run(COMMAND &command) {
  INITCOMMONCONTROLSEX icc;
  icc.dwSize = sizeof(icc);
  icc.dwICC = ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES;
  InitCommonControlsEx(&icc);
  CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);

  HINSTANCE hi = GetModuleHandleW(NULL);
  g_win_font = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
  g_win_font_bold = CreateFontW(-16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");

  WNDCLASSEXW wc;
  ZeroMemory(&wc, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW;
  wc.lpfnWndProc = sfx_win_main_proc;
  wc.hInstance = hi;
  wc.hCursor = LoadCursorW(NULL, MAKEINTRESOURCEW(32512)); /* IDC_ARROW */
  wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
  wc.lpszClassName = L"FreeArcSfxGuiWnd";
  RegisterClassExW(&wc);

  WNDCLASSEXW wcp = wc;
  wcp.lpfnWndProc = sfx_win_pwd_proc;
  wcp.lpszClassName = L"FreeArcSfxPwdWnd";
  RegisterClassExW(&wcp);

  WNDCLASSEXW wco = wc;
  wco.lpfnWndProc = sfx_win_ow_proc;
  wco.lpszClassName = L"FreeArcSfxOwWnd";
  RegisterClassExW(&wco);

  int sw = GetSystemMetrics(SM_CXSCREEN);
  int sh = GetSystemMetrics(SM_CYSCREEN);
  int win_w = 490, win_h = 282;
  int wx = (sw > win_w) ? (sw - win_w) / 2 : 40;
  int wy = (sh > win_h) ? (sh - win_h) / 2 : 40;

  HWND hwnd = CreateWindowExW(0, L"FreeArcSfxGuiWnd", L"FreeArc-c Self-Extracting Archive",
                              WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX | WS_VISIBLE,
                              wx, wy, win_w, win_h, NULL, NULL, hi, NULL);
  g_sfx_gui.lock();
  g_sfx_gui.hwnd_main = hwnd;
  g_sfx_gui.gui_active = true;
  g_sfx_gui.unlock();

  SfxWorkerArg warg = {&command};
  HANDLE th = CreateThread(NULL, 0, sfx_win_worker_thread, &warg, 0, NULL);

  MSG msg;
  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
    if (!IsDialogMessageW(hwnd, &msg)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
  }

  g_sfx_gui.lock();
  if (!g_sfx_gui.worker_done) {
    g_sfx_gui.cancel_requested = true;
    g_sfx_gui.setup_accepted = false;
  }
  g_sfx_gui.unlock();
  SetEvent(g_sfx_gui.ev_setup_done);
  SetEvent(g_sfx_gui.ev_modal_done);
  if (th) {
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
  }
  if (g_win_font) DeleteObject(g_win_font);
  if (g_win_font_bold) DeleteObject(g_win_font_bold);
  CoUninitialize();
  sfx_gui_wipe_secrets();
  return g_sfx_gui.worker_ok ? EXIT_SUCCESS : FREEARC_EXIT_ERROR;
}

#else

/* Pure runtime X11 backend loaded via dlopen("libX11.so.6") — zero link dependencies */
struct SfxX11Api {
  void *lib;
  Display *(*XOpenDisplay)(const char *);
  int (*XCloseDisplay)(Display *);
  int (*XDefaultScreen)(Display *);
  Window (*XRootWindow)(Display *, int);
  unsigned long (*XBlackPixel)(Display *, int);
  unsigned long (*XWhitePixel)(Display *, int);
  Colormap (*XDefaultColormap)(Display *, int);
  Status (*XAllocColor)(Display *, Colormap, XColor *);
  Window (*XCreateSimpleWindow)(Display *, Window, int, int, unsigned int, unsigned int,
                                unsigned int, unsigned long, unsigned long);
  int (*XStoreName)(Display *, Window, const char *);
  int (*XSelectInput)(Display *, Window, long);
  int (*XMapWindow)(Display *, Window);
  int (*XDestroyWindow)(Display *, Window);
  Atom (*XInternAtom)(Display *, const char *, Bool);
  Status (*XSetWMProtocols)(Display *, Window, Atom *, int);
  GC (*XCreateGC)(Display *, Drawable, unsigned long, XGCValues *);
  int (*XFreeGC)(Display *, GC);
  XFontStruct *(*XLoadQueryFont)(Display *, const char *);
  int (*XFreeFont)(Display *, XFontStruct *);
  int (*XSetFont)(Display *, GC, Font);
  int (*XSetForeground)(Display *, GC, unsigned long);
  int (*XFillRectangle)(Display *, Drawable, GC, int, int, unsigned int, unsigned int);
  int (*XDrawRectangle)(Display *, Drawable, GC, int, int, unsigned int, unsigned int);
  int (*XDrawLine)(Display *, Drawable, GC, int, int, int, int);
  int (*XDrawString)(Display *, Drawable, GC, int, int, const char *, int);
  int (*XLookupString)(XKeyEvent *, char *, int, KeySym *, XComposeStatus *);
  int (*XPending)(Display *);
  int (*XNextEvent)(Display *, XEvent *);
  int (*XConnectionNumber)(Display *);
  int (*XFlush)(Display *);
  int (*XSetNormalHints)(Display *, Window, XSizeHints *);
};

static inline bool sfx_x11_load(SfxX11Api &x) {
  memset(&x, 0, sizeof(x));
  x.lib = dlopen("libX11.so.6", RTLD_LAZY);
  if (!x.lib) x.lib = dlopen("libX11.so", RTLD_LAZY);
  if (!x.lib) return false;
#define LOAD_SYM(name) \
  do { \
    *(void **)(&x.name) = dlsym(x.lib, #name); \
    if (!x.name) { dlclose(x.lib); x.lib = NULL; return false; } \
  } while (0)
  LOAD_SYM(XOpenDisplay);
  LOAD_SYM(XCloseDisplay);
  LOAD_SYM(XDefaultScreen);
  LOAD_SYM(XRootWindow);
  LOAD_SYM(XBlackPixel);
  LOAD_SYM(XWhitePixel);
  LOAD_SYM(XDefaultColormap);
  LOAD_SYM(XAllocColor);
  LOAD_SYM(XCreateSimpleWindow);
  LOAD_SYM(XStoreName);
  LOAD_SYM(XSelectInput);
  LOAD_SYM(XMapWindow);
  LOAD_SYM(XDestroyWindow);
  LOAD_SYM(XInternAtom);
  LOAD_SYM(XSetWMProtocols);
  LOAD_SYM(XCreateGC);
  LOAD_SYM(XFreeGC);
  LOAD_SYM(XLoadQueryFont);
  LOAD_SYM(XFreeFont);
  LOAD_SYM(XSetFont);
  LOAD_SYM(XSetForeground);
  LOAD_SYM(XFillRectangle);
  LOAD_SYM(XDrawRectangle);
  LOAD_SYM(XDrawLine);
  LOAD_SYM(XDrawString);
  LOAD_SYM(XLookupString);
  LOAD_SYM(XPending);
  LOAD_SYM(XNextEvent);
  LOAD_SYM(XConnectionNumber);
  LOAD_SYM(XFlush);
  LOAD_SYM(XSetNormalHints);
#undef LOAD_SYM
  return true;
}

static inline std::string sfx_x11_browse_dir(const std::string &start_dir) {
  for (size_t c = 0; c < 2; c++) {
    int pfd[2];
    if (pipe(pfd) != 0) continue;
    pid_t pid = fork();
    if (pid == 0) {
      close(pfd[0]);
      dup2(pfd[1], STDOUT_FILENO);
      close(pfd[1]);
      if (c == 0) {
        std::string fn = "--filename=" + (start_dir.empty() ? "." : start_dir) + "/";
        const char *av[] = {"zenity", "--file-selection", "--directory",
                            "--title=Select destination folder", fn.c_str(), NULL};
        execvp("zenity", (char *const *)av);
      } else {
        const char *av[] = {"kdialog", "--getexistingdirectory",
                            start_dir.empty() ? "." : start_dir.c_str(), NULL};
        execvp("kdialog", (char *const *)av);
      }
      _exit(127);
    }
    close(pfd[1]);
    std::string out;
    char buf[512];
    ssize_t n;
    while ((n = read(pfd[0], buf, sizeof(buf))) > 0) out.append(buf, (size_t)n);
    close(pfd[0]);
    int st = 0;
    if (pid > 0) {
      while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
      if (WIFEXITED(st) && WEXITSTATUS(st) == 0) {
        while (!out.empty() && (out[out.size() - 1] == '\n' || out[out.size() - 1] == '\r'))
          out.resize(out.size() - 1);
        if (!out.empty()) return out;
      }
      if (WIFEXITED(st) && WEXITSTATUS(st) != 127) {
        return ""; /* User cancelled dialog */
      }
    }
  }
  return "";
}

static inline unsigned long sfx_x11_rgb(SfxX11Api &x, Display *dpy, int scr,
                                        unsigned short r, unsigned short g, unsigned short b) {
  XColor col;
  col.red = r;
  col.green = g;
  col.blue = b;
  col.flags = DoRed | DoGreen | DoBlue;
  if (x.XAllocColor(dpy, x.XDefaultColormap(dpy, scr), &col)) return col.pixel;
  return (r + g + b) > 98304 ? x.XWhitePixel(dpy, scr) : x.XBlackPixel(dpy, scr);
}

static void *sfx_posix_worker_thread(void *p) {
  SfxWorkerArg *wa = (SfxWorkerArg *)p;
  sfx_gui_run_worker_body(wa->cmd);
  return NULL;
}

struct SfxRect { int x, y, w, h; };
static inline bool sfx_pt_in(const SfxRect &r, int px, int py) {
  return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h;
}

static inline int sfx_gui_main_run(COMMAND &command) {
  const char *disp = getenv("DISPLAY");
  if (!disp || !*disp) return -2;

  SfxX11Api x;
  if (!sfx_x11_load(x)) return -2;
  Display *dpy = x.XOpenDisplay(disp);
  if (!dpy) {
    dlclose(x.lib);
    return -2;
  }

  if (pipe(g_sfx_gui.wake_pipe) != 0) {
    x.XCloseDisplay(dpy);
    dlclose(x.lib);
    return -2;
  }

  int scr = x.XDefaultScreen(dpy);
  unsigned long c_bg     = sfx_x11_rgb(x, dpy, scr, 0xF000, 0xF000, 0xF000);
  unsigned long c_white  = sfx_x11_rgb(x, dpy, scr, 0xFFFF, 0xFFFF, 0xFFFF);
  unsigned long c_text   = sfx_x11_rgb(x, dpy, scr, 0x1800, 0x1800, 0x1800);
  unsigned long c_muted  = sfx_x11_rgb(x, dpy, scr, 0x5500, 0x5500, 0x5500);
  unsigned long c_border = sfx_x11_rgb(x, dpy, scr, 0xA000, 0xA000, 0xA000);
  unsigned long c_btn    = sfx_x11_rgb(x, dpy, scr, 0xE200, 0xE200, 0xE200);
  unsigned long c_accent = sfx_x11_rgb(x, dpy, scr, 0x0000, 0x6C00, 0xC800);
  unsigned long c_green  = sfx_x11_rgb(x, dpy, scr, 0x1D00, 0x7A00, 0x3500);
  unsigned long c_red    = sfx_x11_rgb(x, dpy, scr, 0xB800, 0x2000, 0x2000);

  const int WIN_W = 490, WIN_H = 264;
  Window win = x.XCreateSimpleWindow(dpy, x.XRootWindow(dpy, scr), 120, 120,
                                     WIN_W, WIN_H, 1, c_border, c_bg);
  x.XStoreName(dpy, win, "FreeArc-c Self-Extracting Archive");
  XSizeHints sh;
  sh.flags = PMinSize | PMaxSize;
  sh.min_width = sh.max_width = WIN_W;
  sh.min_height = sh.max_height = WIN_H;
  x.XSetNormalHints(dpy, win, &sh);

  Atom wm_del = x.XInternAtom(dpy, "WM_DELETE_WINDOW", False);
  x.XSetWMProtocols(dpy, win, &wm_del, 1);
  x.XSelectInput(dpy, win, ExposureMask | KeyPressMask | ButtonPressMask | StructureNotifyMask);

  GC gc = x.XCreateGC(dpy, win, 0, NULL);
  XFontStruct *font = x.XLoadQueryFont(dpy, "7x14");
  if (!font) font = x.XLoadQueryFont(dpy, "6x13");
  if (!font) font = x.XLoadQueryFont(dpy, "fixed");
  if (font) x.XSetFont(dpy, gc, font->fid);

  x.XMapWindow(dpy, win);
  x.XFlush(dpy);

  g_sfx_gui.lock();
  g_sfx_gui.gui_active = true;
  g_sfx_gui.unlock();

  pthread_t pth;
  SfxWorkerArg warg = {&command};
  if (pthread_create(&pth, NULL, sfx_posix_worker_thread, &warg) != 0) {
    if (font) x.XFreeFont(dpy, font);
    x.XFreeGC(dpy, gc);
    x.XDestroyWindow(dpy, win);
    x.XCloseDisplay(dpy);
    dlclose(x.lib);
    return -2;
  }

  const SfxRect r_edit    = {16, 84, 356, 26};
  const SfxRect r_browse  = {382, 84, 92, 26};
  const SfxRect r_chk     = {16, 120, 200, 20};
  const SfxRect r_bar     = {16, 152, 458, 20};
  const SfxRect r_extract = {284, 218, 92, 28};
  const SfxRect r_cancel  = {382, 218, 92, 28};
  const SfxRect r_m_edit  = {44, 114, 402, 26};
  const SfxRect r_m_ok    = {266, 154, 86, 28};
  const SfxRect r_m_can   = {360, 154, 86, 28};
  const SfxRect r_ow_btns[5] = {
      {34, 154, 72, 28}, {112, 154, 92, 28}, {210, 154, 72, 28},
      {288, 154, 86, 28}, {380, 154, 80, 28}
  };

  std::string local_dest;
  std::string local_pwd;
  bool local_ow = false;
  bool synced_setup = false;
  bool focus_edit = true;

  auto draw_btn = [&](const SfxRect &r, const char *lbl, unsigned long bg, unsigned long fg, bool enabled) {
    x.XSetForeground(dpy, gc, enabled ? bg : c_bg);
    x.XFillRectangle(dpy, win, gc, r.x, r.y, (unsigned)r.w, (unsigned)r.h);
    x.XSetForeground(dpy, gc, c_border);
    x.XDrawRectangle(dpy, win, gc, r.x, r.y, (unsigned)r.w, (unsigned)r.h);
    x.XSetForeground(dpy, gc, enabled ? fg : c_muted);
    int len = (int)strlen(lbl);
    int tx = r.x + (r.w - len * 7) / 2;
    if (tx < r.x + 4) tx = r.x + 4;
    x.XDrawString(dpy, win, gc, tx, r.y + 19, lbl, len);
  };

  auto draw_text_fit = [&](int tx, int ty, int max_chars, const std::string &s, unsigned long fg) {
    x.XSetForeground(dpy, gc, fg);
    std::string sub = ((int)s.size() > max_chars && max_chars > 3)
                          ? ("..." + s.substr(s.size() - (size_t)(max_chars - 3)))
                          : s;
    x.XDrawString(dpy, win, gc, tx, ty, sub.c_str(), (int)sub.size());
  };

  auto redraw = [&]() {
    g_sfx_gui.lock();
    SfxGuiPhase ph = g_sfx_gui.phase;
    SfxModalKind modal = g_sfx_gui.modal;
    std::string title = g_sfx_gui.title;
    std::string arc = g_sfx_gui.arc_display;
    std::string status = g_sfx_gui.status_text;
    std::string mprompt = g_sfx_gui.modal_prompt;
    if (ph == SFX_GUI_SETUP && !synced_setup) {
      local_dest = g_sfx_gui.dest_dir;
      local_ow = g_sfx_gui.overwrite_all;
      synced_setup = true;
    }
    bool ok = g_sfx_gui.worker_ok;
    uint64_t total = g_sfx_gui.arc_total_bytes;
    uint64_t cur = g_sfx_gui.arc_cur_bytes;
    uint64_t sp = g_sfx_gui.arc_start_pos;
    bool has_sp = g_sfx_gui.has_start_pos;
    g_sfx_gui.unlock();

    x.XSetForeground(dpy, gc, c_bg);
    x.XFillRectangle(dpy, win, gc, 0, 0, WIN_W, WIN_H);

    draw_text_fit(16, 28, 64, title.empty() ? "FreeArc-c Self-Extracting Archive" : title, c_text);
    draw_text_fit(16, 48, 64, "Archive: " + arc, c_muted);
    draw_text_fit(16, 74, 30, "Extract to:", c_text);

    x.XSetForeground(dpy, gc, ph == SFX_GUI_SETUP ? c_white : c_bg);
    x.XFillRectangle(dpy, win, gc, r_edit.x, r_edit.y, (unsigned)r_edit.w, (unsigned)r_edit.h);
    x.XSetForeground(dpy, gc, (ph == SFX_GUI_SETUP && focus_edit) ? c_accent : c_border);
    x.XDrawRectangle(dpy, win, gc, r_edit.x, r_edit.y, (unsigned)r_edit.w, (unsigned)r_edit.h);
    std::string shown_dest = local_dest;
    if (shown_dest.size() > 47) shown_dest = "..." + shown_dest.substr(shown_dest.size() - 44);
    draw_text_fit(r_edit.x + 6, r_edit.y + 18, 48, shown_dest + ((ph == SFX_GUI_SETUP && focus_edit) ? "_" : ""), c_text);

    draw_btn(r_browse, "Browse...", c_btn, c_text, ph == SFX_GUI_SETUP);

    x.XSetForeground(dpy, gc, c_white);
    x.XFillRectangle(dpy, win, gc, r_chk.x, r_chk.y + 3, 14, 14);
    x.XSetForeground(dpy, gc, c_border);
    x.XDrawRectangle(dpy, win, gc, r_chk.x, r_chk.y + 3, 14, 14);
    if (local_ow) {
      x.XSetForeground(dpy, gc, c_accent);
      x.XDrawLine(dpy, win, gc, r_chk.x + 3, r_chk.y + 10, r_chk.x + 6, r_chk.y + 14);
      x.XDrawLine(dpy, win, gc, r_chk.x + 6, r_chk.y + 14, r_chk.x + 12, r_chk.y + 6);
    }
    draw_text_fit(r_chk.x + 22, r_chk.y + 15, 36, "Overwrite existing files",
                  ph == SFX_GUI_SETUP ? c_text : c_muted);

    x.XSetForeground(dpy, gc, c_white);
    x.XFillRectangle(dpy, win, gc, r_bar.x, r_bar.y, (unsigned)r_bar.w, (unsigned)r_bar.h);
    x.XSetForeground(dpy, gc, c_border);
    x.XDrawRectangle(dpy, win, gc, r_bar.x, r_bar.y, (unsigned)r_bar.w, (unsigned)r_bar.h);
    int pct = 0;
    if (ph == SFX_GUI_DONE && ok) {
      pct = 100;
    } else if (ph == SFX_GUI_EXTRACTING && total > 0) {
      uint64_t denom = (has_sp && total > sp) ? (total - sp) : total;
      uint64_t num = (has_sp && cur > sp) ? (cur - sp) : cur;
      if (num > denom) num = denom;
      pct = (denom > 0) ? (int)((num * 100ULL) / denom) : 0;
    }
    if (pct > 0) {
      int fw = ((r_bar.w - 2) * pct) / 100;
      x.XSetForeground(dpy, gc, (ph == SFX_GUI_DONE && !ok) ? c_red : c_accent);
      x.XFillRectangle(dpy, win, gc, r_bar.x + 1, r_bar.y + 1, (unsigned)fw, (unsigned)(r_bar.h - 2));
    }

    unsigned long st_col = c_text;
    if (ph == SFX_GUI_DONE) st_col = ok ? c_green : c_red;
    draw_text_fit(16, 196, 65, status, st_col);

    draw_btn(r_extract, "Extract", c_accent, c_white, ph == SFX_GUI_SETUP);
    draw_btn(r_cancel, ph == SFX_GUI_DONE ? "Close" : "Cancel", c_btn, c_text, true);

    if (modal != SFX_MODAL_NONE) {
      x.XSetForeground(dpy, gc, c_bg);
      x.XFillRectangle(dpy, win, gc, 24, 58, 442, 144);
      x.XSetForeground(dpy, gc, c_accent);
      x.XDrawRectangle(dpy, win, gc, 24, 58, 442, 144);
      x.XDrawRectangle(dpy, win, gc, 25, 59, 440, 142);

      size_t nl = mprompt.find('\n');
      if (nl != std::string::npos) {
        draw_text_fit(40, 82, 58, mprompt.substr(0, nl), c_text);
        draw_text_fit(40, 104, 58, mprompt.substr(nl + 1), c_muted);
      } else {
        draw_text_fit(40, 88, 58, mprompt, c_text);
      }

      if (modal == SFX_MODAL_PASSWORD) {
        x.XSetForeground(dpy, gc, c_white);
        x.XFillRectangle(dpy, win, gc, r_m_edit.x, r_m_edit.y, (unsigned)r_m_edit.w, (unsigned)r_m_edit.h);
        x.XSetForeground(dpy, gc, c_accent);
        x.XDrawRectangle(dpy, win, gc, r_m_edit.x, r_m_edit.y, (unsigned)r_m_edit.w, (unsigned)r_m_edit.h);
        std::string masked(local_pwd.size(), '*');
        masked += "_";
        draw_text_fit(r_m_edit.x + 6, r_m_edit.y + 18, 52, masked, c_text);
        draw_btn(r_m_ok, "OK", c_accent, c_white, true);
        draw_btn(r_m_can, "Cancel", c_btn, c_text, true);
      } else {
        static const char *const kOwLbls[5] = {"Yes", "Yes All", "No", "Skip All", "Cancel"};
        for (int i = 0; i < 5; i++) {
          draw_btn(r_ow_btns[i], kOwLbls[i], i == 0 ? c_accent : c_btn,
                   i == 0 ? c_white : c_text, true);
        }
      }
    }
    x.XFlush(dpy);
  };

  redraw();
  int xfd = x.XConnectionNumber(dpy);
  bool running = true;
  while (running) {
    struct pollfd pfds[2];
    pfds[0].fd = xfd;
    pfds[0].events = POLLIN;
    pfds[0].revents = 0;
    pfds[1].fd = g_sfx_gui.wake_pipe[0];
    pfds[1].events = POLLIN;
    pfds[1].revents = 0;

    if (x.XPending(dpy) == 0) {
      int pr = poll(pfds, 2, 200);
      if (pr < 0 && errno == EINTR) continue;
    }

    if (pfds[1].revents & POLLIN) {
      char drain[64];
      ssize_t r = read(g_sfx_gui.wake_pipe[0], drain, sizeof(drain));
      (void)r;
      redraw();
    }

    while (x.XPending(dpy) > 0) {
      XEvent ev;
      x.XNextEvent(dpy, &ev);
      if (ev.type == Expose && ev.xexpose.count == 0) {
        redraw();
      } else if (ev.type == ClientMessage && (Atom)ev.xclient.data.l[0] == wm_del) {
        g_sfx_gui.lock();
        g_sfx_gui.window_closed = true;
        if (!g_sfx_gui.worker_done) {
          g_sfx_gui.cancel_requested = true;
          g_sfx_gui.setup_accepted = false;
        }
        pthread_cond_broadcast(&g_sfx_gui.cv);
        g_sfx_gui.unlock();
        running = false;
      } else if (ev.type == ButtonPress && ev.xbutton.button == 1) {
        int mx = ev.xbutton.x, my = ev.xbutton.y;
        g_sfx_gui.lock();
        SfxGuiPhase ph = g_sfx_gui.phase;
        SfxModalKind modal = g_sfx_gui.modal;
        bool wdone = g_sfx_gui.worker_done;
        g_sfx_gui.unlock();

        if (modal == SFX_MODAL_PASSWORD) {
          if (sfx_pt_in(r_m_ok, mx, my)) {
            g_sfx_gui.lock();
            g_sfx_gui.modal_input = local_pwd;
            g_sfx_gui.modal_answer = 'y';
            g_sfx_gui.modal_ready = true;
            pthread_cond_broadcast(&g_sfx_gui.cv);
            g_sfx_gui.unlock();
            local_pwd.clear();
          } else if (sfx_pt_in(r_m_can, mx, my)) {
            g_sfx_gui.lock();
            g_sfx_gui.modal_answer = 'q';
            g_sfx_gui.modal_ready = true;
            pthread_cond_broadcast(&g_sfx_gui.cv);
            g_sfx_gui.unlock();
            local_pwd.clear();
          }
          redraw();
        } else if (modal == SFX_MODAL_OVERWRITE) {
          static const int kOwMap[5] = {'y', 'a', 'n', 's', 'q'};
          for (int i = 0; i < 5; i++) {
            if (sfx_pt_in(r_ow_btns[i], mx, my)) {
              g_sfx_gui.lock();
              g_sfx_gui.modal_answer = kOwMap[i];
              g_sfx_gui.modal_ready = true;
              pthread_cond_broadcast(&g_sfx_gui.cv);
              g_sfx_gui.unlock();
              break;
            }
          }
          redraw();
        } else {
          focus_edit = (ph == SFX_GUI_SETUP && sfx_pt_in(r_edit, mx, my));
          if (ph == SFX_GUI_SETUP && sfx_pt_in(r_browse, mx, my)) {
            std::string picked = sfx_x11_browse_dir(local_dest);
            if (!picked.empty()) local_dest = picked;
          } else if (ph == SFX_GUI_SETUP && sfx_pt_in(r_chk, mx, my)) {
            local_ow = !local_ow;
          } else if (ph == SFX_GUI_SETUP && sfx_pt_in(r_extract, mx, my)) {
            g_sfx_gui.lock();
            g_sfx_gui.dest_dir = local_dest;
            g_sfx_gui.overwrite_all = local_ow;
            g_sfx_gui.setup_accepted = true;
            g_sfx_gui.phase = SFX_GUI_EXTRACTING;
            pthread_cond_broadcast(&g_sfx_gui.cv);
            g_sfx_gui.unlock();
          } else if (sfx_pt_in(r_cancel, mx, my)) {
            if (wdone) {
              running = false;
            } else {
              g_sfx_gui.lock();
              g_sfx_gui.cancel_requested = true;
              g_sfx_gui.setup_accepted = false;
              pthread_cond_broadcast(&g_sfx_gui.cv);
              g_sfx_gui.unlock();
              if (ph == SFX_GUI_SETUP) running = false;
            }
          }
          redraw();
        }
      } else if (ev.type == KeyPress) {
        char kbuf[32];
        KeySym ks = NoSymbol;
        int kl = x.XLookupString(&ev.xkey, kbuf, sizeof(kbuf) - 1, &ks, NULL);
        g_sfx_gui.lock();
        SfxGuiPhase ph = g_sfx_gui.phase;
        SfxModalKind modal = g_sfx_gui.modal;
        bool wdone = g_sfx_gui.worker_done;
        g_sfx_gui.unlock();

        if (modal == SFX_MODAL_PASSWORD) {
          if (ks == XK_Return || ks == XK_KP_Enter) {
            g_sfx_gui.lock();
            g_sfx_gui.modal_input = local_pwd;
            g_sfx_gui.modal_answer = 'y';
            g_sfx_gui.modal_ready = true;
            pthread_cond_broadcast(&g_sfx_gui.cv);
            g_sfx_gui.unlock();
            local_pwd.clear();
          } else if (ks == XK_Escape) {
            g_sfx_gui.lock();
            g_sfx_gui.modal_answer = 'q';
            g_sfx_gui.modal_ready = true;
            pthread_cond_broadcast(&g_sfx_gui.cv);
            g_sfx_gui.unlock();
            local_pwd.clear();
          } else if (ks == XK_BackSpace) {
            if (!local_pwd.empty()) local_pwd.resize(local_pwd.size() - 1);
          } else if (kl > 0 && (unsigned char)kbuf[0] >= 32) {
            local_pwd.append(kbuf, (size_t)kl);
          }
          redraw();
        } else if (ph == SFX_GUI_SETUP) {
          if (ks == XK_Return || ks == XK_KP_Enter) {
            g_sfx_gui.lock();
            g_sfx_gui.dest_dir = local_dest;
            g_sfx_gui.overwrite_all = local_ow;
            g_sfx_gui.setup_accepted = true;
            g_sfx_gui.phase = SFX_GUI_EXTRACTING;
            pthread_cond_broadcast(&g_sfx_gui.cv);
            g_sfx_gui.unlock();
          } else if (ks == XK_Escape) {
            g_sfx_gui.lock();
            g_sfx_gui.cancel_requested = true;
            g_sfx_gui.setup_accepted = false;
            pthread_cond_broadcast(&g_sfx_gui.cv);
            g_sfx_gui.unlock();
            running = false;
          } else if (ks == XK_BackSpace && focus_edit) {
            if (!local_dest.empty()) local_dest.resize(local_dest.size() - 1);
          } else if (focus_edit && kl > 0 && (unsigned char)kbuf[0] >= 32) {
            local_dest.append(kbuf, (size_t)kl);
          }
          redraw();
        } else if (wdone && (ks == XK_Return || ks == XK_Escape || ks == XK_KP_Enter)) {
          running = false;
        }
      }
    }
  }

  g_sfx_gui.lock();
  if (!g_sfx_gui.worker_done) {
    g_sfx_gui.window_closed = true;
    g_sfx_gui.cancel_requested = true;
    pthread_cond_broadcast(&g_sfx_gui.cv);
  }
  g_sfx_gui.unlock();
  pthread_join(pth, NULL);

  if (font) x.XFreeFont(dpy, font);
  x.XFreeGC(dpy, gc);
  x.XDestroyWindow(dpy, win);
  x.XCloseDisplay(dpy);
  dlclose(x.lib);
  sfx_gui_wipe_secrets();
  return g_sfx_gui.worker_ok ? EXIT_SUCCESS : FREEARC_EXIT_ERROR;
}
#endif
