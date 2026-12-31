/*
 * gzip_stream.h - Shared streaming reader for plain and gzip (.gz / BGZF) files
 *
 * Uses the vendored zlib inflate engine (cls/third_party/zlib/) compiled
 * statically into plugins that include this header (zero external -lz dep).
 * Supports concatenated gzip members (BGZF / cat a.fq.gz b.fq.gz) seamlessly
 * and exposes constant-memory read_some(), read_exact(), skip(), and
 * read_line() helpers.
 */
#ifndef FREEARC_FPM_GZIP_STREAM_H
#define FREEARC_FPM_GZIP_STREAM_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <windows.h>
#endif

#include "../../cls/third_party/zlib/zlib.h"

namespace fpm_gz {

class GzStream {
public:
  GzStream()
      : fp_(NULL), is_gzip_(false), z_init_(false), eof_(false), err_(false),
        stream_ended_(false), gzip_members_(0), bytes_in_(0), bytes_out_(0),
        out_pos_(0), out_len_(0) {
    memset(&zs_, 0, sizeof(zs_));
  }

  ~GzStream() { close(); }

  bool open(const char *path) {
    close();
    if (!path || !*path)
      return false;
#ifdef _WIN32
    int wn = MultiByteToWideChar(CP_UTF8, 0, path, -1, NULL, 0);
    if (wn <= 1)
      return false;
    std::vector<wchar_t> wp((size_t)wn);
    MultiByteToWideChar(CP_UTF8, 0, path, -1, &wp[0], wn);
    fp_ = _wfopen(&wp[0], L"rb");
#else
    fp_ = fopen(path, "rb");
#endif
    if (!fp_)
      return false;

    unsigned char magic[3];
    size_t got = fread(magic, 1, 3, fp_);
    if (got >= 3 && magic[0] == 0x1Fu && magic[1] == 0x8Bu &&
        magic[2] == 0x08u) {
      is_gzip_ = true;
      stream_ended_ = false;
      memcpy(in_buf_, magic, got);
      zs_.zalloc = gz_zalloc;
      zs_.zfree = gz_zfree;
      zs_.opaque = Z_NULL;
      zs_.next_in = in_buf_;
      zs_.avail_in = (uInt)got;
      bytes_in_ = got;
      if (inflateInit2(&zs_, 16 + MAX_WBITS) != Z_OK) {
        close();
        return false;
      }
      z_init_ = true;
      gzip_members_ = 1;
    } else {
      is_gzip_ = false;
      if (got > 0) {
        memcpy(out_buf_, magic, got);
        out_pos_ = 0;
        out_len_ = got;
        bytes_in_ = got;
      }
    }
    return true;
  }

  void close() {
    if (z_init_) {
      inflateEnd(&zs_);
      z_init_ = false;
    }
    if (fp_) {
      fclose(fp_);
      fp_ = NULL;
    }
    is_gzip_ = false;
    eof_ = false;
    err_ = false;
    stream_ended_ = false;
    gzip_members_ = 0;
    bytes_in_ = 0;
    bytes_out_ = 0;
    out_pos_ = 0;
    out_len_ = 0;
    memset(&zs_, 0, sizeof(zs_));
  }

  bool is_gzip() const { return is_gzip_; }
  bool had_error() const { return err_; }
  bool is_eof() const { return eof_ && out_pos_ >= out_len_; }
  uint64_t gzip_members() const { return gzip_members_; }
  uint64_t bytes_in() const { return bytes_in_; }
  uint64_t bytes_out() const { return bytes_out_; }

  /* Read up to cap bytes into dst. Returns >0 bytes, 0 on EOF, -1 on error. */
  int read_some(void *dst, size_t cap) {
    if (cap == 0)
      return 0;
    if (out_pos_ < out_len_) {
      size_t take = out_len_ - out_pos_;
      if (take > cap)
        take = cap;
      memcpy(dst, out_buf_ + out_pos_, take);
      out_pos_ += take;
      bytes_out_ += take;
      return (int)take;
    }
    if (err_)
      return -1;
    if (eof_)
      return 0;
    if (!refill_out())
      return err_ ? -1 : 0;
    return read_some(dst, cap);
  }

  /* Read exact n bytes into dst. Returns false on short read or error. */
  bool read_exact(void *dst, size_t n) {
    unsigned char *p = (unsigned char *)dst;
    size_t got = 0;
    while (got < n) {
      int r = read_some(p + got, n - got);
      if (r <= 0)
        return false;
      got += (size_t)r;
    }
    return true;
  }

  /* Skip n uncompressed bytes (fseeko on plain files; bounded stream read on gz). */
  bool skip(uint64_t n) {
    if (n == 0)
      return true;
    /* Drain already-buffered output first. */
    if (out_pos_ < out_len_) {
      size_t avail = out_len_ - out_pos_;
      if ((uint64_t)avail >= n) {
        out_pos_ += (size_t)n;
        bytes_out_ += n;
        return true;
      }
      out_pos_ = out_len_;
      bytes_out_ += avail;
      n -= avail;
    }
    if (!is_gzip_) {
      if (err_ || eof_ || !fp_)
        return false;
#ifdef _WIN32
      __int64 cur = _ftelli64(fp_);
      if (cur < 0 || _fseeki64(fp_, 0, SEEK_END) != 0) {
        err_ = true;
        return false;
      }
      __int64 end = _ftelli64(fp_);
      if (end < cur || n > (uint64_t)(end - cur) ||
          _fseeki64(fp_, cur + (__int64)n, SEEK_SET) != 0) {
        (void)_fseeki64(fp_, cur, SEEK_SET);
        err_ = true;
        return false;
      }
#else
      off_t cur = ftello(fp_);
      if (cur < 0 || fseeko(fp_, 0, SEEK_END) != 0) {
        err_ = true;
        return false;
      }
      off_t end = ftello(fp_);
      if (end < cur || n > (uint64_t)(end - cur) ||
          fseeko(fp_, cur + (off_t)n, SEEK_SET) != 0) {
        (void)fseeko(fp_, cur, SEEK_SET);
        err_ = true;
        return false;
      }
#endif
      bytes_in_ += n;
      bytes_out_ += n;
      return true;
    }
    unsigned char scratch[8192];
    while (n > 0) {
      size_t want = (n < sizeof(scratch)) ? (size_t)n : sizeof(scratch);
      int r = read_some(scratch, want);
      if (r <= 0)
        return false;
      n -= (uint64_t)r;
    }
    return true;
  }

  /* Read a single line (stripping trailing \r\n or \n). Truncates storage past
   * max_len while still consuming until newline so line sync stays intact. */
  bool read_line(std::string &line, size_t max_len, bool *truncated_line = NULL) {
    line.clear();
    if (truncated_line)
      *truncated_line = false;
    bool got_any = false;
    for (;;) {
      if (out_pos_ >= out_len_) {
        if (err_ || eof_ || !refill_out())
          break;
      }
      got_any = true;
      const unsigned char *base = out_buf_ + out_pos_;
      size_t rem = out_len_ - out_pos_;
      const unsigned char *nl = (const unsigned char *)memchr(base, '\n', rem);
      size_t chunk = nl ? (size_t)(nl - base) : rem;
      if (line.size() < max_len) {
        size_t take = chunk;
        if (line.size() + take > max_len) {
          take = max_len - line.size();
          if (truncated_line)
            *truncated_line = true;
        }
        line.append((const char *)base, take);
      } else if (chunk > 0 && truncated_line) {
        *truncated_line = true;
      }
      if (nl) {
        out_pos_ += chunk + 1;
        bytes_out_ += chunk + 1;
        break;
      }
      out_pos_ += rem;
      bytes_out_ += rem;
    }
    if (!got_any)
      return false;
    if (!line.empty() && line[line.size() - 1] == '\r')
      line.erase(line.size() - 1, 1);
    return true;
  }

private:
  static const size_t kBufSize = 65536;

  static voidpf gz_zalloc(voidpf, uInt items, uInt size) {
    return calloc(items, size);
  }
  static void gz_zfree(voidpf, voidpf addr) { free(addr); }

  FILE *fp_;
  bool is_gzip_;
  bool z_init_;
  bool eof_;
  bool err_;
  bool stream_ended_;
  uint64_t gzip_members_;
  uint64_t bytes_in_;
  uint64_t bytes_out_;
  z_stream zs_;
  unsigned char in_buf_[kBufSize];
  unsigned char out_buf_[kBufSize];
  size_t out_pos_;
  size_t out_len_;

  bool fill_in() {
    if (!fp_)
      return false;
    if (zs_.avail_in > 0 && zs_.next_in != in_buf_)
      memmove(in_buf_, zs_.next_in, zs_.avail_in);
    zs_.next_in = in_buf_;
    size_t space = kBufSize - zs_.avail_in;
    if (space == 0)
      return true;
    size_t got = fread(in_buf_ + zs_.avail_in, 1, space, fp_);
    if (got > 0) {
      zs_.avail_in += (uInt)got;
      bytes_in_ += got;
      return true;
    }
    if (ferror(fp_))
      err_ = true;
    return zs_.avail_in > 0;
  }

  bool refill_out() {
    out_pos_ = 0;
    out_len_ = 0;
    if (!fp_ || err_ || eof_)
      return false;

    if (!is_gzip_) {
      size_t got = fread(out_buf_, 1, kBufSize, fp_);
      if (got == 0) {
        if (ferror(fp_))
          err_ = true;
        else
          eof_ = true;
        return false;
      }
      out_len_ = got;
      bytes_in_ += got;
      return true;
    }

    for (;;) {
      if (zs_.avail_in == 0) {
        if (!fill_in()) {
          if (!err_) {
            if (!stream_ended_)
              err_ = true;
            else
              eof_ = true;
          }
          return false;
        }
      }
      zs_.next_out = out_buf_;
      zs_.avail_out = (uInt)kBufSize;
      int rc = inflate(&zs_, Z_NO_FLUSH);
      size_t produced = kBufSize - zs_.avail_out;

      if (rc == Z_OK || rc == Z_BUF_ERROR) {
        stream_ended_ = false;
        if (produced > 0) {
          out_len_ = produced;
          return true;
        }
        if (rc == Z_BUF_ERROR && zs_.avail_in == 0 && feof(fp_)) {
          err_ = true;
          return false;
        }
        continue;
      }

      if (rc == Z_STREAM_END) {
        stream_ended_ = true;
        if (zs_.avail_in < 2 && !feof(fp_))
          fill_in();
        if (zs_.avail_in >= 2 && zs_.next_in[0] == 0x1Fu &&
            zs_.next_in[1] == 0x8Bu) {
          if (inflateReset(&zs_) != Z_OK) {
            err_ = true;
            if (produced > 0) {
              out_len_ = produced;
              return true;
            }
            return false;
          }
          stream_ended_ = false;
          gzip_members_++;
          if (produced > 0) {
            out_len_ = produced;
            return true;
          }
          continue;
        }
        eof_ = true;
        if (produced > 0) {
          out_len_ = produced;
          return true;
        }
        return false;
      }

      err_ = true;
      return false;
    }
  }
};

} /* namespace fpm_gz */

#endif /* FREEARC_FPM_GZIP_STREAM_H */
