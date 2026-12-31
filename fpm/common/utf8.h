/*
 * utf8.h - Shared strict RFC 3629 UTF-8 validator, sanitizer, hex encoder,
 *          and minimal Cyrillic NFC / case-fold helpers for FPM plugins
 *          (fpm-pathcheck, fpm-charset).
 *
 * Pure inline C++ helpers (no static destructors; safe with dlopen/__cxa_atexit).
 */
#ifndef FREEARC_FPM_COMMON_UTF8_H
#define FREEARC_FPM_COMMON_UTF8_H

#include <stddef.h>
#include <stdint.h>
#include <string>

namespace fpm_utf8 {

/* Decodes one strict RFC 3629 codepoint at s[pos..len). Returns false on
 * overlongs (e.g. C0 80), surrogates (D800..DFFF), > U+10FFFF, or truncation. */
static inline bool decode_one(const uint8_t *s, size_t len, size_t &pos,
                              uint32_t &cp) {
  if (pos >= len)
    return false;
  uint8_t c = s[pos];
  if (c < 0x80) {
    cp = c;
    pos += 1;
    return true;
  }
  if ((c & 0xE0) == 0xC0) {
    if (pos + 1 >= len || (s[pos + 1] & 0xC0) != 0x80)
      return false;
    uint32_t v = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(s[pos + 1] & 0x3F);
    if (v < 0x80)
      return false;
    cp = v;
    pos += 2;
    return true;
  }
  if ((c & 0xF0) == 0xE0) {
    if (pos + 2 >= len || (s[pos + 1] & 0xC0) != 0x80 ||
        (s[pos + 2] & 0xC0) != 0x80)
      return false;
    uint32_t v = ((uint32_t)(c & 0x0F) << 12) |
                 ((uint32_t)(s[pos + 1] & 0x3F) << 6) |
                 (uint32_t)(s[pos + 2] & 0x3F);
    if (v < 0x800 || (v >= 0xD800 && v <= 0xDFFF))
      return false;
    cp = v;
    pos += 3;
    return true;
  }
  if ((c & 0xF8) == 0xF0) {
    if (pos + 3 >= len || (s[pos + 1] & 0xC0) != 0x80 ||
        (s[pos + 2] & 0xC0) != 0x80 || (s[pos + 3] & 0xC0) != 0x80)
      return false;
    uint32_t v = ((uint32_t)(c & 0x07) << 18) |
                 ((uint32_t)(s[pos + 1] & 0x3F) << 12) |
                 ((uint32_t)(s[pos + 2] & 0x3F) << 6) |
                 (uint32_t)(s[pos + 3] & 0x3F);
    if (v < 0x10000 || v > 0x10FFFF)
      return false;
    cp = v;
    pos += 4;
    return true;
  }
  return false;
}

static inline bool is_valid_utf8(const uint8_t *s, size_t len) {
  size_t pos = 0;
  uint32_t cp = 0;
  while (pos < len) {
    if (!decode_one(s, len, pos, cp))
      return false;
  }
  return true;
}

/* Same as is_valid_utf8(), optionally allowing a truncated 1..3-byte trailing
 * multi-byte sequence when the buffer stopped at a bounded read cap. */
static inline bool is_valid_utf8_prefix(const uint8_t *s, size_t len,
                                        bool allow_truncated_tail) {
  size_t pos = 0;
  uint32_t cp = 0;
  while (pos < len) {
    size_t prev = pos;
    if (!decode_one(s, len, pos, cp)) {
      if (allow_truncated_tail && (len - prev) < 4) {
        uint8_t lead = s[prev];
        size_t need = 0;
        if ((lead & 0xE0) == 0xC0 && lead >= 0xC2)
          need = 2;
        else if ((lead & 0xF0) == 0xE0)
          need = 3;
        else if ((lead & 0xF8) == 0xF0 && lead <= 0xF4)
          need = 4;
        if (need > (len - prev)) {
          bool cont_ok = true;
          for (size_t k = prev + 1; k < len; k++) {
            if ((s[k] & 0xC0) != 0x80) {
              cont_ok = false;
              break;
            }
          }
          if (cont_ok)
            return true;
        }
      }
      return false;
    }
  }
  return true;
}

static inline void append_utf8(std::string &out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back((char)cp);
  } else if (cp < 0x800) {
    out.push_back((char)(0xC0 | (cp >> 6)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back((char)(0xE0 | (cp >> 12)));
    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back((char)(0xF0 | (cp >> 18)));
    out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back((char)(0x80 | (cp & 0x3F)));
  }
}

static inline std::string sanitize_to_utf8(const uint8_t *s, size_t len) {
  std::string out;
  out.reserve(len + 8);
  size_t pos = 0;
  while (pos < len) {
    uint32_t cp = 0;
    size_t prev = pos;
    if (decode_one(s, len, pos, cp)) {
      append_utf8(out, cp);
    } else {
      append_utf8(out, 0xFFFDu);
      pos = prev + 1;
    }
  }
  return out;
}

static inline std::string bytes_to_hex(const uint8_t *s, size_t len) {
  static const char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; i++) {
    out.push_back(kHex[(s[i] >> 4) & 0xF]);
    out.push_back(kHex[s[i] & 0xF]);
  }
  return out;
}

static inline bool is_cyrillic_cp(uint32_t cp) {
  return cp >= 0x0400 && cp <= 0x04FF;
}

static inline uint32_t compose_cyrillic_pair(uint32_t base, uint32_t comb) {
  if (comb == 0x0306) {
    if (base == 0x0438) return 0x0439; /* и + breve -> й */
    if (base == 0x0418) return 0x0419; /* И + breve -> Й */
  } else if (comb == 0x0308) {
    if (base == 0x0435) return 0x0451; /* е + diaeresis -> ё */
    if (base == 0x0415) return 0x0401; /* Е + diaeresis -> Ё */
    if (base == 0x0456) return 0x0457; /* і + diaeresis -> ї */
    if (base == 0x0406) return 0x0407; /* І + diaeresis -> Ї */
  } else if (comb == 0x0301) {
    if (base == 0x043A) return 0x045C; /* к + acute -> ќ */
    if (base == 0x041A) return 0x040C; /* К + acute -> Ќ */
    if (base == 0x0433) return 0x0453; /* г + acute -> ѓ */
    if (base == 0x0413) return 0x0403; /* Г + acute -> Ѓ */
  }
  return 0;
}

static inline uint32_t fold_case_cp(uint32_t cp) {
  if (cp >= 'A' && cp <= 'Z')
    return cp + 32;
  if ((cp >= 0x00C0 && cp <= 0x00D6) || (cp >= 0x00D8 && cp <= 0x00DE))
    return cp + 0x20; /* Latin-1 Supplement uppercase */
  if (cp >= 0x0100 && cp <= 0x017E && cp != 0x0130 && cp != 0x0131 &&
      cp != 0x0178) {
    if (cp < 0x0138) {
      if ((cp & 1u) == 0)
        return cp + 1;
    } else if (cp >= 0x0139 && cp <= 0x0148) {
      if ((cp & 1u) == 1)
        return cp + 1;
    } else if (cp >= 0x014A && cp <= 0x0177) {
      if ((cp & 1u) == 0)
        return cp + 1;
    } else if (cp >= 0x0179 && cp <= 0x017E) {
      if ((cp & 1u) == 1)
        return cp + 1;
    }
  }
  if (cp == 0x0178)
    return 0x00FF; /* Ÿ -> ÿ */
  if (cp >= 0x0410 && cp <= 0x042F)
    return cp + 0x20;
  if (cp == 0x0401) return 0x0451; /* Ё -> ё */
  if (cp == 0x0404) return 0x0454; /* Є -> є */
  if (cp == 0x0406) return 0x0456; /* І -> і */
  if (cp == 0x0407) return 0x0457; /* Ї -> ї */
  if (cp == 0x0403) return 0x0453; /* Ѓ -> ѓ */
  if (cp == 0x040C) return 0x045C; /* Ќ -> ќ */
  if (cp == 0x0490) return 0x0491; /* Ґ -> ґ */
  if (cp == '\\')
    return '/';
  return cp;
}

/* Returns false if valid UTF-8 contains decomposed Cyrillic pairs or combining
 * marks (U+0300..U+036F) following a Cyrillic base letter. */
static inline bool is_cyrillic_nfc(const uint8_t *s, size_t len) {
  size_t pos = 0;
  uint32_t prev = 0;
  while (pos < len) {
    uint32_t cp = 0;
    if (!decode_one(s, len, pos, cp))
      return false;
    if (cp >= 0x0300 && cp <= 0x036F && is_cyrillic_cp(prev))
      return false;
    prev = cp;
  }
  return true;
}

/* Composes Cyrillic NFD pairs and folds ASCII + Cyrillic case ('\' -> '/')
 * for cross-platform collision detection. */
static inline std::string normalize_nfc_and_fold(const uint8_t *s, size_t len) {
  std::string out;
  out.reserve(len);
  size_t pos = 0;
  bool have_prev = false;
  uint32_t prev = 0;
  while (pos < len) {
    uint32_t cp = 0;
    if (!decode_one(s, len, pos, cp)) {
      if (have_prev) {
        append_utf8(out, fold_case_cp(prev));
        have_prev = false;
      }
      append_utf8(out, 0xFFFDu);
      pos++;
      continue;
    }
    if (have_prev) {
      uint32_t comp = compose_cyrillic_pair(prev, cp);
      if (comp != 0) {
        prev = comp;
        continue;
      }
      append_utf8(out, fold_case_cp(prev));
    }
    prev = cp;
    have_prev = true;
  }
  if (have_prev)
    append_utf8(out, fold_case_cp(prev));
  return out;
}

} /* namespace fpm_utf8 */

#endif /* FREEARC_FPM_COMMON_UTF8_H */

