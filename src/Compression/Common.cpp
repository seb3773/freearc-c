#include <stdlib.h>
#include <string>
#include <vector>
#ifdef FREEARC_UNIX
#include <sys/resource.h>
#include <sys/wait.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#endif
#ifdef FREEARC_WIN
#include <io.h>
#endif
#include "Common.h"
#include "Compression.h"

// Used in 4x4 only: read entire input buffer before compression begins, allocate output buffer large enough to hold entire compressed output.
// Thread-local: 4x4 sets it for its own reader thread and for each of its worker threads, so that
// independent solid blocks compressed concurrently in other threads are never affected.
FA_THREAD_LOCAL int compress_all_at_once = 0;

// Number of worker threads used by the enclosing 4x4 instance (0 outside 4x4).
FA_THREAD_LOCAL int compress_4x4_workers = 0;

// Per-block worker thread budget assigned by ExtractDirBlockParallel (0 = auto/GetCompressionThreads()).
FA_THREAD_LOCAL int decompress_block_threads = 0;

// Set by the archiver in -nobitexact mode: codecs may then trade bit-exact parity with legacy
// FreeArc for encoding speed (the produced streams stay decodable by any FreeArc unarc).
int nobitexact_speed_mode = 0;

// Для обработки ошибок во вложенных процедурах - longjmp сигнализирует процедуре верхнего уровня о произошедшей ошибке
#ifdef FREEARC_DLL
FA_THREAD_LOCAL int jmpready = FALSE;
FA_THREAD_LOCAL jmp_buf jumper;
#else
FA_THREAD_LOCAL int jmpready = FALSE;
FA_THREAD_LOCAL jmp_buf jumper;
#endif

#ifndef FREEARC_STANDALONE_TORNADO

// ****************************************************************************
// MEMORY ALLOCATION **********************************************************
// ****************************************************************************

// #define _SZ_ALLOC_DEBUG
/* use _SZ_ALLOC_DEBUG to debug alloc/free operations */
#ifdef _SZ_ALLOC_DEBUG
#include <stdio.h>
int g_allocCount = 0;
int g_allocCountMid = 0;
int g_allocCountBig = 0;
#define alloc_debug_printf(x) fprintf x
#else
#define alloc_debug_printf(x)
#endif

void *MyAlloc(size_t size) throw()
{
  if (size == 0)
    return 0;
  alloc_debug_printf((stderr, "\nAlloc %10d bytes; count = %10d", size, g_allocCount++));
  return ::malloc(size);
}

void MyFree(void *address) throw()
{
  if (address != 0)
    alloc_debug_printf((stderr, "\nFree; count = %10d", --g_allocCount));

  ::free(address);
}

#ifdef FREEARC_WIN

void *MidAlloc(size_t size) throw()
{
  if (size == 0)
    return 0;
  alloc_debug_printf((stderr, "\nAlloc_Mid %10d bytes;  count = %10d", size, g_allocCountMid++));
  return ::VirtualAlloc(0, size, MEM_COMMIT, PAGE_READWRITE);
}

void MidFree(void *address) throw()
{
  if (address == 0)
    return;
  if (address != 0)
  alloc_debug_printf((stderr, "\nFree_Mid; count = %10d", --g_allocCountMid));
  ::VirtualFree(address, 0, MEM_RELEASE);
}

static SIZE_T g_LargePageSize =
    #ifdef _WIN64
    (1 << 21);
    #else
    (1 << 22);
    #endif

typedef SIZE_T (WINAPI *GetLargePageMinimumP)();

int SetLargePageSize()
{
  GetLargePageMinimumP largePageMinimum = (GetLargePageMinimumP)
        ::GetProcAddress(::GetModuleHandle(TEXT("kernel32.dll")), "GetLargePageMinimum");
  if (largePageMinimum == 0)
    return FALSE;
  SIZE_T size = largePageMinimum();
  if (size == 0 || (size & (size - 1)) != 0)
    return FALSE;
  g_LargePageSize = size;
  return TRUE;
}


void *BigAlloc(size_t size) throw()
{
  if (size == 0)
    return 0;
  alloc_debug_printf((stderr, "\nAlloc_Big %10d bytes;  count = %10d", size, g_allocCountBig++));

  if (size > 256*kb)
  {
    void *res = ::VirtualAlloc(0, (size + g_LargePageSize - 1) & (~(g_LargePageSize - 1)),
        MEM_COMMIT | MEM_4MB_PAGES | MEM_TOP_DOWN, PAGE_READWRITE);
    if (res != 0)
      return res;
  }
  return ::VirtualAlloc(0, size, MEM_COMMIT | MEM_TOP_DOWN, PAGE_READWRITE);
}

void BigFree(void *address) throw()
{
  if (address == 0)
    return;
  alloc_debug_printf((stderr, "\nFree_Big; count = %10d", --g_allocCountBig));

  ::VirtualFree(address, 0, MEM_RELEASE);
}

#endif


// ****************************************************************************
// Функции парсинга и арифметики **********************************************
// ****************************************************************************

// Копирует строчку from в to, но не более len символов
void strncopy( char *to, char *from, int len ) {
  if (!to || len <= 0) return;
  if (!from) { *to = '\0'; return; }
  for (int i = len; --i && *from; )     *to++ = *from++;
  *to = '\0';
}

// Разбить строку str на подстроки, разделённые символом splitter.
// Результат - в строке str splitter заменяется на '\0'
//   и массив result заполняется ссылками на выделенные в str подстроки + NULL (аналогично argv)
// Возвращает число найденных подстрок
int split (char *str, char splitter, char **result_base, int result_size)
{
  if (!result_base || result_size <= 0) return 0;
  char **result      = result_base;
  char **result_last = result_base+result_size-1;
  *result++ = str;
  while (*str && result < result_last)
  {
    while (*str && *str!=splitter) str++;
    if (*str) {
      *str++ = '\0';
      *result++ = str;
    }
  }
  *result = NULL;
  return result-result_base;
}

// Заменяет в строке original все вхождения from на to,
// возвращая вновь выделенную new строку и освобождая оригинал, если была хоть одна замена
char *subst (char *original, char *from, char *to)
{
  if (!original || !from || !*from) return original;
  bool owned = false;
  while(1) {
    char *p = strstr (original, from);
    if (!p) {
      if (!owned) return original;
      return original;
    }
    size_t nlen = strlen(original)+strlen(to)-strlen(from)+1;
    char *newstr = (char*) malloc(nlen);
    if (!newstr) return original;
    memcpy (newstr, original, p-original);
    strcpy (newstr+(p-original), to);
    strcat (newstr+(p-original), p+strlen(from));
    free (original);
    original = newstr;
    owned = true;
  }
}

// Пропускает пробелы в начале строки и убирает их в конце, модифицируя строку
char *trim_spaces(char *s)
{
  if (!s) return s;
  while(isspace((unsigned char)*s)) s++;
  if (*s == '\0') return s;
  char *last = &last_char(s);
  while(last>=s && isspace((unsigned char)*last))  *last-- = '\0';
  return s;
}

// Replace from:how_many substring and put result in new allocated area
char *str_replace_n (char *orig, char *from, int how_many, char *to)
{
  char *result = new char [strlen(orig) + strlen(to) - how_many + 1], *p=result;
  memcpy(p, orig, from-orig); p += from-orig;
  strcpy(p, to);
  strcat(p, from+how_many);
  return result;
}

// Replace substring and put result in new allocated area
char *str_replace (char *orig, char *from, char *to)
{
  char *p = strstr(orig, from);
  if (p)  return str_replace_n (orig, p, strlen(from), to);
  else    return strdup_msg (orig);
}

#endif // !FREEARC_STANDALONE_TORNADO

// If the string param contains an integer, return it - otherwise set error=1
MemSize parseInt (char *param, int *error)
{
  uint64 n=0;
  char c = *param=='='? *++param : *param;
  if (c<'0' || c>'9') {*error=1; return 0;}
  while (c>='0' && c<='9') {
    uint64 digit = (uint64)(c - '0');
    if (n > ((uint64)(MemSize)-1 - digit) / 10) {*error=1; return 0;}
    n = n*10 + digit;
    c = *++param;
  }
  if (c!='\0') {*error=1; return 0;}
  return (MemSize)n;
}

// Similar to parseInt, but the string param can contain a suffix b/k/m/g/^, representing units of memory, or in the case of '^' (default), the relevant power of 2
MemSize parseMem (char *param, int *error)
{
  uint64 n=0;
  char c = *param=='='? *++param : *param;
  if (c<'0' || c>'9') {*error=1; return 0;}
  while (c>='0' && c<='9') {
    uint64 digit = (uint64)(c - '0');
    if (n > (UINT64_MAX - digit) / 10) {*error=1; return 0;}
    n = n*10 + digit;
    c = *++param;
  }
  uint64 val = 0;
  switch (c)
  {
    case 'b':  val = n; break;
    case 'k':  if (n > ((uint64)(MemSize)-1) / kb) {*error=1; return 0;} val = n*kb; break;
    case 'm':  if (n > ((uint64)(MemSize)-1) / mb) {*error=1; return 0;} val = n*mb; break;
    case 'g':  if (n > ((uint64)(MemSize)-1) / gb) {*error=1; return 0;} val = n*gb; break;
    case '^':
    case '\0': if (n >= 32) {*error=1; return 0;} val = (uint64)1u << n; break;
    default:   *error=1; return 0;
  }
  if (val > (uint64)(MemSize)-1) {*error=1; return 0;}
  return (MemSize)val;
}

// Returns a string with the amount of memory
void showMem (MemSize mem, char *result)
{
       if (mem%gb==0) sprintf (result, "%ugb", mem/gb);
  else if (mem%mb==0) sprintf (result, "%umb", mem/mb);
  else if (mem%kb==0) sprintf (result, "%ukb", mem/kb);
  else                sprintf (result, "%ub",  mem);
}

MemSize rounddown_mem (MemSize n)
{
         if (n < 32*kb) return n;
    else if (n < 32*mb) return roundDown (n, 1*kb);
    else                return roundDown (n, 1*mb);
}


// ****************************************************************************
// Windows charset conversion routines ****************************************
// ****************************************************************************

#ifdef FREEARC_WIN
// Converts UTF-8 string to UTF-16
WCHAR *utf8_to_utf16 (const char *utf8, WCHAR *_utf16)
{
  WCHAR *utf16 = _utf16;
  do {
    BYTE c = utf8[0];   UINT c32;
         if (c<=0x7F)   c32 = c;
    else if (c<=0xBF)   c32 = '?';
    else if (c<=0xDF)   c32 = ((c&0x1F) << 6) +  (utf8[1]&0x3F),  utf8++;
    else if (c<=0xEF)   c32 = ((c&0x0F) <<12) + ((utf8[1]&0x3F) << 6) +  (utf8[2]&0x3F),  utf8+=2;
    else                c32 = ((c&0x0F) <<18) + ((utf8[1]&0x3F) <<12) + ((utf8[2]&0x3F) << 6) + (utf8[3]&0x3F),  utf8+=3;

    // Now c32 represents full 32-bit Unicode char
    if (c32 <= 0xFFFF)  *utf16++ = c32;
    else                c32-=0x10000, *utf16++ = c32/0x400 + 0xd800, *utf16++ = c32%0x400 + 0xdc00;

  } while (*utf8++);
  return _utf16;
}

// Converts UTF-16 string to UTF-8
char *utf16_to_utf8 (const WCHAR *utf16, char *_utf8)
{
  char *utf8 = _utf8;
  do {
    UINT c = utf16[0];
    if (0xd800<=c && c<=0xdbff && 0xdc00<=utf16[1] && utf16[1]<=0xdfff)
      c = (c - 0xd800)*0x400 + (UINT)(*++utf16 - 0xdc00) + 0x10000;

    // Now c represents full 32-bit Unicode char
         if (c<=0x7F)   *utf8++ = c;
    else if (c<=0x07FF) *utf8++ = 0xC0|(c>> 6)&0x1F,  *utf8++ = 0x80|(c>> 0)&0x3F;
    else if (c<=0xFFFF) *utf8++ = 0xE0|(c>>12)&0x0F,  *utf8++ = 0x80|(c>> 6)&0x3F,  *utf8++ = 0x80|(c>> 0)&0x3F;
    else                *utf8++ = 0xF0|(c>>18)&0x0F,  *utf8++ = 0x80|(c>>12)&0x3F,  *utf8++ = 0x80|(c>> 6)&0x3F,  *utf8++ = 0x80|(c>> 0)&0x3F;

  } while (*utf16++);
  return _utf8;
}

// Converts UTF-8 string to OEM
char *utf8_to_oem (const char *utf8, char *oem)
{
  WCHAR *utf16 = (WCHAR*) malloc(MY_FILENAME_MAX*4);
  utf8_to_utf16 (utf8, utf16);
  CharToOemW (utf16, oem);
  free (utf16);
  return oem;
}

// Converts OEM string to UTF-8
char *oem_to_utf8 (const char  *oem, char *utf8)
{
  WCHAR *utf16 = (WCHAR*) malloc(MY_FILENAME_MAX*4);
  OemToCharW (oem, utf16);
  utf16_to_utf8 (utf16, utf8);
  free (utf16);
  return utf8;
}
#endif


//*****************************************************************************
// File/system operations *****************************************************
//*****************************************************************************

// Directory for temporary files
static char *TempDir = 0;
static bool TempDirExplicit = false;

#ifdef FREEARC_WIN
static volatile LONG g_temp_dir_cs_init = 0;
static CRITICAL_SECTION g_temp_dir_cs;
static void ensure_temp_dir_cs() {
  if (InterlockedCompareExchange(&g_temp_dir_cs_init, 0, 0) != 2) {
    if (InterlockedCompareExchange(&g_temp_dir_cs_init, 1, 0) == 0) {
      InitializeCriticalSection(&g_temp_dir_cs);
      InterlockedExchange(&g_temp_dir_cs_init, 2);
    } else {
      while (InterlockedCompareExchange(&g_temp_dir_cs_init, 0, 0) != 2) {
        Sleep(0);
      }
    }
  }
}
struct TempDirLock {
  TempDirLock()  { ensure_temp_dir_cs(); EnterCriticalSection(&g_temp_dir_cs); }
  ~TempDirLock() { LeaveCriticalSection(&g_temp_dir_cs); }
};
#else
static pthread_mutex_t g_temp_dir_mtx = PTHREAD_MUTEX_INITIALIZER;
struct TempDirLock {
  TempDirLock()  { pthread_mutex_lock(&g_temp_dir_mtx); }
  ~TempDirLock() { pthread_mutex_unlock(&g_temp_dir_mtx); }
};
#endif

// Set temporary files directory
void SetTempDir (const CFILENAME dir)
{
  TempDirLock lock;
  if (dir && TempDir && strcmp(dir,TempDir)==0) {
    TempDirExplicit = (*dir != '\0');
    return;  // the same string
  }
  if (TempDir) { free(TempDir); TempDir = NULL; }
  TempDirExplicit = false;
  if (dir && *dir)
  {
    TempDir = strdup(dir);
    TempDirExplicit = (TempDir != NULL);
  }
}

// Return last value set or OS-default temporary directory
CFILENAME GetTempDir (void)
{
  static FA_THREAD_LOCAL char tls_temp_dir[MY_FILENAME_MAX];
  TempDirLock lock;
  if (!TempDir)
  {
#ifdef FREEARC_WIN
    char *tmp = (char*) malloc_msg();
    GetTempPathA(MY_FILENAME_MAX, tmp);
    char *shrunk = (char*) realloc (tmp, (strlen(tmp)+1));
    TempDir = shrunk ? shrunk : tmp;
#else
    const char *env_tmp = getenv("TMPDIR");
    if (!env_tmp || !*env_tmp) env_tmp = getenv("TEMP");
    if (!env_tmp || !*env_tmp) env_tmp = getenv("TMP");
    if (!env_tmp || !*env_tmp) env_tmp = "/tmp";
    TempDir = strdup_msg((char*)env_tmp);
#endif
  }
  snprintf(tls_temp_dir, sizeof(tls_temp_dir), "%s", TempDir ? TempDir : "");
  return tls_temp_dir;
}

// Return explicitly configured -w temp directory, or NULL when unset
CFILENAME GetExplicitTempDir (void)
{
  static FA_THREAD_LOCAL char tls_exp_temp_dir[MY_FILENAME_MAX];
  TempDirLock lock;
  if (!(TempDirExplicit && TempDir && *TempDir))
    return NULL;
  snprintf(tls_exp_temp_dir, sizeof(tls_exp_temp_dir), "%s", TempDir);
  return tls_exp_temp_dir;
}


// Thread-safe storage for active arc.ini directory and module/executable directory
// so relative external compressors (e.g. lolz, xtool) placed next to arc.ini or unarc.dll
// resolve even when RunCommand executes inside an isolated temp directory.
static std::string g_ext_ini_dir;
static std::string g_ext_exe_dir;

#ifdef FREEARC_WIN
static volatile LONG g_ext_dir_cs_init = 0;
static CRITICAL_SECTION g_ext_dir_cs;
static void ensure_ext_dir_cs() {
  if (InterlockedCompareExchange(&g_ext_dir_cs_init, 0, 0) != 2) {
    if (InterlockedCompareExchange(&g_ext_dir_cs_init, 1, 0) == 0) {
      InitializeCriticalSection(&g_ext_dir_cs);
      InterlockedExchange(&g_ext_dir_cs_init, 2);
    } else {
      while (InterlockedCompareExchange(&g_ext_dir_cs_init, 0, 0) != 2) {
        Sleep(0);
      }
    }
  }
}
struct ExtDirLock {
  ExtDirLock() { ensure_ext_dir_cs(); EnterCriticalSection(&g_ext_dir_cs); }
  ~ExtDirLock() { LeaveCriticalSection(&g_ext_dir_cs); }
};
#else
static pthread_mutex_t g_ext_dir_mtx = PTHREAD_MUTEX_INITIALIZER;
struct ExtDirLock {
  ExtDirLock() { pthread_mutex_lock(&g_ext_dir_mtx); }
  ~ExtDirLock() { pthread_mutex_unlock(&g_ext_dir_mtx); }
};
#endif

extern "C" void SetClsSearchDirs(const char *ini_dir, const char *exe_dir);

void SetExternalToolDirs (const char *ini_dir, const char *exe_dir)
{
  {
    ExtDirLock lock;
    if (ini_dir)
      g_ext_ini_dir = ini_dir;
    if (exe_dir && *exe_dir)
      g_ext_exe_dir = exe_dir;
  }
  SetClsSearchDirs (ini_dir, exe_dir);
}

static bool ext_is_abs_path(const std::string &p)
{
  if (p.empty()) return false;
#ifdef FREEARC_WIN
  if (p[0] == '\\' || p[0] == '/') return true;
  if (p.size() >= 2 && isalpha((unsigned char)p[0]) && p[1] == ':') return true;
  return false;
#else
  return p[0] == '/';
#endif
}

static std::string ext_join_dir(const std::string &dir, const std::string &rel)
{
  if (dir.empty()) return rel;
  char last = dir[dir.size() - 1];
  if (last == '/' || last == '\\') return dir + rel;
  return dir + STR_PATH_DELIMITER + rel;
}

#ifdef FREEARC_WIN
static std::wstring ext_to_wide(const std::string &s)
{
  if (s.empty()) return std::wstring();
  int len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.c_str(), -1, NULL, 0);
  UINT cp = CP_UTF8;
  DWORD flags = MB_ERR_INVALID_CHARS;
  if (len <= 0) {
    cp = CP_ACP;
    flags = 0;
    len = MultiByteToWideChar(cp, flags, s.c_str(), -1, NULL, 0);
  }
  if (len <= 0) return std::wstring();
  std::wstring out((size_t)len, L'\0');
  if (MultiByteToWideChar(cp, flags, s.c_str(), -1, &out[0], len) <= 0)
    return std::wstring();
  if (!out.empty() && out.back() == L'\0') out.pop_back();
  return out;
}

static bool ext_file_exists_win(const std::string &path)
{
  std::wstring w = ext_to_wide(path);
  if (w.empty()) return false;
  DWORD attr = GetFileAttributesW(w.c_str());
  return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}
#else
static bool ext_file_exec_unix(const std::string &path)
{
  return file_exists((CFILENAME)path.c_str()) && !dir_exists(path.c_str()) &&
         ::access(path.c_str(), X_OK) == 0;
}

static std::string ext_shell_quote_unix(const std::string &s)
{
  std::string out = "'";
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] == '\'')
      out += "'\\''";
    else
      out += s[i];
  }
  out += "'";
  return out;
}
#endif

static std::string resolve_external_command(const char *command, const char *curdir)
{
  if (!command) return "";
  const char *p = command;
  while (*p == ' ' || *p == '\t') p++;
  if (!*p) return "";

  std::string exe;
  const char *rest = p;
  if (*p == '"') {
    const char *q = strchr(p + 1, '"');
    if (q) {
      exe.assign(p + 1, q - (p + 1));
      rest = q + 1;
    } else {
      exe = p + 1;
      rest = p + strlen(p);
    }
#ifndef FREEARC_WIN
  } else if (*p == '\'') {
    const char *q = strchr(p + 1, '\'');
    if (q) {
      exe.assign(p + 1, q - (p + 1));
      rest = q + 1;
    } else {
      exe = p + 1;
      rest = p + strlen(p);
    }
#endif
  } else {
    const char *sp = p;
    while (*sp && *sp != ' ' && *sp != '\t') sp++;
    exe.assign(p, sp - p);
    rest = sp;
  }

  if (exe.empty() || ext_is_abs_path(exe))
    return std::string(p);

  std::vector<std::string> dirs;
  {
    ExtDirLock lock;
    if (!g_ext_ini_dir.empty()) dirs.push_back(g_ext_ini_dir);
    if (!g_ext_exe_dir.empty() && g_ext_exe_dir != g_ext_ini_dir)
      dirs.push_back(g_ext_exe_dir);
  }
  if (curdir && *curdir) {
    std::string cd(curdir);
    bool dup = false;
    for (size_t i = 0; i < dirs.size(); i++) {
      if (dirs[i] == cd) { dup = true; break; }
    }
    if (!dup) dirs.push_back(cd);
  }

  for (size_t i = 0; i < dirs.size(); i++) {
    std::string cand = ext_join_dir(dirs[i], exe);
#ifdef FREEARC_WIN
    std::string found;
    if (ext_file_exists_win(cand)) {
      found = cand;
    } else {
      size_t sl = cand.find_last_of("/\\");
      std::string base = (sl == std::string::npos) ? cand : cand.substr(sl + 1);
      bool has_win_ext = false;
      size_t dot = base.find_last_of('.');
      if (dot != std::string::npos) {
        std::string ext = base.substr(dot);
        for (size_t k = 0; k < ext.size(); k++)
          ext[k] = (char)tolower((unsigned char)ext[k]);
        if (ext == ".exe" || ext == ".bat" || ext == ".cmd" || ext == ".com")
          has_win_ext = true;
      }
      if (!has_win_ext && ext_file_exists_win(cand + ".exe"))
        found = cand + ".exe";
    }
    if (!found.empty())
      return std::string("\"") + found + "\"" + rest;
#else
    if (ext_file_exec_unix(cand))
      return ext_shell_quote_unix(cand) + rest;
#endif
  }

  return std::string(p);
}

#ifdef FREEARC_WIN
#include <sys/utime.h>

bool SetFileDateTimeHandle (int fd, time_t mtime)
{
  if (fd < 0 || mtime < 0) return false;
  intptr_t osfh = _get_osfhandle (fd);
  if (osfh == -1) return false;
  uint64 win_t = (uint64)mtime * 10000000ULL + 116444736000000000ULL;
  FILETIME ft;
  ft.dwLowDateTime  = (DWORD)(win_t & 0xFFFFFFFFULL);
  ft.dwHighDateTime = (DWORD)(win_t >> 32);
  return SetFileTime ((HANDLE)osfh, NULL, NULL, &ft) != 0;
}

void SetFileDateTime (const CFILENAME Filename, time_t mtime)
{
  WinUtf16Buf wname (Filename);
  struct _stat64 st;
  _wstat64 (wname, &st);
  struct _utimbuf times;
  times.actime  = st.st_atime;
  times.modtime = mtime;
  _wutime (wname, &times);
}

// Launch a Windows child process, suppressing spurious console windows when
// the caller itself has no attached console (e.g. GUI hosts loading unarc.dll).
static BOOL run_win_process_w (LPCWSTR app, LPWSTR cmd, LPCWSTR curdir,
                               int wait_finish, DWORD *exit_code)
{
  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  ZeroMemory (&si, sizeof(si));
  si.cb = sizeof(si);
  ZeroMemory (&pi, sizeof(pi));

  DWORD flags = (GetConsoleWindow () == NULL) ? CREATE_NO_WINDOW : 0;
  BOOL process_created = CreateProcessW (app, cmd, NULL, NULL, FALSE, flags,
                                         NULL, curdir, &si, &pi);
  if (!process_created) {
    if (exit_code) {
      DWORD err = GetLastError ();
      *exit_code = err ? err : 1;
    }
    return FALSE;
  }

  DWORD code = 0;
  if (wait_finish) {
    WaitForSingleObject (pi.hProcess, INFINITE);
    GetExitCodeProcess  (pi.hProcess, &code);
  }
  CloseHandle (pi.hProcess);
  CloseHandle (pi.hThread);
  if (exit_code)
    *exit_code = code;
  return TRUE;
}

// Execute program `filename` in the directory `curdir` optionally waiting until it finished
void RunProgram (const CFILENAME filename, const CFILENAME curdir, int wait_finish)
{
  std::wstring wfile = filename ? ext_to_wide(filename) : std::wstring();
  std::wstring wdir  = curdir   ? ext_to_wide(curdir)   : std::wstring();
  run_win_process_w (filename ? wfile.c_str() : NULL, NULL,
                     wdir.empty() ? NULL : wdir.c_str(), wait_finish, NULL);
}

// Execute `command` in the directory `curdir` optionally waiting until it finished
int RunCommand (const CFILENAME command, const CFILENAME curdir, int wait_finish)
{
  if (!command)
    return 1;
  std::string resolved = resolve_external_command(command, curdir);
  std::wstring wcmd = ext_to_wide(resolved);
  if (wcmd.empty())
    return 1;
  std::vector<WCHAR> cmd_buf(wcmd.begin(), wcmd.end());
  cmd_buf.push_back(L'\0');
  std::wstring wdir = (curdir && *curdir) ? ext_to_wide(curdir) : std::wstring();
  DWORD ExitCode = 0;
  run_win_process_w (NULL, &cmd_buf[0],
                     wdir.empty() ? NULL : wdir.c_str(), wait_finish, &ExitCode);
  return (int)ExitCode;
}

#ifndef FREEARC_SFX_MINI
struct WinStdioRing {
  CRITICAL_SECTION cs;
  HANDLE data_ev;
  HANDLE space_ev;
  HANDLE wake_ev;
  HANDLE pipe;
  BYTE   buf[262144];
  size_t head;
  size_t count;
  bool   eof;
  bool   err;
  bool   stop;
};

static void win_ring_init (WinStdioRing *r, HANDLE pipe, HANDLE wake_ev)
{
  InitializeCriticalSection (&r->cs);
  r->data_ev  = CreateEventW (NULL, FALSE, FALSE, NULL);
  r->space_ev = CreateEventW (NULL, FALSE, FALSE, NULL);
  r->wake_ev  = wake_ev;
  r->pipe     = pipe;
  r->head     = 0;
  r->count    = 0;
  r->eof      = false;
  r->err      = false;
  r->stop     = false;
}

static void win_ring_destroy (WinStdioRing *r)
{
  if (r->pipe != INVALID_HANDLE_VALUE) CloseHandle (r->pipe);
  if (r->data_ev)  CloseHandle (r->data_ev);
  if (r->space_ev) CloseHandle (r->space_ev);
  DeleteCriticalSection (&r->cs);
}

static DWORD WINAPI win_stdin_thread (LPVOID param)
{
  WinStdioRing *r = (WinStdioRing *)param;
  BYTE tmp[65536];
  for (;;) {
    EnterCriticalSection (&r->cs);
    while (r->count == 0 && !r->eof && !r->stop) {
      LeaveCriticalSection (&r->cs);
      WaitForSingleObject (r->data_ev, 50);
      EnterCriticalSection (&r->cs);
    }
    if (r->stop || (r->count == 0 && r->eof)) {
      LeaveCriticalSection (&r->cs);
      break;
    }
    size_t take = r->count < sizeof(tmp) ? r->count : sizeof(tmp);
    size_t first = sizeof(r->buf) - r->head;
    if (first > take) first = take;
    memcpy (tmp, r->buf + r->head, first);
    if (take > first) memcpy (tmp + first, r->buf, take - first);
    r->head = (r->head + take) % sizeof(r->buf);
    r->count -= take;
    LeaveCriticalSection (&r->cs);
    SetEvent (r->space_ev);
    SetEvent (r->wake_ev);

    size_t pos = 0;
    while (pos < take) {
      DWORD written = 0;
      if (!WriteFile (r->pipe, tmp + pos, (DWORD)(take - pos), &written, NULL) || written == 0) {
        EnterCriticalSection (&r->cs);
        r->err = true;
        LeaveCriticalSection (&r->cs);
        SetEvent (r->wake_ev);
        goto done;
      }
      pos += written;
    }
  }
done:
  CloseHandle (r->pipe);
  r->pipe = INVALID_HANDLE_VALUE;
  SetEvent (r->wake_ev);
  return 0;
}

static DWORD WINAPI win_stdout_thread (LPVOID param)
{
  WinStdioRing *r = (WinStdioRing *)param;
  BYTE tmp[65536];
  for (;;) {
    DWORD got = 0;
    if (!ReadFile (r->pipe, tmp, (DWORD)sizeof(tmp), &got, NULL) || got == 0) {
      EnterCriticalSection (&r->cs);
      r->eof = true;
      LeaveCriticalSection (&r->cs);
      SetEvent (r->wake_ev);
      break;
    }
    size_t pos = 0;
    while (pos < got) {
      EnterCriticalSection (&r->cs);
      while (r->count == sizeof(r->buf) && !r->stop) {
        LeaveCriticalSection (&r->cs);
        WaitForSingleObject (r->space_ev, 50);
        EnterCriticalSection (&r->cs);
      }
      if (r->stop) {
        LeaveCriticalSection (&r->cs);
        goto done;
      }
      size_t free_sz = sizeof(r->buf) - r->count;
      size_t take = (got - pos) < free_sz ? (got - pos) : free_sz;
      size_t tail = (r->head + r->count) % sizeof(r->buf);
      size_t first = sizeof(r->buf) - tail;
      if (first > take) first = take;
      memcpy (r->buf + tail, tmp + pos, first);
      if (take > first) memcpy (r->buf, tmp + pos + first, take - first);
      r->count += take;
      pos += take;
      LeaveCriticalSection (&r->cs);
      SetEvent (r->data_ev);
      SetEvent (r->wake_ev);
    }
  }
done:
  CloseHandle (r->pipe);
  r->pipe = INVALID_HANDLE_VALUE;
  SetEvent (r->wake_ev);
  return 0;
}

int RunCommandStdio (const CFILENAME command, const CFILENAME curdir,
                     STDIO_READ_CB read_cb, STDIO_WRITE_CB write_cb,
                     void *ctx, int *io_err)
{
  if (io_err) *io_err = 0;
  if (!command) return 1;
  std::string resolved = resolve_external_command (command, curdir);
  std::wstring wcmd = ext_to_wide (resolved);
  if (wcmd.empty()) return 1;
  std::vector<WCHAR> cmd_buf (wcmd.begin(), wcmd.end());
  cmd_buf.push_back (L'\0');
  std::wstring wdir = (curdir && *curdir) ? ext_to_wide (curdir) : std::wstring();

  SECURITY_ATTRIBUTES sa;
  ZeroMemory (&sa, sizeof(sa));
  sa.nLength = sizeof(sa);
  sa.bInheritHandle = TRUE;

  HANDLE in_rd = INVALID_HANDLE_VALUE, in_wr = INVALID_HANDLE_VALUE;
  HANDLE out_rd = INVALID_HANDLE_VALUE, out_wr = INVALID_HANDLE_VALUE;
  if (read_cb) {
    if (!CreatePipe (&in_rd, &in_wr, &sa, 0)) return 1;
    SetHandleInformation (in_wr, HANDLE_FLAG_INHERIT, 0);
  }
  if (write_cb) {
    if (!CreatePipe (&out_rd, &out_wr, &sa, 0)) {
      if (in_rd != INVALID_HANDLE_VALUE) CloseHandle (in_rd);
      if (in_wr != INVALID_HANDLE_VALUE) CloseHandle (in_wr);
      return 1;
    }
    SetHandleInformation (out_rd, HANDLE_FLAG_INHERIT, 0);
  }

  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  ZeroMemory (&si, sizeof(si));
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput  = read_cb  ? in_rd  : GetStdHandle (STD_INPUT_HANDLE);
  si.hStdOutput = write_cb ? out_wr : GetStdHandle (STD_OUTPUT_HANDLE);
  si.hStdError  = GetStdHandle (STD_ERROR_HANDLE);
  ZeroMemory (&pi, sizeof(pi));

  DWORD flags = (GetConsoleWindow () == NULL) ? CREATE_NO_WINDOW : 0;
  BOOL ok = CreateProcessW (NULL, &cmd_buf[0], NULL, NULL, TRUE, flags,
                            NULL, wdir.empty() ? NULL : wdir.c_str(), &si, &pi);
  if (in_rd  != INVALID_HANDLE_VALUE) CloseHandle (in_rd);
  if (out_wr != INVALID_HANDLE_VALUE) CloseHandle (out_wr);
  if (!ok) {
    DWORD err = GetLastError ();
    if (in_wr  != INVALID_HANDLE_VALUE) CloseHandle (in_wr);
    if (out_rd != INVALID_HANDLE_VALUE) CloseHandle (out_rd);
    return err ? (int)err : 1;
  }

  HANDLE wake_ev = CreateEventW (NULL, FALSE, FALSE, NULL);
  WinStdioRing in_ring, out_ring;
  HANDLE h_in_thr = NULL, h_out_thr = NULL;
  bool thr_fail = (wake_ev == NULL);
  if (!thr_fail && read_cb) {
    win_ring_init (&in_ring, in_wr, wake_ev);
    in_wr = INVALID_HANDLE_VALUE;
    h_in_thr = CreateThread (NULL, 0, win_stdin_thread, &in_ring, 0, NULL);
    if (!h_in_thr) {
      win_ring_destroy (&in_ring);
      thr_fail = true;
    }
  }
  if (!thr_fail && write_cb) {
    win_ring_init (&out_ring, out_rd, wake_ev);
    out_rd = INVALID_HANDLE_VALUE;
    h_out_thr = CreateThread (NULL, 0, win_stdout_thread, &out_ring, 0, NULL);
    if (!h_out_thr) {
      win_ring_destroy (&out_ring);
      thr_fail = true;
    }
  }
  if (thr_fail) {
    TerminateProcess (pi.hProcess, 1);
    if (read_cb && h_in_thr) {
      EnterCriticalSection (&in_ring.cs); in_ring.stop = true; LeaveCriticalSection (&in_ring.cs);
      SetEvent (in_ring.data_ev);
      WaitForSingleObject (h_in_thr, INFINITE); CloseHandle (h_in_thr); win_ring_destroy (&in_ring);
    }
    if (write_cb && h_out_thr) {
      EnterCriticalSection (&out_ring.cs); out_ring.stop = true; LeaveCriticalSection (&out_ring.cs);
      SetEvent (out_ring.space_ev);
      WaitForSingleObject (h_out_thr, INFINITE); CloseHandle (h_out_thr); win_ring_destroy (&out_ring);
    }
    if (in_wr  != INVALID_HANDLE_VALUE) CloseHandle (in_wr);
    if (out_rd != INVALID_HANDLE_VALUE) CloseHandle (out_rd);
    if (wake_ev) CloseHandle (wake_ev);
    WaitForSingleObject (pi.hProcess, INFINITE);
    CloseHandle (pi.hProcess);
    CloseHandle (pi.hThread);
    return 1;
  }

  BYTE tmp[65536];
  bool in_done  = !read_cb;
  bool out_done = !write_cb;
  int  cb_err   = 0;

  while ((!in_done || !out_done) && !cb_err) {
    bool moved = false;
    if (!out_done) {
      size_t take = 0;
      bool eof = false;
      EnterCriticalSection (&out_ring.cs);
      if (out_ring.count > 0) {
        take = out_ring.count < sizeof(tmp) ? out_ring.count : sizeof(tmp);
        size_t first = sizeof(out_ring.buf) - out_ring.head;
        if (first > take) first = take;
        memcpy (tmp, out_ring.buf + out_ring.head, first);
        if (take > first) memcpy (tmp + first, out_ring.buf, take - first);
        out_ring.head = (out_ring.head + take) % sizeof(out_ring.buf);
        out_ring.count -= take;
      } else if (out_ring.eof) {
        eof = true;
      }
      LeaveCriticalSection (&out_ring.cs);
      if (take > 0) {
        moved = true;
        SetEvent (out_ring.space_ev);
        int wrc = write_cb (ctx, tmp, (int)take);
        if (wrc < 0) { cb_err = wrc; break; }
      } else if (eof) {
        out_done = true;
        moved = true;
      }
    }
    if (!in_done) {
      size_t free_sz = 0;
      bool broken = false;
      EnterCriticalSection (&in_ring.cs);
      broken = in_ring.err;
      free_sz = sizeof(in_ring.buf) - in_ring.count;
      LeaveCriticalSection (&in_ring.cs);
      if (broken) {
        in_done = true;
        moved = true;
      } else if (free_sz > 0) {
        size_t want = free_sz < sizeof(tmp) ? free_sz : sizeof(tmp);
        int n = read_cb (ctx, tmp, (int)want);
        if (n < 0) { cb_err = n; break; }
        EnterCriticalSection (&in_ring.cs);
        if (n == 0) {
          in_ring.eof = true;
          in_done = true;
        } else {
          size_t tail = (in_ring.head + in_ring.count) % sizeof(in_ring.buf);
          size_t first = sizeof(in_ring.buf) - tail;
          if (first > (size_t)n) first = (size_t)n;
          memcpy (in_ring.buf + tail, tmp, first);
          if ((size_t)n > first) memcpy (in_ring.buf, tmp + first, (size_t)n - first);
          in_ring.count += (size_t)n;
        }
        LeaveCriticalSection (&in_ring.cs);
        SetEvent (in_ring.data_ev);
        moved = true;
      }
    }
    if (!moved && (!in_done || !out_done))
      WaitForSingleObject (wake_ev, 20);
  }

  if (cb_err) {
    TerminateProcess (pi.hProcess, 1);
    if (read_cb) {
      EnterCriticalSection (&in_ring.cs); in_ring.stop = true; LeaveCriticalSection (&in_ring.cs);
      SetEvent (in_ring.data_ev);
    }
    if (write_cb) {
      EnterCriticalSection (&out_ring.cs); out_ring.stop = true; LeaveCriticalSection (&out_ring.cs);
      SetEvent (out_ring.space_ev);
    }
  }
  if (h_in_thr)  { WaitForSingleObject (h_in_thr,  INFINITE); CloseHandle (h_in_thr);  win_ring_destroy (&in_ring); }
  if (h_out_thr) { WaitForSingleObject (h_out_thr, INFINITE); CloseHandle (h_out_thr); win_ring_destroy (&out_ring); }
  if (wake_ev) CloseHandle (wake_ev);

  DWORD code = 0;
  WaitForSingleObject (pi.hProcess, INFINITE);
  GetExitCodeProcess (pi.hProcess, &code);
  CloseHandle (pi.hProcess);
  CloseHandle (pi.hThread);
  if (io_err) *io_err = cb_err;
  return cb_err ? 1 : (int)code;
}
#endif // !FREEARC_SFX_MINI

// Execute file `filename` in the directory `curdir` optionally waiting until it finished
void RunFile (const CFILENAME filename, const CFILENAME curdir, int wait_finish)
{
  SHELLEXECUTEINFOA sei;
  ZeroMemory(&sei, sizeof(SHELLEXECUTEINFOA));
  sei.cbSize = sizeof(SHELLEXECUTEINFOA);
  sei.fMask = (wait_finish? SEE_MASK_NOCLOSEPROCESS : 0);
  sei.hwnd = GetActiveWindow();
  sei.lpFile = filename;
  sei.lpDirectory = curdir;
  sei.nShow = SW_SHOW;

  BOOL rc = ShellExecuteExA(&sei);
  if (rc && wait_finish && sei.hProcess) {
    WaitForSingleObject(sei.hProcess, INFINITE);
    CloseHandle (sei.hProcess);
  }
}

#else // For Unix:

bool SetFileDateTimeHandle (int fd, time_t mtime)
{
#if defined(_POSIX_C_SOURCE) || defined(__linux__) || defined(__unix__) || defined(__APPLE__)
  if (fd < 0) return false;
  struct timespec ts[2];
  ts[0].tv_sec = 0;
  ts[0].tv_nsec = UTIME_OMIT;
  ts[1].tv_sec = mtime;
  ts[1].tv_nsec = 0;
  return ::futimens (fd, ts) == 0;
#else
  (void)fd; (void)mtime;
  return false;
#endif
}

void SetFileDateTime(const CFILENAME Filename, time_t mtime)
{
  struct stat st;
    stat (Filename, &st);
  struct utimbuf times;
    times.actime  = st.st_atime;
    times.modtime = mtime;
  utime (Filename, &times);
}

// Execute `command` in the directory `curdir` optionally waiting until it finished
int RunCommand (const CFILENAME command, const CFILENAME curdir, int wait_finish)
{
  if (!command)
    return 1;
  std::string resolved = resolve_external_command(command, curdir);
  if (resolved.empty())
    return 1;

  if (!wait_finish) {
    pid_t pid = fork();
    if (pid < 0)
      return 1;
    if (pid == 0) {
      pid_t grand = fork();
      if (grand == 0) {
        if (curdir && *curdir && chdir(curdir) != 0)
          _exit(127);
        execl("/bin/sh", "sh", "-c", resolved.c_str(), (char *)NULL);
        _exit(127);
      }
      _exit(grand < 0 ? 127 : 0);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return 0;
  }

  pid_t pid = fork();
  if (pid < 0)
    return 1;
  if (pid == 0) {
    if (curdir && *curdir && chdir(curdir) != 0)
      _exit(127);
    execl("/bin/sh", "sh", "-c", resolved.c_str(), (char *)NULL);
    _exit(127);
  }

  int status = 0;
  while (waitpid(pid, &status, 0) < 0) {
    if (errno != EINTR)
      return 1;
  }
  if (WIFEXITED(status))
    return WEXITSTATUS(status);
  if (WIFSIGNALED(status))
    return 128 + WTERMSIG(status);
  return 1;
}

#ifndef FREEARC_SFX_MINI
static void unix_set_nonblock (int fd)
{
  int fl = fcntl (fd, F_GETFL, 0);
  if (fl >= 0) fcntl (fd, F_SETFL, fl | O_NONBLOCK);
}

int RunCommandStdio (const CFILENAME command, const CFILENAME curdir,
                     STDIO_READ_CB read_cb, STDIO_WRITE_CB write_cb,
                     void *ctx, int *io_err)
{
  if (io_err) *io_err = 0;
  if (!command) return 1;
  std::string resolved = resolve_external_command (command, curdir);
  if (resolved.empty()) return 1;

  int in_pipe[2]  = {-1, -1};
  int out_pipe[2] = {-1, -1};
  if (read_cb && pipe (in_pipe) != 0)
    return 1;
  if (write_cb && pipe (out_pipe) != 0) {
    if (in_pipe[0] >= 0) { close (in_pipe[0]); close (in_pipe[1]); }
    return 1;
  }
  if (in_pipe[1] >= 0)  fcntl (in_pipe[1],  F_SETFD, FD_CLOEXEC);
  if (out_pipe[0] >= 0) fcntl (out_pipe[0], F_SETFD, FD_CLOEXEC);

  sigset_t sigpipe_set, old_sigset;
  sigemptyset (&sigpipe_set);
  sigaddset (&sigpipe_set, SIGPIPE);
  bool sig_masked = (pthread_sigmask (SIG_BLOCK, &sigpipe_set, &old_sigset) == 0);
  bool was_pending = false;
  if (sig_masked) {
    sigset_t pend;
    sigemptyset (&pend);
    if (sigpending (&pend) == 0 && sigismember (&pend, SIGPIPE))
      was_pending = true;
  }

  pid_t pid = fork ();
  if (pid < 0) {
    if (in_pipe[0] >= 0)  { close (in_pipe[0]);  close (in_pipe[1]); }
    if (out_pipe[0] >= 0) { close (out_pipe[0]); close (out_pipe[1]); }
    if (sig_masked) pthread_sigmask (SIG_SETMASK, &old_sigset, NULL);
    return 1;
  }
  if (pid == 0) {
    setpgid (0, 0);
    if (sig_masked) pthread_sigmask (SIG_SETMASK, &old_sigset, NULL);
    if (curdir && *curdir && chdir (curdir) != 0)
      _exit (127);
    if (in_pipe[0] >= 0) {
      dup2 (in_pipe[0], STDIN_FILENO);
      close (in_pipe[0]);
      close (in_pipe[1]);
    }
    if (out_pipe[1] >= 0) {
      dup2 (out_pipe[1], STDOUT_FILENO);
      close (out_pipe[1]);
      close (out_pipe[0]);
    }
    execl ("/bin/sh", "sh", "-c", resolved.c_str(), (char *)NULL);
    _exit (127);
  }
  setpgid (pid, pid);

  int in_fd  = in_pipe[1];
  int out_fd = out_pipe[0];
  if (in_pipe[0] >= 0)  close (in_pipe[0]);
  if (out_pipe[1] >= 0) close (out_pipe[1]);
  if (in_fd >= 0)  unix_set_nonblock (in_fd);
  if (out_fd >= 0) unix_set_nonblock (out_fd);

  unsigned char ibuf[65536], obuf[65536];
  size_t in_pos = 0, in_len = 0;
  int cb_err = 0;

  while ((in_fd >= 0 || out_fd >= 0) && !cb_err) {
    struct pollfd fds[2];
    int nfds = 0, in_idx = -1, out_idx = -1;
    if (out_fd >= 0) {
      out_idx = nfds;
      fds[nfds].fd = out_fd;
      fds[nfds].events = POLLIN;
      fds[nfds].revents = 0;
      nfds++;
    }
    if (in_fd >= 0) {
      in_idx = nfds;
      fds[nfds].fd = in_fd;
      fds[nfds].events = POLLOUT;
      fds[nfds].revents = 0;
      nfds++;
    }
    int pr = poll (fds, nfds, -1);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (out_idx >= 0 && (fds[out_idx].revents & (POLLIN | POLLHUP | POLLERR))) {
      ssize_t n = read (out_fd, obuf, sizeof(obuf));
      if (n > 0) {
        int wrc = write_cb (ctx, obuf, (int)n);
        if (wrc < 0) { cb_err = wrc; break; }
      } else if (n == 0) {
        close (out_fd);
        out_fd = -1;
      } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        close (out_fd);
        out_fd = -1;
      }
    }
    if (in_idx >= 0 && (fds[in_idx].revents & (POLLOUT | POLLERR | POLLHUP))) {
      if (fds[in_idx].revents & (POLLERR | POLLHUP)) {
        close (in_fd);
        in_fd = -1;
      } else {
        if (in_pos == in_len) {
          int r = read_cb (ctx, ibuf, (int)sizeof(ibuf));
          if (r < 0) { cb_err = r; break; }
          if (r == 0) {
            close (in_fd);
            in_fd = -1;
            continue;
          }
          in_pos = 0;
          in_len = (size_t)r;
        }
        ssize_t w = write (in_fd, ibuf + in_pos, in_len - in_pos);
        if (w > 0) {
          in_pos += (size_t)w;
          if (in_pos == in_len) in_pos = in_len = 0;
        } else if (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
          close (in_fd);
          in_fd = -1;
        }
      }
    }
  }

  if (in_fd >= 0)  close (in_fd);
  if (out_fd >= 0) close (out_fd);
  if (cb_err) {
    kill (-pid, SIGTERM);
    kill (pid, SIGTERM);
  }

  int status = 0;
  if (cb_err) {
    int waited = 0;
    pid_t wr;
    while ((wr = waitpid (pid, &status, WNOHANG)) == 0 && waited < 50) {
      struct timespec ts = {0, 20000000L}; // 20 ms * 50 = 1s bounded wait
      nanosleep (&ts, NULL);
      waited++;
    }
    if (wr == 0) {
      kill (-pid, SIGKILL);
      kill (pid, SIGKILL);
      while (waitpid (pid, &status, 0) < 0 && errno == EINTR) {}
    } else if (wr < 0 && errno != ECHILD) {
      status = -1;
    }
  } else {
    while (waitpid (pid, &status, 0) < 0) {
      if (errno != EINTR) { status = -1; break; }
    }
  }
  if (sig_masked) {
    if (!was_pending) {
      struct timespec ts = {0, 0};
      while (sigtimedwait (&sigpipe_set, NULL, &ts) < 0 && errno == EINTR) {}
    }
    pthread_sigmask (SIG_SETMASK, &old_sigset, NULL);
  }
  if (io_err) *io_err = cb_err;
  if (cb_err) return 1;
  if (status < 0) return 1;
  if (WIFEXITED (status)) return WEXITSTATUS (status);
  if (WIFSIGNALED (status)) return 128 + WTERMSIG (status);
  return 1;
}
#endif // !FREEARC_SFX_MINI

// Execute file `filename` in the directory `curdir` optionally waiting until it finished
void RunFile (const CFILENAME filename, const CFILENAME curdir, int wait_finish)
{
  RunCommand (filename, curdir, wait_finish);
}

#endif // Windows/Unix


// Создать каталоги на пути к name (iteratively to stay O(1) stack on Windows worker threads)
static inline bool is_dir_delim (char c)
{
  return strchr (DIRECTORY_DELIMITERS, c) != NULL;
}

void BuildPathTo (CFILENAME name)
{
  if (!name || !*name) return;
  size_t len = strlen (name);
  char stack_buf[512];
  char *buf = (len + 1 <= sizeof(stack_buf)) ? stack_buf : (char*) malloc_msg (len + 1);
  memcpy (buf, name, len + 1);

  char *path_ptr = NULL;
  for (char *p = buf + len; --p >= buf;) {
    if (is_dir_delim (*p)) { path_ptr = p; break; }
  }
  if (path_ptr == NULL) {
    if (buf != stack_buf) free (buf);
    return;
  }

  *path_ptr = 0;
  if (buf[0] && !file_exists (buf))
  {
    // Find the deepest existing ancestor so we only create missing subdirectories top-down
    size_t start = 0;
    for (char *p = path_ptr; --p >= buf;) {
      if (!is_dir_delim (*p)) continue;
      if (p > buf && is_dir_delim (p[-1])) continue;
#ifdef FREEARC_WIN
      if ((p == buf + 2 && buf[1] == ':' && isalpha ((unsigned char)buf[0])) || p == buf) {
        start = (size_t)(p - buf) + 1;
        break;
      }
#else
      if (p == buf) {
        start = 1;
        break;
      }
#endif
      *p = 0;
      bool exists = file_exists (buf);
      *p = name[p - buf];
      if (exists) {
        start = (size_t)(p - buf) + 1;
        break;
      }
    }

    for (size_t i = start; i <= (size_t)(path_ptr - buf); i++) {
      if (buf[i] == 0 || is_dir_delim (buf[i])) {
        if (i > 0 && is_dir_delim (name[i - 1])) continue;
        char saved = buf[i];
        buf[i] = 0;
        if (buf[0]) {
#ifdef FREEARC_WIN
          if (!(i == 2 && buf[1] == ':' && isalpha ((unsigned char)buf[0])))
#endif
            create_dir (buf);
        }
        buf[i] = saved;
      }
    }
  }

  if (buf != stack_buf) free (buf);
}


// ****************************************************************************************************************************
// ПОДДЕРЖКА СПИСКА ВРЕМЕННЫХ ФАЙЛОВ И УДАЛЕНИЕ ИХ ПРИ АВАРИЙНОМ ВЫХОДЕ ИЗ ПРОГРАММЫ ******************************************
// ****************************************************************************************************************************

// Table of temporary files that should be deleted on ^Break (guarded against >100 entries and races)
#ifdef FREEARC_WIN
static volatile LONG g_temp_files_cs_init = 0;
static CRITICAL_SECTION g_temp_files_cs;
static void ensure_temp_files_cs() {
  if (InterlockedCompareExchange(&g_temp_files_cs_init, 0, 0) != 2) {
    if (InterlockedCompareExchange(&g_temp_files_cs_init, 1, 0) == 0) {
      InitializeCriticalSection(&g_temp_files_cs);
      InterlockedExchange(&g_temp_files_cs_init, 2);
    } else {
      while (InterlockedCompareExchange(&g_temp_files_cs_init, 0, 0) != 2) {
        Sleep(0);
      }
    }
  }
}
struct TempFilesLock {
  TempFilesLock()  { ensure_temp_files_cs(); EnterCriticalSection(&g_temp_files_cs); }
  ~TempFilesLock() { LeaveCriticalSection(&g_temp_files_cs); }
};
#else
static pthread_mutex_t g_temp_files_mtx = PTHREAD_MUTEX_INITIALIZER;
struct TempFilesLock {
  TempFilesLock()  { pthread_mutex_lock(&g_temp_files_mtx); }
  ~TempFilesLock() { pthread_mutex_unlock(&g_temp_files_mtx); }
};
#endif

struct TempFileEntry {
  void       *token;   // Opaque identity key only — NEVER dereferenced (safe across longjmp)
  std::string path;
};

static std::vector<TempFileEntry> *g_temporary_files = NULL;

void registerTemporaryFile (MYFILE &file)
{
  std::string p = file.filename ? std::string(file.filename) : std::string();
  TempFilesLock lock;
  if (!g_temporary_files)
    g_temporary_files = new std::vector<TempFileEntry>();
  for (size_t i = 0; i < g_temporary_files->size(); i++) {
    if ((*g_temporary_files)[i].token == (void*)&file) {
      g_temporary_files->erase(g_temporary_files->begin() + i);
      break;
    }
  }
  TempFileEntry e;
  e.token = (void*)&file;
  e.path  = p;
  g_temporary_files->push_back(e);
}

void unregisterTemporaryFile (MYFILE &file)
{
  TempFilesLock lock;
  if (!g_temporary_files) return;
  for (size_t i = 0; i < g_temporary_files->size(); i++) {
    if ((*g_temporary_files)[i].token == (void*)&file) {
      g_temporary_files->erase(g_temporary_files->begin() + i);
      return;
    }
  }
}

void removeTemporaryFiles (void)
{
  std::vector<TempFileEntry> snapshot;
  {
    TempFilesLock lock;
    if (!g_temporary_files || g_temporary_files->empty())
      return;
    snapshot = *g_temporary_files;
    g_temporary_files->clear();
  }
  // Enum files in reverse order in order to delete dirs after files they contain
  for (int i = (int)snapshot.size() - 1; i >= 0; i--) {
    const std::string &p = snapshot[(size_t)i].path;
    if (p.empty()) continue;
#ifdef FREEARC_WIN
    wchar_t wpath[MY_FILENAME_MAX * 2];
    if (MultiByteToWideChar(CP_UTF8, 0, p.c_str(), -1, wpath, MY_FILENAME_MAX * 2) > 0) {
      if (!DeleteFileW(wpath))
        RemoveDirectoryW(wpath);
    }
#else
    if (unlink(p.c_str()) != 0)
      rmdir(p.c_str());
#endif
  }
}



#ifndef FREEARC_NO_TIMING

//*****************************************************************************
// Вывод заголовка окна *******************************************************
//*****************************************************************************

#ifdef FREEARC_WIN
#include <windows.h>

TCHAR Saved_Title[MY_FILENAME_MAX];
bool Saved = FALSE;

// Установить заголовок консольного окна
void EnvSetConsoleTitle (TCHAR *title)
{
  if (!Saved) {
    GetConsoleTitle (Saved_Title, MY_FILENAME_MAX);
    Saved = TRUE;
  }
  SetConsoleTitle (title);
}

// Восстановить заголовок, который был в начале работы программы
void EnvResetConsoleTitle (void)
{
  if (Saved) {
    SetConsoleTitle (Saved_Title);
    Saved = FALSE;
  }
}

#else // !FREEARC_WIN

void EnvSetConsoleTitle (char *title)
{
  fprintf (stderr, "\033]0;%s\a", title);
}

void EnvResetConsoleTitle (void)    {};

#endif


//*****************************************************************************
// Timing execution ***********************************************************
//*****************************************************************************

#ifdef FREEARC_WIN
// Returns number of wall-clock seconds since some moment
double GetGlobalTime (void)
{
  __int64 freq, t0;
  if( QueryPerformanceFrequency ((LARGE_INTEGER*)&freq) ) {
    QueryPerformanceCounter ((LARGE_INTEGER*)&t0);
    return ((double)t0)/freq;
  } else {
    return ((double)GetTickCount())/1000;
  }
}

// Returns number of seconds spent in this thread
double GetThreadCPUTime (void)
{
  FILETIME kt, ut, x, y;
  int ok = GetThreadTimes(GetCurrentThread(),&x,&y,&kt,&ut);
  return !ok? -1 : ((double) (((long long)(ut.dwHighDateTime) << 32) + ut.dwLowDateTime)) / 10000000;
}
#endif // FREEARC_WIN


#ifdef FREEARC_UNIX
// Returns number of wall-clock seconds since some moment
double GetGlobalTime (void)
{
  struct timespec ts;
  int res = clock_gettime(CLOCK_REALTIME, &ts);
  return res? -1 : (ts.tv_sec + ((double)ts.tv_nsec) / 1000000000);
}

// Returns number of seconds spent in this thread
double GetThreadCPUTime (void)
{
  // clock_gettime() gives us per-thread CPU time.  It isn't
  // reliable on Linux, but it's the best we have.
  struct timespec ts;
  int res = clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return res? -1 : (ts.tv_sec + ((double)ts.tv_nsec) / 1000000000);
}
#endif // FREEARC_UNIX

// Time-based random number
unsigned time_based_random(void)
{
  double t = GetGlobalTime();
  return (unsigned)t + (unsigned)(t*1000000000);
}
#endif // !FREEARC_NO_TIMING

void SetCompressionThreadPriority (void)
{
#ifdef FREEARC_WIN
  SetThreadPriority (GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#else
  int old = getpriority(PRIO_PROCESS, 0);
  setpriority(PRIO_PROCESS, 0, old+1);
#endif
}
