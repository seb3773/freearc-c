/*	MCM file compressor

  Copyright (C) 2013, Google Inc.
  Authors: Mathieu Chartier

  LICENSE

    This file is part of the MCM file compressor.

    MCM is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    MCM is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with MCM.  If not, see <http://www.gnu.org/licenses/>.
*/

// Adapted for cls-mcm:
//  - native SSE2 path kept on x86_64
//  - bit-exact portable scalar implementation (MCM_HAS_SSE2 == 0) for
//    ARM64 and other architectures. Every emulated intrinsic reproduces the
//    exact 16/32-bit signed semantics of the SSE2 instruction:
//      pmaddwd  (wrap-around 32-bit horizontal sum of 16x16 products)
//      paddsw   (signed 16-bit saturating add)
//      pmulhw   (signed 16x16 product, arithmetic >> 16)
//      pshufd   (32-bit lane permutation)
//      pextrw   (zero-extended 16-bit extract)
//      pinsrw   (16-bit insert)
//      movd / movd r32 (low 32 bits)
//      pslld    (32-bit lane shift left)
#ifndef _MIXER_HPP_
#define _MIXER_HPP_

#include "Util.hpp"
#include "Compressor.hpp"

#if MCM_HAS_SSE2

typedef __m128i M128I;

#define mcm_cvtsi32_si128(x) _mm_cvtsi32_si128(x)
#define mcm_cvtsi128_si32(a) _mm_cvtsi128_si32(a)
#define mcm_insert_epi16(a, v, idx) _mm_insert_epi16((a), (v), (idx))
#define mcm_extract_epi16(a, idx) _mm_extract_epi16((a), (idx))
#define mcm_shuffle_epi32(a, imm) _mm_shuffle_epi32((a), (imm))
#define mcm_madd_epi16(a, b) _mm_madd_epi16((a), (b))
#define mcm_add_epi32(a, b) _mm_add_epi32((a), (b))
#define mcm_adds_epi16(a, b) _mm_adds_epi16((a), (b))
#define mcm_mulhi_epi16(a, b) _mm_mulhi_epi16((a), (b))
#define mcm_slli_epi32(a, bits) _mm_slli_epi32((a), (bits))

#else

// Portable 128-bit vector of 8 signed 16-bit lanes (two's complement).
struct M128I {
  int16_t w[8];
};

static inline uint32_t mcm_lane_get(const M128I& a, int i) {
  return static_cast<uint32_t>(static_cast<uint16_t>(a.w[2 * i])) |
         (static_cast<uint32_t>(static_cast<uint16_t>(a.w[2 * i + 1])) << 16);
}

static inline void mcm_lane_set(M128I& a, int i, uint32_t v) {
  a.w[2 * i] = static_cast<int16_t>(static_cast<uint16_t>(v & 0xFFFFu));
  a.w[2 * i + 1] = static_cast<int16_t>(static_cast<uint16_t>(v >> 16));
}

static inline int16_t mcm_s16(uint32_t v) {
  return static_cast<int16_t>(static_cast<uint16_t>(v));
}

static inline M128I mcm_cvtsi32_si128(int x) {
  M128I r;
  const uint32_t u = static_cast<uint32_t>(x);
  r.w[0] = mcm_s16(u);
  r.w[1] = mcm_s16(u >> 16);
  r.w[2] = 0; r.w[3] = 0; r.w[4] = 0; r.w[5] = 0; r.w[6] = 0; r.w[7] = 0;
  return r;
}

static inline int mcm_cvtsi128_si32(M128I a) {
  return static_cast<int>(mcm_lane_get(a, 0));
}

static inline M128I mcm_insert_epi16(M128I a, int v, int idx) {
  a.w[idx & 7] = mcm_s16(static_cast<uint32_t>(v));
  return a;
}

static inline int mcm_extract_epi16(M128I a, int idx) {
  // pextrw zero-extends the 16-bit word into the 32-bit GPR.
  return static_cast<int>(static_cast<uint16_t>(a.w[idx & 7]));
}

static inline M128I mcm_shuffle_epi32(M128I a, int imm) {
  M128I r;
  for (int i = 0; i < 4; ++i) {
    const int src = (imm >> (2 * i)) & 3;
    mcm_lane_set(r, i, mcm_lane_get(a, src));
  }
  return r;
}

static inline M128I mcm_madd_epi16(M128I a, M128I b) {
  M128I r;
  for (int i = 0; i < 4; ++i) {
    const int32_t p0 = static_cast<int32_t>(a.w[2 * i]) * static_cast<int32_t>(b.w[2 * i]);
    const int32_t p1 = static_cast<int32_t>(a.w[2 * i + 1]) * static_cast<int32_t>(b.w[2 * i + 1]);
    // PMADDWD wraps on 32-bit overflow (0x8000 * 0x8000 + 0x8000 * 0x8000).
    const uint32_t sum = static_cast<uint32_t>(p0) + static_cast<uint32_t>(p1);
    mcm_lane_set(r, i, sum);
  }
  return r;
}

static inline M128I mcm_add_epi32(M128I a, M128I b) {
  M128I r;
  for (int i = 0; i < 4; ++i) {
    mcm_lane_set(r, i, mcm_lane_get(a, i) + mcm_lane_get(b, i));
  }
  return r;
}

static inline M128I mcm_adds_epi16(M128I a, M128I b) {
  M128I r;
  for (int i = 0; i < 8; ++i) {
    const int32_t s = static_cast<int32_t>(a.w[i]) + static_cast<int32_t>(b.w[i]);
    if (s > 32767) r.w[i] = 32767;
    else if (s < -32768) r.w[i] = -32768;
    else r.w[i] = static_cast<int16_t>(s);
  }
  return r;
}

static inline M128I mcm_mulhi_epi16(M128I a, M128I b) {
  M128I r;
  for (int i = 0; i < 8; ++i) {
    const int32_t p = static_cast<int32_t>(a.w[i]) * static_cast<int32_t>(b.w[i]);
    // Signed 32-bit product shifted right arithmetically by 16.
    r.w[i] = static_cast<int16_t>(p >> 16);
  }
  return r;
}

static inline M128I mcm_slli_epi32(M128I a, int bits) {
  M128I r;
  for (int i = 0; i < 4; ++i) {
    const uint32_t v = bits >= 32 ? 0u : (mcm_lane_get(a, i) << bits);
    mcm_lane_set(r, i, v);
  }
  return r;
}

#endif

template <typename T, const uint32_t kWeights>
class Mixer {
public:
  // Each mixer has its own set of weights.
  T w_[kWeights];

  // Skew weight.
  int skew_;

  // Current learn rate.
  int learn_;
public:
  Mixer() {
    Init(12);
  }

  ALWAYS_INLINE static uint32_t NumWeights() {
    return kWeights;
  }

  ALWAYS_INLINE int GetLearn() const {
    return learn_;
  }

  ALWAYS_INLINE int NextLearn(size_t max_shift) {
    auto before = learn_;
    ++learn_;
    learn_ -= learn_ >> max_shift;
    return before;
  }

  ALWAYS_INLINE T GetWeight(uint32_t index) const {
    check(index < kWeights);
    return w_[index];
  }

  ALWAYS_INLINE void SetWeight(uint32_t index, T weight) {
    check(index < kWeights);
    w_[index] = weight;
  }

  void Init(int prob_shift, int extra = 0) {
    for (auto& cw : w_) {
      cw = static_cast<T>(((16 + extra) << prob_shift) / kWeights / 16);
    }
    // Last weight is skew.
    skew_ = 0;
    learn_ = 0;
  }

  ALWAYS_INLINE int P(
    int prob_shift,
    int p0 = 0, int p1 = 0, int p2 = 0, int p3 = 0, int p4 = 0, int p5 = 0, int p6 = 0, int p7 = 0,
    int p8 = 0, int p9 = 0, int p10 = 0, int p11 = 0, int p12 = 0, int p13 = 0, int p14 = 0, int p15 = 0) const {
    int64_t ptotal = skew_;
    if (kWeights > 0) ptotal += p0 * static_cast<int>(GetWeight(0));
    if (kWeights > 1) ptotal += p1 * static_cast<int>(GetWeight(1));
    if (kWeights > 2) ptotal += p2 * static_cast<int>(GetWeight(2));
    if (kWeights > 3) ptotal += p3 * static_cast<int>(GetWeight(3));
    if (kWeights > 4) ptotal += p4 * static_cast<int>(GetWeight(4));
    if (kWeights > 5) ptotal += p5 * static_cast<int>(GetWeight(5));
    if (kWeights > 6) ptotal += p6 * static_cast<int>(GetWeight(6));
    if (kWeights > 7) ptotal += p7 * static_cast<int>(GetWeight(7));
    if (kWeights > 8) ptotal += p8 * static_cast<int>(GetWeight(8));
    if (kWeights > 9) ptotal += p9 * static_cast<int>(GetWeight(9));
    if (kWeights > 10) ptotal += p10 * static_cast<int>(GetWeight(10));
    if (kWeights > 11) ptotal += p11 * static_cast<int>(GetWeight(11));
    if (kWeights > 12) ptotal += p12 * static_cast<int>(GetWeight(12));
    if (kWeights > 13) ptotal += p13 * static_cast<int>(GetWeight(13));
    if (kWeights > 14) ptotal += p14 * static_cast<int>(GetWeight(14));
    if (kWeights > 15) ptotal += p15 * static_cast<int>(GetWeight(15));
    return ptotal >> prob_shift;
  }

  ALWAYS_INLINE bool Update(int pr, uint32_t bit,
    uint32_t prob_shift = 12, int limit = 24, int delta_round = 250, int skew_learn = 1,
    int learn_mult = 31, size_t shift = 16,
    int p0 = 0, int p1 = 0, int p2 = 0, int p3 = 0, int p4 = 0, int p5 = 0, int p6 = 0, int p7 = 0,
    int p8 = 0, int p9 = 0, int p10 = 0, int p11 = 0, int p12 = 0, int p13 = 0, int p14 = 0, int p15 = 0) {
    const int64_t base_learn = static_cast<int64_t>(bit << prob_shift) - pr;
    const int64_t err = base_learn * learn_mult;
    const bool ret = err < static_cast<int64_t>(-delta_round) || err > static_cast<int64_t>(delta_round);
    if (ret) {
      UpdateRec<0>(p0, err, shift);
      UpdateRec<1>(p1, err, shift);
      UpdateRec<2>(p2, err, shift);
      UpdateRec<3>(p3, err, shift);
      UpdateRec<4>(p4, err, shift);
      UpdateRec<5>(p5, err, shift);
      UpdateRec<6>(p6, err, shift);
      UpdateRec<7>(p7, err, shift);
      UpdateRec<8>(p8, err, shift);
      UpdateRec<9>(p9, err, shift);
      UpdateRec<10>(p10, err, shift);
      UpdateRec<11>(p11, err, shift);
      UpdateRec<12>(p12, err, shift);
      UpdateRec<13>(p13, err, shift);
      UpdateRec<14>(p14, err, shift);
      UpdateRec<15>(p15, err, shift);
      skew_ += err << skew_learn;
      learn_ += learn_ < limit;
    }
    return ret;
  }

private:
  template <const int kIndex>
  ALWAYS_INLINE void UpdateRec(int64_t p, int64_t err, size_t shift) {
    if (kWeights > kIndex) {
      w_[kIndex] += (err * p) >> shift;
    }
  }
};

template <const uint32_t weights, const uint32_t fp_shift = 16, const uint32_t wshift = 7>
class MMXMixer {
public:
  static const int round = 1 << (fp_shift - 1);
  // Each mixer has its own set of weights.
  M128I w; // Add dummy skew weight at the end.
  int skew;
  // Current learn rate.
  int learn, pad1, pad2;
public:
  MMXMixer() {
    init();
  }

  ALWAYS_INLINE int getLearn() const {
    return learn;
  }

  short getWeight(uint32_t index) const {
    check(index < weights);
    switch (index) {
    case 0: return static_cast<short>(mcm_extract_epi16(w, 0));
    case 1: return static_cast<short>(mcm_extract_epi16(w, 1));
    case 2: return static_cast<short>(mcm_extract_epi16(w, 2));
    case 3: return static_cast<short>(mcm_extract_epi16(w, 3));
    case 4: return static_cast<short>(mcm_extract_epi16(w, 4));
    case 5: return static_cast<short>(mcm_extract_epi16(w, 5));
    case 6: return static_cast<short>(mcm_extract_epi16(w, 6));
    case 7: return static_cast<short>(mcm_extract_epi16(w, 7));
    }
    return 0;
  }

  void init() {
    w = mcm_cvtsi32_si128(0);
    if (weights) {
      int iw = (1 << fp_shift) / weights;
      if (weights > 0) w = mcm_insert_epi16(w, iw, 0);
      if (weights > 1) w = mcm_insert_epi16(w, iw, 1);
      if (weights > 2) w = mcm_insert_epi16(w, iw, 2);
      if (weights > 3) w = mcm_insert_epi16(w, iw, 3);
      if (weights > 4) w = mcm_insert_epi16(w, iw, 4);
      if (weights > 5) w = mcm_insert_epi16(w, iw, 5);
      if (weights > 6) w = mcm_insert_epi16(w, iw, 6);
      if (weights > 7) w = mcm_insert_epi16(w, iw, 7);
    }
    skew = 0;
    learn = 192;
  }

  // Calculate and return prediction.
  ALWAYS_INLINE uint32_t p(M128I probs) const {
    M128I dp = mcm_madd_epi16(w, probs);
    // p0*w0+p1*w1, ...
    dp = mcm_add_epi32(dp, mcm_shuffle_epi32(dp, (shuffle<1, 0, 3, 2>::value)));
    dp = mcm_add_epi32(dp, mcm_shuffle_epi32(dp, (shuffle<2, 3, 0, 1>::value)));

    const int dp0 = mcm_cvtsi128_si32(dp);
    const int sum = dp0 + static_cast<int>(static_cast<uint32_t>(skew) << wshift);
    return static_cast<uint32_t>(sum >> static_cast<int>(fp_shift));
  }

  // Neural network learn, assumes probs are stretched.
  ALWAYS_INLINE bool update(M128I probs, int pr, uint32_t bit, uint32_t pshift = 12, uint32_t limit = 13) {
    int err = ((bit << pshift) - pr) * learn;
    bool ret = false;
    if (fastAbs(err) >= (round >> (pshift - 1))) {
      err >>= 3;
      probs = mcm_slli_epi32(probs, 3);
      if (err > 32767) err = 32767; // Make sure we don't overflow.
      if (err < -32768) err = -32768;
      auto serr = static_cast<uint32_t>(static_cast<uint16_t>(err));
      M128I verr = mcm_shuffle_epi32(mcm_cvtsi32_si128(static_cast<int>(serr | (serr << 16))), 0);
      // shift must be 16
      w = mcm_adds_epi16(w, mcm_mulhi_epi16(probs, verr));
      ret = true;
    }
    static const uint32_t sq_learn = 9;
    skew += (err + (1 << (sq_learn - 1))) >> sq_learn;
    learn -= learn > static_cast<int>(limit);
    return ret;
  }
};

template <typename Mixer>
class MixerArray {
  std::vector<Mixer> mixers_;
  Mixer* cur_mixers_;
public:
  template <typename... Args>
  void Init(size_t count, Args... args) {
    mixers_.resize(count);
    for (auto& m : mixers_) {
      m.Init(args...);
    }
    SetContext(0);
  }

  ALWAYS_INLINE size_t Size() const {
    return mixers_.size();
  }

  ALWAYS_INLINE void SetContext(size_t ctx) {
    cur_mixers_ = &mixers_[ctx];
  }

  ALWAYS_INLINE size_t GetContext() const {
    return static_cast<size_t>(cur_mixers_ - &mixers_[0]);
  }

  ALWAYS_INLINE Mixer* GetMixer() {
    return cur_mixers_;
  }

  ALWAYS_INLINE Mixer* GetMixer(size_t idx) {
    return &mixers_[idx];
  }
};

#endif
