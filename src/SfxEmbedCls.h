#ifndef FREEARC_SFX_EMBED_CLS_H
#define FREEARC_SFX_EMBED_CLS_H

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#ifdef _WIN32
#  include <windows.h>
#else
#  include <dirent.h>
#  include <fcntl.h>
#  include <sys/stat.h>
#  include <sys/types.h>
#  include <unistd.h>
#endif

// Fixed 32-byte ACLS trailer placed immediately before HEADER_BLOCK (at SFXSize - 32).
// Uncompressed payload format:
//   u32 entry_count
//   entry[0..entry_count-1]:
//     u16 name_len
//     u8  name[name_len]  (flat basename only, no path separators)
//     u32 flags           (bit 0: executable)
//     u64 size
//     u8  data[size]
static const uint8_t  SFX_EMBED_CLS_MAGIC[4] = {'A', 'C', 'L', 'S'};
static const uint16_t SFX_EMBED_CLS_VERSION  = 1;
static const uint32_t SFX_EMBED_CLS_TRAILER_SIZE = 32;
static const uint16_t SFX_EMBED_CODEC_STORING  = 0;
static const uint16_t SFX_EMBED_CODEC_LZMA     = 1;
static const uint16_t SFX_EMBED_CODEC_BCJ_LZMA = 2;
static const uint32_t SFX_EMBED_FLAG_EXEC      = 1u;

static inline void sfx_ec_put16(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void sfx_ec_put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xffu);
  p[1] = (uint8_t)((v >> 8) & 0xffu);
  p[2] = (uint8_t)((v >> 16) & 0xffu);
  p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void sfx_ec_put64(uint8_t *p, uint64_t v) {
  sfx_ec_put32(p, (uint32_t)(v & 0xffffffffu));
  sfx_ec_put32(p + 4, (uint32_t)(v >> 32));
}

static inline uint16_t sfx_ec_get16(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t sfx_ec_get32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
         ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t sfx_ec_get64(const uint8_t *p) {
  return (uint64_t)sfx_ec_get32(p) | ((uint64_t)sfx_ec_get32(p + 4) << 32);
}

static inline bool sfx_ec_is_win_reserved(const std::string &name) {
  size_t dot = name.find('.');
  std::string stem = (dot == std::string::npos) ? name : name.substr(0, dot);
  for (size_t i = 0; i < stem.size(); i++)
    stem[i] = (char)toupper((unsigned char)stem[i]);
  if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL")
    return true;
  if (stem.size() == 4 &&
      (stem.compare(0, 3, "COM") == 0 || stem.compare(0, 3, "LPT") == 0) &&
      stem[3] >= '1' && stem[3] <= '9')
    return true;
  return false;
}

static inline bool sfx_ec_is_safe_basename(const std::string &name) {
  if (name.empty() || name.size() > 255)
    return false;
  if (name == "." || name == "..")
    return false;
  for (size_t i = 0; i < name.size(); i++) {
    unsigned char c = (unsigned char)name[i];
    if (c < 0x20 || c == '/' || c == '\\' || c == ':')
      return false;
  }
  char last = name[name.size() - 1];
  if (last == '.' || last == ' ')
    return false;
  if (sfx_ec_is_win_reserved(name))
    return false;
  return true;
}

#ifdef FREEARC_SFX

extern "C" void SetClsEmbeddedDir(const char *embed_dir);

struct SfxMemCodecCtx {
  const uint8_t *in;
  size_t in_size;
  size_t in_pos;
  uint8_t *out;
  size_t out_cap;
  size_t out_pos;
};

static inline int sfx_ec_mem_cb(const char *what, void *buf, int size, void *auxdata) {
  SfxMemCodecCtx *ctx = (SfxMemCodecCtx *)auxdata;
  if (!what)
    return FREEARC_ERRCODE_NOT_IMPLEMENTED;
  if (strcmp(what, "read") == 0) {
    if (size <= 0)
      return 0;
    size_t avail = ctx->in_size - ctx->in_pos;
    size_t take = ((size_t)size < avail) ? (size_t)size : avail;
    if (take > 0) {
      memcpy(buf, ctx->in + ctx->in_pos, take);
      ctx->in_pos += take;
    }
    return (int)take;
  }
  if (strcmp(what, "write") == 0) {
    if (size <= 0)
      return 0;
    if ((size_t)size > ctx->out_cap - ctx->out_pos)
      return FREEARC_ERRCODE_OUTBLOCK_TOO_SMALL;
    memcpy(ctx->out + ctx->out_pos, buf, (size_t)size);
    ctx->out_pos += (size_t)size;
    return size;
  }
  return FREEARC_ERRCODE_NOT_IMPLEMENTED;
}

#ifdef _WIN32
static inline std::wstring sfx_ec_utf8_to_wide(const std::string &s) {
  if (s.empty())
    return std::wstring();
  int len = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, NULL, 0);
  if (len <= 0)
    return std::wstring();
  std::wstring w((size_t)len, L'\0');
  if (MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], len) <= 0)
    return std::wstring();
  if (!w.empty() && w[w.size() - 1] == L'\0')
    w.erase(w.size() - 1);
  return w;
}

static inline std::string sfx_ec_wide_to_utf8(const std::wstring &w) {
  if (w.empty())
    return std::string();
  int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, NULL, 0, NULL, NULL);
  if (len <= 0)
    return std::string();
  std::string s((size_t)len, '\0');
  if (WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, &s[0], len, NULL, NULL) <= 0)
    return std::string();
  if (!s.empty() && s[s.size() - 1] == '\0')
    s.erase(s.size() - 1);
  return s;
}

static inline void sfx_ec_wipe_dir_win(const std::wstring &wdir) {
  if (wdir.size() < 4)
    return;
  if (wdir.size() <= 3 && wdir[1] == L':')
    return;
  std::wstring pat = wdir;
  if (pat[pat.size() - 1] != L'\\' && pat[pat.size() - 1] != L'/')
    pat += L'\\';
  pat += L'*';
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat.c_str(), &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0)
        continue;
      std::wstring child = wdir;
      if (child[child.size() - 1] != L'\\' && child[child.size() - 1] != L'/')
        child += L'\\';
      child += fd.cFileName;
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) == 0)
          sfx_ec_wipe_dir_win(child);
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
#  pragma push_macro("lstat")
#  undef lstat
static inline void sfx_ec_wipe_dir_posix(const std::string &dir) {
  if (dir.empty() || dir == "/" || dir == "." || dir.size() < 6)
    return;
  DIR *dp = opendir(dir.c_str());
  if (!dp)
    return;
  struct dirent *ent;
  while ((ent = readdir(dp)) != NULL) {
    if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0)
      continue;
    std::string child = dir + "/" + ent->d_name;
    struct stat st;
    if (lstat(child.c_str(), &st) != 0)
      continue;
    if (S_ISDIR(st.st_mode)) {
      sfx_ec_wipe_dir_posix(child);
      rmdir(child.c_str());
    } else {
      unlink(child.c_str());
    }
  }
  closedir(dp);
  rmdir(dir.c_str());
}
#  pragma pop_macro("lstat")
#endif

static inline void sfx_ec_wipe_dir(const std::string &dir) {
  if (dir.empty())
    return;
#ifdef _WIN32
  sfx_ec_wipe_dir_win(sfx_ec_utf8_to_wide(dir));
#else
  sfx_ec_wipe_dir_posix(dir);
#endif
}

static inline std::string sfx_ec_make_temp_dir(std::string &err_msg) {
#ifdef _WIN32
  wchar_t base[MAX_PATH];
  DWORD n = GetTempPathW(MAX_PATH, base);
  if (n == 0 || n >= MAX_PATH) {
    err_msg = "GetTempPathW failed";
    return "";
  }
  DWORD pid = GetCurrentProcessId();
  DWORD tick = GetTickCount();
  for (unsigned attempt = 0; attempt < 256; attempt++) {
    wchar_t cand[MAX_PATH];
    _snwprintf(cand, MAX_PATH, L"%lsarc_cls_%lu_%lu_%u", base,
               (unsigned long)pid, (unsigned long)tick, attempt);
    cand[MAX_PATH - 1] = L'\0';
    if (CreateDirectoryW(cand, NULL))
      return sfx_ec_wide_to_utf8(cand);
    if (GetLastError() != ERROR_ALREADY_EXISTS)
      break;
  }
  err_msg = "CreateDirectoryW failed for embedded CLS temp dir";
  return "";
#else
  std::string tmpl;
  const char *env_tmp = getenv("TMPDIR");
  if (env_tmp && env_tmp[0] == '/' && strlen(env_tmp) < 512) {
    tmpl = env_tmp;
    while (tmpl.size() > 1 && tmpl[tmpl.size() - 1] == '/')
      tmpl.erase(tmpl.size() - 1);
    tmpl += "/arc_cls_XXXXXX";
  } else {
    tmpl = "/tmp/arc_cls_XXXXXX";
  }
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  char *res = mkdtemp(&buf[0]);
  if (!res) {
    tmpl = "/tmp/arc_cls_XXXXXX";
    buf.assign(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    res = mkdtemp(&buf[0]);
  }
  if (!res) {
    err_msg = "mkdtemp failed for embedded CLS temp dir";
    return "";
  }
  chmod(res, 0700);
  return std::string(res);
#endif
}

static inline bool sfx_ec_write_file(const std::string &dir,
                                     const std::string &name,
                                     const uint8_t *data, size_t size,
                                     bool exec_flag, std::string &err_msg) {
#ifdef _WIN32
  (void)exec_flag;
  std::wstring wpath = sfx_ec_utf8_to_wide(dir + "\\" + name);
  if (wpath.empty()) {
    err_msg = "invalid UTF-8 path for embedded CLS file";
    return false;
  }
  HANDLE h = CreateFileW(wpath.c_str(), GENERIC_WRITE, 0, NULL, CREATE_NEW,
                         FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    err_msg = "cannot write embedded CLS file " + name;
    return false;
  }
  size_t off = 0;
  while (off < size) {
    DWORD chunk = (size - off > 1048576u) ? 1048576u : (DWORD)(size - off);
    DWORD written = 0;
    if (!WriteFile(h, data + off, chunk, &written, NULL) || written != chunk) {
      CloseHandle(h);
      err_msg = "write failure for embedded CLS file " + name;
      return false;
    }
    off += written;
  }
  CloseHandle(h);
  return true;
#else
  std::string path = dir + "/" + name;
  mode_t mode = exec_flag ? 0700 : 0600;
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, mode);
  if (fd < 0) {
    err_msg = "cannot write embedded CLS file " + name;
    return false;
  }
  size_t off = 0;
  while (off < size) {
    ssize_t w = write(fd, data + off, size - off);
    if (w <= 0) {
      if (w < 0 && errno == EINTR)
        continue;
      close(fd);
      err_msg = "write failure for embedded CLS file " + name;
      return false;
    }
    off += (size_t)w;
  }
  close(fd);
  return true;
#endif
}

static inline std::string &sfx_ec_active_dir(void) {
  static std::string g_dir;
  return g_dir;
}

static inline void sfx_embed_cls_cleanup(void) {
  std::string &dir = sfx_ec_active_dir();
  if (dir.empty())
    return;
  SetClsEmbeddedDir(NULL);
  std::string to_wipe;
  to_wipe.swap(dir);
  sfx_ec_wipe_dir(to_wipe);
}

static inline void sfx_ec_atexit_handler(void) {
  sfx_embed_cls_cleanup();
}

static inline bool sfx_ec_detect_stub_end(MYFILE &arcfile, FILESIZE sfx_size,
                                          uint64_t &out_stub_end) {
  out_stub_end = 0;
  if (sfx_size < 64)
    return false;
  uint8_t hdr[64];
  arcfile.seek(0);
  if (arcfile.tryRead(hdr, 64) != 64)
    return false;

  // ELF64 little-endian: max(max PT_LOAD end, section header table end)
  if (hdr[0] == 0x7fu && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F' &&
      hdr[4] == 2 && hdr[5] == 1) {
    uint64_t e_phoff = sfx_ec_get64(hdr + 32);
    uint64_t e_shoff = sfx_ec_get64(hdr + 40);
    uint16_t e_phent = sfx_ec_get16(hdr + 54);
    uint16_t e_phnum = sfx_ec_get16(hdr + 56);
    uint16_t e_shent = sfx_ec_get16(hdr + 58);
    uint16_t e_shnum = sfx_ec_get16(hdr + 60);
    if (e_phent < 56 || e_phnum == 0 || e_phnum > 128)
      return false;
    uint64_t stub_end = 0;
    for (uint16_t i = 0; i < e_phnum; i++) {
      uint64_t off = e_phoff + (uint64_t)i * e_phent;
      if (off + 56 > (uint64_t)sfx_size)
        return false;
      uint8_t ph[56];
      arcfile.seek((FILESIZE)off);
      if (arcfile.tryRead(ph, 56) != 56)
        return false;
      uint32_t p_type = sfx_ec_get32(ph + 0);
      if (p_type == 1 /* PT_LOAD */) {
        uint64_t p_offset = sfx_ec_get64(ph + 8);
        uint64_t p_filesz = sfx_ec_get64(ph + 32);
        if (p_offset > UINT64_MAX - p_filesz)
          return false;
        uint64_t seg_end = p_offset + p_filesz;
        if (seg_end > stub_end)
          stub_end = seg_end;
      }
    }
    if (e_shoff != 0 && e_shnum != 0 && e_shent != 0) {
      if (e_shnum <= 4096 && e_shent <= 256) {
        uint64_t sh_sz = (uint64_t)e_shnum * e_shent;
        if (e_shoff <= UINT64_MAX - sh_sz) {
          uint64_t sh_end = e_shoff + sh_sz;
          if (sh_end <= (uint64_t)sfx_size && sh_end > stub_end)
            stub_end = sh_end;
        }
      }
    }
    if (stub_end == 0)
      return false;
    out_stub_end = stub_end;
    return true;
  }

  // PE32 / PE32+ (MZ): max(PointerToRawData + SizeOfRawData) over sections
  if (hdr[0] == 'M' && hdr[1] == 'Z') {
    uint32_t pe_off = sfx_ec_get32(hdr + 60);
    if (pe_off < 64 || (uint64_t)pe_off + 24 > (uint64_t)sfx_size)
      return false;
    uint8_t pe[24];
    arcfile.seek((FILESIZE)pe_off);
    if (arcfile.tryRead(pe, 24) != 24)
      return false;
    if (pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0)
      return false;
    uint16_t nsec = sfx_ec_get16(pe + 6);
    uint16_t opt_sz = sfx_ec_get16(pe + 20);
    if (nsec == 0 || nsec > 96)
      return false;
    uint64_t sec_off = (uint64_t)pe_off + 24 + opt_sz;
    if (sec_off + (uint64_t)nsec * 40 > (uint64_t)sfx_size)
      return false;
    uint64_t stub_end = 0;
    for (uint16_t i = 0; i < nsec; i++) {
      uint8_t sh[40];
      arcfile.seek((FILESIZE)(sec_off + (uint64_t)i * 40));
      if (arcfile.tryRead(sh, 40) != 40)
        return false;
      uint32_t raw_sz = sfx_ec_get32(sh + 16);
      uint32_t raw_ptr = sfx_ec_get32(sh + 20);
      if (raw_sz > 0) {
        uint64_t end = (uint64_t)raw_ptr + (uint64_t)raw_sz;
        if (end > stub_end)
          stub_end = end;
      }
    }
    if (stub_end == 0)
      return false;
    out_stub_end = stub_end;
    return true;
  }

  return false;
}

static inline bool sfx_embed_cls_prepare(MYFILE &arcfile, FILESIZE sfx_size,
                                         std::string &err_msg,
                                         bool first_cb_is_header = true) {
  sfx_embed_cls_cleanup();

  if (sfx_size < (FILESIZE)SFX_EMBED_CLS_TRAILER_SIZE)
    return true;

  uint64_t stub_end = 0;
  if (sfx_ec_detect_stub_end(arcfile, sfx_size, stub_end)) {
    if ((uint64_t)sfx_size < stub_end) {
      err_msg = "ERROR: SFX header boundary precedes end of executable stub";
      return false;
    }
    if ((uint64_t)sfx_size == stub_end)
      return true;
  }

  uint8_t tr[SFX_EMBED_CLS_TRAILER_SIZE];
  arcfile.seek(sfx_size - (FILESIZE)SFX_EMBED_CLS_TRAILER_SIZE);
  if (arcfile.tryRead(tr, sizeof(tr)) != (int)sizeof(tr))
    return true;

  if (memcmp(tr, SFX_EMBED_CLS_MAGIC, 4) != 0)
    return true;

  if (!first_cb_is_header) {
    err_msg = "ERROR: archive structure corrupted (first control block is not HEADER_BLOCK)";
    return false;
  }

  uint16_t version    = sfx_ec_get16(tr + 4);
  uint16_t codec_id   = sfx_ec_get16(tr + 6);
  uint64_t comp_size  = sfx_ec_get64(tr + 8);
  uint64_t orig_size  = sfx_ec_get64(tr + 16);
  uint32_t comp_crc32 = sfx_ec_get32(tr + 24);
  uint32_t orig_crc32 = sfx_ec_get32(tr + 28);

  if (version != SFX_EMBED_CLS_VERSION) {
    err_msg = "ERROR: unsupported embedded CLS version";
    return false;
  }
  const uint64_t max_payload = 256ULL * 1024ULL * 1024ULL;
  if (comp_size == 0 || comp_size > max_payload ||
      comp_size > (uint64_t)(sfx_size - SFX_EMBED_CLS_TRAILER_SIZE) ||
      orig_size < 4 || orig_size > max_payload) {
    err_msg = "ERROR: embedded CLS container header corrupted";
    return false;
  }
  if (stub_end > 0) {
    uint64_t container_start = (uint64_t)sfx_size - SFX_EMBED_CLS_TRAILER_SIZE - comp_size;
    if (container_start != stub_end) {
      err_msg = "ERROR: embedded CLS container does not align with SFX stub end";
      return false;
    }
  }

  std::vector<uint8_t> comp_buf((size_t)comp_size);
  arcfile.seek(sfx_size - (FILESIZE)SFX_EMBED_CLS_TRAILER_SIZE - (FILESIZE)comp_size);
  if (arcfile.tryRead(&comp_buf[0], (int)comp_size) != (int)comp_size) {
    err_msg = "ERROR: failed reading embedded CLS payload";
    return false;
  }
  if ((uint32_t)CalcCRC(&comp_buf[0], (uint)comp_size) != comp_crc32) {
    err_msg = "ERROR: embedded CLS payload CRC mismatch (compressed)";
    return false;
  }

  std::vector<uint8_t> orig_buf((size_t)orig_size);
  if (codec_id == SFX_EMBED_CODEC_STORING) {
    if (comp_size != orig_size) {
      err_msg = "ERROR: embedded CLS size mismatch";
      return false;
    }
    memcpy(&orig_buf[0], &comp_buf[0], (size_t)orig_size);
  } else if (codec_id == SFX_EMBED_CODEC_LZMA || codec_id == SFX_EMBED_CODEC_BCJ_LZMA) {
    SfxMemCodecCtx ctx;
    ctx.in = &comp_buf[0];
    ctx.in_size = (size_t)comp_size;
    ctx.in_pos = 0;
    ctx.out = &orig_buf[0];
    ctx.out_cap = (size_t)orig_size;
    ctx.out_pos = 0;
    char method_buf[32];
    strcpy(method_buf, (codec_id == SFX_EMBED_CODEC_BCJ_LZMA) ? "bcj+lzma" : "lzma");
    int rc = (codec_id == SFX_EMBED_CODEC_BCJ_LZMA)
                 ? MultiDecompress(method_buf, sfx_ec_mem_cb, &ctx)
                 : Decompress(method_buf, sfx_ec_mem_cb, &ctx);
    if (rc < 0 || ctx.out_pos != (size_t)orig_size) {
      err_msg = "ERROR: embedded CLS decompression failed";
      return false;
    }
  } else {
    err_msg = "ERROR: unknown embedded CLS codec";
    return false;
  }

  if ((uint32_t)CalcCRC(&orig_buf[0], (uint)orig_size) != orig_crc32) {
    err_msg = "ERROR: embedded CLS payload CRC mismatch";
    return false;
  }

  uint32_t count = sfx_ec_get32(&orig_buf[0]);
  if (count == 0 || count > 1024u) {
    err_msg = "ERROR: invalid embedded CLS entry count";
    return false;
  }

  std::string dir = sfx_ec_make_temp_dir(err_msg);
  if (dir.empty())
    return false;

  static bool s_atexit_registered = false;
  if (!s_atexit_registered) {
    atexit(sfx_ec_atexit_handler);
    s_atexit_registered = true;
  }

  size_t pos = 4;
  std::vector<std::string> seen_names;
  for (uint32_t i = 0; i < count; i++) {
    if (pos + 2 > orig_buf.size()) {
      sfx_ec_wipe_dir(dir);
      err_msg = "ERROR: truncated embedded CLS header";
      return false;
    }
    uint16_t name_len = sfx_ec_get16(&orig_buf[pos]);
    pos += 2;
    if (name_len == 0 || pos + name_len + 12 > orig_buf.size()) {
      sfx_ec_wipe_dir(dir);
      err_msg = "ERROR: invalid embedded CLS entry";
      return false;
    }
    std::string fname((const char *)&orig_buf[pos], name_len);
    pos += name_len;
    if (!sfx_ec_is_safe_basename(fname)) {
      sfx_ec_wipe_dir(dir);
      err_msg = "ERROR: unsafe embedded CLS filename";
      return false;
    }
    for (size_t s = 0; s < seen_names.size(); s++) {
      if (seen_names[s] == fname) {
        sfx_ec_wipe_dir(dir);
        err_msg = "ERROR: duplicate embedded CLS entry";
        return false;
      }
    }
    seen_names.push_back(fname);

    uint32_t flags = sfx_ec_get32(&orig_buf[pos]);
    uint64_t fsz   = sfx_ec_get64(&orig_buf[pos + 4]);
    pos += 12;
    if (fsz > orig_buf.size() - pos) {
      sfx_ec_wipe_dir(dir);
      err_msg = "ERROR: truncated embedded CLS file data";
      return false;
    }
    if (!sfx_ec_write_file(dir, fname, &orig_buf[pos], (size_t)fsz,
                           (flags & SFX_EMBED_FLAG_EXEC) != 0, err_msg)) {
      sfx_ec_wipe_dir(dir);
      return false;
    }
    pos += (size_t)fsz;
  }

  sfx_ec_active_dir() = dir;
  SetClsEmbeddedDir(dir.c_str());
  return true;
}

#endif // FREEARC_SFX

#if !defined(FREEARC_SFX) && !defined(FREEARC_DECOMPRESS_ONLY)

struct SfxEmbedFile {
  std::string basename;
  std::string disk_path;
  bool executable;
};

struct SfxEmbedPackCtx {
  const uint8_t *in;
  size_t in_size;
  size_t in_pos;
  std::vector<uint8_t> *out;
};

static inline int sfx_ec_pack_cb(const char *what, void *buf, int size, void *auxdata) {
  SfxEmbedPackCtx *ctx = (SfxEmbedPackCtx *)auxdata;
  if (!what)
    return FREEARC_ERRCODE_NOT_IMPLEMENTED;
  if (strcmp(what, "read") == 0) {
    if (size <= 0)
      return 0;
    size_t avail = ctx->in_size - ctx->in_pos;
    size_t take = ((size_t)size < avail) ? (size_t)size : avail;
    if (take > 0) {
      memcpy(buf, ctx->in + ctx->in_pos, take);
      ctx->in_pos += take;
    }
    return (int)take;
  }
  if (strcmp(what, "write") == 0) {
    if (size <= 0)
      return 0;
    const uint8_t *p = (const uint8_t *)buf;
    ctx->out->insert(ctx->out->end(), p, p + (size_t)size);
    return size;
  }
  return FREEARC_ERRCODE_NOT_IMPLEMENTED;
}

static inline bool sfx_build_embedded_cls_blob(const std::vector<SfxEmbedFile> &files,
                                               bool use_bcj_x86,
                                               std::vector<uint8_t> &out_container,
                                               uint64_t &out_orig_payload_bytes,
                                               std::string &err_msg) {
  out_container.clear();
  out_orig_payload_bytes = 0;
  if (files.empty())
    return true;
  if (files.size() > 1024u) {
    err_msg = "ERROR: too many embedded CLS files (max 1024)";
    return false;
  }

  std::vector<uint8_t> payload(4, 0);
  sfx_ec_put32(&payload[0], (uint32_t)files.size());

  for (size_t i = 0; i < files.size(); i++) {
    const SfxEmbedFile &ef = files[i];
    if (!sfx_ec_is_safe_basename(ef.basename) || ef.basename.size() > 65535u) {
      err_msg = "ERROR: invalid embedded CLS filename '" + ef.basename + "'";
      return false;
    }
    FILE *fp = fopen(ef.disk_path.c_str(), "rb");
    if (!fp) {
      err_msg = "ERROR: cannot open embedded CLS file '" + ef.disk_path + "'";
      return false;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
      fclose(fp);
      err_msg = "ERROR: cannot seek embedded CLS file '" + ef.disk_path + "'";
      return false;
    }
    long fsz_l = ftell(fp);
    if (fsz_l < 0 || (uint64_t)fsz_l > 128ULL * 1024ULL * 1024ULL ||
        fseek(fp, 0, SEEK_SET) != 0) {
      fclose(fp);
      err_msg = "ERROR: invalid size for embedded CLS file '" + ef.disk_path + "'";
      return false;
    }
    uint64_t fsz = (uint64_t)fsz_l;
    if (payload.size() + 2 + ef.basename.size() + 12 + fsz >
        256ULL * 1024ULL * 1024ULL) {
      fclose(fp);
      err_msg = "ERROR: embedded CLS total size exceeds 256 MiB limit";
      return false;
    }

    size_t hdr_off = payload.size();
    payload.resize(hdr_off + 2 + ef.basename.size() + 12 + (size_t)fsz);
    sfx_ec_put16(&payload[hdr_off], (uint16_t)ef.basename.size());
    memcpy(&payload[hdr_off + 2], ef.basename.data(), ef.basename.size());
    size_t meta_off = hdr_off + 2 + ef.basename.size();
    sfx_ec_put32(&payload[meta_off], ef.executable ? SFX_EMBED_FLAG_EXEC : 0u);
    sfx_ec_put64(&payload[meta_off + 4], fsz);
    size_t data_off = meta_off + 12;
    size_t got = 0;
    while (got < (size_t)fsz) {
      size_t n = fread(&payload[data_off + got], 1, (size_t)fsz - got, fp);
      if (n == 0) {
        fclose(fp);
        err_msg = "ERROR: truncated read of embedded CLS file '" + ef.disk_path + "'";
        return false;
      }
      got += n;
    }
    fclose(fp);
  }

  out_orig_payload_bytes = (uint64_t)payload.size();
  uint32_t orig_crc = (uint32_t)CalcCRC(&payload[0], (uint)payload.size());

  std::vector<uint8_t> comp_buf;
  uint16_t codec_id = use_bcj_x86 ? SFX_EMBED_CODEC_BCJ_LZMA : SFX_EMBED_CODEC_LZMA;
  char method_buf[32];
  strcpy(method_buf, use_bcj_x86 ? "bcj+lzma:max" : "lzma:max");

  SfxEmbedPackCtx pctx;
  pctx.in = &payload[0];
  pctx.in_size = payload.size();
  pctx.in_pos = 0;
  pctx.out = &comp_buf;
  int rc = MultiCompress(method_buf, sfx_ec_pack_cb, &pctx);
  if (rc < 0 || comp_buf.empty() || comp_buf.size() >= payload.size()) {
    codec_id = SFX_EMBED_CODEC_STORING;
    comp_buf = payload;
  }

  uint32_t comp_crc = (uint32_t)CalcCRC(&comp_buf[0], (uint)comp_buf.size());
  out_container.resize(comp_buf.size() + SFX_EMBED_CLS_TRAILER_SIZE);
  memcpy(&out_container[0], &comp_buf[0], comp_buf.size());
  uint8_t *tr = &out_container[comp_buf.size()];
  memcpy(tr, SFX_EMBED_CLS_MAGIC, 4);
  sfx_ec_put16(tr + 4, SFX_EMBED_CLS_VERSION);
  sfx_ec_put16(tr + 6, codec_id);
  sfx_ec_put64(tr + 8, (uint64_t)comp_buf.size());
  sfx_ec_put64(tr + 16, (uint64_t)payload.size());
  sfx_ec_put32(tr + 24, comp_crc);
  sfx_ec_put32(tr + 28, orig_crc);
  return true;
}

#endif // !FREEARC_SFX && !FREEARC_DECOMPRESS_ONLY

#endif // FREEARC_SFX_EMBED_CLS_H

