/* meshoptimizer codec and filter wrappers. */
#include "mesh_codec.h"

#include <stdint.h>
#include <string.h>

#include <vector>

#include "mesh_common.h"
#include "meshoptimizer.h"

namespace meshlp {

bool view_bounds_ok(uint64_t raw_len, uint32_t stride, uint32_t count) {
  if (count == 0 || stride == 0) return false;
  if ((uint64_t)count * (uint64_t)stride != raw_len) return false;
  return raw_len <= kMaxViewRaw;
}

size_t vertex_encode_buf(const uint8_t* raw, uint64_t count,
                         uint32_t stride, int level, int version,
                         std::vector<uint8_t>& out) {
  size_t bound = meshopt_encodeVertexBufferBound((size_t)count, (size_t)stride);
  out.resize(bound);
  size_t n = meshopt_encodeVertexBufferLevel(
      out.data(), out.size(), raw, (size_t)count, (size_t)stride, level,
      version);
  out.resize(n);
  return n;
}

int vertex_decode_buf(const uint8_t* comp, size_t comp_len, uint64_t count,
                      uint32_t stride, std::vector<uint8_t>& out) {
  out.assign((size_t)(count * stride), 0);
  return meshopt_decodeVertexBuffer(out.data(), (size_t)count, (size_t)stride,
                                    comp, comp_len);
}

void load_indices(const uint8_t* raw, uint64_t count, uint32_t idx_size,
                  std::vector<uint32_t>& out) {
  out.resize((size_t)count);
  if (idx_size == 2) {
    for (size_t i = 0; i < (size_t)count; i++) out[i] = ld16(raw + i * 2u);
  } else {
    for (size_t i = 0; i < (size_t)count; i++) out[i] = ld32(raw + i * 4u);
  }
}

static void store_indices_u16(const uint16_t* src, size_t count, uint8_t* dst) {
  for (size_t i = 0; i < count; i++) st16(dst + i * 2u, src[i]);
}

static void store_indices_u32(const uint32_t* src, size_t count, uint8_t* dst) {
  for (size_t i = 0; i < count; i++) st32(dst + i * 4u, src[i]);
}

size_t index_encode_buf(uint8_t mode, const uint32_t* idx,
                        uint64_t count, int version,
                        std::vector<uint8_t>& out) {
  if (mode == kModeTri) {
    size_t bound = meshopt_encodeIndexBufferBound((size_t)count, (size_t)count);
    out.resize(bound);
    size_t n = meshopt_encodeIndexBufferVersion(out.data(), out.size(), idx,
                                                (size_t)count, version);
    out.resize(n);
    return n;
  }
  size_t bound = meshopt_encodeIndexSequenceBound((size_t)count, (size_t)count);
  out.resize(bound);
  size_t n = meshopt_encodeIndexSequenceVersion(out.data(), out.size(), idx,
                                                (size_t)count, version);
  out.resize(n);
  return n;
}

int index_decode_to_bytes(uint8_t mode, const uint8_t* comp, size_t comp_len,
                          uint64_t count, uint32_t idx_size, uint8_t* dst) {
  if (idx_size == 2) {
    std::vector<uint16_t> tmp((size_t)count);
    int rc = (mode == kModeTri)
                 ? meshopt_decodeIndexBuffer(tmp.data(), (size_t)count, 2, comp, comp_len)
                 : meshopt_decodeIndexSequence(tmp.data(), (size_t)count, 2, comp, comp_len);
    if (rc != 0) return rc;
    store_indices_u16(tmp.data(), (size_t)count, dst);
    return 0;
  }
  std::vector<uint32_t> tmp((size_t)count);
  int rc = (mode == kModeTri)
               ? meshopt_decodeIndexBuffer(tmp.data(), (size_t)count, 4, comp, comp_len)
               : meshopt_decodeIndexSequence(tmp.data(), (size_t)count, 4, comp, comp_len);
  if (rc != 0) return rc;
  store_indices_u32(tmp.data(), (size_t)count, dst);
  return 0;
}

/* Convert decoded OCT/QUAT filter output (snorm integers) to the float
 * input that meshopt_encodeFilterOct/Quat expect. */
static void snorm_ints_to_floats(const uint8_t* raw, uint64_t count,
                                 uint32_t stride, int filter,
                                 std::vector<float>& f) {
  f.resize((size_t)(count * 4u));
  if (filter == kFilterOct) {
    if (stride == 4) {
      const float scale = 1.0f / 127.0f;
      for (size_t i = 0; i < (size_t)count; i++) {
        int8_t v[4];
        memcpy(v, raw + i * 4u, 4);
        for (int k = 0; k < 4; k++) f[i * 4u + k] = (float)v[k] * scale;
      }
    } else {
      const float scale = 1.0f / 32767.0f;
      for (size_t i = 0; i < (size_t)count; i++) {
        int16_t v[4];
        memcpy(v, raw + i * 8u, 8);
        for (int k = 0; k < 4; k++) f[i * 4u + k] = (float)v[k] * scale;
      }
    }
  } else { /* QUAT: stride 8, int16 snorm */
    const float scale = 1.0f / 32767.0f;
    for (size_t i = 0; i < (size_t)count; i++) {
      int16_t v[4];
      memcpy(v, raw + i * 8u, 8);
      for (int k = 0; k < 4; k++) f[i * 4u + k] = (float)v[k] * scale;
    }
  }
}

bool filter_allowed(int filter, int mode, uint64_t stride, int* is_color) {
  if (is_color) *is_color = 0;
  if (filter == kFilterNone) return true;
  if (mode != kModeAttr) return false;
  if (filter == kFilterOct) return stride == 4 || stride == 8;
  if (filter == kFilterQuat) return stride == 8;
  if (filter == kFilterExp)
    return stride >= 4 && stride <= 256 && (stride % 4u) == 0;
  if (filter == kFilterColor) {
    if (is_color) *is_color = 1;
    return stride == 4 || stride == 8;
  }
  return false;
}

static void encode_filter_params(int filter, const float* f, uint64_t count,
                                 uint32_t stride, int fbits, int fmode,
                                 uint8_t* dst) {
  if (filter == kFilterOct)
    meshopt_encodeFilterOct(dst, (size_t)count, (size_t)stride, fbits, f);
  else if (filter == kFilterQuat)
    meshopt_encodeFilterQuat(dst, (size_t)count, 8, fbits, f);
  else if (filter == kFilterExp)
    meshopt_encodeFilterExp(dst, (size_t)count, (size_t)stride, fbits, f,
                            (meshopt_EncodeExpMode)fmode);
}

size_t apply_encode_filter(int filter, const uint8_t* raw, uint64_t count,
                           uint32_t stride, int fbits, int fmode,
                           std::vector<uint8_t>& filtered) {
  filtered.resize((size_t)(count * stride));
  if (filter == kFilterOct || filter == kFilterQuat) {
    std::vector<float> f;
    snorm_ints_to_floats(raw, count, stride, filter, f);
    encode_filter_params(filter, f.data(), count, stride, fbits, fmode,
                         filtered.data());
  } else if (filter == kFilterExp) {
    size_t nf = (size_t)(count * (stride / 4u));
    std::vector<float> f(nf);
    if (nf > 0) memcpy(f.data(), raw, nf * sizeof(float));
    encode_filter_params(filter, f.data(), count, stride, fbits, fmode,
                         filtered.data());
  }
  return filtered.size();
}

void apply_decode_filter(int filter, uint8_t* buf, uint64_t count,
                         uint32_t stride) {
  if (filter == kFilterOct)
    meshopt_decodeFilterOct(buf, (size_t)count, (size_t)stride);
  else if (filter == kFilterQuat)
    meshopt_decodeFilterQuat(buf, (size_t)count, (size_t)stride);
  else if (filter == kFilterExp)
    meshopt_decodeFilterExp(buf, (size_t)count, (size_t)stride);
}

/* Rebuild the filtered bytes from decoded raw bytes. Returns false when no
 * (bits, mode) combination reproduces the original filtered bytes. */
bool recover_filter(int filter, const uint8_t* raw, const uint8_t* filtered,
                    uint64_t count, uint32_t stride, int* fbits, int* fmode) {
  *fbits = 0;
  *fmode = 0;
  if (filter == kFilterNone)
    return memcmp(raw, filtered, (size_t)(count * stride)) == 0;
  if (filter == kFilterOct || filter == kFilterQuat) {
    int lo = (filter == kFilterQuat) ? 4 : 2;
    int hi = (filter == kFilterOct && stride == 4) ? 8 : 16;
    std::vector<float> f;
    snorm_ints_to_floats(raw, count, stride, filter, f);
    std::vector<uint8_t> tmp((size_t)(count * stride));
    for (int bits = lo; bits <= hi; bits++) {
      encode_filter_params(filter, f.data(), count, stride, bits, 0,
                           tmp.data());
      if (memcmp(tmp.data(), filtered, tmp.size()) == 0) {
        *fbits = bits;
        *fmode = 0;
        return true;
      }
    }
    return false;
  }
  if (filter == kFilterExp) {
    size_t nf = (size_t)(count * (stride / 4u));
    std::vector<float> f(nf);
    if (nf > 0) memcpy(f.data(), raw, nf * sizeof(float));
    long long maxm = 0;
    for (size_t i = 0; i < nf; i++) {
      uint32_t w = ld32(filtered + i * 4u);
      int32_t m = (int32_t)(w << 8) >> 8;
      long long am = m < 0 ? -(long long)m : (long long)m;
      if (am > maxm) maxm = am;
    }
    int minbits = 1;
    while (minbits < 24 && ((1LL << (minbits - 1)) - 1) < maxm) minbits++;
    std::vector<uint8_t> tmp((size_t)(count * stride));
    static const int kModeOrder[4] = {1, 3, 0, 2};
    for (int mi = 0; mi < 4; mi++) {
      int m = kModeOrder[mi];
      for (int bits = minbits; bits <= 24; bits++) {
        encode_filter_params(filter, f.data(), count, stride, bits, m,
                             tmp.data());
        if (memcmp(tmp.data(), filtered, tmp.size()) == 0) {
          *fbits = bits;
          *fmode = m;
          return true;
        }
      }
    }
    return false;
  }
  return false;
}

}  // namespace meshlp
