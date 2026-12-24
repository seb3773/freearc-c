// mcm_codec.hpp - mcm encode/decode dispatch, REC_MCM payload codec and
// record emitter. Header-only for cls-mcm.cpp.
#ifndef MCM_CODEC_HPP_
#define MCM_CODEC_HPP_

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

#include "mcm1_rules.h"
#include "mcm/CM-inl.hpp"
#include "mcm/X86Binary.hpp"
#include "mcm_classify.hpp"
#include "mcm_container.hpp"
#include "mcm_options.hpp"

namespace mcm_cls {

// ---------------------------------------------------------------------------
// mcm engine dispatch
// ---------------------------------------------------------------------------
template <size_t kInputs, bool kUseSSE>
static void encode_impl(uint32_t mem_level, bool lzp, Detector::Profile profile,
                        Stream* in, Stream* out) {
  std::unique_ptr<cm::CM<kInputs, kUseSSE>> comp(
      new cm::CM<kInputs, kUseSSE>(mem_level, lzp, profile));
  comp->setOpt(0);
  // max_count = unlimited: force_profile_ path stops at the input stream EOF.
  comp->compress(in, out, 0xFFFFFFFFFFFFFFFFULL);
}

static void encode_dispatch(int mode, int mem_level, bool lzp, Detector::Profile profile,
                            Stream* in, Stream* out) {
  const uint32_t mem = static_cast<uint32_t>(mem_level);
  switch (mode) {
    case kModeT: encode_impl<3, false>(mem, lzp, profile, in, out); break;
    case kModeF: encode_impl<4, false>(mem, lzp, profile, in, out); break;
    case kModeM: encode_impl<6, false>(mem, lzp, profile, in, out); break;
    case kModeH: encode_impl<10, false>(mem, lzp, profile, in, out); break;
    case kModeX: encode_impl<13, true>(mem, lzp, profile, in, out); break;
    case kModeS: encode_impl<6, false>(mem, lzp, Detector::kProfileSimple, in, out); break;
    default: throw McmError();
  }
}

template <size_t kInputs, bool kUseSSE>
static void decode_impl(uint32_t mem_level, bool lzp, Detector::Profile profile,
                        Stream* in, Stream* out, uint64_t max_filtered,
                        uint32_t* filtered_len) {
  std::unique_ptr<cm::CM<kInputs, kUseSSE>> comp(
      new cm::CM<kInputs, kUseSSE>(mem_level, lzp, profile));
  comp->setOpt(0);
  comp->decompressPrefixed(in, out, max_filtered, filtered_len);
}

static void decode_dispatch(int mode, int mem_level, bool lzp, Detector::Profile profile,
                            Stream* in, Stream* out, uint64_t max_filtered,
                            uint32_t* filtered_len) {
  const uint32_t mem = static_cast<uint32_t>(mem_level);
  switch (mode) {
    case kModeT: decode_impl<3, false>(mem, lzp, profile, in, out, max_filtered, filtered_len); break;
    case kModeF: decode_impl<4, false>(mem, lzp, profile, in, out, max_filtered, filtered_len); break;
    case kModeM: decode_impl<6, false>(mem, lzp, profile, in, out, max_filtered, filtered_len); break;
    case kModeH: decode_impl<10, false>(mem, lzp, profile, in, out, max_filtered, filtered_len); break;
    case kModeX: decode_impl<13, true>(mem, lzp, profile, in, out, max_filtered, filtered_len); break;
    case kModeS: decode_impl<6, false>(mem, lzp, Detector::kProfileSimple, in, out, max_filtered, filtered_len); break;
    default: throw McmError();
  }
}

// ---------------------------------------------------------------------------
// Stream adapters used by the REC_MCM payload codec
// ---------------------------------------------------------------------------
// In-memory stream yielding a 4-byte LE prefix followed by a data buffer.
class PrefixedMemoryStream : public ReadStream {
public:
  PrefixedMemoryStream(uint32_t prefix, const uint8_t* data, size_t len)
      : data_(data), len_(len), pos_(0), prefix_pos_(0) {
    prefix_[0] = static_cast<uint8_t>(prefix);
    prefix_[1] = static_cast<uint8_t>(prefix >> 8);
    prefix_[2] = static_cast<uint8_t>(prefix >> 16);
    prefix_[3] = static_cast<uint8_t>(prefix >> 24);
  }
  virtual int get() {
    if (prefix_pos_ < 4) return prefix_[prefix_pos_++];
    if (pos_ >= len_) return EOF;
    return data_[pos_++];
  }
  virtual size_t read(uint8_t* buf, size_t n) {
    size_t out = 0;
    while (out < n && prefix_pos_ < 4) buf[out++] = prefix_[prefix_pos_++];
    if (out < n) {
      const size_t take = std::min(len_ - pos_, n - out);
      if (take != 0) {
        std::memcpy(buf + out, data_ + pos_, take);
        pos_ += take;
        out += take;
      }
    }
    return out;
  }
  virtual uint64_t tell() const {
    return static_cast<uint64_t>(prefix_pos_) + pos_;
  }

private:
  uint8_t prefix_[4];
  const uint8_t* data_;
  size_t len_;
  size_t pos_;
  size_t prefix_pos_;
};

struct McmTooBig {};

// Append-only output sink with an exact byte cap. Throwing McmTooBig aborts
// encoding as soon as the payload cannot be strictly smaller than RAW.
class BoundedWriteStream : public WriteStream {
public:
  BoundedWriteStream(uint8_t* out, size_t limit)
      : out_(out), limit_(limit), size_(0) {
  }
  virtual int get() {
    throw McmError();
  }
  virtual void put(int c) {
    if (size_ >= limit_) throw McmTooBig();
    out_[size_++] = static_cast<uint8_t>(c);
  }
  virtual void write(const uint8_t* data, size_t n) {
    if (n > limit_ - size_) throw McmTooBig();
    if (n != 0) std::memcpy(out_ + size_, data, n);
    size_ += n;
  }
  virtual uint64_t tell() const {
    return static_cast<uint64_t>(size_);
  }
  size_t size() const { return size_; }

private:
  uint8_t* out_;
  size_t limit_;
  size_t size_;
};

// Drains a filter into a fixed-capacity buffer. Returns false if the filter
// would exceed the bound.
static bool drain_stream(Stream* in, uint8_t* out, size_t cap, size_t& out_len) {
  out_len = 0;
  uint8_t buf[16 * 1024];
  for (;;) {
    const size_t n = in->read(buf, sizeof(buf));
    if (n == 0) return true;
    if (n > cap - out_len) return false;
    std::memcpy(out + out_len, buf, n);
    out_len += n;
  }
}

struct EncodedPayload {
  std::unique_ptr<uint8_t[]> data;
  size_t size = 0;
};

// Tries to encode one chunk with mcm. On success fills payload with the
// 4-byte sub-header + raw mcm block stream (the compressed stream itself
// starts with the little-endian filtered length) and returns true. Falls back
// to RAW (returns false) if mcm fails, output is not strictly smaller, or
// output would reach the RAW size (bounded sink stops early).
static bool try_encode_mcm(const uint8_t* data, size_t len, const Options& o,
                           EncodedPayload& out) {
  out.data.reset();
  out.size = 0;
  // Payload = 4-byte sub-header + range-coded stream, strictly smaller than
  // RAW. The range coder flushes at least 5 bytes, so tiny chunks stay RAW.
  if (len < 10 || len > 0xFFFFFFFFULL) return false;
  try {
    const bool lzp = (o.lzp != 0); // auto (-1) and 1 both enable LZP
    const bool is_text = (o.mode == kModeS) ? false : classify_text(data, len);
    int pcode = 0;
    int ftype = 0;
    if (!mcm1_choose_filters(o.mode, is_text ? 1 : 0, o.filt != 0, &pcode, &ftype)) {
      return false;
    }
    const Detector::Profile dprofile = det_profile(pcode);

    ReadMemoryStream raw_in(data, data + len);
    Stream* in_stream = &raw_in;
    std::unique_ptr<Filter> filter;
    if (ftype == MCM1_FILT_DICT) {
      ReadMemoryStream analysis_in(data, data + len);
      Analyzer analyzer;
      analyzer.analyze(&analysis_in);
      auto& builder = analyzer.getDictBuilder();
      Dict::CodeWordGeneratorFast generator;
      Dict::CodeWordSet code_words;
      CodeWordMap dict_codes;
      dict_codes.Add(128, 256);
      generator.Generate(builder, &code_words, 5, 40, 32, dict_codes.Count());
      auto* df = new Dict::Filter(&raw_in, 0x3, 0x4, 0x6);
      filter.reset(df);
      df->AddCodeWords(code_words.GetCodeWords(),
                       static_cast<uint8_t>(code_words.num1_),
                       static_cast<uint8_t>(code_words.num2_),
                       static_cast<uint8_t>(code_words.num3_),
                       dict_codes.Count());
      in_stream = df;
    } else if (ftype == MCM1_FILT_X86) {
      auto* xf = new X86AdvancedFilter(&raw_in);
      filter.reset(xf);
      in_stream = xf;
    }

    // Materialize the filtered bytes (if any) so the 4-byte filtered length
    // can be compressed as the first four symbols of the mcm block stream.
    std::unique_ptr<uint8_t[]> filtered;
    const uint8_t* filtered_data = data;
    size_t filtered_len = len;
    if (filter) {
      const uint64_t maxf64 = mcm1_max_filtered_len(len);
      if (maxf64 > static_cast<uint64_t>(SIZE_MAX)) return false;
      const size_t maxf = static_cast<size_t>(maxf64);
      filtered.reset(new uint8_t[maxf]);
      size_t got = 0;
      if (!drain_stream(in_stream, filtered.get(), maxf, got)) return false;
      filtered_data = filtered.get();
      filtered_len = got;
    }
    if (filtered_len == 0 || filtered_len > 0xFFFFFFFFULL) return false;
    PrefixedMemoryStream prefixed(static_cast<uint32_t>(filtered_len),
                                  filtered_data, filtered_len);

    // Payload buffer cap: len - 1 total bytes (strictly smaller than RAW),
    // so the range-coded stream may use at most len - 5 bytes.
    const size_t max_comp = len - 5;
    std::unique_ptr<uint8_t[]> payload(new uint8_t[len - 1]);
    payload[0] = static_cast<uint8_t>(o.mode);
    payload[1] = static_cast<uint8_t>(o.mem_level);
    payload[2] = mcm1_make_filters(pcode, ftype, lzp ? 1 : 0);
    payload[3] = 0;
    BoundedWriteStream wbs(payload.get() + 4, max_comp);
    encode_dispatch(o.mode, o.mem_level, lzp, dprofile, &prefixed, &wbs);
    out.data = std::move(payload);
    out.size = 4 + wbs.size();
    return true;
  } catch (const McmTooBig&) {
    out.data.reset();
    out.size = 0;
    return false;
  } catch (const std::bad_alloc&) {
    out.data.reset();
    out.size = 0;
    throw;
  } catch (...) {
    out.data.reset();
    out.size = 0;
    return false;
  }
}

static void decode_one_mcm(CLS_CALLBACK cb, void* inst, const std::vector<uint8_t>& payload,
                           uint32_t raw_len, uint32_t raw_crc, int verify) {
  const size_t n = payload.size();
  if (n < 9) throw McmError();
  const uint8_t* p = payload.data();
  const int mode = p[0];
  const int mem_level = p[1];
  const uint8_t fbits = p[2];
  if (p[3] != 0 || !mcm1_subheader_valid(mode, mem_level, fbits)) throw McmError();
  const int lzp = fbits & 1;
  const int ftype = (fbits >> MCM1_FILTERS_TYPE_SHIFT) & 3;
  const int pcode = (fbits >> MCM1_FILTERS_PROFILE_SHIFT) & 3;

  const uint64_t max_filtered = mcm1_max_filtered_len(raw_len);

  ReadMemoryStream cin(p + 4, p + n);
  HostWriteStream hws(cb, inst, raw_len);
  std::unique_ptr<Filter> filter;
  Stream* out_stream = &hws;
  if (ftype == MCM1_FILT_DICT) {
    auto* df = new Dict::Filter(&hws);
    filter.reset(df);
    out_stream = df;
  } else if (ftype == MCM1_FILT_X86) {
    auto* xf = new X86AdvancedFilter(&hws);
    filter.reset(xf);
    out_stream = xf;
  }
  uint32_t filtered_len = 0;
  decode_dispatch(mode, mem_level, lzp != 0, det_profile(pcode), &cin, out_stream,
                  max_filtered, &filtered_len);
  // Reject trailing junk inside the REC_MCM payload: the range coded stream
  // must consume every byte after the 4-byte sub-header. CM::decompressPrefixed
  // already rejects truncation (EOF during range decoding).
  if (filtered_len == 0 || cin.tell() != static_cast<uint64_t>(n - 4)) {
    throw McmError();
  }
  if (filter) filter->flush();
  if (hws.count() != raw_len) throw McmError();
  if (verify && hws.final_crc() != raw_crc) throw McmError();
}

// ---------------------------------------------------------------------------
// Record emission (REC_MCM when strictly smaller, else REC_RAW)
// ---------------------------------------------------------------------------
static int emit_record(CLS_CALLBACK cb, void* inst, const uint8_t* raw, size_t len,
                       const Options& o) {
  if (len == 0 || len > 0xFFFFFFFFULL) return CLS_ERROR_GENERAL;
  const uint32_t raw_len = static_cast<uint32_t>(len);
  const uint32_t raw_crc = crc32_buf(raw, len);

  EncodedPayload payload;
  const bool use_mcm = try_encode_mcm(raw, len, o, payload);

  uint8_t rec[MCM1_RECORD_SIZE];
  if (use_mcm && payload.size < len) {
    make_record_header(rec, kRecMcm, raw_len, static_cast<uint32_t>(payload.size),
                       raw_crc, crc32_buf(payload.data.get(), payload.size));
    int r = write_bytes(cb, inst, rec, sizeof(rec));
    if (r < 0) return r;
    return write_bytes(cb, inst, payload.data.get(), payload.size);
  } else {
    make_record_header(rec, kRecRaw, raw_len, raw_len, raw_crc, raw_crc);
    int r = write_bytes(cb, inst, rec, sizeof(rec));
    if (r < 0) return r;
    return write_bytes(cb, inst, raw, len);
  }
}

} // namespace mcm_cls

#endif
