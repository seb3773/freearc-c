// mcm_classify.hpp - content classification for cls-mcm (text vs binary).
#ifndef MCM_CLASSIFY_HPP_
#define MCM_CLASSIFY_HPP_

#include <cstdint>
#include <cstddef>

#include "mcm1_rules.h"
#include "mcm/Detector.hpp"
#include "mcm/Stream.hpp"

namespace mcm_cls {

// Returns true when the chunk is text-majority according to the adapted mcm
// Detector block analyzer.
static bool classify_text(const uint8_t* data, size_t len) {
  ReadMemoryStream rms(data, data + len);
  Detector detector(&rms);
  detector.init();
  uint64_t text_bytes = 0;
  uint64_t binary_bytes = 0;
  for (;;) {
    Detector::DetectedBlock block = detector.detectBlock();
    if (block.profile() == Detector::kProfileEOF) break;
    const uint64_t want = block.length();
    uint64_t got = 0;
    for (; got < want; ++got) {
      const int c = detector.popChar();
      if (c == EOF) break;
    }
    if (block.profile() == Detector::kProfileText) text_bytes += got;
    else binary_bytes += got;
    if (got < want) break;
  }
  return text_bytes > 0 && text_bytes > binary_bytes;
}

static Detector::Profile det_profile(int pcode) {
  switch (pcode) {
    case MCM1_PROF_TEXT: return Detector::kProfileText;
    case MCM1_PROF_SIMPLE: return Detector::kProfileSimple;
    case MCM1_PROF_BINARY:
    default: return Detector::kProfileBinary;
  }
}

} // namespace mcm_cls

#endif
