#pragma once
#ifndef knz_lean_streams
#define knz_lean_streams

#include <cstddef>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include "../types.hpp"

namespace kanzi {

typedef std::ptrdiff_t streamsize;
typedef int64 streampos;

struct ios_base {
  typedef int iostate;
  static const iostate goodbit = 0;
  static const iostate badbit = 1;
  static const iostate eofbit = 2;
  static const iostate failbit = 4;

  enum seekdir { beg = 0, cur = 1, end = 2 };

  class failure : public std::runtime_error {
  public:
    explicit failure(const std::string &msg) : std::runtime_error(msg) {}
  };
};

struct ios : public ios_base {};

class streambuf {
public:
  typedef int int_type;

  struct traits_type {
    static int_type eof() { return -1; }
    static int_type not_eof(int_type c) { return (c == -1) ? 0 : c; }
    static bool eq_int_type(int_type a, int_type b) { return a == b; }
    static int_type to_int_type(char c) {
      return int_type(static_cast<unsigned char>(c));
    }
    static char to_char_type(int_type c) { return static_cast<char>(c); }
  };

  streambuf()
      : _gbeg(nullptr), _gcur(nullptr), _gend(nullptr), _pbeg(nullptr),
        _pcur(nullptr), _pend(nullptr) {}
  virtual ~streambuf() {}

  int_type sgetc() {
    if (_gcur < _gend)
      return traits_type::to_int_type(*_gcur);
    return underflow();
  }

  int_type sbumpc() {
    if (_gcur < _gend)
      return traits_type::to_int_type(*_gcur++);
    return uflow();
  }

  streamsize sgetn(char *s, streamsize n) { return xsgetn(s, n); }

  int_type sputc(char c) {
    if (_pcur < _pend) {
      *_pcur++ = c;
      return traits_type::to_int_type(c);
    }
    return overflow(traits_type::to_int_type(c));
  }

  streamsize sputn(const char *s, streamsize n) { return xsputn(s, n); }

  int pubsync() { return sync(); }
  streampos pubseekpos(streampos sp) { return seekpos(sp); }
  streampos pubseekoff(streamsize off, ios_base::seekdir dir) {
    return seekoff(off, dir);
  }

protected:
  char *eback() const { return _gbeg; }
  char *gptr() const { return _gcur; }
  char *egptr() const { return _gend; }
  void gbump(int n) { _gcur += n; }
  void setg(char *gbeg, char *gnext, char *gend) {
    _gbeg = gbeg;
    _gcur = gnext;
    _gend = gend;
  }

  char *pbase() const { return _pbeg; }
  char *pptr() const { return _pcur; }
  char *epptr() const { return _pend; }
  void pbump(int n) { _pcur += n; }
  void setp(char *pbeg, char *pend) {
    _pbeg = pbeg;
    _pcur = pbeg;
    _pend = pend;
  }

  virtual int_type underflow() { return traits_type::eof(); }

  virtual int_type uflow() {
    int_type c = underflow();
    if (!traits_type::eq_int_type(c, traits_type::eof()))
      _gcur++;
    return c;
  }

  virtual streamsize xsgetn(char *s, streamsize n) {
    streamsize total = 0;
    while (total < n) {
      if (_gcur < _gend) {
        streamsize avail = _gend - _gcur;
        streamsize take = (n - total < avail) ? (n - total) : avail;
        std::memcpy(s + total, _gcur, static_cast<std::size_t>(take));
        _gcur += take;
        total += take;
      } else {
        int_type c = uflow();
        if (traits_type::eq_int_type(c, traits_type::eof()))
          break;
        s[total++] = traits_type::to_char_type(c);
      }
    }
    return total;
  }

  virtual int_type overflow(int_type) { return traits_type::eof(); }

  virtual streamsize xsputn(const char *s, streamsize n) {
    streamsize total = 0;
    while (total < n) {
      if (_pcur < _pend) {
        streamsize avail = _pend - _pcur;
        streamsize take = (n - total < avail) ? (n - total) : avail;
        std::memcpy(_pcur, s + total, static_cast<std::size_t>(take));
        _pcur += take;
        total += take;
      } else {
        if (traits_type::eq_int_type(
                overflow(traits_type::to_int_type(s[total])),
                traits_type::eof()))
          break;
        total++;
      }
    }
    return total;
  }

  virtual int sync() { return 0; }
  virtual streampos seekoff(streamsize, ios_base::seekdir) { return -1; }
  virtual streampos seekpos(streampos) { return -1; }

private:
  char *_gbeg;
  char *_gcur;
  char *_gend;
  char *_pbeg;
  char *_pcur;
  char *_pend;
};

class istream {
public:
  explicit istream(streambuf *sb = nullptr)
      : _sb(sb), _state(sb ? ios_base::goodbit : ios_base::badbit), _gcount(0) {
  }
  virtual ~istream() {}

  streambuf *rdbuf() const { return _sb; }
  streambuf *rdbuf(streambuf *sb) {
    streambuf *old = _sb;
    _sb = sb;
    clear(_sb ? ios_base::goodbit : ios_base::badbit);
    return old;
  }

  ios_base::iostate rdstate() const { return _state; }
  void clear(ios_base::iostate s = ios_base::goodbit) { _state = s; }
  void setstate(ios_base::iostate s) { _state |= s; }
  bool good() const { return _state == ios_base::goodbit; }
  bool eof() const { return (_state & ios_base::eofbit) != 0; }
  bool fail() const {
    return (_state & (ios_base::failbit | ios_base::badbit)) != 0;
  }
  bool bad() const { return (_state & ios_base::badbit) != 0; }
  explicit operator bool() const { return !fail(); }
  bool operator!() const { return fail(); }

  streamsize gcount() const { return _gcount; }

  virtual int get() {
    _gcount = 0;
    if (!good() || !_sb) {
      setstate(ios_base::failbit);
      return -1;
    }
    streambuf::int_type c = _sb->sbumpc();
    if (streambuf::traits_type::eq_int_type(c, streambuf::traits_type::eof())) {
      setstate(ios_base::eofbit | ios_base::failbit);
      return -1;
    }
    _gcount = 1;
    return c;
  }

  virtual istream &read(char *s, streamsize n) {
    _gcount = 0;
    if (n == 0)
      return *this;
    if (!good() || !_sb) {
      setstate(ios_base::failbit);
      return *this;
    }
    _gcount = _sb->sgetn(s, n);
    if (_gcount < n)
      setstate(ios_base::eofbit | ios_base::failbit);
    return *this;
  }

  virtual streampos tellg() {
    return (!fail() && _sb) ? _sb->pubseekoff(0, ios_base::cur) : -1;
  }

  virtual istream &seekg(streampos pos) {
    if (!fail() && _sb && _sb->pubseekpos(pos) == -1)
      setstate(ios_base::failbit);
    return *this;
  }

  virtual istream &putback(char) {
    setstate(ios_base::badbit);
    return *this;
  }

  virtual istream &unget() {
    setstate(ios_base::badbit);
    return *this;
  }

private:
  streambuf *_sb;
  ios_base::iostate _state;
  streamsize _gcount;
};

class ostream {
public:
  explicit ostream(streambuf *sb = nullptr)
      : _sb(sb), _state(sb ? ios_base::goodbit : ios_base::badbit) {}
  virtual ~ostream() {}

  streambuf *rdbuf() const { return _sb; }
  streambuf *rdbuf(streambuf *sb) {
    streambuf *old = _sb;
    _sb = sb;
    clear(_sb ? ios_base::goodbit : ios_base::badbit);
    return old;
  }

  ios_base::iostate rdstate() const { return _state; }
  void clear(ios_base::iostate s = ios_base::goodbit) { _state = s; }
  void setstate(ios_base::iostate s) { _state |= s; }
  bool good() const { return _state == ios_base::goodbit; }
  bool eof() const { return (_state & ios_base::eofbit) != 0; }
  bool fail() const {
    return (_state & (ios_base::failbit | ios_base::badbit)) != 0;
  }
  bool bad() const { return (_state & ios_base::badbit) != 0; }
  explicit operator bool() const { return !fail(); }
  bool operator!() const { return fail(); }

  virtual ostream &put(char c) {
    if (!good() || !_sb)
      return *this;
    if (streambuf::traits_type::eq_int_type(_sb->sputc(c),
                                            streambuf::traits_type::eof()))
      setstate(ios_base::badbit);
    return *this;
  }

  virtual ostream &write(const char *s, streamsize n) {
    if (n <= 0 || !good() || !_sb)
      return *this;
    if (_sb->sputn(s, n) != n)
      setstate(ios_base::badbit);
    return *this;
  }

  virtual ostream &flush() {
    if (_sb && _sb->pubsync() != 0)
      setstate(ios_base::badbit);
    return *this;
  }

  virtual streampos tellp() {
    return (!fail() && _sb) ? _sb->pubseekoff(0, ios_base::cur) : -1;
  }

  virtual ostream &seekp(streampos pos) {
    if (!fail() && _sb && _sb->pubseekpos(pos) == -1)
      setstate(ios_base::failbit);
    return *this;
  }

private:
  streambuf *_sb;
  ios_base::iostate _state;
};

struct _SetW {
  int w;
};
struct _SetFill {
  char c;
};
inline _SetW setw(int w) { return {w}; }
inline _SetFill setfill(char c) { return {c}; }
enum _FmtTag { hex_tag, dec_tag, uppercase_tag };
inline _FmtTag hex_manip() { return hex_tag; }
inline _FmtTag dec_manip() { return dec_tag; }
inline _FmtTag uppercase_manip() { return uppercase_tag; }

class stringstream {
public:
  stringstream() : _hex(false), _upper(false), _width(0), _fill(' ') {}

  std::string str() const { return _s; }
  void str(const std::string &v) { _s = v; }

  stringstream &operator<<(const char *v) {
    if (v)
      _s += v;
    _width = 0;
    return *this;
  }
  stringstream &operator<<(const std::string &v) {
    _s += v;
    _width = 0;
    return *this;
  }
  stringstream &operator<<(char v) {
    _s += v;
    _width = 0;
    return *this;
  }
  stringstream &operator<<(bool v) {
    _s += (v ? '1' : '0');
    _width = 0;
    return *this;
  }
  stringstream &operator<<(short v) { return *this << static_cast<long long>(v); }
  stringstream &operator<<(unsigned short v) {
    return *this << static_cast<unsigned long long>(v);
  }
  stringstream &operator<<(int v) { return *this << static_cast<long long>(v); }
  stringstream &operator<<(unsigned int v) {
    return *this << static_cast<unsigned long long>(v);
  }
  stringstream &operator<<(long v) { return *this << static_cast<long long>(v); }
  stringstream &operator<<(unsigned long v) {
    return *this << static_cast<unsigned long long>(v);
  }
  stringstream &operator<<(long long v) {
    char buf[64];
    if (_hex)
      std::snprintf(buf, sizeof(buf), _upper ? "%llX" : "%llx",
                    static_cast<unsigned long long>(v));
    else
      std::snprintf(buf, sizeof(buf), "%lld", v);
    append_padded(buf);
    return *this;
  }
  stringstream &operator<<(unsigned long long v) {
    char buf[64];
    if (_hex)
      std::snprintf(buf, sizeof(buf), _upper ? "%llX" : "%llx", v);
    else
      std::snprintf(buf, sizeof(buf), "%llu", v);
    append_padded(buf);
    return *this;
  }
  stringstream &operator<<(double v) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.2f", v);
    append_padded(buf);
    return *this;
  }
  stringstream &operator<<(_SetW sw) {
    _width = sw.w;
    return *this;
  }
  stringstream &operator<<(_SetFill sf) {
    _fill = sf.c;
    return *this;
  }
  stringstream &operator<<(_FmtTag (*fn)()) {
    _FmtTag t = fn();
    if (t == hex_tag)
      _hex = true;
    else if (t == dec_tag)
      _hex = false;
    else if (t == uppercase_tag)
      _upper = true;
    return *this;
  }

private:
  void append_padded(const char *s) {
    std::size_t len = std::strlen(s);
    if (_width > 0 && static_cast<std::size_t>(_width) > len)
      _s.append(static_cast<std::size_t>(_width) - len, _fill);
    _s.append(s, len);
    _width = 0;
  }

  std::string _s;
  bool _hex;
  bool _upper;
  int _width;
  char _fill;
};

#define KANZI_HEX ::kanzi::hex_manip
#define KANZI_DEC ::kanzi::dec_manip
#define KANZI_UPPERCASE ::kanzi::uppercase_manip

} // namespace kanzi

#endif

