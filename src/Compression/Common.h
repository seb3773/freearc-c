// Common definitions, used by various parts of FreeArc project
#ifndef FREEARC_COMMON_H
#define FREEARC_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <time.h>
#include <setjmp.h>

#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>

#ifdef FREEARC_WIN
#include <windows.h>
#include <direct.h>
#include <float.h>
#define strcasecmp stricmp
#ifndef __GNUC__
#define logb       _logb
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

/******************************************************************************
** ������� ����������� FREEARC ************************************************
******************************************************************************/
#if !defined(FREEARC_WIN) && !defined(FREEARC_UNIX)
#error "You must define OS!"
#endif

#if defined(FREEARC_INTEL_BYTE_ORDER)
#if _BIG_ENDIAN
#error "You're compiling for Motorola byte order, but FREEARC_INTEL_BYTE_ORDER was defined."
#endif
#elif defined(FREEARC_MOTOROLA_BYTE_ORDER)
#if _M_IX86 || __i386 || __x86_64
#error "You're compiling for Intel byte order, but FREEARC_MOTOROLA_BYTE_ORDER was defined."
#endif
#else
#error "You must define byte order!"
#endif

#ifdef FREEARC_WIN
#define UNSUPPORTED_PATH_DELIMITERS   "/"
#define PATH_DELIMITER                '\\'
#define STR_PATH_DELIMITER            "\\"
#else
#define UNSUPPORTED_PATH_DELIMITERS   ":\\"
#define PATH_DELIMITER                '/'
#define STR_PATH_DELIMITER            "/"
#endif

#define  DIRECTORY_DELIMITERS         "/\\"
#define  ALL_PATH_DELIMITERS          ":/\\"


/******************************************************************************
** �������� ��� ������� �����, ������������ � ��������� ***********************
******************************************************************************/
typedef unsigned long        ulong;
typedef unsigned int         uint,   UINT;
typedef unsigned short int   ushort;
typedef unsigned char        uchar;
#ifdef __GNUC__
#include <stdint.h>
typedef          uint64_t    uint64;
typedef          uint32_t    uint32;
typedef          uint16_t    uint16;
typedef          uint8_t     uint8,  byte, BYTE;
typedef          int64_t     sint64, int64;
typedef          int32_t     sint32, int32;
typedef          int16_t     sint16, int16;
typedef          int8_t      sint8,  int8;
#else
typedef          __int64     sint64, int64;
typedef unsigned __int64     uint64;
typedef          __int32     sint32, int32;
typedef unsigned __int32     uint32;
typedef          __int16     sint16, int16;
typedef unsigned __int16     uint16;
typedef          __int8      sint8,  int8;
typedef unsigned __int8      uint8,  byte, BYTE;
#endif

typedef unsigned             MemSize;          // ����� ������
typedef char*                FILENAME;         // ��� �����
#ifdef FREEARC_WIN
typedef int64                FILESIZE;         // ������ �����
#else
typedef off_t                FILESIZE;
#endif


/******************************************************************************
** ����������� ����������� ****************************************************
******************************************************************************/
#define make4byte(a,b,c,d)       ((a)+256*((b)+256*((c)+256*(((uint32)d)))))
#define iterate(num, statement)  {for( int i=0; i<(num); i++) {statement;}}
#define iterate_var(i, num)      for( int i=0; i<(num); i++)
#define iterate_array(i, array)  for( int i=0; i<(array).size; i++)
#ifndef TRUE
#define TRUE                     1
#endif
#ifndef FALSE
#define FALSE                    0
#endif

#define PATH_CHARS               ":/\\"
#define is_path_char(c)          in_set(c, PATH_CHARS)
#define EQUAL                    0   /* result of strcmp/memcmp for equal strings */
#define in_set(c, set)           ((c) != '\0' && strchr (set, (unsigned char)(c)) != NULL)
#define in_set0(c, set)          (memchr (set, c, sizeof(set) ) != 0)
#define str_end(str)             (strchr (str,'\0'))
#define last_char(str)           (str_end(str) [-1])
#define strequ(a,b)              (strcmp((a),(b))==EQUAL)
#define namecmp                  strcasecmp
#define nameequ(s1,s2)           (namecmp(s1,s2)==EQUAL)
#define start_with(str,with)     (strncmp (str, with, strlen(with))==EQUAL)
static inline bool end_with (const char *str, const char *with)
{
  size_t sl = strlen(str), wl = strlen(with);
  return sl >= wl && nameequ(str + sl - wl, with);
}
#define find_extension(str)      (find_extension_in_entry (drop_dirname(str)))
#define mymax(a,b)               ((a)>(b)? (a) : (b))
#define mymin(a,b)               ((a)<(b)? (a) : (b))
#define inrange(x,a,b)           ((a)<=(x) && (x)<(b))
#define elements(arr)            (sizeof(arr)/sizeof(*arr))
#define endof(arr)               ((arr)+elements(arr))
#define zeroArray(arr)           (memset (arr, 0, sizeof(arr)))

// Skip directory in filename
static inline char *drop_dirname (char *filename)
{
  if (!filename || !*filename) return filename;
  char *p;
  for (p = &last_char(filename); p >= filename; p--)
  {
    if (is_path_char(*p))
      return p+1;
  }
  return filename;
}


// ****************************************************************************
// FILE OPERATIONS ************************************************************
// ****************************************************************************

#define MY_FILENAME_MAX 65536                  /* maximum length of filename */

#ifdef FREEARC_WIN

#include <io.h>
#include <fcntl.h>
#include <tchar.h>
typedef const char* CFILENAME;
WCHAR *utf8_to_utf16 (const char *utf8, WCHAR *utf16);
char  *utf16_to_utf8 (const WCHAR *utf16, char *utf8);
#define set_flen(stream,new_size)               (chsize( file_no(stream), new_size ))
#define get_flen(stream)                        (_filelengthi64(fileno(stream)))
#define myeof(file)                             (feof(file))
#define get_ftime(stream,tstamp)                getftime( file_no(stream), (struct ftime *) &tstamp )
#define set_ftime(stream,tstamp)                setftime( file_no(stream), (struct ftime *) &tstamp )
#define set_binary_mode(file)                   setmode(fileno(file),O_BINARY)

// Number of 100 nanosecond units from 01.01.1601 to 01.01.1970
#define EPOCH_BIAS    116444736000000000ull

static inline void WINAPI UnixTimeToFileTime( time_t time, FILETIME* ft )
{
  *(uint64*)ft = EPOCH_BIAS + time * 10000000ull;
}


#endif // FREEARC_WIN


#ifdef FREEARC_UNIX

#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <utime.h>
#include <errno.h>

#define __cdecl
#define SSIZE_T ssize_t

typedef char* CFILENAME;
typedef char  TCHAR;
#define _T
#define _tcscmp         strcmp
#define _tcschr         strchr
#define	_tcsrchr	strrchr
#define _tcscpy         strcpy
#define _stprintf       sprintf
#define _tcslen         strlen
#define _tstat          stat
#define _stat           stat
#define _trmdir         rmdir
#define _trename        rename
#define _tremove        remove
#define _taccess        access

typedef int (*FARPROC) (void);

static inline int create_dir (CFILENAME name)   {return mkdir(name,0777);}
#define get_flen(stream)                        (myfilelength( fileno (stream)))
#define set_binary_mode(file)
#define myeof(file)                             (get_flen(file) == ftell(file))
static inline off_t myfilelength (int h)
{
  off_t saved = lseek (h, 0, SEEK_CUR);
  off_t size  = lseek (h, 0, SEEK_END);
  lseek (h, saved, SEEK_SET);
  return size<0? -1 : size;
}

#endif // FREEARC_UNIX

#define file_read(file, buf, size)              fread  (buf, 1, size, file)
#define file_write(file, buf, size)             fwrite (buf, 1, size, file)

#if (defined(FREEARC_DLL) || defined(FREEARC_WIN)) && defined(__cplusplus)
extern "C++" {
template <typename T, size_t N>
struct DllLocalArray {
  T *p;
  DllLocalArray() : p((T*)malloc(N * sizeof(T))) {}
  ~DllLocalArray() { free(p); }
  operator T*() const { return p; }
  static size_t cap() { return N; }
};
}
#  define DLL_LOCAL_ARRAY(T, name, N) DllLocalArray<T, (N)> name
#  define DLL_LOCAL_CAP(name, T, N)   (name).cap()
#else
#  define DLL_LOCAL_ARRAY(T, name, N) T name[N]
#  define DLL_LOCAL_CAP(name, T, N)   sizeof(name)
#endif

#ifdef FREEARC_WIN

// Stack buffer for short paths avoids 128 KiB heap allocation per Win32 path call
struct WinUtf16Buf
{
  enum { SMALL_CAP = 512 };
  WCHAR  small[SMALL_CAP];
  WCHAR *heap;
  WCHAR *ptr;
  explicit WinUtf16Buf (const char *utf8) : heap(NULL) {
    size_t len = utf8 ? strlen(utf8) : 0;
    if (len + 4 <= SMALL_CAP) {
      ptr = small;
    } else {
      heap = (WCHAR*) malloc ((len + 4) * sizeof(WCHAR));
      ptr = heap ? heap : small;
    }
    if (utf8 && (heap || len + 4 <= SMALL_CAP))
      utf8_to_utf16 (utf8, ptr);
    else
      ptr[0] = 0;
  }
  ~WinUtf16Buf() { free(heap); }
  operator WCHAR*() { return ptr; }
  operator const WCHAR*() const { return ptr; }
};

static inline int create_dir (CFILENAME name) {
  WinUtf16Buf wname(name);
  return _wmkdir(wname);
}
static inline int remove_dir (CFILENAME name) {
  WinUtf16Buf wname(name);
  return _wrmdir(wname);
}
static inline int remove_file (CFILENAME name) {
  WinUtf16Buf wname(name);
  return _wremove(wname);
}
static inline int file_exists (CFILENAME name) {
  WinUtf16Buf wname(name);
  return _waccess(wname, 0) == 0;
}
static inline int rename_file (CFILENAME oldname, CFILENAME newname) {
  WinUtf16Buf wold(oldname);
  WinUtf16Buf wnew(newname);
  return _wrename(wold, wnew);
}
static inline int dir_exists (CFILENAME name) {
  WinUtf16Buf wname(name);
  struct _stat64 st;
  if (_wstat64(wname, &st) != 0) return 0;
  return (st.st_mode & S_IFDIR) != 0;
}
#else
static inline int remove_dir  (CFILENAME name)  {return rmdir(name);}
static inline int remove_file (CFILENAME name)  {return remove(name);}
static inline int file_exists (CFILENAME name)  {return access(name,0) == 0;}
static inline int rename_file (CFILENAME oldname, CFILENAME newname)  {return rename(oldname,newname);}
static inline int dir_exists (const char *name)
{
  struct stat st;
  if (stat(name,&st) != 0) return 0;
  return S_ISDIR(st.st_mode);
}
#endif

void BuildPathTo(CFILENAME name);  // ������� �������� �� ���� � name
void SetFileDateTime (const CFILENAME Filename, time_t t); // ���������� �����/���� ����������� �����
bool SetFileDateTimeHandle (int fd, time_t mtime);
void RunProgram (const CFILENAME filename, const CFILENAME curdir, int wait_finish);  // Execute program `filename` in the directory `curdir` optionally waiting until it finished
int  RunCommand (const CFILENAME command,  const CFILENAME curdir, int wait_finish);  // Execute `command` in the directory `curdir` optionally waiting until it finished
#ifndef FREEARC_SFX_MINI
typedef int (*STDIO_READ_CB)(void *ctx, void *buf, int size);
typedef int (*STDIO_WRITE_CB)(void *ctx, const void *buf, int size);
int  RunCommandStdio (const CFILENAME command, const CFILENAME curdir,
                      STDIO_READ_CB read_cb, STDIO_WRITE_CB write_cb,
                      void *ctx, int *io_err);
#endif
void RunFile    (const CFILENAME filename, const CFILENAME curdir, int wait_finish);  // Execute file `filename` in the directory `curdir` optionally waiting until it finished
void SetExternalToolDirs (const char *ini_dir, const char *exe_dir);
void SetTempDir (const CFILENAME dir);     // Set temporary files directory
CFILENAME GetTempDir (void);               // Return last value set or GetTempPath (%TEMP)
CFILENAME GetExplicitTempDir (void);       // Return explicitly configured -w dir, or NULL if unset
void SetCompressionThreadPriority (void);


#define GCC_VERSION (__GNUC__ * 100 + __GNUC_MINOR__)

#if (GCC_VERSION >= 302) || (__INTEL_COMPILER >= 800) || defined(__clang__)
#  define expect(expr,value)    (__builtin_expect ((expr),(value)) )
#else
#  define expect(expr,value)    (expr)
#endif

#define likely(expr)     expect((expr) != 0, 1)
#define unlikely(expr)   expect((expr) != 0, 0)

#if (GCC_VERSION >= 304)
#  define prefetch(var)   __builtin_prefetch(&(var))
#elif 1
#include <xmmintrin.h>
#  define prefetch(var)   (_mm_prefetch((char*)&(var),_MM_HINT_T0))
#else
#  define prefetch(var)   ((void)0)
#endif

#define CACHE_ROW 64


// ****************************************************************************
// ****************************************************************************
// ****************************************************************************

#ifdef FREEARC_INTEL_BYTE_ORDER

/* Safe unaligned little-endian load/store helpers (no aliasing/alignment UB) */
static inline uint16 fa_read_u16(const void *p) { uint16 v; memcpy(&v, p, sizeof(v)); return v; }
static inline uint32 fa_read_u32(const void *p) { uint32 v; memcpy(&v, p, sizeof(v)); return v; }
static inline uint64 fa_read_u64(const void *p) { uint64 v; memcpy(&v, p, sizeof(v)); return v; }
static inline void fa_write_u16(void *p, uint16 x) { memcpy(p, &x, sizeof(x)); }
static inline void fa_write_u32(void *p, uint32 x) { memcpy(p, &x, sizeof(x)); }
static inline void fa_write_u64(void *p, uint64 x) { memcpy(p, &x, sizeof(x)); }
static inline void fa_write_u24(void *p, uint32 x) { uint32 v = (x & 0xffffffu) | (fa_read_u32(p) & 0xff000000u); fa_write_u32(p, v); }
// Read unsigned 16/24/32-bit value at given address
#define value16(p)               fa_read_u16(p)
#define value24(p)               (fa_read_u32(p) & 0xffffffu)
#define value32(p)               fa_read_u32(p)
#define value64(p)               fa_read_u64(p)
// Write unsigned 16/24/32-bit value to given address
#define setvalue16(p,x)          fa_write_u16((p), (uint16)(x))
#define setvalue24(p,x)          fa_write_u24((p), (uint32)(x))
#define setvalue32(p,x)          fa_write_u32((p), (uint32)(x))
#define setvalue64(p,x)          fa_write_u64((p), (uint64)(x))

#elif FREEARC_MOTOROLA_BYTE_ORDER
// routines for non-little-endian cpus, written by Joachim Henke
#if _ARCH_PPC
#if __GNUC__ == 4 && __GNUC_MINOR__ > 0 || __GNUC__ > 4
#define PPC_MCONSTR "Z"
#else
#define PPC_MCONSTR "Q"
#endif
#define PPC_LBRX(s,p,x)   __asm__ ("l"  s "brx %0,%y1" : "=r" (x) : PPC_MCONSTR (*p))
#define PPC_STBRX(s,p,x)  __asm__ ("st" s "brx %1,%y0" : "=" PPC_MCONSTR (*p) : "r" (x))
#endif

static inline uint16 value16 (void *p)
{
  uint16 x;
#if _ARCH_PPC
  uint16 *m = (uint16 *)p;
  PPC_LBRX("h", m, x);
#else
  uint8 *m = (uint8 *)p;
  x = m[0] + (m[1] << 8);
#endif
  return x;
}

static inline uint32 value24 (void *p)
{
  uint32 x;
#if __GNUC__ == 4 && __GNUC_MINOR__ > 2 || __GNUC__ > 4
  uint32 *m = (uint32 *)p;
  x = __builtin_bswap32(*m) & 0xffffff;
#elif _ARCH_PPC
  uint32 *m = (uint32 *)p;
  PPC_LBRX("w", m, x);
  x &= 0xffffff;
#else
  uint8 *m = (uint8 *)p;
  x = m[0] + (m[1] << 8) + (m[2] << 16);
#endif
  return x;
}

static inline uint32 value32 (void *p)
{
  uint32 x;
#if __GNUC__ == 4 && __GNUC_MINOR__ > 2 || __GNUC__ > 4
  uint32 *m = (uint32 *)p;
  x = __builtin_bswap32(*m);
#elif _ARCH_PPC
  uint32 *m = (uint32 *)p;
  PPC_LBRX("w", m, x);
#else
  uint8 *m = (uint8 *)p;
  x = m[0] + (m[1] << 8) + (m[2] << 16) + (m[3] << 24);
#endif
  return x;
}

static inline uint64 value64 (void *p)
{
  uint64 x;
#if _ARCH_PPC && __PPU__
  uint64 *m = (uint64 *)p;
  PPC_LBRX("d", m, x);
#else
  uint32 *m = (uint32 *)p;
  x = value32(m) + ((uint64)value32(m + 1) << 32);
#endif
  return x;
}

static inline void setvalue16 (void *p, uint16 x)
{
#if _ARCH_PPC
  uint16 *m = (uint16 *)p;
  PPC_STBRX("h", m, x);
#else
  uint8 *m = (uint8 *)p;
  m[0] = x;
  m[1] = x >> 8;
#endif
}

static inline void setvalue24 (void *p, uint32 x)
{
  uint8 *m = (uint8 *)p;
  m[0] = x;
  m[1] = x >> 8;
  m[2] = x >> 16;
}

static inline void setvalue32 (void *p, uint32 x)
{
#if __GNUC__ == 4 && __GNUC_MINOR__ > 2 || __GNUC__ > 4
  uint32 *m = (uint32 *)p;
  *m = __builtin_bswap32(x);
#elif _ARCH_PPC
  uint32 *m = (uint32 *)p;
  PPC_STBRX("w", m, x);
#else
  uint8 *m = (uint8 *)p;
  m[0] = x;
  m[1] = x >> 8;
  m[2] = x >> 16;
  m[3] = x >> 24;
#endif
}

static inline void setvalue64 (void *p, uint64 x)
{
#if _ARCH_PPC && __PPU__
  uint64 *m = (uint64 *)p;
  PPC_STBRX("d", m, x);
#else
  uint32 *m = (uint32 *)p;
  setvalue32(m, x);
  setvalue32(m + 1, x >> 32);
#endif
}

#endif //FREEARC_MOTOROLA_BYTE_ORDER

// Check for equality
#define val16equ(p,q)             (value16(p) == value16(q))
#define val24equ(p,q)             (value24(p) == value24(q))
#define val32equ(p,q)             (value32(p) == value32(q))
#define val64equ(p,q)             (value64(p) == value64(q))

// Free memory block and set pointer to NULL
#ifndef FreeAndNil
#define FreeAndNil(p)            ((p) && (free(p),    (p)=NULL))
#define BigFreeAndNil(p)         ((p) && (BigFree(p), (p)=NULL))
#endif

// Exit code used to indicate serious problems in FreeArc utilities
#define FREEARC_EXIT_ERROR 2

// ����������, ������������ ��� ������������ �� ������� �� ������� �������� ��������
#ifndef FA_THREAD_LOCAL
#  if defined(_MSC_VER)
#    define FA_THREAD_LOCAL __declspec(thread)
#  else
#    define FA_THREAD_LOCAL __thread
#  endif
#endif

#ifdef FREEARC_DLL
extern FA_THREAD_LOCAL int jmpready;
extern FA_THREAD_LOCAL jmp_buf jumper;
void freearc_dll_report_error(const char *msg);
void freearc_dll_set_errcode(int code);
void freearc_dll_on_check_fail(void);
#else
extern FA_THREAD_LOCAL int jmpready;
extern FA_THREAD_LOCAL jmp_buf jumper;
#endif

// ��������� ��������� � ����������� ��������� ���������
extern FILE *g_logfile;

#include <stdarg.h>
#ifndef CHECK
static inline void fa_check_format(char *buf, const char *fmt, ...)
#ifdef __GNUC__
    __attribute__((format(printf, 2, 3)))
#endif
    ;
static inline void fa_check_format(char *buf, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, (size_t)MY_FILENAME_MAX * 4, fmt, ap);
  va_end(ap);
  buf[(size_t)MY_FILENAME_MAX * 4 - 1] = '\0';
}
#  ifdef FREEARC_DLL
#    define CHECK(a,b)           {if (!(a))  {char *s=(char*)malloc(MY_FILENAME_MAX*4);  if (s) {fa_check_format b; freearc_dll_report_error(s); free(s);} else {freearc_dll_report_error("ERROR: out of memory");}  freearc_dll_on_check_fail();  if (jmpready) longjmp(jumper,1);  abort();}}
#  elif defined(FREEARC_GUI)
     void freearc_gui_check_fail(const char *msg);
#    define CHECK(a,b)           {if (!(a))  {if (jmpready) longjmp(jumper,1);  char *s=(char*)malloc(MY_FILENAME_MAX*4);  if (s) {fa_check_format b; freearc_gui_check_fail(s); free(s);} else {freearc_gui_check_fail("ERROR: out of memory");}  ON_CHECK_FAIL();  exit(FREEARC_EXIT_ERROR);}}
#  elif defined(FREEARC_WIN)
#    define CHECK(a,b)           {if (!(a))  {if (jmpready) longjmp(jumper,1);  char *s=(char*)malloc(MY_FILENAME_MAX*4);  if (s) {fa_check_format b; UINT cp=GetConsoleOutputCP(); if (cp==CP_UTF8 || cp==0) {printf("\n%s",s);} else {char *oem=(char*)malloc(MY_FILENAME_MAX*4); if (oem) {utf8_to_oem(s,oem); printf("\n%s",oem); free(oem);} else printf("\n%s",s);} if (g_logfile) {fprintf(g_logfile, "\n%s\n", s); fflush(g_logfile);} free(s);} ON_CHECK_FAIL();  exit(FREEARC_EXIT_ERROR);}}
#  else
#    define CHECK(a,b)           {if (!(a))  {if (jmpready) longjmp(jumper,1);  char *s=(char*)malloc(MY_FILENAME_MAX*4);  if (s) {fa_check_format b;  printf("\n%s",s);  if (g_logfile) {fprintf(g_logfile, "\n%s\n", s); fflush(g_logfile);}  free(s);} else {printf("\nERROR: out of memory");}  ON_CHECK_FAIL();  exit(FREEARC_EXIT_ERROR);}}
#  endif
#endif

#ifndef ON_CHECK_FAIL
#define ON_CHECK_FAIL()
#endif

// ������������� Jump Point � ����� �������� retcode
#define SET_JMP_POINT(retcode)                                                         \
{                                                                                      \
  if (!jmpready && setjmp(jumper) != 0)                                                \
    /* ���� �� ������ ��� ������������� ������ � ����� �� ���������� �������� */      \
    {jmpready = FALSE; return retcode;}                                                \
  jmpready = TRUE;                                                                     \
}

// ������� Jump Point
#define RESET_JMP_POINT()                                                              \
{                                                                                      \
  jmpready = FALSE;                                                                    \
}


// Include statements marked as debug(..)  only if we enabled debugging
#ifdef DEBUG
#define debug(stmt)  stmt
#else
#define debug(stmt)  ((void)0)
#endif

// Include statements marked as stat_only(..) only if we enabled gathering stats.
// Note: Do NOT redefine `stat(...)` here — it collides with POSIX/MinGW sys/stat.h
// (notably `#define stat _stat64` when `-D_FILE_OFFSET_BITS=64` is enabled on Win64).
#ifdef STAT
#define stat_only(stmt)  stmt
#else
#define stat_only(stmt)  ((void)0)
#endif

// Define default parameter value only when compiled as C++
#ifdef __cplusplus
#define DEFAULT(x,n) x=n
#else
#define DEFAULT(x,n) x
#endif

#define then


// ****************************************************************************
// MEMORY ALLOCATION **********************************************************
// ****************************************************************************
#ifndef __cplusplus
#define throw()
#endif

#ifdef FREEARC_STANDALONE_TORNADO
#define MidAlloc(size) malloc(size)
#define MidFree(address) free(address)
#define BigAlloc(size) malloc(size)
#define BigFree(address) free(address)
#else
void *MyAlloc(size_t size) throw();
void MyFree(void *address) throw();
#ifdef FREEARC_WIN
int SetLargePageSize();
void *MidAlloc(size_t size) throw();
void MidFree(void *address) throw();
void *BigAlloc(size_t size) throw();
void BigFree(void *address) throw();
#else
#define MidAlloc(size) MyAlloc(size)
#define MidFree(address) MyFree(address)
#define BigAlloc(size) MyAlloc(size)
#define BigFree(address) MyFree(address)
#endif


// ****************************************************************************
// ������� �������� � ���������� **********************************************
// ****************************************************************************
void strncopy (char *to, char *from, int len);   // �������� ������� from � to, �� �� ����� len ��������
int  split (char *str, char splitter, char **result, int result_size);  // ������� ������ str �� ���������, ���������� �������� splitter
char*subst (char *original, char *from, char *to);  // �������� � ������ original ��� ��������� from �� to
char*trim_spaces (char *s);                      // ���������� ������� � ������ ������ � ������� �� � �����, ����������� ������
char *str_replace_n (char *orig, char *from, int how_many, char *to);   // Replace from:how_many substring and put result in new allocated area
char *str_replace   (char *orig, char *from, char *to);    // Replace substring and put result in new allocated area
#endif // !FREEARC_STANDALONE_TORNADO
MemSize parseInt (char *param, int *error);  // If the string param contains an integer, return it - otherwise set error=1
MemSize parseMem (char *param, int *error);  // Similarly, but the string param can contain a suffix b/k/m/g/^, representing units of memory, or in the case of '^' (default), the relevant power of 2
void showMem (MemSize mem, char *result);    // Returns a string with the amount of memory
MemSize rounddown_mem (MemSize n);           // Round memory amount down to a "human" boundary


// Round first number *down* to divisible by second one
static inline MemSize roundDown (MemSize a, MemSize b)
{
  return b>1? a/b*b : a;
}

// Round first number *up* to divisible by second one
static inline MemSize roundUp (MemSize a, MemSize b)
{
  return b>1? roundDown(a-1,b)+b : a;
}


// Whole part of number's binary logarithm (logb) - please ensure that n > 0
static inline MemSize lb (MemSize n)
{
    MemSize result;
#if __INTEL_COMPILER
    result = _bit_scan_reverse(n);
#elif _MSC_VER >= 1400
    _BitScanReverse((DWORD *)&result, n);
#elif __GNUC__ == 3 && __GNUC_MINOR__ > 3 || __GNUC__ > 3
    result = __builtin_clz(n) ^ (8 * sizeof(unsigned int) - 1);
#else
    result = 0;
    if (n > 0xffff) result = 16, n >>= 16;
    if (n > 0xff)   result += 8, n >>= 8;
    if (n > 0xf)    result += 4, n >>= 4;
    if (n > 0x3)    result += 2, n >>= 2;
    if (n > 0x1)    result += 1;
#endif
    return result;
}

// ��� ��������� ��������� ����� � ��������� ������ �������
// ����, �������� f(13,2)=16
static inline MemSize roundup_to_power_of (MemSize n, MemSize base)
{
    MemSize result = base;
    if (!(--n))
        return 1;
    if (base == 2)
        result <<= lb(n);
    else
        while (n /= base)
            result *= base;
    return result;
}

// ��� ��������� ��������� ����� � ��������� ����� �������
// ����, �������� f(13,2)=8
static inline MemSize rounddown_to_power_of (MemSize n, MemSize base)
{
    MemSize result = 1;
    if (!n)
        return 1;
    if (base == 2)
        result <<= lb(n);
    else
        while (n /= base)
            result *= base;
    return result;
}

// ��� ��������� ��������� ����� � �������������� ��������� �������
// ����, �������� f(9,2)=8  f(15,2)=16
static inline MemSize round_to_nearest_power_of (MemSize n, MemSize base)
{
    MemSize result;
    uint64 nn = ((uint64)n)*n/base;
    if (nn==0)  return 1;
    for (result=base; (nn/=base*base) != 0; result *= base);
    return result;
}

// ���������� ����� � ������, ���������� �������: "1.234.567"
static inline char* show3 (uint64 n, char *buf)
{
    char *p = buf + 27;
    int i = 4;

    *p = '\0';
    do {
        if (!--i) *--p = '.', i = 3;
        *--p = '0' + (n % 10);
    } while (n /= 10);

    return p;
}

// �������� ������� �� ��������� from �� ������ to
static inline char *replace (char *str, char* from, char to)
{
  char *p;
  for (p=str; *p; p++)
    if (in_set (*p, from))
      *p = to;
  return str;
}

// ��������� �������� �������� �������, ���������������� ��� ����������������� �����
static inline int char2int(char c) {return isdigit(c)? c-'0' : tolower(c)-'a'+10;}

#ifdef FREEARC_WIN
// Windows charset conversion routines
WCHAR *utf8_to_utf16 (const char  *utf8,  WCHAR *utf16);  // Converts UTF-8 string to UTF-16
char  *utf16_to_utf8 (const WCHAR *utf16, char  *utf8);   // Converts UTF-16 string to UTF-8
char  *utf8_to_oem   (const char  *utf8,  char  *oem);    // Converts UTF-8 string to OEM
char  *oem_to_utf8   (const char  *oem,   char  *utf8);   // Converts OEM string to UTF-8
#endif

#ifndef FREEARC_NO_TIMING
// ����� ��������� ����
void EnvSetConsoleTitle (CFILENAME title);  // ���������� ��������� ����������� ����
void EnvResetConsoleTitle (void);  // ������������ ���������, ������� ��� � ������ ������ ���������

// Timing execution
double GetGlobalTime     (void);   // Returns number of wall-clock seconds since some moment
double GetThreadCPUTime  (void);   // Returns number of seconds spent in this thread

// Time-based random number
unsigned time_based_random(void);
#endif

#ifdef __cplusplus

// Register/unregister temporary files that should be deleted on ^Break
class MYFILE;
void registerTemporaryFile   (MYFILE &file);
void unregisterTemporaryFile (MYFILE &file);
void removeTemporaryFiles    (void);

// Checked malloc
static inline void *malloc_msg (unsigned long size = MY_FILENAME_MAX * 4)
{
  void *ptr = malloc(size);
  CHECK (ptr, (s,"ERROR: can't alloc %lu memory bytes", size));
  return ptr;
}

// Checked strdup
static inline char *strdup_msg (char *old)
{
  if (!old) return NULL;
  char *str = (char*) malloc_msg (strlen(old)+1);
  strcpy (str, old);
  return str;
}

}       // extern "C"


/******************************************************************************
** �����, �������������� ������ � ������� *************************************
******************************************************************************/

enum MODE {READ_MODE, WRITE_MODE}; // ����� �������� �����
struct MYFILE
{
  // Mark file as temporary, removed automatically by destructor
  bool is_temp;
  void mark_as_temporary()           {registerTemporaryFile(*this); is_temp = TRUE;}

  int handle;
  char *filename;
  char *utf8name, *utf8lastname, *oemname;

  void SetBaseDir (char *utf8dir)    // Set base dir
  {
    if (utf8dir != utf8name) {
      size_t len = utf8dir ? strlen(utf8dir) : 0;
      CHECK (len + 2 < MY_FILENAME_MAX * 4, (s, "ERROR: base directory path exceeds maximum length"));
      if (len) memcpy (utf8name, utf8dir, len);
      utf8name[len] = '\0';
    }
    if (utf8name[0] != '\0' && !is_path_char (last_char(utf8name))) {
      size_t cur = strlen(utf8name);
      CHECK (cur + 2 < MY_FILENAME_MAX * 4, (s, "ERROR: base directory path exceeds maximum length"));
      utf8name[cur] = PATH_DELIMITER;
      utf8name[cur + 1] = '\0';
    }
    utf8lastname = str_end(utf8name);
  }

  void setname (const char *_filename)
  {
    const char *src = _filename ? _filename : "";
    size_t len = strlen(src);
    size_t used = (size_t)(utf8lastname - utf8name);
    CHECK (used < MY_FILENAME_MAX * 4 && len < (MY_FILENAME_MAX * 4 - used),
           (s, "ERROR: filename exceeds maximum path length"));
    memcpy (utf8lastname, src, len + 1);
    filename = utf8name;
  }
  FILENAME displayname (void)        {return utf8name;}

  // Multi-volume support
  struct VolumeEntry {
    char *name;
    FILESIZE size;
    FILESIZE start_pos;
  };
  int num_vols;
  VolumeEntry *vols;
  int cur_vol_idx;
  FILESIZE virt_pos;
  FILESIZE total_virt_size;

  enum VolumeFmt { VF_NONE = 0, VF_DOT_NUM3, VF_PART_NUM, VF_PART_NUM2 };

  static void format_volume_name(const char *prefix, VolumeFmt fmt, int num, char *out, size_t out_size)
  {
    if (!out || out_size == 0) return;
    switch (fmt) {
      case VF_DOT_NUM3:  snprintf(out, out_size, "%s.%03d", prefix, num); break;
      case VF_PART_NUM2: snprintf(out, out_size, "%s.part%02d.arc", prefix, num); break;
      case VF_PART_NUM:  snprintf(out, out_size, "%s.part%d.arc", prefix, num); break;
      default:           out[0] = 0; break;
    }
  }

  static bool detect_volume_pattern(const char *fn, char *prefix_buf, size_t prefix_size, VolumeFmt *out_fmt, int *start_num)
  {
    if (!fn || !*fn || !prefix_buf || prefix_size == 0 || !out_fmt) return false;
    *out_fmt = VF_NONE;
    size_t len = strlen(fn);
    // 1. Check if fn ends with .NNN (e.g. .001)
    if (len > 4 && fn[len-4] == '.' && isdigit((unsigned char)fn[len-3]) &&
        isdigit((unsigned char)fn[len-2]) && isdigit((unsigned char)fn[len-1])) {
      if (len - 4 >= prefix_size) return false;
      memcpy(prefix_buf, fn, len - 4);
      prefix_buf[len - 4] = 0;
      *out_fmt = VF_DOT_NUM3;
      *start_num = atoi(fn + len - 3);
      return true;
    }
    // 2. Check if fn contains .partN.arc
    const char *part = strstr(fn, ".part");
    if (part) {
      const char *num_start = part + 5;
      if (isdigit((unsigned char)*num_start)) {
        char *endp = NULL;
        long n = strtol(num_start, &endp, 10);
        if (endp && strcasecmp(endp, ".arc") == 0) {
          int digits = (int)(endp - num_start);
          size_t prefix_len = (size_t)(part - fn);
          if (prefix_len >= prefix_size) return false;
          memcpy(prefix_buf, fn, prefix_len);
          prefix_buf[prefix_len] = 0;
          *out_fmt = (digits >= 2 && num_start[0] == '0') ? VF_PART_NUM2 : VF_PART_NUM;
          *start_num = (int)n;
          return true;
        }
      }
    }
    // 3. Check if fn doesn't have .001, but fn.001 exists
    DLL_LOCAL_ARRAY(char, test001, MY_FILENAME_MAX * 4);
    snprintf(test001, DLL_LOCAL_CAP(test001, char, MY_FILENAME_MAX * 4), "%s.001", fn);
    if (file_exists(test001)) {
      if (len >= prefix_size) return false;
      memcpy(prefix_buf, fn, len + 1);
      *out_fmt = VF_DOT_NUM3;
      *start_num = 1;
      return true;
    }
    // 4. Check if fn without .arc + .arc.001 exists
    snprintf(test001, DLL_LOCAL_CAP(test001, char, MY_FILENAME_MAX * 4), "%s.arc.001", fn);
    if (file_exists(test001)) {
      if (len + 4 >= prefix_size) return false;
      snprintf(prefix_buf, prefix_size, "%s.arc", fn);
      *out_fmt = VF_DOT_NUM3;
      *start_num = 1;
      return true;
    }
    return false;
  }

  void init()                             {handle   = -1;
                                           is_temp  = FALSE;
                                           num_vols = 0;
                                           vols     = NULL;
                                           cur_vol_idx = -1;
                                           virt_pos = 0;
                                           total_virt_size = 0;
                                           oemname  = (char*)  malloc_msg (MY_FILENAME_MAX);
                                           utf8name = (char*)  malloc_msg (MY_FILENAME_MAX*4);
                                           utf8lastname = utf8name;
                                           filename = utf8name;
                                           setname("");}

  void setname (MYFILE &base, FILENAME filename) {SetBaseDir (base.utf8name); setname (filename);}

  MYFILE ()                               {init();}
  MYFILE (FILENAME filename)              {init(); setname (filename);}
  MYFILE (MYFILE &base, FILENAME filename){init(); setname (base, filename);}
  MYFILE (FILENAME filename, MODE mode)   {init(); open (filename, mode);}
  virtual void done()                     {tryClose();
                                           if (is_temp)  remove(), unregisterTemporaryFile(*this), is_temp = FALSE;}
  virtual ~MYFILE()                       {done();
                                           free(oemname); free(utf8name);}
  // File operations
  virtual bool exists ()
  {
    if (file_exists(filename)) return true;
    DLL_LOCAL_ARRAY(char, pat_buf, MY_FILENAME_MAX * 4);
    VolumeFmt vfmt = VF_NONE;
    int start_num = 1;
    if (detect_volume_pattern(filename, pat_buf, DLL_LOCAL_CAP(pat_buf, char, MY_FILENAME_MAX * 4), &vfmt, &start_num)) {
      DLL_LOCAL_ARRAY(char, test_name, MY_FILENAME_MAX * 4);
      format_volume_name((const char*)pat_buf, vfmt, start_num, test_name, DLL_LOCAL_CAP(test_name, char, MY_FILENAME_MAX * 4));
      if (file_exists(test_name)) return true;
    }
    return false;
  }
  virtual bool rename (MYFILE &other)     {return rename_file(filename, other.filename) == 0;}
  virtual int  remove ()                  {return remove_file(filename);}

  bool tryOpenWriteDirect (bool nofollow = false)
  {
#ifdef FREEARC_WIN
    (void)nofollow;
    WinUtf16Buf wfn (filename);
    handle = ::_wopen (wfn, O_WRONLY|O_BINARY|O_CREAT|O_TRUNC, S_IREAD|S_IWRITE);
#else
    int flags = O_WRONLY | O_CREAT | O_TRUNC;
    if (nofollow) flags |= O_NOFOLLOW;
    handle =   ::open (filename, flags, S_IREAD|S_IWRITE);
#endif
    return handle>=0;
  }

  bool tryOpen (MODE mode)
  {
    if (mode==WRITE_MODE) {
      BuildPathTo (filename);
      return tryOpenWriteDirect ();
    }
    // Multi-volume detection for READ_MODE
    DLL_LOCAL_ARRAY(char, pat_buf, MY_FILENAME_MAX * 4);
    VolumeFmt vfmt = VF_NONE;
    int start_num = 1;
    if (detect_volume_pattern(filename, pat_buf, DLL_LOCAL_CAP(pat_buf, char, MY_FILENAME_MAX * 4), &vfmt, &start_num)) {
      DLL_LOCAL_ARRAY(char, test_name, MY_FILENAME_MAX * 4);
      int count = 0;
      while (true) {
        format_volume_name((const char*)pat_buf, vfmt, start_num + count, test_name, DLL_LOCAL_CAP(test_name, char, MY_FILENAME_MAX * 4));
        if (!file_exists(test_name))
          break;
        count++;
      }
      if (count > 1 || (count >= 1 && !file_exists(filename)) || (count == 1 && start_num == 1 && strstr(filename, ".001"))) {
        num_vols = count;
        vols = (VolumeEntry*) malloc(num_vols * sizeof(VolumeEntry));
        FILESIZE cur_start = 0;
        for (int i = 0; i < num_vols; i++) {
          format_volume_name((const char*)pat_buf, vfmt, start_num + i, test_name, DLL_LOCAL_CAP(test_name, char, MY_FILENAME_MAX * 4));
          vols[i].name = strdup(test_name);
#ifdef FREEARC_WIN
          DLL_LOCAL_ARRAY(WCHAR, wvol, MY_FILENAME_MAX);
          utf8_to_utf16 (vols[i].name, wvol);
          int vh = ::_wopen (wvol, O_RDONLY|O_BINARY);
          if (vh >= 0) {
            vols[i].size = (FILESIZE)_filelengthi64(vh);
            ::close(vh);
          } else {
            vols[i].size = 0;
          }
#else
          int vh = ::open(vols[i].name, O_RDONLY);
          if (vh >= 0) {
            vols[i].size = (FILESIZE)myfilelength(vh);
            ::close(vh);
          } else {
            vols[i].size = 0;
          }
#endif
          vols[i].start_pos = cur_start;
          cur_start += vols[i].size;
        }
        total_virt_size = cur_start;
        virt_pos = 0;
        cur_vol_idx = 0;
#ifdef FREEARC_WIN
        DLL_LOCAL_ARRAY(WCHAR, wvol0, MY_FILENAME_MAX);
        utf8_to_utf16 (vols[0].name, wvol0);
        handle = ::_wopen (wvol0, O_RDONLY|O_BINARY);
#else
        handle = ::open(vols[0].name, O_RDONLY);
#endif
        return handle >= 0;
      }
    }
#ifdef FREEARC_WIN
    WinUtf16Buf wfn (filename);
    handle = ::_wopen (wfn, O_RDONLY|O_BINARY, S_IREAD|S_IWRITE);
#else
    handle =   ::open (filename, O_RDONLY, S_IREAD|S_IWRITE);
#endif
    return handle>=0;
  }

  MYFILE& open (MODE mode)
  {
    bool success = tryOpen(mode);
    CHECK (success, (s,"ERROR: can't open file %s", utf8name));
    return *this;
  }

  MYFILE& open (FILENAME _filename, MODE mode)
  {
    setname (_filename);
    return open (mode);
  }

  void SetFileDateTime (time_t mtime)   {::SetFileDateTime (filename, mtime);}
  void closeWithMeta (time_t mtime, unsigned int mode, bool apply_mode)
  {
    bool dt_done = false, mode_done = !apply_mode;
    if (handle >= 0) {
      dt_done = ::SetFileDateTimeHandle (handle, mtime);
#ifndef _WIN32
      if (apply_mode)
        mode_done = (::fchmod (handle, mode & 0777) == 0);
#endif
    }
    close();
    if (!dt_done) SetFileDateTime (mtime);
#ifndef _WIN32
    if (!mode_done) ::chmod (filename, mode & 0777);
#endif
  }
  void close()
  {
    if (handle >= 0) {
      CHECK (::close(handle)==0, (s,"ERROR: can't close file %s", utf8name));
      handle = -1;
    }
    if (vols) {
      for (int i = 0; i < num_vols; i++)
        free(vols[i].name);
      free(vols);
      vols = NULL;
      num_vols = 0;
      cur_vol_idx = -1;
    }
  }
  bool isopen()    {return handle>=0;}
  void tryClose()
  {
    if (handle >= 0) {
      ::close(handle);
      handle = -1;
    }
    if (vols) {
      for (int i = 0; i < num_vols; i++)
        free(vols[i].name);
      free(vols);
      vols = NULL;
      num_vols = 0;
      cur_vol_idx = -1;
    }
  }

#ifdef FREEARC_WIN
  FILESIZE size    ()                {return num_vols > 0 ? total_virt_size : _filelengthi64 (handle);}
  FILESIZE curpos  ()                {return num_vols > 0 ? virt_pos : _lseeki64 (handle, 0,   SEEK_CUR);}
  void     seek    (FILESIZE pos)
  {
    if (num_vols > 0) {
      CHECK(pos <= total_virt_size, (s,"ERROR: file seek operation failed"));
      virt_pos = pos;
      int target = num_vols - 1;
      for (int i = 0; i < num_vols - 1; i++) {
        if (pos < vols[i].start_pos + vols[i].size) {
          target = i;
          break;
        }
      }
      if (cur_vol_idx != target) {
        if (handle >= 0) ::close(handle);
        DLL_LOCAL_ARRAY(WCHAR, wvol, MY_FILENAME_MAX);
        utf8_to_utf16 (vols[target].name, wvol);
        handle = ::_wopen(wvol, O_RDONLY|O_BINARY);
        CHECK(handle >= 0, (s,"ERROR: can't open volume %s", vols[target].name));
        cur_vol_idx = target;
      }
      FILESIZE off = pos - vols[target].start_pos;
      CHECK( _lseeki64 (handle, off, SEEK_SET) == (off_t)off, (s,"ERROR: file seek operation failed"));
    } else {
      CHECK( _lseeki64 (handle, pos, SEEK_SET) == pos, (s,"ERROR: file seek operation failed"));
    }
  }
#else
  FILESIZE size    ()                {return num_vols > 0 ? total_virt_size : myfilelength (handle);}
  FILESIZE curpos  ()                {return num_vols > 0 ? virt_pos : lseek (handle, 0,   SEEK_CUR);}
  void     seek    (FILESIZE pos)
  {
    if (num_vols > 0) {
      CHECK(pos <= total_virt_size, (s,"ERROR: file seek operation failed"));
      virt_pos = pos;
      int target = num_vols - 1;
      for (int i = 0; i < num_vols - 1; i++) {
        if (pos < vols[i].start_pos + vols[i].size) {
          target = i;
          break;
        }
      }
      if (cur_vol_idx != target) {
        if (handle >= 0) ::close(handle);
        handle = ::open(vols[target].name, O_RDONLY);
        CHECK(handle >= 0, (s,"ERROR: can't open volume %s", vols[target].name));
        cur_vol_idx = target;
      }
      FILESIZE off = pos - vols[target].start_pos;
      CHECK( lseek (handle, off, SEEK_SET) == (off_t)off, (s,"ERROR: file seek operation failed"));
    } else {
      CHECK( lseek (handle, pos, SEEK_SET) == pos, (s,"ERROR: file seek operation failed"));
    }
  }
#endif

  FILESIZE tryRead (void *buf, FILESIZE size)
  {
    if (size <= 0) return 0;
    if (handle < 0) return -1;
    if (num_vols > 0) {
      if (virt_pos >= total_virt_size) return 0;
      char *dst = (char*)buf;
      FILESIZE total_read = 0;
      while (total_read < size && virt_pos < total_virt_size) {
        int v = cur_vol_idx;
        FILESIZE left_in_vol = (vols[v].start_pos + vols[v].size > virt_pos)
                             ? (vols[v].start_pos + vols[v].size - virt_pos) : 0;
        if (left_in_vol == 0) {
          if (v + 1 >= num_vols) break;
          cur_vol_idx = v + 1;
          if (handle >= 0) ::close(handle);
#ifdef FREEARC_WIN
          DLL_LOCAL_ARRAY(WCHAR, wvol, MY_FILENAME_MAX);
          utf8_to_utf16 (vols[cur_vol_idx].name, wvol);
          handle = ::_wopen(wvol, O_RDONLY|O_BINARY);
#else
          handle = ::open(vols[cur_vol_idx].name, O_RDONLY);
#endif
          CHECK(handle >= 0, (s,"ERROR: can't open volume %s", vols[cur_vol_idx].name));
#ifdef FREEARC_WIN
          _lseeki64(handle, 0, SEEK_SET);
#else
          lseek(handle, 0, SEEK_SET);
#endif
          continue;
        }
        FILESIZE want = size - total_read;
        if (want > left_in_vol) want = left_in_vol;
        size_t to_read = (size_t)want;
#ifdef FREEARC_WIN
        if (to_read > 0x7FFFFFFF) to_read = 0x7FFFFFFF;
#endif
        int res = ::read(handle, dst + total_read, to_read);
        if (res <= 0) break;
        total_read += res;
        virt_pos += res;
      }
      return total_read;
    } else {
      size_t to_read = (size_t)size;
#ifdef FREEARC_WIN
      if (to_read > 0x7FFFFFFF) to_read = 0x7FFFFFFF;
#endif
      int result = ::read (handle, buf, to_read);
      CHECK(result>=0, (s,"ERROR: file read operation failed"));
      return result;
    }
  }
  void     read    (void *buf, FILESIZE size)   {CHECK (tryRead (buf, size) == size, (s,"ERROR: can't read %lu bytes", (unsigned long)size));}
  void     write   (void *buf, FILESIZE size)
  {
    const char *src = (const char*)buf;
    FILESIZE left = size;
    while (left > 0) {
      size_t chunk = (left > (FILESIZE)0x40000000) ? (size_t)0x40000000 : (size_t)left;
      ssize_t w = ::write (handle, src, (unsigned int)chunk);
      if (w < 0) {
#ifndef FREEARC_WIN
        if (errno == EINTR) continue;
#endif
        CHECK (FALSE, (s,"ERROR: file write operation failed"));
      }
      CHECK (w > 0, (s,"ERROR: file write operation failed"));
      src += (size_t)w;
      left -= (FILESIZE)w;
    }
  }
};


struct MYDIR : MYFILE
{
  int create_dir() {return ::create_dir(filename);}
  int remove_dir() {return ::remove_dir(filename);}
  int dir_exists() {return ::dir_exists(filename);}
  virtual int remove ()  {return remove_dir();}

  // Make it a temporary directory, removed automatically by destructor
  bool create_tempdir()
  {
    const char *tdir = GetTempDir();
    if (!tdir) return FALSE;
    snprintf(utf8name, MY_FILENAME_MAX * 4, "%s", tdir);
    SetBaseDir (utf8name);
#ifndef FREEARC_WIN
    char tmpl[MY_FILENAME_MAX * 4];
    int tn = snprintf(tmpl, sizeof(tmpl), "%s%sfreearcXXXXXX",
                      utf8name, (utf8name[0] && utf8name[strlen(utf8name)-1] == '/') ? "" : "/");
    if (tn > 0 && (size_t)tn < sizeof(tmpl) && mkdtemp(tmpl) != NULL) {
      const char *base = strrchr(tmpl, '/');
      setname((FILENAME)(base ? base + 1 : tmpl));
      mark_as_temporary();
      return TRUE;
    }
#endif
    for (unsigned i = time_based_random(), cnt=0; cnt<1000; cnt++)
    {
        i = i*54322457 + 137;
        char dirname[64];
        snprintf(dirname, sizeof(dirname), "freearc%u", i);
        setname(dirname);
        BuildPathTo(filename);
        if (create_dir() == 0)   {mark_as_temporary(); return TRUE;}  // Success
    }
    return FALSE;                                                     // Fail
  }
  virtual ~MYDIR()  {done();}
};


/******************************************************************************
** Bounds-checked arrays ******************************************************
******************************************************************************/

#ifdef DEBUG
#define ARRAYD(type,name,size)  Array<type> name
template <class ELEM>
struct Array
{
    int n;
    ELEM *p;
    Array(int _n)             {n=_n; p=(ELEM*)malloc_msg(sizeof(ELEM)*n);}
    ~Array()                  {free(p);}
    ELEM& operator [](int i)  {CHECK( 0<=i && i<n, (s,"INDEXING ERROR: %d instead of [0,%d)", i, n));
                               return p[i];}
    operator void*()          {return p;}
};
#else
#define ARRAYD(type,name,size)  type name[size]
#endif

#endif  // __cplusplus

/******************************************************************************
** END. ***********************************************************************
******************************************************************************/

#endif  // FREEARC_COMMON_H
