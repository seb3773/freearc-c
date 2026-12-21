// Adapted from MCM Stream.hpp for cls-mcm:
//  - only in-memory streams; no stdio, no cerr/cout, no VerifyStream
//  - ReadMemoryStream supports tell()/seek() (needed by CM::decompress)
//  - error conditions throw McmError (never exit/abort)
#ifndef STREAM_HPP_
#define STREAM_HPP_

#include <algorithm>
#include <cstring>

#include "Util.hpp"

class Tellable {
public:
  virtual uint64_t tell() const {
    unimplementedError(__FUNCTION__);
    return 0;
  }
};

class Stream : public Tellable {
public:
  virtual int get() = 0;
  virtual void put(int c) = 0;
  virtual size_t read(uint8_t* buf, size_t n) {
    size_t count;
    for (count = 0; count < n; ++count) {
      auto c = get();
      if (c == EOF) {
        break;
      }
      buf[count] = c;
    }
    return count;
  }
  virtual size_t readat(uint64_t pos, uint8_t* buf, size_t n) {
    seek(pos);
    return read(buf, n);
  }
  virtual void write(const uint8_t* buf, size_t n) {
    for (; n; --n) {
      put(*(buf++));
    }
  }
  virtual void writeat(uint64_t pos, const uint8_t* buf, size_t n) {
    seek(pos);
    write(buf, n);
  }
  virtual void seek(uint64_t) {
    unimplementedError(__FUNCTION__);
  }
  virtual ~Stream() {
  }
  void writeString(const char* str, char terminator) {
    while (*str != '\0') {
      put(*(str++));
    }
    put(terminator);
  }
};

class WriteStream : public Stream {
public:
  virtual int get() {
    unimplementedError(__FUNCTION__);
    return 0;
  }
  virtual void put(int c) = 0;
  virtual ~WriteStream() {}
};

class ReadStream : public Stream {
public:
  virtual int get() = 0;
  virtual void put(int) {
    unimplementedError(__FUNCTION__);
  }
  virtual ~ReadStream() {}
};

class ReadMemoryStream : public ReadStream {
public:
  ReadMemoryStream(const std::vector<uint8_t>* buffer)
    : buffer_(buffer->empty() ? nullptr : buffer->data())
    , pos_(buffer_)
    , limit_(buffer_ + buffer->size()) {
  }
  ReadMemoryStream(const uint8_t* buffer, const uint8_t* limit) : buffer_(buffer), pos_(buffer), limit_(limit) {
  }
  virtual int get() {
    if (pos_ >= limit_) {
      return EOF;
    }
    return *pos_++;
  }
  virtual size_t read(uint8_t* buf, size_t n) {
    const size_t remain = static_cast<size_t>(limit_ - pos_);
    const size_t read_count = std::min(remain, n);
    if (read_count != 0) {
      std::memcpy(buf, pos_, read_count);
      pos_ += read_count;
    }
    return read_count;
  }
  virtual uint64_t tell() const {
    return static_cast<uint64_t>(pos_ - buffer_);
  }
  virtual void seek(uint64_t pos) {
    if (pos > static_cast<uint64_t>(limit_ - buffer_)) {
      throw McmError();
    }
    pos_ = buffer_ + pos;
  }

private:
  const uint8_t* const buffer_;
  const uint8_t* pos_;
  const uint8_t* const limit_;
};

class WriteVectorStream : public WriteStream {
public:
  explicit WriteVectorStream(std::vector<uint8_t>* buffer) : buffer_(buffer) {
  }
  virtual void put(int c) {
    buffer_->push_back(static_cast<uint8_t>(c));
  }
  virtual void write(const uint8_t* data, size_t count) {
    buffer_->insert(buffer_->end(), data, data + count);
  }
  virtual uint64_t tell() const {
    return buffer_->size();
  }

private:
  std::vector<uint8_t>* const buffer_;
};

template <const uint32_t buffer_size>
class BufferedStreamReader {
public:
  Stream* stream;
  size_t buffer_count, buffer_pos;
  uint8_t buffer[buffer_size];
  bool done_;

  bool done() const { return done_; }

  BufferedStreamReader(Stream* stream) {
    init(stream);
  }
  virtual ~BufferedStreamReader() {
  }
  void init(Stream* new_stream) {
    if (new_stream == nullptr) throw McmError();
    stream = new_stream;
    buffer_pos = 0;
    buffer_count = 0;
    done_ = false;
  }
  ALWAYS_INLINE size_t remain() const {
    return buffer_count - buffer_pos;
  }
  ALWAYS_INLINE int get() {
    if (UNLIKELY(remain() == 0 && Refill() == false)) {
      return EOF;
    }
    return buffer[buffer_pos++];
  }
  void put(int) {
    unimplementedError(__FUNCTION__);
  }
  uint64_t tell() const {
    return stream->tell() + buffer_pos;
  }
private:
  NO_INLINE bool Refill() {
    buffer_pos = 0;
    buffer_count = stream->read(buffer, buffer_size);
    if (UNLIKELY(buffer_count == 0)) {
      done_ = true;
      return false;
    }
    return true;
  }
};

template <const uint32_t kBufferSize>
class BufferedStreamWriter {
public:
  BufferedStreamWriter(Stream* stream) {
    init(stream);
  }
  virtual ~BufferedStreamWriter() {
    // Never let an exception escape a destructor (e.g. during unwinding).
    try {
      flush();
    } catch (...) {
    }
  }
  void init(Stream* new_stream) {
    if (new_stream == nullptr) throw McmError();
    stream_ = new_stream;
    ptr_ = buffer_;
  }
  NO_INLINE void flush() {
    if (ptr_ != buffer_) {
      const size_t n = static_cast<size_t>(ptr_ - buffer_);
      // Consume the buffer before writing so a throwing stream cannot cause
      // the destructor to retry the write.
      ptr_ = buffer_;
      stream_->write(buffer_, n);
    }
  }
  ALWAYS_INLINE void put(uint8_t c) {
    if (UNLIKELY(ptr_ >= end())) {
      flush();
    }
    *(ptr_++) = c;
  }
  int get() {
    unimplementedError(__FUNCTION__);
    return 0;
  }
  uint64_t tell() const {
    return stream_->tell() + static_cast<uint64_t>(ptr_ - buffer_);
  }

private:
  const uint8_t* end() const {
    return &buffer_[kBufferSize];
  }
  Stream* stream_;
  uint8_t buffer_[kBufferSize];
  uint8_t* ptr_;
};

#endif
