#pragma once

// ��������� �������, ��������� FreeArc:
//   ������ � ������������� Footer ����� � ������ ����������
#include <stdlib.h>
#include <stdio.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <string.h>
#include <ctype.h>
#include <string>
#include <new>

#include "Environment.h"
#include "Compression/Compression.h"
#include "WinCompat.h"
#include <utility>
#include <vector>

static inline bool is_path_sep_char(char c)
{
  return c == '/' || c == '\\';
}

static inline bool is_win_dos_device_name(const char *seg, size_t len)
{
  size_t stem = 0;
  while (stem < len && seg[stem] != '.') stem++;
  while (stem > 0 && seg[stem - 1] == ' ') stem--;
  if (stem == 3) {
    if (strncasecmp(seg, "CON", 3) == 0 || strncasecmp(seg, "PRN", 3) == 0 ||
        strncasecmp(seg, "AUX", 3) == 0 || strncasecmp(seg, "NUL", 3) == 0)
      return true;
  } else if (stem == 4) {
    if ((strncasecmp(seg, "COM", 3) == 0 || strncasecmp(seg, "LPT", 3) == 0) &&
        seg[3] >= '1' && seg[3] <= '9')
      return true;
  } else if (stem == 6 && strncasecmp(seg, "CONIN$", 6) == 0) {
    return true;
  } else if (stem == 7 && strncasecmp(seg, "CONOUT$", 7) == 0) {
    return true;
  }
  return false;
}

static inline bool is_safe_archive_relpath(const char *p)
{
  if (!p || !*p) return false;
  if (is_path_sep_char(p[0])) return false;
  if (isalpha((unsigned char)p[0]) && p[1] == ':') return false;
#ifdef FREEARC_WIN
  if (strchr(p, ':') != NULL) return false;
#endif
  const char *cur = p;
  while (*cur) {
    while (*cur && is_path_sep_char(*cur)) cur++;
    if (!*cur) break;
    const char *seg = cur;
    while (*cur && !is_path_sep_char(*cur)) cur++;
    size_t slen = (size_t)(cur - seg);
    if (slen == 1 && seg[0] == '.') continue;
    if (slen == 2 && seg[0] == '.' && seg[1] == '.') return false;
#ifdef FREEARC_WIN
    size_t tlen = slen;
    while (tlen > 0 && (seg[tlen - 1] == '.' || seg[tlen - 1] == ' ')) tlen--;
    if (tlen == 0 || tlen != slen) return false;
    if (is_win_dos_device_name(seg, slen)) return false;
#endif
  }
  return true;
}

static inline bool is_safe_symlink_target(const char *entry_relpath, const char *target)
{
  if (!entry_relpath || !*entry_relpath || !target || !*target) return false;
  if (is_path_sep_char(target[0])) return false;
  if (isalpha((unsigned char)target[0]) && target[1] == ':') return false;

  // Count lexical parent depth inside the extraction root.
  int seg_count = 0;
  const char *p = entry_relpath;
  while (*p) {
    while (*p && is_path_sep_char(*p)) p++;
    if (!*p) break;
    const char *seg = p;
    while (*p && !is_path_sep_char(*p)) p++;
    size_t slen = (size_t)(p - seg);
    if (slen == 1 && seg[0] == '.') continue;
    seg_count++;
  }
  if (seg_count == 0) return false;
  int depth = seg_count - 1;

  p = target;
  while (*p) {
    while (*p && is_path_sep_char(*p)) p++;
    if (!*p) break;
    const char *seg = p;
    while (*p && !is_path_sep_char(*p)) p++;
    size_t slen = (size_t)(p - seg);
    if (slen == 1 && seg[0] == '.') continue;
    size_t tlen = slen;
    while (tlen > 0 && (seg[tlen - 1] == '.' || seg[tlen - 1] == ' ')) tlen--;
    if (tlen == 0) {
      depth--;
      if (depth < 0) return false;
    } else {
      depth++;
    }
  }
  return true;
}

#ifndef FREEARC_WIN
/* Resolve a symlink target component-by-component from parent(link_fullpath),
 * following any already-existing symlinks on disk (bounded hop count) so
 * chained symlinks cannot escape base_dir. Rejects absolute targets. */
static inline bool is_symlink_target_resolved_under_base(const char *base_dir,
                                                         const char *link_fullpath,
                                                         const char *target,
                                                         bool allow_equal = true)
{
  if (!link_fullpath || !*link_fullpath || !target || !*target) return false;
  if (is_path_sep_char(target[0])) return false;

  char rbuf[PATH_MAX];
  const char *base_in = (base_dir && *base_dir) ? base_dir : ".";
  if (!realpath(base_in, rbuf)) return false;
  std::string base_real(rbuf);
  while (base_real.size() > 1 && base_real.back() == '/') base_real.pop_back();

  std::string link_s(link_fullpath);
  while (link_s.size() > 1 && link_s.back() == '/') link_s.pop_back();
  size_t lsl = link_s.rfind('/');
  std::string parent_in = (lsl == std::string::npos) ? "." : (lsl == 0 ? "/" : link_s.substr(0, lsl));
  if (!realpath(parent_in.c_str(), rbuf)) return false;
  std::string cur(rbuf);
  while (cur.size() > 1 && cur.back() == '/') cur.pop_back();

  auto push_rev = [](std::vector<std::string> &stk, const char *s) {
    std::vector<std::string> segs;
    const char *p = s;
    while (*p) {
      while (*p && is_path_sep_char(*p)) p++;
      if (!*p) break;
      const char *beg = p;
      while (*p && !is_path_sep_char(*p)) p++;
      segs.push_back(std::string(beg, (size_t)(p - beg)));
    }
    for (size_t i = segs.size(); i > 0; i--)
      stk.push_back(segs[i - 1]);
  };

  std::vector<std::string> pending;
  push_rev(pending, target);
  int hops = 0;
  while (!pending.empty()) {
    std::string seg = pending.back();
    pending.pop_back();
    if (seg.empty() || seg == ".") continue;
    if (seg == "..") {
      size_t sl = cur.rfind('/');
      if (sl == std::string::npos || sl == 0) cur = "/";
      else cur.resize(sl);
      continue;
    }
    std::string next = (cur == "/") ? ("/" + seg) : (cur + "/" + seg);
    struct stat st;
    if (lstat(next.c_str(), &st) == 0 && S_ISLNK(st.st_mode)) {
      if (++hops > 40) return false;
      char ltgt[PATH_MAX];
      ssize_t n = readlink(next.c_str(), ltgt, sizeof(ltgt) - 1);
      if (n <= 0) return false;
      ltgt[n] = '\0';
      if (is_path_sep_char(ltgt[0])) return false;
      push_rev(pending, ltgt);
      continue;
    }
    cur = next;
  }

  if (cur.size() == base_real.size())
    return allow_equal && (cur == base_real);
  if (cur.size() < base_real.size()) return false;
  if (cur.compare(0, base_real.size(), base_real) != 0) return false;
  return base_real == "/" || cur[base_real.size()] == '/';
}
#endif

static inline bool is_link_path(const char *path)
{
#ifdef FREEARC_WIN
  WinUtf16Buf wfn(path);
  DWORD attr = GetFileAttributesW(wfn);
  return (attr != INVALID_FILE_ATTRIBUTES) && ((attr & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
#else
  struct stat st;
  if (lstat(path, &st) != 0) return false;
  return S_ISLNK(st.st_mode);
#endif
}

static inline bool path_has_symlink_component(const char *fullpath, size_t base_len, bool include_leaf)
{
  if (!fullpath || !*fullpath) return false;
  size_t len = strlen(fullpath);
  if (base_len > len) base_len = len;
  char stack_buf[512];
  char *buf = (len + 1 <= sizeof(stack_buf)) ? stack_buf : (char*)malloc(len + 1);
  if (!buf) return true;
  memcpy(buf, fullpath, len + 1);

  bool found = false;
  size_t pos = base_len;
  while (pos < len) {
    while (pos < len && is_path_sep_char(buf[pos])) pos++;
    if (pos >= len) break;
    while (pos < len && !is_path_sep_char(buf[pos])) pos++;
    if (!include_leaf && pos >= len) break;
    char saved = buf[pos];
    buf[pos] = '\0';
    if (is_link_path(buf)) {
      found = true;
      buf[pos] = saved;
      break;
    }
    buf[pos] = saved;
  }
  if (buf != stack_buf) free(buf);
  return found;
}

static inline bool is_resolved_path_under_base(const char *base_dir, const char *fullpath, bool allow_equal = false)
{
#ifdef FREEARC_WIN
  if (!fullpath || !*fullpath) return false;
  std::wstring base_probe = (base_dir && *base_dir) ? win_utf8_to_wide(base_dir) : L".";
  std::wstring targ_probe = win_utf8_to_wide(fullpath);
  if (base_probe.empty() || targ_probe.empty()) return false;
  DWORD bsz = GetFullPathNameW(base_probe.c_str(), 0, NULL, NULL);
  DWORD tsz = GetFullPathNameW(targ_probe.c_str(), 0, NULL, NULL);
  if (bsz == 0 || tsz == 0) return false;
  std::wstring base_full(bsz + 2, L'\0');
  std::wstring targ_full(tsz + 1, L'\0');
  DWORD bn = GetFullPathNameW(base_probe.c_str(), bsz + 1, &base_full[0], NULL);
  DWORD tn = GetFullPathNameW(targ_probe.c_str(), tsz + 1, &targ_full[0], NULL);
  if (bn == 0 || bn > bsz || tn == 0 || tn > tsz) return false;
  base_full.resize(bn);
  targ_full.resize(tn);
  while (base_full.size() > 3 && (base_full.back() == L'\\' || base_full.back() == L'/'))
    base_full.pop_back();
  while (targ_full.size() > 3 && (targ_full.back() == L'\\' || targ_full.back() == L'/'))
    targ_full.pop_back();
  if (targ_full.size() == base_full.size()) {
    return allow_equal && (_wcsicmp(targ_full.c_str(), base_full.c_str()) == 0);
  }
  if (targ_full.size() < base_full.size()) return false;
  if (_wcsnicmp(targ_full.c_str(), base_full.c_str(), base_full.size()) != 0) return false;
  wchar_t last = base_full.back();
  if (last == L'\\' || last == L'/') return true;
  wchar_t next = targ_full[base_full.size()];
  return next == L'\\' || next == L'/';
#else
  if (!fullpath || !*fullpath) return false;
  auto resolve_path_lenient = [](const char *in_path, std::string &out_path) -> bool {
    if (!in_path || !*in_path) return false;
    char resolved[PATH_MAX];
    if (realpath(in_path, resolved)) {
      out_path = resolved;
      while (out_path.size() > 1 && out_path.back() == '/') out_path.pop_back();
      return true;
    }
    std::string cur(in_path);
    while (cur.size() > 1 && cur.back() == '/') cur.pop_back();
    std::string tail;
    for (;;) {
      size_t sl = cur.rfind('/');
      if (sl == std::string::npos) {
        if (!realpath(".", resolved)) return false;
        out_path = resolved;
        tail = tail.empty() ? cur : (cur + "/" + tail);
        break;
      }
      std::string comp = cur.substr(sl + 1);
      if (comp != "." && !comp.empty())
        tail = tail.empty() ? comp : (comp + "/" + tail);
      std::string parent = (sl == 0) ? "/" : cur.substr(0, sl);
      if (realpath(parent.c_str(), resolved)) {
        out_path = resolved;
        break;
      }
      if (sl == 0) return false;
      cur = parent;
    }
    while (out_path.size() > 1 && out_path.back() == '/') out_path.pop_back();
    size_t pos = 0;
    while (pos < tail.size()) {
      size_t nx = tail.find('/', pos);
      std::string seg = (nx == std::string::npos) ? tail.substr(pos) : tail.substr(pos, nx - pos);
      pos = (nx == std::string::npos) ? tail.size() : nx + 1;
      if (seg.empty() || seg == ".") continue;
      if (seg == "..") {
        size_t sl = out_path.rfind('/');
        if (sl == std::string::npos || sl == 0) out_path = "/";
        else out_path.resize(sl);
        continue;
      }
      if (out_path != "/") out_path.push_back('/');
      out_path.append(seg);
    }
    return true;
  };
  std::string base_real, targ_real;
  const char *bp = (base_dir && *base_dir) ? base_dir : ".";
  if (!resolve_path_lenient(bp, base_real)) return false;
  if (!resolve_path_lenient(fullpath, targ_real)) return false;
  size_t blen = base_real.size();
  size_t tlen = targ_real.size();
  if (tlen == blen) return allow_equal && targ_real == base_real;
  if (tlen < blen) return false;
  if (targ_real.compare(0, blen, base_real) != 0) return false;
  return (blen == 1 && base_real[0] == '/') || targ_real[blen] == '/';
#endif
}

#define aSIGNATURE make4byte(65,114,67,1)  /* ��������� ������� FreeArc: ArC */
#define MAX_FOOTER_DESCRIPTOR_SIZE 4096    /* ������������ ������ ����������� ����� ������ */

static char *g_archive_password = NULL;
static const char *g_archive_password_bytes = NULL;
static size_t g_archive_password_len = 0;
static inline void SetArchivePassword (char *p) {
  g_archive_password = p;
  g_archive_password_bytes = p;
  g_archive_password_len = p ? strlen(p) : 0;
}
static inline void SetArchivePasswordBytes (const char *p, size_t len) {
  g_archive_password = (char*)p;
  g_archive_password_bytes = p;
  g_archive_password_len = p ? len : 0;
}
static inline char *GetArchivePassword (void)   { return g_archive_password; }
static inline const char *GetArchivePasswordBytes (size_t *out_len) {
  if (out_len) *out_len = g_archive_password_len;
  return g_archive_password_bytes;
}

#if defined(FREEARC_LIBRARY) || defined(FREEARC_GUI)
#ifdef FREEARC_LIBRARY
extern int freearc_dll_ask_password(int attempt);
static inline int freearc_prompt_password(int attempt) { return freearc_dll_ask_password(attempt); }
#else
extern int sfx_gui_ask_password(int attempt);
static inline int freearc_prompt_password(int attempt) { return sfx_gui_ask_password(attempt); }
#endif
static inline int ResolveArchiveBlockPassword (char *compressor, char *resolved)
{
  int attempt = 0;
  for (;;) {
    size_t plen = 0;
    const char *pbytes = GetArchivePasswordBytes(&plen);
    int prc = ApplyPasswordBytesToCompressor (compressor, pbytes, plen, resolved);
    if (prc != FREEARC_ERRCODE_GENERAL && prc != FREEARC_ERRCODE_BAD_COMPRESSED_DATA)
      return prc;
    int action = freearc_prompt_password (attempt++);
    if (action == 'q') return FREEARC_ERRCODE_OPERATION_TERMINATED;
    if (action != 'y') return prc;
  }
}
#endif

/******************************************************************************
** �����, ����������� �������, ������� ���� ������ :) *************************
******************************************************************************/
#ifdef __cplusplus
template <typename T> class ARRAY
{
public:
  int size;                         // ���-�� ��������� � �������
  T  *data;                         // ������, ���������� � �������
  bool autodelete;                  // ������������� ������� data ��� �������� ������ �������

  void setsize (int _size)          {CHECK(_size >= 0, (s,"ERROR: archive structure corrupted (negative array size)")); size = _size; data = size? new (std::nothrow) T[size] : NULL; CHECK(size==0 || data!=NULL, (s,"ERROR: not enough memory")); autodelete=TRUE;}
  void resize (int _size)           {if(autodelete) delete[] data; setsize(_size);}   // �������� ����� ��� ������������� �������
  void set (int _size, void* ptr)   {resize(0); size=_size, data=(T*)ptr, autodelete=FALSE;}  // ������������ � �������� ����������� ������� ��������� ����� � ������
  ARRAY (int _size=0)               {setsize (_size);}       // ������� ������ � ������ _size
  ~ARRAY()                          {resize(0);}
  T& operator[] (int i)             {return data[i];}
  T& operator() (int i)             {return data[i];}
};

#endif  // __cplusplus


/******************************************************************************
** �������� ��� ������� �����, ������������ � ��������� ***********************
******************************************************************************/
typedef time_t   XFILETIME;        // ����/����� �����
typedef int      BOOL;             // ��������� ���
typedef uint32   CRC;              // CRC �����
typedef char*    COMPRESSOR;       // ����� ������
typedef int      BLOCKTYPE;        // ��� ��������� �����:
enum {DESCR_BLOCK=0, HEADER_BLOCK, DATA_BLOCK, DIR_BLOCK, FOOTER_BLOCK, RECOVERY_BLOCK};

struct BLOCK                       // ���������� � ����� ������
{
  BLOCKTYPE  type;
  COMPRESSOR compressor;
  FILESIZE   pos;
  FILESIZE   origsize;
  FILESIZE   compsize;
  CRC        crc;
};

struct BLOCK_DESCRIPTOR : BLOCK {};// ���������� ����� ������


/******************************************************************************
** ������ ������ ������ *******************************************************
******************************************************************************/
class MEMORY_BUFFER
{
public:
    char *buf;         // ����� ������ ������, ��������� ��� ������������ ������
    char *origbuf;
    char *bufend;      // ����� ����� ������, ������������ ��� �������� ������ �� ��� �������
    char *p;           // ������� ��������� ������

    MEMORY_BUFFER () {buf = NULL; origbuf = NULL;}
    ~MEMORY_BUFFER() {free (buf); free (origbuf);}

    // ������������ ����� ��� ������ ������ �� ����� `file` � ������� `pos` ����� `len`
    MEMORY_BUFFER& open (MYFILE &file, FILESIZE pos, FILESIZE size)
    {
      free (buf);
      buf = NULL;
      free (origbuf);
      origbuf = NULL;
      FILESIZE arc_sz = file.size();
      CHECK (pos >= 0 && size >= 0 && pos <= arc_sz && size <= (arc_sz - pos) && size <= (FILESIZE)(256 * mb),
             (s,"ERROR: archive structure corrupted (invalid block range)"));
      buf = (char*) calloc ((size_t)size + 8, 1);
      CHECK (buf, (s,"ERROR: can't alloc %lu memory bytes", (unsigned long)(size+8)));
      file.seek (pos);
      file.read (buf, size);
      p=buf, bufend=p+size;
      return *this;
    }

    MEMORY_BUFFER& openCompressedCheckCRC (COMPRESSOR compressor, FILESIZE origsize, MYFILE &file, FILESIZE pos, FILESIZE compsize, CRC right_crc)
    {
      open (file, pos, compsize);
      CHECK (origsize >= 0 && origsize <= (FILESIZE)(256 * mb),
             (s,"ERROR: archive structure corrupted (invalid uncompressed block size)"));
      free (origbuf);
      origbuf = (char*) calloc ((size_t)origsize + 8, 1);
      CHECK (origbuf, (s,"ERROR: can't alloc %lu memory bytes", (unsigned long)(origsize+8)));
      char resolved[MAX_METHOD_STRLEN];
      resolved[0] = 0;
      struct ResolvedWiper {
        char *p;
        size_t n;
        ~ResolvedWiper() {
          volatile char *vp = (volatile char *)p;
          for (size_t k = 0; k < n; k++) vp[k] = 0;
        }
      } _resolved_wiper = {resolved, sizeof(resolved)};
#if defined(FREEARC_LIBRARY) || defined(FREEARC_GUI)
      int prc = ResolveArchiveBlockPassword (compressor, resolved);
#ifdef FREEARC_LIBRARY
      if (prc < 0) {
        free(origbuf);
        origbuf = NULL;
        freearc_dll_set_errcode (prc == FREEARC_ERRCODE_BAD_COMPRESSED_DATA ? FREEARC_ERRCODE_BAD_COMPRESSED_DATA :
                                 prc == FREEARC_ERRCODE_OPERATION_TERMINATED ? FREEARC_ERRCODE_OPERATION_TERMINATED :
                                 prc == FREEARC_ERRCODE_NOT_ENOUGH_MEMORY ? FREEARC_ERRCODE_NOT_ENOUGH_MEMORY :
                                 prc == FREEARC_ERRCODE_GENERAL ? FREEARC_ERRCODE_GENERAL :
                                 FREEARC_ERRCODE_INVALID_COMPRESSOR);
      }
#endif
      CHECK (prc!=FREEARC_ERRCODE_OPERATION_TERMINATED, (s,"ERROR: operation terminated by user"));
#else
      size_t plen = 0;
      const char *pbytes = GetArchivePasswordBytes(&plen);
      int prc = ApplyPasswordBytesToCompressor (compressor, pbytes, plen, resolved);
#endif
      CHECK (prc!=FREEARC_ERRCODE_GENERAL, (s,"ERROR: archive is encrypted, use -pPassword"));
      CHECK (prc!=FREEARC_ERRCODE_BAD_COMPRESSED_DATA, (s,"ERROR: wrong password"));
      CHECK (prc!=FREEARC_ERRCODE_NOT_ENOUGH_MEMORY, (s,"ERROR: KDF decompression memory exceeds -ld limit or out of memory"));
      CHECK (prc>=0, (s,"ERROR: unsupported compression method \"%s\"", compressor));
      {
        extern uint64 GetEncryptionRuntimeDecompLimit (void);
        uint64 rt_lim = GetEncryptionRuntimeDecompLimit();
        if (rt_lim > 0) {
          char lim_tmp[MAX_METHOD_STRLEN];
          strncopy(lim_tmp, resolved, sizeof(lim_tmp));
          CMETHOD lim_arr[MAX_METHODS_IN_COMPRESSOR];
          int lim_n = split(lim_tmp, COMPRESSION_METHODS_DELIMITER, lim_arr, MAX_METHODS_IN_COMPRESSOR);
          uint64 total_req = 0;
          for (int li = 0; li < lim_n; li++) {
            MemSize m1 = GetDecompressionMem(lim_arr[li]);
            if (m1 == (MemSize)FREEARC_ERRCODE_INVALID_COMPRESSOR) continue;
            uint64 mreq = GetDecompressionMem64(lim_arr[li]);
            if (mreq > UINT64_MAX - total_req) { total_req = UINT64_MAX; break; }
            total_req += mreq;
          }
          if (total_req > rt_lim) {
            free(origbuf);
            origbuf = NULL;
#ifdef FREEARC_LIBRARY
            freearc_dll_set_errcode(FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);
#endif
            CHECK(false, (s, "ERROR: control block decompression requires %llu MB, exceeding -ld limit of %llu MB",
                          (unsigned long long)((total_req + 1048575ULL) / 1048576ULL),
                          (unsigned long long)((rt_lim + 1048575ULL) / 1048576ULL)));
          }
        }
      }
      int result = DecompressMem (resolved, buf, compsize, origbuf, origsize);
#ifdef FREEARC_LIBRARY
      if (result != origsize) {
        free(origbuf);
        origbuf = NULL;
        freearc_dll_set_errcode (result < 0 ? result : FREEARC_ERRCODE_BAD_COMPRESSED_DATA);
      }
#endif
      if (result==FREEARC_ERRCODE_INVALID_COMPRESSOR) {
        char safe_m[MAX_METHOD_STRLEN];
        HideEncryptionKeys (resolved, safe_m);
        CHECK (false, (s,"ERROR: unsupported compression method \"%s\"", safe_m));
      }
      CHECK (result==origsize, (s,"ERROR: archive structure corrupted (decompression of control block failed)"));
      free(buf), p=buf=origbuf, origbuf=NULL, bufend=buf+origsize;
      CRC crc = CalcCRC (buf, origsize);
#ifdef FREEARC_LIBRARY
      if (crc != right_crc) freearc_dll_set_errcode (FREEARC_ERRCODE_BAD_COMPRESSED_DATA);
#endif
      CHECK (crc==right_crc, (s,"ERROR: archive structure corrupted (control block failed CRC check)"))
      return *this;
    }

    // ��������� ������ �� ����� � ����� � ��������� ������������ �� CRC ��������, ����������� � ��������� ������ ���� ������
    MEMORY_BUFFER& openWithCRCAtEnd (MYFILE &file, FILESIZE pos, FILESIZE size)
    {
      open (file, pos, size);
      CHECK (size >= (FILESIZE)sizeof(CRC), (s,"ERROR: archive structure corrupted (descriptor too small)"));
      bufend -= sizeof(CRC);
      CRC right_crc;
      memcpy (&right_crc, bufend, sizeof(CRC));
      CRC crc = CalcCRC (buf, size-sizeof(CRC));
#if !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
      if (crc != right_crc && GetCRCPoly() == DEFAULT_CRC_POLY &&
          (right_crc & 0xF0000000u) == 0xF0000000u &&
          size > sizeof(CRC) && size <= MAX_FOOTER_DESCRIPTOR_SIZE) {
        CRC alt = INIT_CRC;
        for (FILESIZE k = 0; k < size - (FILESIZE)sizeof(CRC); k++) {
          alt ^= (uint8)buf[k];
          for (int b = 0; b < 8; b++)
            alt = (alt & 1u) ? ((alt >> 1) ^ 0x0895171bu) : (alt >> 1);
        }
        if ((alt ^ INIT_CRC) == right_crc) {
          fprintf(stderr, "NOTE: descriptor CRC matches non-standard reflected CRC-32 polynomial 0x0895171b; retry with --crc-poly=0x0895171b\n");
        }
      }
#endif
      CHECK (crc==right_crc, (s,"ERROR: archive structure corrupted (descriptor failed CRC check)"))
      return *this;
    }


    bool eof ()         {return p>=bufend;}
    void skip (int n)   {CHECK(n>=0 && (size_t)n <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); p+=n;}
    // ��������� ����� ����� � ������� � ���������� ������
    uint64 readInteger()
    {
      CHECK (p < bufend, (s,"ERROR: archive structure corrupted (bad data)"));
      uint8 b0 = *p;
           if ((b0&  1)==  0)  {uint8  v; memcpy(&v, p, 1); skip(1); return (uint64)(v >> 1);}
      else if ((b0&  3)==  1)  {CHECK(2 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint16 v; memcpy(&v, p, 2); skip(2); return (uint64)(v >> 2);}
      else if ((b0&  7)==  3)  {CHECK(3 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint32 v=0; memcpy(&v, p, 3); skip(3); return (uint64)(v >> 3);}
      else if ((b0& 15)==  7)  {CHECK(4 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint32 v; memcpy(&v, p, 4); skip(4); return (uint64)(v >> 4);}
      else if ((b0& 31)== 15)  {CHECK(5 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint64 v=0; memcpy(&v, p, 5); skip(5); return v >> 5;}
      else if ((b0& 63)== 31)  {CHECK(6 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint64 v=0; memcpy(&v, p, 6); skip(6); return v >> 6;}
      else if ((b0&127)== 63)  {CHECK(7 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint64 v=0; memcpy(&v, p, 7); skip(7); return v >> 7;}
      else if ((b0&255)==127)  {CHECK(8 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint64 v; memcpy(&v, p, 8); skip(8); return v >> 8;}
      else                     {skip(1); CHECK(8 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint64 v; memcpy(&v, p, 8); skip(8); return v;}
    }

    template <typename T> MEMORY_BUFFER &read (T *x)   {*x = readInteger(); return *this;}
    template <typename T> MEMORY_BUFFER &read1(T *x)   {CHECK(1 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint8  v; memcpy(&v, p, 1); skip(1); *x = v; return *this;}
    template <typename T> MEMORY_BUFFER &read2(T *x)   {CHECK(2 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint16 v; memcpy(&v, p, 2); skip(2); *x = v; return *this;}
    template <typename T> MEMORY_BUFFER &read4(T *x)   {CHECK(4 <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad data)")); uint32 v; memcpy(&v, p, 4); skip(4); *x = v; return *this;}

    // ��������� `n` �������� � ������� �� ��� ����������������� ������
    template <typename T> MEMORY_BUFFER &read (int n, ARRAY<T> *array)
    {
      CHECK (n >= 0 && (size_t)n <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad element count)"));
      array->resize(n);
      iterate (n, read( &((*array)[i]) ));
      return *this;
    }
    template <typename T> MEMORY_BUFFER &read1 (int n, ARRAY<T> *array)
    {
      CHECK (n >= 0 && (size_t)n <= (size_t)(bufend - p), (s,"ERROR: archive structure corrupted (bad element count)"));
      array->resize(n);
      iterate (n, read1( &((*array)[i]) ));
      return *this;
    }
    template <typename T> MEMORY_BUFFER &read4 (int n, ARRAY<T> *array)
    {
      CHECK (n >= 0 && (size_t)n <= (size_t)(bufend - p) / 4, (s,"ERROR: archive structure corrupted (bad element count)"));
      array->resize(n);
      iterate (n, read4( &((*array)[i]) ));
      return *this;
    }
    // ��������� �� ������ ���-�� ��������� � ������� � ����� ��� ����������
    template <typename T> MEMORY_BUFFER &read( ARRAY<T> *array)
    {
      int n; read (&n);        // ��������� ���������� ��������� � �������
      return read (n, array);  // ������� � ������ ��������� �������
    }

    MEMORY_BUFFER &read (char *x)     // ��������� ������
    {
      *x = *(char*)p;
      skip(1);
      return *this;
    }

    MEMORY_BUFFER &read (char* *x)    // ��������� ������
    {
      char *end = (char*) memchr( p, '\0', (uint8*)bufend - (uint8*)p);
      CHECK(end, (s,"ERROR: archive structure corrupted (bad string)"));
      *x = (char*)p;         // ����������� ������ ����� ��������� ��������������� � �����
      p = end+1;
      return *this;
    }

    MEMORY_BUFFER &read (BLOCK_DESCRIPTOR *x)    // ��������� ���������� ����� ������
    {
      read (&x->type);
      read (&x->compressor);
      read (&x->pos);
      read (&x->origsize);
      read (&x->compsize);
      read4(&x->crc);
      return *this;
    }
};


/*****************************************************************************************************
** ��������� ���������� ����� ������, �.�. ����������� � ������ ��������������� ����� ������ ����� ***
*****************************************************************************************************/

struct LOCAL_BLOCK_DESCRIPTOR : BLOCK
{
  MEMORY_BUFFER buffer;  // �����, ������������ ��� ������ �����������. ����������� �������� compressor ����� ��������� �� ������ � ���� ������

  // ��������� �� ������ ��������� ���������� �����
  void read_into (MEMORY_BUFFER &mem_buf, MYFILE &arcfile, FILESIZE descr_pos)
  {
    FILESIZE descr_size  =  mymin (arcfile.size()-descr_pos, MAX_FOOTER_DESCRIPTOR_SIZE);
    mem_buf.openWithCRCAtEnd (arcfile, descr_pos, descr_size);
    uint32 sign;
    mem_buf.read4 (&sign );
    mem_buf.read  (&type );
    mem_buf.read  (&compressor );
    mem_buf.read  (&origsize );
    mem_buf.read  (&compsize );
    mem_buf.read4 (&crc );
    CHECK (sign==aSIGNATURE && origsize>0 && compsize>0 && compsize<=descr_pos, (s,"ERROR: archive structure corrupted (strange descriptor)"));
    pos = descr_pos-compsize;
  }
  LOCAL_BLOCK_DESCRIPTOR () {}
  LOCAL_BLOCK_DESCRIPTOR (MYFILE &arcfile, FILESIZE descr_pos)
  {
    read_into (buffer, arcfile, descr_pos);
  }
};

// ��������� ���������� FOOTER BLOCK
struct FOOTER_BLOCK_LOCAL_DESCRIPTOR : LOCAL_BLOCK_DESCRIPTOR
{
  // ��������� ��������� ���������� ����� � ��������� �������������� ��������, ������� ����� ������ ��� FOOTER BLOCK
  FOOTER_BLOCK_LOCAL_DESCRIPTOR (MEMORY_BUFFER &mem_buf, MYFILE &arcfile, FILESIZE descr_pos)
  {
    read_into (mem_buf, arcfile, descr_pos);
    CHECK (type==FOOTER_BLOCK, (s,"ERROR: archive structure corrupted (footer block not found)"));
  }
  FOOTER_BLOCK_LOCAL_DESCRIPTOR (MYFILE &arcfile, FILESIZE descr_pos)  :  LOCAL_BLOCK_DESCRIPTOR (arcfile, descr_pos)
  {
    CHECK (type==FOOTER_BLOCK, (s,"ERROR: archive structure corrupted (footer block not found)"));
  }
};

// ����� � �������� ����� ���������� FOOTER BLOCK � ���������� ��� �������
FILESIZE FindFooterDescriptor (MYFILE &arcfile)
{
  char buf[MAX_FOOTER_DESCRIPTOR_SIZE];
  FILESIZE arcsize = arcfile.size();
  FILESIZE size = mymin (arcsize, MAX_FOOTER_DESCRIPTOR_SIZE);
  CHECK (size >= (FILESIZE)sizeof(uint32), (s,"ERROR: this is not FreeArc archive or this archive is corrupt"));
  arcfile.seek (arcsize-size);
  arcfile.read (buf, size);
  for (char *ptr=buf+size-sizeof(uint32); ; ptr--) {
    if ((unsigned char)ptr[0]==65 && (unsigned char)ptr[1]==114 &&
        (unsigned char)ptr[2]==67 && (unsigned char)ptr[3]==1)
      return (arcsize-size)+(ptr-buf);
    CHECK (ptr>buf, (s,"ERROR: this is not FreeArc archive or this archive is corrupt"));
  }
}


/******************************************************************************
** ���������� � ��������� ������ (�.�. ���� ��������� ������) *****************
******************************************************************************/
class ARCHIVE
{
private:
  MEMORY_BUFFER buffer;
  MEMORY_BUFFER footer_descr_buf;  // �����, �������� ���������� FOOTER BLOCK. ������������ ������ ��� �������� ������, ��������� �� ���������� ������ �� ���������� � ��� ������
public:
  MYFILE arcfile;        // ���� ������. ����������� ��� �������� ARCHIVE � ����������� ��� ��� �����������
  ARRAY <BLOCK_DESCRIPTOR> control_blocks_descriptors;   // ����������� ��������� ������ ������, �������� �� FOOTER BLOCK
  int                      arcLocked;  // ������� ����, ��� ����� ������ �� ���������
  ARRAY <char>             arcComment; // ����������� � ������. ����� ��������� ������� �������
  FILESIZE                 SFXSize;    // ������ SFX-������ ����� �������

  const char              *arcRRSettings;
  FILESIZE                 footerPos;

  ARCHIVE () : arcLocked(0), SFXSize(0), arcRRSettings(""), footerPos(0) {}
  ARCHIVE (FILENAME arcname) : arcfile (arcname, READ_MODE), arcLocked(0), SFXSize(0), arcRRSettings(""), footerPos(0) {}   // ��������� ���� ������
  void read_structure();               // ��������� �������� ��������� ������
};

// ��������� �� FOOTER BLOCK �������� ��������� ������
void ARCHIVE::read_structure()
{
  FILESIZE pos = FindFooterDescriptor (arcfile);            // ����� � ������ ���������� FOOTER BLOCK
  FOOTER_BLOCK_LOCAL_DESCRIPTOR arcFooter (footer_descr_buf, arcfile, pos);
  footerPos = arcFooter.pos;   // ��������� ���� ���������� � ������������ ���
  buffer.openCompressedCheckCRC (arcFooter.compressor, arcFooter.origsize, arcfile, arcFooter.pos, arcFooter.compsize, arcFooter.crc); // ��������� � ����� ���������� FOOTER BLOCK
  int n_cb;
  buffer.read (&n_cb);
  CHECK (n_cb > 0 && n_cb <= 1048576 &&
         (size_t)n_cb <= (size_t)(buffer.bufend - buffer.p) / 9,
         (s,"ERROR: archive structure corrupted (bad control block count)"));
  buffer.read (n_cb, &control_blocks_descriptors);
  iterate_array (i, control_blocks_descriptors) {
    CHECK (control_blocks_descriptors[i].pos >= 0 && control_blocks_descriptors[i].pos <= arcFooter.pos,
           (s,"ERROR: archive structure corrupted (bad control block offset)"));
    control_blocks_descriptors[i].pos  =  arcFooter.pos - control_blocks_descriptors[i].pos;
  }
  SFXSize = control_blocks_descriptors[0].pos;
  buffer.read1 (&arcLocked);
  int cmtlen;  buffer.read (&cmtlen);
  CHECK (cmtlen >= 0 && (size_t)cmtlen <= (size_t)(buffer.bufend - buffer.p) / 4, (s,"ERROR: archive structure corrupted (bad comment length)"));
  arcComment.set (cmtlen, buffer.p);
  for (int i=0; i<cmtlen; i++)  arcComment[i] = buffer.p[i*4];
  buffer.skip (cmtlen*4);
  char *rr_settings = (char*)""; if (!buffer.eof())  buffer.read (&rr_settings);
  arcRRSettings = rr_settings ? rr_settings : "";
  if (!buffer.eof()) {
    buffer.read (&cmtlen);
    if (cmtlen>0) {
      CHECK ((size_t)cmtlen <= (size_t)(buffer.bufend - buffer.p), (s,"ERROR: archive structure corrupted (bad comment length)"));
      arcComment.set (cmtlen, buffer.p);
      buffer.skip (cmtlen);
    }
  }
}


/******************************************************************************
** ���� �������� **************************************************************
******************************************************************************/
class DIRECTORY_BLOCK
{
public:
  MYFILE &arcfile;                     // ���� ������, �������� ����������� ��� ������� ���� ��������
private:
  MEMORY_BUFFER buffer;                // �����, �������� ���� ������� � �������� ����. ��������������� ����� ������ ��������� �� ���� �����, ������� �� �� ��������� �� ���������� ������ � ���������

  int               dirs_in_block;     // ���������� ���������, ���������� � ���� DIRECTORY BLOCK
  ARRAY <FILENAME>  dirs;              // ����� ���������
  ARRAY <int>       dir_numbers;       // ����� �������� ��� ������� �� ������
public:
  FILENAME  dirname (int i)  {return dirs[dir_numbers[i]];}
  bool      copy_fullname(int i, char buffer[], size_t cap = MY_FILENAME_MAX * 4);
  FILENAME  fullname(int i, char buffer[], size_t cap = MY_FILENAME_MAX * 4);
  int               total_files;       // ���������� ������, ��������� � ���� ����� ��������
  ARRAY <FILENAME>  name;              // ����� ������ (��� ����� ��������)
  ARRAY <FILESIZE>  size;              // ������� ������
  ARRAY <XFILETIME> time;              // ����� ����������� ������
  ARRAY <BOOL>      isdir;             // ��������� ����� "��� �������?"
  ARRAY <CRC>       crc;               // CRC ������

  int                       num_of_blocks;  // ���-�� ������ ������
  ARRAY <int>               num_of_files;   // ���-�� ������ � ������ ����� ������, ������� ����� ������ ��������� ���������� �� ����� ������� ����� � ��������� ����� ��� block_start()/block_end()
  ARRAY <BLOCK_DESCRIPTOR>  data_block;

  ARRAY <uint32>            mode;           // Unix permissions / file mode
  ARRAY <BOOL>              issymlink;      // Is entry a symlink?
  ARRAY <char*>             symlink_target; // Symlink target path     // �������� ������ ������ (����������, ������� � ������, �����)

  int block_start (int block_num)  {return block_num>0? num_of_files[block_num-1] : 0;}  // ����� ������� ����� � ����� ������ block_num
  int block_end   (int block_num)  {return num_of_files[block_num];}                     // ����� ������� ����� � ��������� ����� ������ (�.�. ���������� � ���� + 1)

  DIRECTORY_BLOCK (ARCHIVE &arc) : arcfile (arc.arcfile), total_files(0), num_of_blocks(0) {}
  void read (BLOCK &block_info);
  DIRECTORY_BLOCK (ARCHIVE &arc, BLOCK &block_info);   // ������ �� ������ ���������� ����� �������� � ���������� ��� ���, ����� ���������� ������� ������ � �������� ������ ����� � ������ ����� ������
};

DIRECTORY_BLOCK::DIRECTORY_BLOCK (ARCHIVE &arc, BLOCK &block_info) : arcfile (arc.arcfile), total_files(0), num_of_blocks(0)
{
  read (block_info);
}

void DIRECTORY_BLOCK::read (BLOCK &block_info)
{
  // �������� � ����� ���������� ��������, ��������� ��� � �������� CRC
  CHECK (block_info.type == DIR_BLOCK, (s,"INTERNAL ERROR: must be dir block"));
  buffer.openCompressedCheckCRC (block_info.compressor, block_info.origsize, arcfile, block_info.pos, block_info.compsize, block_info.crc);

  // ��������� ����� ���-�� solid-������ � ���������� � ������ �� ��� - ���-�� ������, ����������,
  // �������� ������ solid-����� ������������ ����� ��������, � ����������� ������
  buffer.read  (&num_of_blocks);
  CHECK (num_of_blocks >= 0 && num_of_blocks <= 2097152 &&
         (size_t)num_of_blocks <= (size_t)(buffer.bufend - buffer.p) / (num_of_blocks > 16 ? 16 : 4),
         (s,"ERROR: archive structure corrupted (bad block count)"));
  buffer.read  (num_of_blocks, &num_of_files);
  ARRAY <COMPRESSOR> compressors;   buffer.read  (num_of_blocks, &compressors);
  ARRAY <FILESIZE>   offsets;       buffer.read  (num_of_blocks, &offsets);
  ARRAY <FILESIZE>   compsizes;     buffer.read  (num_of_blocks, &compsizes);

  // �������������� data_block[] �� ����������� ������
  data_block.setsize (num_of_blocks);
  iterate_array (i, data_block)
  {
    CHECK (offsets[i] >= 0 && offsets[i] <= block_info.pos &&
           compsizes[i] >= 0 && compsizes[i] <= offsets[i],
           (s,"ERROR: archive structure corrupted (bad data block bounds)"));
    data_block[i].type       = DATA_BLOCK;
    data_block[i].compressor = compressors[i];
    data_block[i].pos        = block_info.pos - offsets[i];    // �������� ���������� ����� ����� � ������ ������ �� ��� �������� ������������ ����� ��������
    data_block[i].origsize   = 0;               // � ��� ���� ����?
    data_block[i].compsize   = compsizes[i];
    data_block[i].crc        = 0;               // CRC ������ ������ �� �������� - ��� �� � ����
    //printf("datablock %s %d %d\n", data_block[i].compressor, data_block[i].pos, data_block[i].compsize);
  }

  // ��������� ����� ���-�� ������ � ���� �������� � ������� num_of_files[block_num] ���, ����� ���� ������ ����� ���� ������������ ��� ����������� ������, ������������� ����� ������ block_num
  total_files = 0;
  int max_files_in_block = (int)((size_t)(buffer.bufend - buffer.buf) / 8);
  for (int i = 0; i < num_of_blocks; i++) {
    CHECK (num_of_files[i] >= 0 && num_of_files[i] <= max_files_in_block - total_files,
           (s,"ERROR: archive structure corrupted (bad block file count)"));
    total_files += num_of_files[i];
    num_of_files[i] = total_files;
  }

  int n_dirs;
  buffer.read  (&n_dirs);
  CHECK (n_dirs >= 0 && n_dirs <= 4194304 &&
         (size_t)n_dirs <= (size_t)(buffer.bufend - buffer.p),
         (s,"ERROR: archive structure corrupted (bad directory count)"));
  buffer.read  (n_dirs, &dirs);
  iterate_array (i, dirs)    replace (dirs[i], UNSUPPORTED_PATH_DELIMITERS, PATH_DELIMITER);

  buffer.read  (total_files, &name);
  buffer.read  (total_files, &dir_numbers);
  iterate_var (i, total_files)
    CHECK (dir_numbers[i] >= 0 && dir_numbers[i] < dirs.size, (s,"ERROR: archive structure corrupted (bad directory index)"));
  buffer.read  (total_files, &size);
  iterate_var (i, total_files)
    CHECK (size[i] >= 0, (s,"ERROR: archive structure corrupted (negative file size)"));
  buffer.read4 (total_files, &time);
  buffer.read1 (total_files, &isdir);
  buffer.read4 (total_files, &crc);

  // Initialize defaults for POSIX mode and symlinks
  mode.resize (total_files);
  issymlink.resize (total_files);
  symlink_target.resize (total_files);
  for (int i = 0; i < total_files; i++) {
    mode[i] = isdir[i] ? (S_IFDIR | 0755) : (S_IFREG | 0644);
    issymlink[i] = FALSE;
    symlink_target[i] = (char*)"";
  }

  // Parse extended metadata tags if present
  while (!buffer.eof()) {
    uint64 tag = buffer.readInteger();
    if (tag == 0) break;
    if (tag == 1) { // TAG_POSIX_MODE = 1
      uint64 count = buffer.readInteger();
      CHECK (count <= (uint64)total_files, (s,"ERROR: archive structure corrupted (bad POSIX mode count)"));
      for (uint64 i = 0; i < count; i++) {
        uint32 m = 0;
        buffer.read4(&m);
        mode[(int)i] = m;
      }
    } else if (tag == 2) { // TAG_SYMLINK = 2
      uint64 count = buffer.readInteger();
      CHECK (count <= (uint64)total_files, (s,"ERROR: archive structure corrupted (bad symlink count)"));
      for (uint64 i = 0; i < count; i++) {
        char *target = NULL;
        buffer.read(&target);
        if (i < total_files) {
          symlink_target[i] = target ? target : (char*)"";
          if (target && *target) {
            issymlink[i] = TRUE;
            mode[i] = (mode[i] & ~S_IFMT) | S_IFLNK;
          }
        }
      }
    } else {
      break; // Unknown tag
    }
  }

  //iterate( total_files, printf("%s %s %d %d\n", dirname(i), name[i], size[i], isdir[i]));
  //printf("%d files\n", total_files);
}

// ������ ��� i-�� �����
bool DIRECTORY_BLOCK::copy_fullname (int i, char buffer[], size_t cap)
{
  if (!buffer || cap == 0 || i < 0 || i >= total_files) return false;
  int dn = dir_numbers[i];
  const char *d = (dn >= 0 && dn < dirs.size && dirs[dn]) ? dirs[dn] : "";
  const char *n = name[i] ? name[i] : "";
  size_t dlen = strlen(d);
  size_t nlen = strlen(n);
  size_t sep = (dlen > 0) ? 1 : 0;
  if (dlen + sep + nlen >= cap) return false;
  if (dlen > 0) {
    memcpy(buffer, d, dlen);
    buffer[dlen] = PATH_DELIMITER;
  }
  memcpy(buffer + dlen + sep, n, nlen + 1);
  return true;
}

FILENAME DIRECTORY_BLOCK::fullname (int i, char buffer[], size_t cap)
{
  CHECK (copy_fullname(i, buffer, cap), (s,"ERROR: archive entry path exceeds maximum length"));
  return buffer;
}
