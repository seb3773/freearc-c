#include "Recovery.h"
#include "Compression/Compression.h"
#include "Environment.h"
#include "WinCompat.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif

// ============================================================================
// Constants & binary layout (FArr v1)
// ============================================================================

static const uint32_t kRecDescSize = 64;
static const uint32_t kRecVersion = 1;
static const uint32_t kRecFlagStart = 0;
static const uint32_t kRecFlagEnd = 1;
static const uint32_t kMinSector = 512;
static const uint32_t kMaxSector = 64u << 20;
static const uint32_t kMaxAutoSector = 1u << 20;
static const uint64_t kMaxAutoSectors = 1ULL << 25; // 32 Mi sectors
static const size_t kMaxParityRam = 128u << 20;     // 128 MiB parity RAM cap
static const size_t kIoChunk = 1u << 20;
static const int kRsMaxSectors = 256;

// Archive block signature & type (must match ArcStructure.h)
static const uint32_t kArcSignature = 0x01437241u; // "ArC\x01"
static const uint64_t kRecoveryBlockType = 5;

static inline uint16_t get_u16_le(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}
static inline uint32_t get_u32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static inline uint64_t get_u64_le(const uint8_t *p) {
  return (uint64_t)get_u32_le(p) | ((uint64_t)get_u32_le(p + 4) << 32);
}
static inline void put_u16_le(uint8_t *p, uint16_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
}
static inline void put_u32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}
static inline void put_u64_le(uint8_t *p, uint64_t v) {
  put_u32_le(p, (uint32_t)(v & 0xFFFFFFFFULL));
  put_u32_le(p + 4, (uint32_t)(v >> 32));
}

// ============================================================================
// FreeArc variable-length integer & local block descriptor helpers
// ============================================================================

static size_t arc_vint_size(uint64_t v) {
  if (v < (1ULL << 7))  return 1;
  if (v < (1ULL << 14)) return 2;
  if (v < (1ULL << 21)) return 3;
  if (v < (1ULL << 28)) return 4;
  if (v < (1ULL << 35)) return 5;
  if (v < (1ULL << 42)) return 6;
  if (v < (1ULL << 49)) return 7;
  if (v < (1ULL << 56)) return 8;
  return 9;
}

static void arc_write_vint(std::vector<uint8_t> &out, uint64_t v) {
  if (v < (1ULL << 7)) {
    out.push_back((uint8_t)(v << 1));
  } else if (v < (1ULL << 14)) {
    uint16_t x = (uint16_t)((v << 2) | 1);
    out.push_back((uint8_t)(x & 0xFF));
    out.push_back((uint8_t)(x >> 8));
  } else if (v < (1ULL << 21)) {
    uint32_t x = (uint32_t)((v << 3) | 3);
    out.push_back((uint8_t)(x & 0xFF));
    out.push_back((uint8_t)((x >> 8) & 0xFF));
    out.push_back((uint8_t)((x >> 16) & 0xFF));
  } else if (v < (1ULL << 28)) {
    uint32_t x = (uint32_t)((v << 4) | 7);
    uint8_t b[4];
    put_u32_le(b, x);
    out.insert(out.end(), b, b + 4);
  } else if (v < (1ULL << 35)) {
    uint64_t x = (v << 5) | 15;
    for (int i = 0; i < 5; i++)
      out.push_back((uint8_t)((x >> (i * 8)) & 0xFF));
  } else if (v < (1ULL << 42)) {
    uint64_t x = (v << 6) | 31;
    for (int i = 0; i < 6; i++)
      out.push_back((uint8_t)((x >> (i * 8)) & 0xFF));
  } else if (v < (1ULL << 49)) {
    uint64_t x = (v << 7) | 63;
    for (int i = 0; i < 7; i++)
      out.push_back((uint8_t)((x >> (i * 8)) & 0xFF));
  } else if (v < (1ULL << 56)) {
    uint64_t x = (v << 8) | 127;
    uint8_t b[8];
    put_u64_le(b, x);
    out.insert(out.end(), b, b + 8);
  } else {
    out.push_back(0xFF);
    uint8_t b[8];
    put_u64_le(b, v);
    out.insert(out.end(), b, b + 8);
  }
}

uint32_t recovery_local_descr_len(uint64_t rec_len) {
  // signature(4) + type(1) + "storing\0"(8) + origsize(vint) + compsize(vint)
  // + crc(4) + dcrc(4)
  return (uint32_t)(4 + arc_vint_size(kRecoveryBlockType) + 8 +
                    arc_vint_size(rec_len) * 2 + 4 + 4);
}

void recovery_encode_local_descr(uint64_t rec_len, uint32_t payload_crc,
                                 std::vector<uint8_t> &out) {
  out.clear();
  out.reserve(recovery_local_descr_len(rec_len));
  uint8_t b4[4];
  put_u32_le(b4, kArcSignature);
  out.insert(out.end(), b4, b4 + 4);
  arc_write_vint(out, kRecoveryBlockType);
  const char *m = "storing";
  out.insert(out.end(), (const uint8_t *)m, (const uint8_t *)m + 8);
  arc_write_vint(out, rec_len);
  arc_write_vint(out, rec_len);
  put_u32_le(b4, payload_crc);
  out.insert(out.end(), b4, b4 + 4);
  uint32_t dcrc = (uint32_t)CalcCRC(&out[0], (uint)out.size());
  put_u32_le(b4, dcrc);
  out.insert(out.end(), b4, b4 + 4);
}

// ============================================================================
// GF(2^8) Reed-Solomon erasure code (poly 0x11D, normalized Cauchy matrix)
// ============================================================================

namespace {

struct GfTables {
  uint8_t exp[512];
  uint16_t log[256];
  uint8_t mul[256][256];

  GfTables() {
    uint16_t x = 1;
    for (int i = 0; i < 255; i++) {
      exp[i] = (uint8_t)x;
      log[x] = (uint16_t)i;
      x <<= 1;
      if (x & 0x100u)
        x ^= 0x11Du;
    }
    for (int i = 255; i < 512; i++)
      exp[i] = exp[i - 255];
    log[0] = 0;
    for (int a = 0; a < 256; a++) {
      for (int b = 0; b < 256; b++) {
        mul[a][b] = (a == 0 || b == 0) ? 0 : exp[log[a] + log[b]];
      }
    }
  }
};

static const GfTables &gf() {
  static const GfTables t;
  return t;
}

static inline uint8_t gf_mul(uint8_t a, uint8_t b) { return gf().mul[a][b]; }
static inline uint8_t gf_inv(uint8_t a) { return gf().exp[255 - gf().log[a]]; }

static inline uint8_t cauchy_raw(int i, int j) {
  return gf_inv((uint8_t)((255 - i) ^ j));
}

static uint8_t rs_coef(int i, int j) {
  return gf_mul(gf_mul(cauchy_raw(i, j), cauchy_raw(0, 0)),
                gf_inv(gf_mul(cauchy_raw(0, j), cauchy_raw(i, 0))));
}

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
static void xor_row(const uint8_t *src, uint8_t *dst, size_t n) {
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    uint64_t a, b;
    memcpy(&a, dst + i, 8);
    memcpy(&b, src + i, 8);
    a ^= b;
    memcpy(dst + i, &a, 8);
  }
  for (; i < n; i++)
    dst[i] ^= src[i];
}

#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
#include <tmmintrin.h>
__attribute__((target("ssse3")))
static void mul_add_row_ssse3(const uint8_t *tab, const uint8_t *src,
                              uint8_t *dst, size_t n) {
  uint8_t lo[16], hi[16];
  for (int k = 0; k < 16; k++) {
    lo[k] = tab[k];
    hi[k] = tab[k << 4];
  }
  const __m128i vlo = _mm_loadu_si128((const __m128i *)lo);
  const __m128i vhi = _mm_loadu_si128((const __m128i *)hi);
  const __m128i mask = _mm_set1_epi8(0x0F);
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    __m128i x = _mm_loadu_si128((const __m128i *)(src + i));
    __m128i l = _mm_shuffle_epi8(vlo, _mm_and_si128(x, mask));
    __m128i h = _mm_shuffle_epi8(vhi, _mm_and_si128(_mm_srli_epi16(x, 4), mask));
    __m128i p = _mm_xor_si128(l, h);
    __m128i d = _mm_loadu_si128((const __m128i *)(dst + i));
    _mm_storeu_si128((__m128i *)(dst + i), _mm_xor_si128(d, p));
  }
  for (; i < n; i++)
    dst[i] ^= tab[src[i]];
}
#endif

#if defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
static void mul_add_row_neon(const uint8_t *tab, const uint8_t *src,
                             uint8_t *dst, size_t n) {
  uint8_t lo[16], hi[16];
  for (int k = 0; k < 16; k++) {
    lo[k] = tab[k];
    hi[k] = tab[k << 4];
  }
  const uint8x16_t vlo = vld1q_u8(lo);
  const uint8x16_t vhi = vld1q_u8(hi);
  const uint8x16_t mask = vdupq_n_u8(0x0F);
  size_t i = 0;
  for (; i + 16 <= n; i += 16) {
    uint8x16_t x = vld1q_u8(src + i);
    uint8x16_t l = vqtbl1q_u8(vlo, vandq_u8(x, mask));
    uint8x16_t h = vqtbl1q_u8(vhi, vshrq_n_u8(x, 4));
    uint8x16_t p = veorq_u8(l, h);
    uint8x16_t d = vld1q_u8(dst + i);
    vst1q_u8(dst + i, veorq_u8(d, p));
  }
  for (; i < n; i++)
    dst[i] ^= tab[src[i]];
}
#endif

#if defined(__GNUC__) && !defined(__clang__)
__attribute__((optimize("O3")))
#endif
static void mul_add_row(const uint8_t *tab, const uint8_t *src, uint8_t *dst,
                        size_t n) {
#if (defined(__x86_64__) || defined(_M_X64)) && (defined(__GNUC__) || defined(__clang__))
  static int has_ssse3 = -1;
  int cached_ssse3 = __atomic_load_n(&has_ssse3, __ATOMIC_RELAXED);
  if (cached_ssse3 < 0) {
    cached_ssse3 = __builtin_cpu_supports("ssse3") ? 1 : 0;
    __atomic_store_n(&has_ssse3, cached_ssse3, __ATOMIC_RELAXED);
  }
  if (cached_ssse3 && n >= 32) {
    mul_add_row_ssse3(tab, src, dst, n);
    return;
  }
#elif defined(__aarch64__) && defined(__ARM_NEON)
  if (n >= 32) {
    mul_add_row_neon(tab, src, dst, n);
    return;
  }
#endif
  size_t i = 0;
  for (; i + 8 <= n; i += 8) {
    dst[i + 0] ^= tab[src[i + 0]];
    dst[i + 1] ^= tab[src[i + 1]];
    dst[i + 2] ^= tab[src[i + 2]];
    dst[i + 3] ^= tab[src[i + 3]];
    dst[i + 4] ^= tab[src[i + 4]];
    dst[i + 5] ^= tab[src[i + 5]];
    dst[i + 6] ^= tab[src[i + 6]];
    dst[i + 7] ^= tab[src[i + 7]];
  }
  for (; i < n; i++)
    dst[i] ^= tab[src[i]];
}

static inline void rs_mul_add(uint8_t c, const uint8_t *src, uint8_t *dst,
                              size_t n) {
  if (c == 0)
    return;
  if (c == 1) {
    xor_row(src, dst, n);
  } else {
    mul_add_row(gf().mul[c], src, dst, n);
  }
}

static inline void rs_set_row(uint8_t c, const uint8_t *src, uint8_t *dst,
                              size_t n) {
  if (c == 0) {
    memset(dst, 0, n);
  } else if (c == 1) {
    memcpy(dst, src, n);
  } else {
    memset(dst, 0, n);
    mul_add_row(gf().mul[c], src, dst, n);
  }
}

static size_t chunk_for(int rows, size_t sector_size) {
  size_t ch = (64u * 1024u) / (size_t)(rows + 1);
  if (ch < 1024)
    ch = 1024;
  ch &= ~(size_t)63;
  if (ch > sector_size)
    ch = sector_size;
  return ch;
}

static bool invert_matrix(int n, std::vector<uint8_t> &A,
                          std::vector<uint8_t> &Inv) {
  Inv.assign((size_t)n * (size_t)n, 0);
  for (int r = 0; r < n; r++)
    Inv[(size_t)r * n + r] = 1;
  const GfTables &G = gf();
  for (int col = 0; col < n; col++) {
    int p = col;
    while (p < n && A[(size_t)p * n + col] == 0)
      p++;
    if (p == n)
      return false;
    if (p != col) {
      for (int c = 0; c < n; c++) {
        std::swap(A[(size_t)p * n + c], A[(size_t)col * n + c]);
        std::swap(Inv[(size_t)p * n + c], Inv[(size_t)col * n + c]);
      }
    }
    uint8_t f = G.exp[255 - G.log[A[(size_t)col * n + col]]];
    for (int c = 0; c < n; c++) {
      A[(size_t)col * n + c] = G.mul[f][A[(size_t)col * n + c]];
      Inv[(size_t)col * n + c] = G.mul[f][Inv[(size_t)col * n + c]];
    }
    for (int r = 0; r < n; r++) {
      uint8_t rf = A[(size_t)r * n + col];
      if (r == col || rf == 0)
        continue;
      for (int c = 0; c < n; c++) {
        A[(size_t)r * n + c] ^= G.mul[rf][A[(size_t)col * n + c]];
        Inv[(size_t)r * n + c] ^= G.mul[rf][Inv[(size_t)col * n + c]];
      }
    }
  }
  return true;
}

static bool rs_recover(int k, int m, uint8_t **sectors, const bool *present,
                       size_t sector_size) {
  if (k < 1 || m < 1 || k + m > kRsMaxSectors)
    return false;
  int E[kRsMaxSectors], MissPar[kRsMaxSectors];
  int ne = 0, nmp = 0;
  for (int j = 0; j < k; j++)
    if (!present[j])
      E[ne++] = j;
  for (int i = 0; i < m; i++)
    if (!present[k + i])
      MissPar[nmp++] = i;
  if (ne + nmp > m)
    return false;
  if (ne + nmp == 0 || sector_size == 0)
    return true;

  std::vector<uint8_t> C((size_t)k * (size_t)m);
  for (int i = 0; i < m; i++)
    for (int j = 0; j < k; j++)
      C[(size_t)i * k + j] = rs_coef(i, j);

  int P[kRsMaxSectors];
  std::vector<uint8_t> Inv;
  if (ne > 0) {
    int x = 0;
    for (int i = 0; i < m && x < ne; i++)
      if (present[k + i])
        P[x++] = i;
    std::vector<uint8_t> A((size_t)ne * (size_t)ne);
    for (int r = 0; r < ne; r++)
      for (int c = 0; c < ne; c++)
        A[(size_t)r * ne + c] = C[(size_t)P[r] * k + E[c]];
    if (!invert_matrix(ne, A, Inv))
      return false;
  }

  size_t chunk = chunk_for(ne + nmp, sector_size);
  std::vector<uint8_t> syn;
  if (ne > 0)
    syn.resize((size_t)ne * chunk);

  for (size_t off = 0; off < sector_size; off += chunk) {
    size_t n = std::min(chunk, sector_size - off);
    if (ne > 0) {
      for (int r = 0; r < ne; r++)
        memcpy(&syn[(size_t)r * chunk], sectors[k + P[r]] + off, n);
      int ex = 0;
      for (int j = 0; j < k; j++) {
        if (ex < ne && E[ex] == j) {
          ex++;
          continue;
        }
        const uint8_t *src = sectors[j] + off;
        for (int r = 0; r < ne; r++)
          rs_mul_add(C[(size_t)P[r] * k + j], src, &syn[(size_t)r * chunk], n);
      }
      for (int x = 0; x < ne; x++) {
        uint8_t *dst = sectors[E[x]] + off;
        rs_set_row(Inv[(size_t)x * ne], &syn[0], dst, n);
        for (int r = 1; r < ne; r++)
          rs_mul_add(Inv[(size_t)x * ne + r], &syn[(size_t)r * chunk], dst, n);
      }
    }
    for (int x = 0; x < nmp; x++) {
      int i = MissPar[x];
      uint8_t *dst = sectors[k + i] + off;
      memcpy(dst, sectors[0] + off, n);
      for (int j = 1; j < k; j++)
        rs_mul_add(C[(size_t)i * k + j], sectors[j] + off, dst, n);
    }
  }
  return true;
}

static uint64_t rs_stripe_count(uint64_t num_sectors, int m) {
  int kmax = 255 - m;
  if (num_sectors == 0 || kmax < 1)
    return 0;
  return (num_sectors + (uint64_t)kmax - 1) / (uint64_t)kmax;
}

static int rs_stripe_len(uint64_t num_sectors, uint64_t stripes, uint64_t s) {
  if (stripes == 0 || s >= stripes)
    return 0;
  return (int)((num_sectors - s + stripes - 1) / stripes);
}

// ============================================================================
// -rr spec parser & sizing
// ============================================================================

static std::string trim_str(const std::string &s) {
  size_t a = 0, b = s.size();
  while (a < b && isspace((unsigned char)s[a]))
    a++;
  while (b > a && isspace((unsigned char)s[b - 1]))
    b--;
  return s.substr(a, b - a);
}

static bool parse_decimal(const std::string &s, size_t &pos, double &val) {
  size_t start = pos;
  bool seen_digit = false;
  while (pos < s.size() && isdigit((unsigned char)s[pos])) {
    pos++;
    seen_digit = true;
  }
  if (pos < s.size() && s[pos] == '.') {
    pos++;
    while (pos < s.size() && isdigit((unsigned char)s[pos])) {
      pos++;
      seen_digit = true;
    }
  }
  if (!seen_digit || s[start] == '.')
    return false;
  std::string sub = s.substr(start, pos - start);
  char *endp = NULL;
  val = strtod(sub.c_str(), &endp);
  return endp && *endp == '\0' && std::isfinite(val);
}

static bool parse_byte_size(const std::string &s, uint64_t &val,
                            uint64_t def_unit) {
  size_t p = 0;
  double d = 0.0;
  if (!parse_decimal(s, p, d) || d < 0.0)
    return false;
  std::string u;
  for (size_t i = p; i < s.size(); i++)
    u.push_back((char)tolower((unsigned char)s[i]));
  uint64_t mul = def_unit;
  if (u.empty())
    mul = def_unit;
  else if (u == "b")
    mul = 1;
  else if (u == "k" || u == "kb")
    mul = 1024ULL;
  else if (u == "m" || u == "mb")
    mul = 1024ULL * 1024ULL;
  else if (u == "g" || u == "gb")
    mul = 1024ULL * 1024ULL * 1024ULL;
  else
    return false;
  if (d * (double)mul > 4.0e18)
    return false;
  val = (uint64_t)llround(d * (double)mul);
  return true;
}

enum RrKind { kRrPercent, kRrBytes, kRrCount };

struct RrSpec {
  RrKind kind;
  double percent;
  uint64_t bytes;
  uint64_t count;
  uint64_t sector;
};

static bool parse_rr_spec(const std::string &raw, RrSpec &r) {
  memset(&r, 0, sizeof(r));
  std::string a = trim_str(raw);
  if (a.empty()) {
    r.kind = kRrPercent;
    r.percent = 3.0;
    return true;
  }
  size_t star = a.find('*');
  if (star != std::string::npos) {
    if (!parse_byte_size(a.substr(star + 1), r.sector, 1))
      return false;
    std::string left = trim_str(a.substr(0, star));
    if (left.empty())
      return false;
    for (size_t i = 0; i < left.size(); i++)
      if (!isdigit((unsigned char)left[i]))
        return false;
    r.count = strtoull(left.c_str(), NULL, 10);
    r.kind = kRrCount;
    return r.sector >= kMinSector && r.sector <= kMaxSector;
  }
  size_t semi = a.find(';');
  if (semi != std::string::npos) {
    if (!parse_byte_size(a.substr(semi + 1), r.sector, 1) ||
        r.sector < kMinSector || r.sector > kMaxSector)
      return false;
    a = trim_str(a.substr(0, semi));
  }
  if (a.empty())
    return false;
  if (a[a.size() - 1] == '%') {
    size_t p = 0;
    double d = 0.0;
    if (!parse_decimal(a, p, d) || p + 1 != a.size() || d <= 0.0 || d > 100.0)
      return false;
    r.kind = kRrPercent;
    r.percent = d;
    return true;
  }
  if (a[a.size() - 1] == 's' || a[a.size() - 1] == 'S')
    a.resize(a.size() - 1);
  if (!a.empty() && isdigit((unsigned char)a[a.size() - 1])) {
    bool all_digits = true;
    for (size_t i = 0; i < a.size(); i++)
      if (!isdigit((unsigned char)a[i]))
        all_digits = false;
    if (all_digits) {
      errno = 0;
      r.count = strtoull(a.c_str(), NULL, 10);
      if (errno != 0 || r.count == 0)
        return false;
      if (r.sector == 0)
        r.sector = kMinSector;
      if (r.count > UINT64_MAX / r.sector)
        return false;
      r.kind = kRrBytes;
      r.bytes = r.count * r.sector;
      return true;
    }
  }
  if (!parse_byte_size(a, r.bytes, 1) || r.bytes == 0)
    return false;
  r.kind = kRrBytes;
  return true;
}

static inline uint16_t check_width_for(int m) { return m > 0 ? 2u : 4u; }

static uint64_t calc_record_len(uint64_t N, uint32_t SS, int m, uint64_t S,
                                uint16_t W) {
  return 2ULL * kRecDescSize + 2ULL * (4ULL * S + 4ULL) +
         (uint64_t)W * (N + S * (uint64_t)m) + S * (uint64_t)m * (uint64_t)SS;
}

static int best_parity(uint64_t N, uint32_t SS, uint64_t budget,
                       uint64_t &out_S) {
  int res = 0;
  out_S = 0;
  uint64_t cur = 0;
  for (int m = 1; m <= 254; m++) {
    uint64_t Sm = rs_stripe_count(N, m);
    uint64_t nxt = calc_record_len(N, SS, m, Sm, 2);
    if (nxt > budget) {
      if (res > 0 && (nxt - budget < budget - cur)) {
        res = m;
        out_S = Sm;
      }
      break;
    }
    res = m;
    out_S = Sm;
    cur = nxt;
  }
  return res;
}

// ============================================================================
// Descriptor encode/decode
// ============================================================================

struct RecDesc {
  uint64_t prot_head_len;
  uint64_t prot_tail_len;
  uint64_t rec_len;
  uint64_t stripes;
  uint32_t sector_size;
  uint32_t rec_descr_len;
  uint16_t parity;
  uint16_t check_width;
  uint32_t flags;
};

static void encode_rec_desc(uint8_t out[64], const RecDesc &d) {
  memset(out, 0, 64);
  out[0] = 'F';
  out[1] = 'A';
  out[2] = 'r';
  out[3] = 'r';
  put_u32_le(out + 4, kRecVersion);
  put_u64_le(out + 8, d.prot_head_len);
  put_u64_le(out + 16, d.prot_tail_len);
  put_u64_le(out + 24, d.rec_len);
  put_u64_le(out + 32, d.stripes);
  put_u32_le(out + 40, d.sector_size);
  put_u32_le(out + 44, d.rec_descr_len);
  put_u16_le(out + 48, d.parity);
  put_u16_le(out + 50, d.check_width);
  put_u32_le(out + 52, d.flags);
  put_u32_le(out + 56, 0);
  uint32_t crc = (uint32_t)CalcCRC(out, 60);
  put_u32_le(out + 60, crc);
}

static bool decode_rec_desc(const uint8_t in[64], RecDesc &d) {
  if (in[0] != 'F' || in[1] != 'A' || in[2] != 'r' || in[3] != 'r')
    return false;
  if (get_u32_le(in + 4) != kRecVersion)
    return false;
  uint32_t crc = (uint32_t)CalcCRC((void *)in, 60);
  if (crc != get_u32_le(in + 60))
    return false;
  d.prot_head_len = get_u64_le(in + 8);
  d.prot_tail_len = get_u64_le(in + 16);
  d.rec_len = get_u64_le(in + 24);
  d.stripes = get_u64_le(in + 32);
  d.sector_size = get_u32_le(in + 40);
  d.rec_descr_len = get_u32_le(in + 44);
  d.parity = get_u16_le(in + 48);
  d.check_width = get_u16_le(in + 50);
  d.flags = get_u32_le(in + 52);
  if (d.sector_size < kMinSector || d.sector_size > kMaxSector)
    return false;
  if (d.parity > 254 || d.check_width != check_width_for(d.parity))
    return false;
  uint64_t prot_len = d.prot_head_len + d.prot_tail_len;
  if (prot_len == 0 || prot_len < d.prot_head_len)
    return false;
  uint64_t N = (prot_len + d.sector_size - 1) / d.sector_size;
  if (N == 0 || N > kMaxAutoSectors)
    return false;
  if (d.parity > 0 && d.stripes != rs_stripe_count(N, d.parity))
    return false;
  if (d.parity == 0 && d.stripes != 0)
    return false;
  if (d.rec_len !=
      calc_record_len(N, d.sector_size, d.parity, d.stripes, d.check_width))
    return false;
  if (d.rec_descr_len != recovery_local_descr_len(d.rec_len))
    return false;
  if (d.flags != kRecFlagStart && d.flags != kRecFlagEnd)
    return false;
  return true;
}

static inline void put_check(std::vector<uint8_t> &checks, uint16_t W,
                             uint64_t idx, uint32_t crc) {
  if (W == 2) {
    checks[2 * idx] = (uint8_t)(crc & 0xFFu);
    checks[2 * idx + 1] = (uint8_t)((crc >> 8) & 0xFFu);
  } else {
    put_u32_le(&checks[4 * idx], crc);
  }
}

static inline bool check_matches(const std::vector<uint8_t> &checks, uint16_t W,
                                 uint64_t idx, uint32_t crc) {
  if (W == 2) {
    return checks[2 * idx] == (uint8_t)(crc & 0xFFu) &&
           checks[2 * idx + 1] == (uint8_t)((crc >> 8) & 0xFFu);
  }
  return get_u32_le(&checks[4 * idx]) == crc;
}

static void build_stripe_table(const std::vector<uint32_t> &stripe_crc,
                               std::vector<uint8_t> &out) {
  uint64_t S = stripe_crc.size();
  out.resize((size_t)(4 * S + 4));
  for (uint64_t i = 0; i < S; i++)
    put_u32_le(&out[4 * i], stripe_crc[i]);
  uint32_t tcrc =
      S ? (uint32_t)CalcCRC(&out[0], (uint)(4 * S)) : (uint32_t)CalcCRC((void *)"", 0);
  put_u32_le(&out[4 * S], tcrc);
}

static bool stripe_table_ok(const std::vector<uint8_t> &tab, uint64_t S) {
  if (tab.size() != (size_t)(4 * S + 4))
    return false;
  uint32_t tcrc =
      S ? (uint32_t)CalcCRC((void *)&tab[0], (uint)(4 * S))
        : (uint32_t)CalcCRC((void *)"", 0);
  return tcrc == get_u32_le(&tab[4 * S]);
}

// ============================================================================
// Multi-volume file reader / writer for repair
// ============================================================================

struct MultiVolFile {
  struct Vol {
    std::string path;
    uint64_t offset;
    uint64_t size;
    FILE *f;
  };
  std::vector<Vol> vols;
  uint64_t total_size;
  bool is_multivol;
  std::string base_name;

  MultiVolFile() : total_size(0), is_multivol(false) {}
  ~MultiVolFile() { close(); }

  void close() {
    for (size_t i = 0; i < vols.size(); i++) {
      if (vols[i].f) {
        fclose(vols[i].f);
        vols[i].f = NULL;
      }
    }
    vols.clear();
    total_size = 0;
  }

  static bool file_size_of(const std::string &path, uint64_t &sz) {
#ifdef _WIN32
    struct _stat64 st;
    std::wstring w = win_utf8_to_wide(path.c_str());
    if (_wstat64(w.c_str(), &st) != 0)
      return false;
    sz = (uint64_t)st.st_size;
    return true;
#else
    struct stat st;
    if (stat(path.c_str(), &st) != 0)
      return false;
    sz = (uint64_t)st.st_size;
    return true;
#endif
  }

  static FILE *fopen_utf8(const std::string &path, const char *mode) {
#ifdef _WIN32
    std::wstring wp = win_utf8_to_wide(path.c_str());
    std::wstring wm = win_utf8_to_wide(mode);
    return _wfopen(wp.c_str(), wm.c_str());
#else
    return fopen(path.c_str(), mode);
#endif
  }

  static bool fseek64(FILE *f, uint64_t pos) {
#ifdef _WIN32
    return _fseeki64(f, (__int64)pos, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)pos, SEEK_SET) == 0;
#endif
  }

  bool open_read(const std::string &arcname) {
    close();
    uint64_t sz = 0;
    std::string check = arcname;
    // Detect if arcname ends with .001 or if arcname.001 exists
    std::string mv_base;
    if (arcname.size() > 4 && arcname.substr(arcname.size() - 4) == ".001") {
      mv_base = arcname.substr(0, arcname.size() - 4);
    } else if (!file_size_of(arcname, sz) &&
               file_size_of(arcname + ".001", sz)) {
      mv_base = arcname;
    }

    if (!mv_base.empty()) {
      is_multivol = true;
      base_name = mv_base;
      uint64_t off = 0;
      for (int i = 1; i <= 999999; i++) {
        char buf[32];
        snprintf(buf, sizeof(buf), ".%03d", i);
        std::string vp = mv_base + buf;
        uint64_t vsz = 0;
        if (!file_size_of(vp, vsz))
          break;
        FILE *f = fopen_utf8(vp, "rb");
        if (!f)
          break;
        Vol v;
        v.path = vp;
        v.offset = off;
        v.size = vsz;
        v.f = f;
        vols.push_back(v);
        off += vsz;
      }
      total_size = off;
      return !vols.empty();
    }

    if (!file_size_of(arcname, sz))
      return false;
    FILE *f = fopen_utf8(arcname, "rb");
    if (!f)
      return false;
    is_multivol = false;
    base_name = arcname;
    Vol v;
    v.path = arcname;
    v.offset = 0;
    v.size = sz;
    v.f = f;
    vols.push_back(v);
    total_size = sz;
    return true;
  }

  // Reads up to len bytes from pos, zero-filling any bytes past EOF.
  // Returns actual bytes read before EOF.
  size_t read_at(uint64_t pos, uint8_t *buf, size_t len) {
    if (len == 0)
      return 0;
    if (pos >= total_size) {
      memset(buf, 0, len);
      return 0;
    }
    size_t got = 0;
    size_t vi = 0;
    // Binary search volume containing pos
    size_t lo = 0, hi = vols.size();
    while (lo + 1 < hi) {
      size_t mid = (lo + hi) / 2;
      if (vols[mid].offset <= pos)
        lo = mid;
      else
        hi = mid;
    }
    vi = lo;
    while (got < len && vi < vols.size()) {
      Vol &v = vols[vi];
      uint64_t local_off = (pos + got) - v.offset;
      if (local_off >= v.size) {
        vi++;
        continue;
      }
      size_t take = (size_t)std::min<uint64_t>(len - got, v.size - local_off);
      if (!fseek64(v.f, local_off))
        break;
      size_t nr = fread(buf + got, 1, take, v.f);
      got += nr;
      if (nr < take)
        break;
      vi++;
    }
    if (got < len)
      memset(buf + got, 0, len - got);
    return got;
  }
};

struct MultiVolOut {
  struct Vol {
    std::string path;
    uint64_t offset;
    uint64_t limit; // 0 = unlimited (last / single volume)
    FILE *f;
  };
  std::vector<Vol> vols;
  bool opened;

  MultiVolOut() : opened(false) {}
  ~MultiVolOut() { close(); }

  void close() {
    for (size_t i = 0; i < vols.size(); i++) {
      if (vols[i].f) {
        fclose(vols[i].f);
        vols[i].f = NULL;
      }
    }
    vols.clear();
    opened = false;
  }

  void unlink_all() {
    std::vector<std::string> paths;
    for (size_t i = 0; i < vols.size(); i++)
      paths.push_back(vols[i].path);
    close();
    for (size_t i = 0; i < paths.size(); i++) {
#ifdef _WIN32
      _wunlink(win_utf8_to_wide(paths[i].c_str()).c_str());
#else
      unlink(paths[i].c_str());
#endif
    }
  }

  bool create_copy_from(MultiVolFile &src, const std::string &dest_base,
                        uint64_t target_total_size) {
    close();
    std::vector<uint8_t> buf(256u << 10);
    if (!src.is_multivol) {
      FILE *f = MultiVolFile::fopen_utf8(dest_base, "w+b");
      if (!f)
        return false;
      Vol v;
      v.path = dest_base;
      v.offset = 0;
      v.limit = 0;
      v.f = f;
      vols.push_back(v);
      uint64_t copy_len = std::min(src.total_size, target_total_size);
      for (uint64_t p = 0; p < copy_len;) {
        size_t take = (size_t)std::min<uint64_t>(buf.size(), copy_len - p);
        src.read_at(p, &buf[0], take);
        if (fwrite(&buf[0], 1, take, f) != take) {
          unlink_all();
          return false;
        }
        p += take;
      }
      if (target_total_size > copy_len) {
        memset(&buf[0], 0, buf.size());
        for (uint64_t p = copy_len; p < target_total_size;) {
          size_t take =
              (size_t)std::min<uint64_t>(buf.size(), target_total_size - p);
          if (fwrite(&buf[0], 1, take, f) != take) {
            unlink_all();
            return false;
          }
          p += take;
        }
      }
      opened = true;
      return true;
    }

    // Multi-volume copy preserving volume split sizes
    uint64_t off = 0;
    for (size_t i = 0; i < src.vols.size(); i++) {
      char sfx[32];
      snprintf(sfx, sizeof(sfx), ".%03zu", i + 1);
      std::string vp = dest_base + sfx;
      FILE *f = MultiVolFile::fopen_utf8(vp, "w+b");
      if (!f) {
        unlink_all();
        return false;
      }
      Vol v;
      v.path = vp;
      v.offset = off;
      v.limit = (i + 1 < src.vols.size()) ? src.vols[i].size : 0;
      v.f = f;
      vols.push_back(v);
      uint64_t vsz = src.vols[i].size;
      if (i + 1 == src.vols.size() && target_total_size > off)
        vsz = target_total_size - off;
      for (uint64_t p = 0; p < vsz;) {
        size_t take = (size_t)std::min<uint64_t>(buf.size(), vsz - p);
        src.read_at(off + p, &buf[0], take);
        if (fwrite(&buf[0], 1, take, f) != take) {
          unlink_all();
          return false;
        }
        p += take;
      }
      off += vsz;
    }
    opened = true;
    return true;
  }

  bool write_at(uint64_t pos, const uint8_t *buf, size_t len) {
    if (!opened)
      return false;
    size_t done = 0;
    size_t vi = 0;
    while (vi + 1 < vols.size() && vols[vi + 1].offset <= pos)
      vi++;
    while (done < len && vi < vols.size()) {
      Vol &v = vols[vi];
      uint64_t local_off = (pos + done) - v.offset;
      size_t take = len - done;
      if (v.limit > 0) {
        if (local_off >= v.limit) {
          vi++;
          continue;
        }
        take = (size_t)std::min<uint64_t>(take, v.limit - local_off);
      }
      if (!MultiVolFile::fseek64(v.f, local_off))
        return false;
      if (fwrite(buf + done, 1, take, v.f) != take)
        return false;
      done += take;
      vi++;
    }
    return done == len;
  }
};

static std::string default_fixed_name(const std::string &base) {
  size_t sep = base.find_last_of("/\\");
  if (sep == std::string::npos)
    return "fixed." + base;
  return base.substr(0, sep + 1) + "fixed." + base.substr(sep + 1);
}

} // namespace

// ============================================================================
// Public API
// ============================================================================

bool recovery_spec_valid(const std::string &spec) {
  RrSpec r;
  return parse_rr_spec(spec, r);
}

bool recovery_make_plan(uint64_t prot_head_len, uint64_t prot_tail_len,
                        const std::string &spec, RecoveryPlan &out) {
  memset(&out, 0, sizeof(out));
  uint64_t prot_len = prot_head_len + prot_tail_len;
  if (prot_len == 0 || prot_len < prot_head_len)
    return false;
  RrSpec r;
  if (!parse_rr_spec(spec, r))
    return false;

  out.prot_head_len = prot_head_len;
  out.prot_tail_len = prot_tail_len;
  out.prot_len = prot_len;

  if (r.kind == kRrCount) {
    out.sector_size = (uint32_t)r.sector;
    uint64_t N = (prot_len + out.sector_size - 1) / out.sector_size;
    if (N == 0 || N > kMaxAutoSectors)
      return false;
    out.num_data = N;
    if (r.count > 0) {
      int m = 1;
      while (m < 254 && rs_stripe_count(N, m) * (uint64_t)m < r.count)
        m++;
      out.parity = (uint16_t)m;
      out.stripes = rs_stripe_count(N, m);
    } else {
      out.parity = 0;
      out.stripes = 0;
    }
    out.check_width = check_width_for(out.parity);
    out.num_parity = out.stripes * out.parity;
    out.rec_len = calc_record_len(N, out.sector_size, out.parity, out.stripes,
                                  out.check_width);
    out.rec_descr_len = recovery_local_descr_len(out.rec_len);
    return true;
  }

  uint64_t budget = 0;
  if (r.kind == kRrPercent) {
    double scaled = (double)prot_len * r.percent / 100.0;
    if (!(scaled >= 0.0) || scaled >= 18446744073709551615.0)
      budget = prot_len;
    else
      budget = (uint64_t)(scaled + 0.5);
  } else {
    budget = r.bytes;
  }
  if (budget == 0)
    budget = 1;

  uint32_t ss = (uint32_t)r.sector;
  if (ss == 0) {
    ss = kMinSector;
    while (ss < kMaxAutoSector &&
           (((prot_len + ss - 1) / ss > kMaxAutoSectors) ||
            (2ULL * ((prot_len + ss - 1) / ss) > budget / 8))) {
      ss *= 2;
    }
  }
  uint64_t N = (prot_len + ss - 1) / ss;
  if (N == 0 || N > kMaxAutoSectors)
    return false;
  uint64_t S = 0;
  int m = best_parity(N, ss, budget, S);
  if (m == 0) {
    m = 1;
    S = rs_stripe_count(N, 1);
  }
  out.sector_size = ss;
  out.parity = (uint16_t)m;
  out.check_width = 2;
  out.stripes = S;
  out.num_data = N;
  out.num_parity = S * (uint64_t)m;
  out.rec_len = calc_record_len(N, ss, m, S, 2);
  out.rec_descr_len = recovery_local_descr_len(out.rec_len);
  return true;
}

static uint32_t rec_gf2_matrix_times(const uint32_t *mat, uint32_t vec) {
  uint32_t sum = 0;
  while (vec) {
    if (vec & 1u)
      sum ^= *mat;
    vec >>= 1;
    mat++;
  }
  return sum;
}

static void rec_gf2_matrix_square(uint32_t *square, const uint32_t *mat) {
  for (int n = 0; n < 32; n++)
    square[n] = rec_gf2_matrix_times(mat, mat[n]);
}

static void rec_crc32_combine_matrix(uint64_t len2, uint32_t out[32]) {
  uint32_t odd[32], even[32];
  odd[0] = 0xedb88320u;
  uint32_t row = 1u;
  for (int n = 1; n < 32; n++) {
    odd[n] = row;
    row <<= 1;
  }
  rec_gf2_matrix_square(even, odd);
  rec_gf2_matrix_square(odd, even);
  uint32_t mat[32];
  for (int n = 0; n < 32; n++)
    mat[n] = (1u << n);
  const uint32_t *cur = odd;
  uint32_t *nxt = even;
  while (len2 != 0) {
    rec_gf2_matrix_square(nxt, cur);
    if (len2 & 1ULL) {
      uint32_t tmp[32];
      for (int n = 0; n < 32; n++)
        tmp[n] = rec_gf2_matrix_times(nxt, mat[n]);
      memcpy(mat, tmp, sizeof(mat));
    }
    len2 >>= 1;
    const uint32_t *swap_c = cur;
    cur = nxt;
    nxt = const_cast<uint32_t *>(swap_c);
  }
  memcpy(out, mat, sizeof(mat));
}

static uint32_t rec_crc32_combine_fn(uint32_t crc1, uint32_t crc2,
                                     uint64_t len2) {
  if (len2 == 0)
    return crc1;
  uint32_t odd[32], even[32];
  odd[0] = 0xedb88320u;
  uint32_t row = 1u;
  for (int n = 1; n < 32; n++) {
    odd[n] = row;
    row <<= 1;
  }
  rec_gf2_matrix_square(even, odd);
  rec_gf2_matrix_square(odd, even);
  do {
    rec_gf2_matrix_square(even, odd);
    if (len2 & 1ULL)
      crc1 = rec_gf2_matrix_times(even, crc1);
    len2 >>= 1;
    if (len2 == 0)
      break;
    rec_gf2_matrix_square(odd, even);
    if (len2 & 1ULL)
      crc1 = rec_gf2_matrix_times(odd, crc1);
    len2 >>= 1;
  } while (len2 != 0);
  return crc1 ^ crc2;
}

bool recovery_build_payload(const RecoveryPlan &plan,
                            RecoveryReadHeadFn read_head, void *read_ctx,
                            const uint8_t *tail_bytes, RecoveryEmitFn emit_fn,
                            void *emit_ctx, uint32_t &out_payload_crc,
                            std::string &err_msg) {
  out_payload_crc = 0;
  const uint32_t SS = plan.sector_size;
  const int m = plan.parity;
  const uint64_t S = plan.stripes;
  const uint64_t N = plan.num_data;
  const uint64_t P = plan.num_parity;
  const uint16_t W = plan.check_width;

  RecDesc desc;
  desc.prot_head_len = plan.prot_head_len;
  desc.prot_tail_len = plan.prot_tail_len;
  desc.rec_len = plan.rec_len;
  desc.stripes = S;
  desc.sector_size = SS;
  desc.rec_descr_len = plan.rec_descr_len;
  desc.parity = (uint16_t)m;
  desc.check_width = W;
  desc.flags = kRecFlagStart;

  uint8_t desc_start_bytes[64], desc_end_bytes[64];
  encode_rec_desc(desc_start_bytes, desc);
  desc.flags = kRecFlagEnd;
  encode_rec_desc(desc_end_bytes, desc);

  uint32_t crc_acc = INIT_CRC;
  uint64_t total_emitted = 0;
  auto emit_checked = [&](const uint8_t *ptr, size_t len) -> bool {
    if (len == 0)
      return true;
    crc_acc = UpdateCRC((void *)ptr, (uint)len, crc_acc);
    total_emitted += len;
    if (!emit_fn(emit_ctx, ptr, len)) {
      err_msg = "failed writing recovery record";
      return false;
    }
    return true;
  };

  // Helper to read virtual byte stream [0 .. prot_len)
  auto read_virtual = [&](uint64_t vpos, uint8_t *buf, size_t len) -> bool {
    size_t done = 0;
    if (vpos < plan.prot_head_len) {
      size_t htake =
          (size_t)std::min<uint64_t>(len, plan.prot_head_len - vpos);
      if (!read_head(read_ctx, vpos, buf, htake)) {
        err_msg = "failed reading archive bytes for recovery record";
        return false;
      }
      done += htake;
      vpos += htake;
    }
    if (done < len) {
      uint64_t toff = vpos - plan.prot_head_len;
      size_t ttake = len - done;
      if (toff + ttake > plan.prot_tail_len) {
        err_msg = "internal error: virtual read past tail";
        return false;
      }
      memcpy(buf + done, tail_bytes + toff, ttake);
    }
    return true;
  };

  std::vector<uint32_t> stripe_crc((size_t)S, 0);
  uint32_t mat_ss_lut[4][256];
  if (m > 0) {
    uint32_t mat_ss[32];
    rec_crc32_combine_matrix((uint64_t)SS, mat_ss);
    for (int b = 0; b < 4; b++) {
      for (int v = 0; v < 256; v++) {
        uint32_t acc = 0;
        for (int bit = 0; bit < 8; bit++) {
          if (v & (1 << bit))
            acc ^= mat_ss[b * 8 + bit];
        }
        mat_ss_lut[b][v] = acc;
      }
    }
  }
  std::vector<uint8_t> data_checks((size_t)(N * W), 0);
  std::vector<uint8_t> par_checks((size_t)(P * W), 0);

  // Determine parity batching to keep RAM bounded (<= 128 MiB)
  uint64_t batch_p = P;
  if (P > 0 && (uint64_t)SS > 0 && P > kMaxParityRam / SS) {
    batch_p = std::max<uint64_t>(1, kMaxParityRam / SS);
  }
  std::vector<uint8_t> parity_buf((size_t)(batch_p * SS), 0);

  size_t io_chunk = (kIoChunk / SS) * SS;
  if (io_chunk < SS)
    io_chunk = SS;
  std::vector<uint8_t> buf(io_chunk);
  std::vector<uint8_t> pad(SS);

  std::vector<uint8_t> stripe_tab;
  bool header_emitted = false;

  uint64_t p_start = 0;
  do {
    uint64_t p_end = (P > 0) ? std::min<uint64_t>(P, p_start + batch_p) : 0;
    uint64_t p_cnt = p_end - p_start;
    bool first_pass = (p_start == 0);
    if (p_cnt > 0)
      memset(&parity_buf[0], 0, (size_t)(p_cnt * SS));

    uint64_t sector = 0;
    for (uint64_t done = 0; done < plan.prot_len;) {
      size_t got = (size_t)std::min<uint64_t>(io_chunk, plan.prot_len - done);
      if (!read_virtual(done, &buf[0], got))
        return false;
      for (size_t x = 0; x < got;) {
        size_t j = std::min<size_t>(SS, got - x);
        uint32_t scrc = 0;
        if (first_pass) {
          scrc = (uint32_t)CalcCRC(&buf[x], (uint)j);
          put_check(data_checks, W, sector, scrc);
        }
        if (m > 0) {
          uint64_t si = sector % S;
          int pi = (int)(sector / S);
          if (first_pass) {
            if (sector < S) {
              stripe_crc[(size_t)si] = scrc;
            } else if (j == SS) {
              uint32_t prev = stripe_crc[(size_t)si];
              stripe_crc[(size_t)si] =
                  mat_ss_lut[0][prev & 0xffu] ^
                  mat_ss_lut[1][(prev >> 8) & 0xffu] ^
                  mat_ss_lut[2][(prev >> 16) & 0xffu] ^
                  mat_ss_lut[3][(prev >> 24) & 0xffu] ^ scrc;
            } else {
              stripe_crc[(size_t)si] =
                  rec_crc32_combine_fn(stripe_crc[(size_t)si], scrc, (uint64_t)j);
            }
          }
          const uint8_t *src = &buf[x];
          if (j < SS) {
            memcpy(&pad[0], &buf[x], j);
            memset(&pad[j], 0, SS - j);
            src = &pad[0];
          }
          for (int jj = 0; jj < m; jj++) {
            uint64_t pidx = (uint64_t)jj * S + si;
            if (pidx >= p_start && pidx < p_end) {
              uint8_t c = rs_coef(jj, pi);
              rs_mul_add(c, src, &parity_buf[(size_t)((pidx - p_start) * SS)],
                         SS);
            }
          }
        }
        x += j;
        sector++;
      }
      done += got;
    }

    if (first_pass) {
      build_stripe_table(stripe_crc, stripe_tab);
      if (!emit_checked(desc_start_bytes, kRecDescSize))
        return false;
      if (!emit_checked(&stripe_tab[0], stripe_tab.size()))
        return false;
      if (!data_checks.empty() &&
          !emit_checked(&data_checks[0], data_checks.size()))
        return false;
      header_emitted = true;
    }

    if (p_cnt > 0) {
      for (uint64_t k = 0; k < p_cnt; k++) {
        uint32_t pcrc =
            (uint32_t)CalcCRC(&parity_buf[(size_t)(k * SS)], (uint)SS);
        put_check(par_checks, W, p_start + k, pcrc);
      }
      if (!emit_checked(&parity_buf[0], (size_t)(p_cnt * SS)))
        return false;
    }

    p_start = p_end;
  } while (p_start < P);

  if (!header_emitted) {
    build_stripe_table(stripe_crc, stripe_tab);
    if (!emit_checked(desc_start_bytes, kRecDescSize))
      return false;
    if (!emit_checked(&stripe_tab[0], stripe_tab.size()))
      return false;
    if (!data_checks.empty() &&
        !emit_checked(&data_checks[0], data_checks.size()))
      return false;
  }

  if (!par_checks.empty() && !emit_checked(&par_checks[0], par_checks.size()))
    return false;
  if (!emit_checked(&stripe_tab[0], stripe_tab.size()))
    return false;
  if (!emit_checked(desc_end_bytes, kRecDescSize))
    return false;

  if (total_emitted != plan.rec_len) {
    err_msg = "internal error: recovery record emitted size mismatch";
    return false;
  }
  out_payload_crc = crc_acc ^ INIT_CRC;
  return true;
}

// ============================================================================
// Record locator & repair engine
// ============================================================================

static bool find_recovery_record(MultiVolFile &f, RecDesc &d, uint64_t &rec_pos,
                                 bool &tail_desc_ok) {
  rec_pos = 0;
  tail_desc_ok = false;
  if (f.total_size < kRecDescSize)
    return false;

  const size_t kScanBuf = 1u << 20;
  std::vector<uint8_t> buf(kScanBuf);

  // Scan backwards from EOF for any valid "FArr" descriptor (either end copy
  // RecDesc B or start copy RecDesc A). The end copy is normally ~300 bytes
  // before EOF so the very first chunk finds it immediately.
  uint64_t hi = f.total_size;
  while (hi > 0) {
    uint64_t lo = (hi > (kScanBuf - kRecDescSize))
                      ? (hi - (kScanBuf - kRecDescSize))
                      : 0;
    size_t n = (size_t)std::min<uint64_t>(f.total_size - lo,
                                          (hi - lo) + kRecDescSize);
    if (n < kRecDescSize)
      break;
    if (!f.read_at(lo, &buf[0], n)) {
      if (f.total_size <= lo)
        break;
      memset(&buf[0], 0, n);
    }
    for (size_t i = n - kRecDescSize + 1; i-- > 0;) {
      if (buf[i] == 'F' && buf[i + 1] == 'A' && buf[i + 2] == 'r' &&
          buf[i + 3] == 'r') {
        RecDesc cand;
        if (!decode_rec_desc(&buf[i], cand))
          continue;
        uint64_t found_at = lo + i;
        if (cand.flags == kRecFlagEnd) {
          if (found_at + kRecDescSize >= cand.rec_len) {
            uint64_t rpos = found_at + kRecDescSize - cand.rec_len;
            if (cand.prot_head_len <= rpos) {
              d = cand;
              rec_pos = rpos;
              tail_desc_ok = true;
              return true;
            }
          }
        } else if (cand.flags == kRecFlagStart) {
          if (cand.prot_head_len <= found_at) {
            d = cand;
            rec_pos = found_at;
            tail_desc_ok = false;
            return true;
          }
        }
      }
    }
    hi = lo;
  }
  return false;
}

bool recovery_repair_archive(const std::string &arcname,
                             const std::string &output_path,
                             RecoveryRepairResult &res) {
  res = RecoveryRepairResult();
  MultiVolFile f;
  if (!f.open_read(arcname)) {
    res.error_message = "cannot open archive: " + arcname;
    return false;
  }

  RecDesc d;
  uint64_t rec_pos = 0;
  bool tail_desc_ok = false;
  if (!find_recovery_record(f, d, rec_pos, tail_desc_ok)) {
    res.found = false;
    res.error_message = "no FreeArc-c Reed-Solomon recovery record found";
    return false;
  }

  res.found = true;
  const uint32_t SS = d.sector_size;
  const int m = d.parity;
  const uint64_t S = d.stripes;
  const uint16_t W = d.check_width;
  const uint64_t prot_len = d.prot_head_len + d.prot_tail_len;
  const uint64_t N = (prot_len + SS - 1) / SS;
  const uint64_t P = S * (uint64_t)m;
  if (rec_pos < d.prot_head_len || d.rec_len > UINT64_MAX - d.rec_descr_len ||
      rec_pos > UINT64_MAX - (d.rec_len + d.rec_descr_len)) {
    res.error_message = "invalid recovery record offsets";
    return false;
  }
  const uint64_t start_pos = rec_pos - d.prot_head_len;
  const uint64_t tail_pos = rec_pos + d.rec_len + d.rec_descr_len;
  if (tail_pos > UINT64_MAX - d.prot_tail_len) {
    res.error_message = "invalid recovery record total size";
    return false;
  }
  const uint64_t expected_total_size = tail_pos + d.prot_tail_len;

  // Reject forged FArr descriptors before allocating metadata or pre-filling output.
  const uint64_t tab_len = 4ULL * S + 4ULL;
  const uint64_t data_checks_bytes = N * (uint64_t)W;
  const uint64_t parity_bytes = P * (uint64_t)SS;
  const uint64_t par_checks_bytes = P * (uint64_t)W;
  const uint64_t kMaxMetaBytes = 256ULL * 1024ULL * 1024ULL;
  if (S > (kMaxMetaBytes / 16ULL) || P > (kMaxMetaBytes / 8ULL) ||
      N > (kMaxMetaBytes / 8ULL) ||
      (2ULL * tab_len + data_checks_bytes + par_checks_bytes + N + P) >
          kMaxMetaBytes) {
    res.error_message = "recovery record metadata exceeds safety budget";
    return false;
  }
  if (d.rec_len > f.total_size + (uint64_t)SS ||
      (expected_total_size > f.total_size &&
       (expected_total_size - f.total_size) >
           std::min<uint64_t>(parity_bytes, f.total_size))) {
    res.error_message = "recovery record geometry exceeds source archive size";
    return false;
  }

  res.info.prot_head_len = d.prot_head_len;
  res.info.prot_tail_len = d.prot_tail_len;
  res.info.prot_len = prot_len;
  res.info.sector_size = SS;
  res.info.parity = (uint16_t)m;
  res.info.check_width = W;
  res.info.stripes = S;
  res.info.num_data = N;
  res.info.num_parity = P;
  res.info.rec_len = d.rec_len;
  res.info.rec_descr_len = d.rec_descr_len;

  // Layout offsets inside RECOVERY_BLOCK payload:
  //   RecDesc A | StripeTable A | DataChecks (N*W) | Parity (P*SS)
  //   | ParityChecks (P*W) | StripeTable B | RecDesc B
  const uint64_t off_tab_a = kRecDescSize;
  const uint64_t off_data_checks = off_tab_a + tab_len;
  const uint64_t off_parity = off_data_checks + data_checks_bytes;
  const uint64_t off_par_checks = off_parity + parity_bytes;
  const uint64_t off_tab_b = off_par_checks + par_checks_bytes;

  // Read stripe tables (both copies)
  std::vector<uint8_t> tab_a((size_t)tab_len), tab_b((size_t)tab_len);
  f.read_at(rec_pos + off_tab_a, &tab_a[0], (size_t)tab_len);
  f.read_at(rec_pos + off_tab_b, &tab_b[0], (size_t)tab_len);
  bool tab_ok = true;
  const std::vector<uint8_t> *good_tab = NULL;
  if (stripe_table_ok(tab_a, S)) {
    good_tab = &tab_a;
  } else if (stripe_table_ok(tab_b, S)) {
    good_tab = &tab_b;
  } else {
    tab_ok = false;
  }

  std::vector<uint32_t> stripe_crc((size_t)S, 0);
  if (tab_ok && good_tab) {
    for (uint64_t i = 0; i < S; i++)
      stripe_crc[(size_t)i] = get_u32_le(&(*good_tab)[4 * i]);
  }

  std::vector<uint8_t> data_checks((size_t)data_checks_bytes);
  if (data_checks_bytes > 0)
    f.read_at(rec_pos + off_data_checks, &data_checks[0],
              (size_t)data_checks_bytes);
  std::vector<uint8_t> par_checks((size_t)par_checks_bytes);
  if (par_checks_bytes > 0)
    f.read_at(rec_pos + off_par_checks, &par_checks[0],
              (size_t)par_checks_bytes);

  // Virtual read helper over [0 .. prot_len); sets out_truncated=true if past EOF
  auto read_virtual = [&](uint64_t vpos, uint8_t *buf, size_t len,
                          bool &out_trunc) {
    out_trunc = false;
    size_t done = 0;
    if (vpos < d.prot_head_len) {
      size_t htake = (size_t)std::min<uint64_t>(len, d.prot_head_len - vpos);
      size_t got = f.read_at(start_pos + vpos, buf, htake);
      if (got < htake)
        out_trunc = true;
      done += htake;
      vpos += htake;
    }
    if (done < len) {
      uint64_t toff = vpos - d.prot_head_len;
      size_t ttake = len - done;
      size_t got = f.read_at(tail_pos + toff, buf + done, ttake);
      if (got < ttake)
        out_trunc = true;
    }
  };

  auto sector_len = [&](uint64_t idx) -> size_t {
    uint64_t end = (idx + 1) * (uint64_t)SS;
    return (end > prot_len) ? (size_t)(prot_len - idx * (uint64_t)SS)
                            : (size_t)SS;
  };

  // Scan all N data sectors
  std::vector<uint8_t> bad((size_t)N, 0);
  std::vector<uint8_t> bad_par((size_t)P, 0);
  std::vector<int> per_stripe((size_t)S, 0);
  std::vector<uint32_t> computed((size_t)S, INIT_CRC);

  size_t io_chunk = (kIoChunk / SS) * SS;
  if (io_chunk < SS)
    io_chunk = SS;
  std::vector<uint8_t> buf(io_chunk);

  uint64_t sec_idx = 0;
  for (uint64_t base = 0; base < prot_len;) {
    size_t got = (size_t)std::min<uint64_t>(io_chunk, prot_len - base);
    bool chunk_trunc = false;
    read_virtual(base, &buf[0], got, chunk_trunc);
    for (size_t x = 0; x < got;) {
      size_t j = std::min<size_t>(SS, got - x);
      bool trunc = false;
      if (chunk_trunc) {
        // Re-check per-sector truncation accurately
        uint64_t v0 = base + x;
        uint64_t v1 = v0 + j;
        if (v0 < d.prot_head_len) {
          uint64_t hend = std::min(v1, d.prot_head_len);
          if (start_pos + hend > f.total_size)
            trunc = true;
        }
        if (v1 > d.prot_head_len) {
          uint64_t tend = v1 - d.prot_head_len;
          if (tail_pos + tend > f.total_size)
            trunc = true;
        }
      }
      uint32_t scrc = (uint32_t)CalcCRC(&buf[x], (uint)j);
      bool is_bad = trunc || !check_matches(data_checks, W, sec_idx, scrc);
      bad[(size_t)sec_idx] = is_bad ? 1 : 0;
      if (S > 0) {
        uint64_t st = sec_idx % S;
        computed[(size_t)st] = UpdateCRC(&buf[x], (uint)j, computed[(size_t)st]);
        if (is_bad)
          per_stripe[(size_t)st]++;
      }
      if (is_bad)
        res.bad_data_sectors++;
      x += j;
      sec_idx++;
    }
    base += got;
  }
  for (uint64_t i = 0; i < S; i++)
    computed[(size_t)i] ^= INIT_CRC;
  if (!tab_ok) {
    res.bad_record_parts++;
    for (uint64_t i = 0; i < S; i++)
      stripe_crc[(size_t)i] = computed[(size_t)i];
  }

  // Scan parity sectors (read in chunks to stay memory-friendly)
  for (uint64_t p = 0; p < P;) {
    size_t pbatch = (size_t)std::min<uint64_t>(P - p, io_chunk / SS);
    if (pbatch == 0)
      pbatch = 1;
    uint64_t fpos = rec_pos + off_parity + p * (uint64_t)SS;
    size_t need = pbatch * SS;
    size_t got = f.read_at(fpos, &buf[0], need);
    for (size_t k = 0; k < pbatch; k++) {
      bool trunc = ((k + 1) * SS > got);
      uint32_t pcrc = (uint32_t)CalcCRC(&buf[k * SS], (uint)SS);
      bool is_bad = trunc || !check_matches(par_checks, W, p + k, pcrc);
      bad_par[(size_t)(p + k)] = is_bad ? 1 : 0;
      if (is_bad) {
        per_stripe[(size_t)((p + k) % S)]++;
        res.bad_record_parts++;
      }
    }
    p += pbatch;
  }
  buf.clear();

  if (m == 0) {
    // Checks-only record: report only
    res.unrecoverable_sectors = res.bad_data_sectors;
    res.intact = (res.bad_data_sectors == 0 && res.bad_record_parts == 0 &&
                  f.total_size == expected_total_size);
    res.repaired_all = res.intact;
    return res.intact;
  }

  std::string out_base =
      output_path.empty() ? default_fixed_name(f.base_name) : output_path;
  auto canonical_path = [](const std::string &p) -> std::string {
#ifdef FREEARC_WIN
    char buf[MAX_PATH];
    if (_fullpath(buf, p.c_str(), sizeof(buf)))
      return std::string(buf);
#else
    char buf[PATH_MAX];
    if (realpath(p.c_str(), buf))
      return std::string(buf);
#endif
    return p;
  };
  auto same_file_identity = [](const std::string &a, const std::string &b) -> bool {
#ifdef FREEARC_WIN
    wchar_t wa[MAX_PATH], wb[MAX_PATH];
    if (MultiByteToWideChar(CP_UTF8, 0, a.c_str(), -1, wa, MAX_PATH) <= 0 ||
        MultiByteToWideChar(CP_UTF8, 0, b.c_str(), -1, wb, MAX_PATH) <= 0)
      return _stricmp(a.c_str(), b.c_str()) == 0;
    if (_wcsicmp(wa, wb) == 0)
      return true;
    HANDLE ha = CreateFileW(wa, FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (ha == INVALID_HANDLE_VALUE)
      return false;
    HANDLE hb = CreateFileW(wb, FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (hb == INVALID_HANDLE_VALUE) {
      CloseHandle(ha);
      return false;
    }
    BY_HANDLE_FILE_INFORMATION ia, ib;
    bool ok = GetFileInformationByHandle(ha, &ia) &&
              GetFileInformationByHandle(hb, &ib);
    CloseHandle(ha);
    CloseHandle(hb);
    if (!ok)
      return false;
    return ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
           ia.nFileIndexHigh == ib.nFileIndexHigh &&
           ia.nFileIndexLow == ib.nFileIndexLow;
#else
    struct stat sa, sb;
    if (stat(a.c_str(), &sa) != 0 || stat(b.c_str(), &sb) != 0)
      return false;
    return sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
#endif
  };
  auto check_not_source = [&](const std::string &cand) -> bool {
    std::string cc = canonical_path(cand);
    for (size_t vi = 0; vi < f.vols.size(); vi++) {
      if (cc == canonical_path(f.vols[vi].path) ||
          same_file_identity(cand, f.vols[vi].path))
        return false;
    }
    if (cc == canonical_path(f.base_name) || same_file_identity(cand, f.base_name))
      return false;
    return true;
  };
  MultiVolOut outp;
  auto ensure_out = [&]() -> bool {
    if (outp.opened)
      return true;
    bool same_as_src = !check_not_source(out_base);
    if (!same_as_src && f.is_multivol) {
      for (size_t vi = 0; vi < f.vols.size(); vi++) {
        char sfx[32];
        snprintf(sfx, sizeof(sfx), ".%03zu", vi + 1);
        if (!check_not_source(out_base + sfx)) {
          same_as_src = true;
          break;
        }
      }
    }
    if (same_as_src) {
      res.error_message =
          "refusing to overwrite source archive during repair: " + out_base;
      return false;
    }
    if (!outp.create_copy_from(f, out_base, expected_total_size)) {
      res.error_message = "cannot create repaired output: " + out_base;
      return false;
    }
    res.output_path = f.is_multivol ? (out_base + ".001") : out_base;
    res.wrote_output = true;
    return true;
  };

  auto write_virtual = [&](uint64_t vpos, const uint8_t *data,
                           size_t len) -> bool {
    size_t done = 0;
    if (vpos < d.prot_head_len) {
      size_t htake = (size_t)std::min<uint64_t>(len, d.prot_head_len - vpos);
      if (!outp.write_at(start_pos + vpos, data, htake))
        return false;
      done += htake;
      vpos += htake;
    }
    if (done < len) {
      uint64_t toff = vpos - d.prot_head_len;
      size_t ttake = len - done;
      if (!outp.write_at(tail_pos + toff, data + done, ttake))
        return false;
    }
    return true;
  };

  // Rebuild every damaged stripe (or stripe whose CRC mismatched).
  // Fast path keeps the full stripe in RAM when <= kMaxParityRam (128 MiB).
  // Huge-sector stripes (e.g. 64 MiB sectors x 256) are processed in horizontal
  // slices under the same 128 MiB RAM cap (no 32 GiB allocation / OOM).
  auto gf2_matrix_times = [](const uint32_t *mat, uint32_t vec) -> uint32_t {
    uint32_t sum = 0;
    while (vec) {
      if (vec & 1u)
        sum ^= *mat;
      vec >>= 1;
      mat++;
    }
    return sum;
  };
  auto gf2_matrix_square = [&](uint32_t *square, const uint32_t *mat) {
    for (int n = 0; n < 32; n++)
      square[n] = gf2_matrix_times(mat, mat[n]);
  };
  auto rec_crc32_combine = [&](uint32_t crc1, uint32_t crc2,
                               uint64_t len2) -> uint32_t {
    if (len2 == 0)
      return crc1;
    uint32_t odd[32], even[32];
    odd[0] = 0xedb88320u;
    uint32_t row = 1u;
    for (int n = 1; n < 32; n++) {
      odd[n] = row;
      row <<= 1;
    }
    gf2_matrix_square(even, odd);
    gf2_matrix_square(odd, even);
    do {
      gf2_matrix_square(even, odd);
      if (len2 & 1ULL)
        crc1 = gf2_matrix_times(even, crc1);
      len2 >>= 1;
      if (len2 == 0)
        break;
      gf2_matrix_square(odd, even);
      if (len2 & 1ULL)
        crc1 = gf2_matrix_times(odd, crc1);
      len2 >>= 1;
    } while (len2 != 0);
    return crc1 ^ crc2;
  };

  int max_k = rs_stripe_len(N, S, 0) + m;
  if (max_k > kRsMaxSectors)
    max_k = kRsMaxSectors;
  bool use_sliced_repair =
      (max_k > 0 && (uint64_t)max_k * (uint64_t)SS * 2ULL > (uint64_t)kMaxParityRam);
  size_t slice_sz = SS;
  if (use_sliced_repair) {
    slice_sz = kMaxParityRam / (2ULL * (size_t)max_k);
    if (slice_sz >= 4096)
      slice_sz &= ~(size_t)4095;
    if (slice_sz == 0)
      slice_sz = 1;
    if (slice_sz > SS)
      slice_sz = SS;
  }
  std::vector<uint8_t> mem((size_t)max_k * slice_sz);
  std::vector<uint8_t> saved((size_t)max_k * slice_sz);
  uint8_t *ptrs[kRsMaxSectors];
  bool present[kRsMaxSectors];
  bool erased[kRsMaxSectors];

  for (uint64_t st = 0; st < S; st++) {
    if (per_stripe[(size_t)st] == 0 &&
        computed[(size_t)st] == stripe_crc[(size_t)st]) {
      continue;
    }
    int kk = rs_stripe_len(N, S, st);

    // Count data vs parity erasures in this stripe
    int bad_data_cnt = 0, bad_par_cnt = 0;
    for (int q = 0; q < kk; q++)
      if (bad[(size_t)((uint64_t)q * S + st)])
        bad_data_cnt++;
    for (int j = 0; j < m; j++)
      if (bad_par[(size_t)((uint64_t)j * S + st)])
        bad_par_cnt++;

    // If the 32-bit stripe CRC already matches, all data sectors in this
    // stripe are intact (any bad[] flags were caused by damaged DataChecks!).
    bool data_already_intact =
        tab_ok && (computed[(size_t)st] == stripe_crc[(size_t)st]);

    if (!data_already_intact && bad_data_cnt > m) {
      for (int q = 0; q < kk; q++) {
        uint64_t idx = (uint64_t)q * S + st;
        if (bad[(size_t)idx])
          res.unrecoverable_sectors++;
      }
      continue;
    }

    if (use_sliced_repair) {
      for (int q = 0; q < kk; q++) {
        uint64_t idx = (uint64_t)q * S + st;
        erased[q] = data_already_intact ? false : (bad[(size_t)idx] != 0);
      }
      for (int j = 0; j < m; j++) {
        uint64_t pidx = (uint64_t)j * S + st;
        erased[kk + j] = (bad_par[(size_t)pidx] != 0);
      }

      auto load_slice = [&](size_t off, size_t sl) {
        for (int q = 0; q < kk + m; q++)
          ptrs[q] = &mem[(size_t)q * slice_sz];
        for (int q = 0; q < kk; q++) {
          uint64_t idx = (uint64_t)q * S + st;
          size_t slen = sector_len(idx);
          memset(ptrs[q], 0, sl);
          if (off < slen) {
            size_t rlen = std::min<size_t>(sl, slen - off);
            bool tr = false;
            read_virtual(idx * (uint64_t)SS + (uint64_t)off, ptrs[q], rlen, tr);
          }
        }
        for (int j = 0; j < m; j++) {
          uint64_t pidx = (uint64_t)j * S + st;
          memset(ptrs[kk + j], 0, sl);
          f.read_at(rec_pos + off_parity + pidx * (uint64_t)SS + (uint64_t)off,
                    ptrs[kk + j], sl);
        }
      };

      auto eval_candidate = [&](const bool *cand_present, bool verify_crc,
                                uint32_t &out_crc) -> bool {
        uint32_t sec_crc[kRsMaxSectors];
        if (verify_crc) {
          for (int q = 0; q < kk; q++)
            sec_crc[q] = INIT_CRC;
        }
        for (size_t off = 0; off < SS; off += slice_sz) {
          size_t sl = std::min<size_t>(slice_sz, SS - off);
          load_slice(off, sl);
          bool pcopy[kRsMaxSectors];
          for (int q = 0; q < kk + m; q++)
            pcopy[q] = cand_present[q];
          if (!rs_recover(kk, m, ptrs, pcopy, sl))
            return false;
          if (verify_crc) {
            for (int q = 0; q < kk; q++) {
              size_t slen = sector_len((uint64_t)q * S + st);
              if (off < slen) {
                size_t clen = std::min<size_t>(sl, slen - off);
                sec_crc[q] = UpdateCRC(ptrs[q], (uint)clen, sec_crc[q]);
              }
            }
          }
        }
        if (verify_crc) {
          uint32_t comb = 0;
          for (int q = 0; q < kk; q++) {
            size_t slen = sector_len((uint64_t)q * S + st);
            uint32_t qc = sec_crc[q] ^ INIT_CRC;
            comb = (q == 0) ? qc : rec_crc32_combine(comb, qc, (uint64_t)slen);
          }
          out_crc = comb;
        }
        return true;
      };

      bool win_present[kRsMaxSectors];
      bool fixed = false;
      bool regen_parity = false;

      if (data_already_intact) {
        if (bad_data_cnt > 0) {
          res.bad_data_sectors -= (uint64_t)bad_data_cnt;
          res.bad_record_parts += (uint64_t)bad_data_cnt;
        }
        for (int q = 0; q < kk; q++)
          win_present[q] = true;
        for (int j = 0; j < m; j++)
          win_present[kk + j] = false;
        uint32_t dummy_crc = 0;
        fixed = eval_candidate(win_present, false, dummy_crc);
      } else if (bad_data_cnt + bad_par_cnt <= m) {
        for (int try_idx = -1; try_idx < kk + m; try_idx++) {
          if (try_idx >= 0 &&
              (erased[try_idx] || bad_data_cnt + bad_par_cnt + 1 > m))
            continue;
          for (int q = 0; q < kk + m; q++)
            win_present[q] = !erased[q] && (q != try_idx);
          uint32_t sc = 0;
          if (eval_candidate(win_present, tab_ok, sc) &&
              (!tab_ok || sc == stripe_crc[(size_t)st])) {
            fixed = true;
            break;
          }
          if (!tab_ok)
            break;
        }
      } else if (tab_ok && bad_data_cnt <= m) {
        for (int drop_par = -1; drop_par < m; drop_par++) {
          int dp = (drop_par < 0) ? -1 : (m - 1 - drop_par);
          if (dp >= 0 && bad_data_cnt + 1 > m)
            break;
          for (int q = 0; q < kk; q++)
            win_present[q] = !erased[q];
          for (int j = 0; j < m; j++)
            win_present[kk + j] = (j != dp);
          uint32_t sc = 0;
          if (eval_candidate(win_present, true, sc) &&
              sc == stripe_crc[(size_t)st]) {
            fixed = true;
            regen_parity = true;
            break;
          }
        }
      }

      if (!fixed) {
        if (per_stripe[(size_t)st] == 0) {
          res.unrecoverable_sectors++;
        } else {
          for (int q = 0; q < kk; q++) {
            uint64_t idx = (uint64_t)q * S + st;
            if (bad[(size_t)idx])
              res.unrecoverable_sectors++;
          }
        }
        continue;
      }

      uint32_t new_data_crc[kRsMaxSectors];
      uint32_t new_par_crc[kRsMaxSectors];
      bool data_changed[kRsMaxSectors];
      bool par_changed[kRsMaxSectors];
      for (int q = 0; q < kk; q++) {
        new_data_crc[q] = INIT_CRC;
        data_changed[q] = false;
      }
      for (int j = 0; j < m; j++) {
        new_par_crc[j] = INIT_CRC;
        par_changed[j] = false;
      }

      for (size_t off = 0; off < SS; off += slice_sz) {
        size_t sl = std::min<size_t>(slice_sz, SS - off);
        load_slice(off, sl);
        for (int q = 0; q < kk + m; q++)
          memcpy(&saved[(size_t)q * slice_sz], ptrs[q], sl);
        bool pcopy[kRsMaxSectors];
        for (int q = 0; q < kk + m; q++)
          pcopy[q] = win_present[q];
        rs_recover(kk, m, ptrs, pcopy, sl);
        if (regen_parity) {
          for (int q = 0; q < kk; q++) {
            size_t slen = sector_len((uint64_t)q * S + st);
            if (off >= slen)
              memset(ptrs[q], 0, sl);
            else if (off + sl > slen)
              memset(ptrs[q] + (slen - off), 0, off + sl - slen);
          }
          bool all_data[kRsMaxSectors];
          for (int q = 0; q < kk; q++)
            all_data[q] = true;
          for (int j = 0; j < m; j++)
            all_data[kk + j] = false;
          rs_recover(kk, m, ptrs, all_data, sl);
        }
        for (int q = 0; q < kk; q++) {
          uint64_t idx = (uint64_t)q * S + st;
          size_t slen = sector_len(idx);
          if (off < slen) {
            size_t clen = std::min<size_t>(sl, slen - off);
            new_data_crc[q] = UpdateCRC(ptrs[q], (uint)clen, new_data_crc[q]);
            bool ch = (memcmp(ptrs[q], &saved[(size_t)q * slice_sz], clen) != 0);
            if (ch)
              data_changed[q] = true;
            if (ch || (bad[(size_t)idx] && f.total_size < expected_total_size)) {
              if (!ensure_out()) {
                outp.unlink_all();
                res.wrote_output = false;
                return false;
              }
              if (!write_virtual(idx * (uint64_t)SS + (uint64_t)off, ptrs[q],
                                 clen)) {
                res.error_message = "write error while repairing data sector";
                outp.unlink_all();
                res.wrote_output = false;
                return false;
              }
            }
          }
        }
        for (int j = 0; j < m; j++) {
          uint64_t pidx = (uint64_t)j * S + st;
          new_par_crc[j] = UpdateCRC(ptrs[kk + j], (uint)sl, new_par_crc[j]);
          bool ch = (memcmp(ptrs[kk + j], &saved[(size_t)(kk + j) * slice_sz],
                            sl) != 0);
          if (ch) {
            par_changed[j] = true;
            if (!ensure_out()) {
              outp.unlink_all();
              res.wrote_output = false;
              return false;
            }
            if (!outp.write_at(rec_pos + off_parity + pidx * (uint64_t)SS +
                                   (uint64_t)off,
                               ptrs[kk + j], sl)) {
              res.error_message = "write error while repairing parity sector";
              outp.unlink_all();
              res.wrote_output = false;
              return false;
            }
          }
        }
      }

      if (!tab_ok) {
        uint32_t comb = 0;
        for (int q = 0; q < kk; q++) {
          size_t slen = sector_len((uint64_t)q * S + st);
          uint32_t qc = new_data_crc[q] ^ INIT_CRC;
          comb = (q == 0) ? qc : rec_crc32_combine(comb, qc, (uint64_t)slen);
        }
        stripe_crc[(size_t)st] = comb;
      }
      for (int q = 0; q < kk; q++) {
        uint64_t idx = (uint64_t)q * S + st;
        if (data_already_intact) {
          if (bad[(size_t)idx]) {
            put_check(data_checks, W, idx, new_data_crc[q] ^ INIT_CRC);
            bad[(size_t)idx] = 0;
          }
        } else if (bad[(size_t)idx] || data_changed[q]) {
          if (!bad[(size_t)idx]) {
            bad[(size_t)idx] = 1;
            res.bad_data_sectors++;
          }
          put_check(data_checks, W, idx, new_data_crc[q] ^ INIT_CRC);
          res.repaired_data_sectors++;
        }
      }
      for (int j = 0; j < m; j++) {
        uint64_t pidx = (uint64_t)j * S + st;
        if (par_changed[j] || bad_par[(size_t)pidx]) {
          if (!bad_par[(size_t)pidx] && par_changed[j])
            res.bad_record_parts++;
          put_check(par_checks, W, pidx, new_par_crc[j] ^ INIT_CRC);
        }
      }
      continue;
    }

    for (int q = 0; q < kk + m; q++)
      ptrs[q] = &mem[(size_t)q * SS];
    for (int q = 0; q < kk; q++) {
      uint64_t idx = (uint64_t)q * S + st;
      size_t slen = sector_len(idx);
      memset(ptrs[q], 0, SS);
      bool tr = false;
      read_virtual(idx * (uint64_t)SS, ptrs[q], slen, tr);
      erased[q] = data_already_intact ? false : (bad[(size_t)idx] != 0);
    }
    for (int j = 0; j < m; j++) {
      uint64_t pidx = (uint64_t)j * S + st;
      f.read_at(rec_pos + off_parity + pidx * (uint64_t)SS, ptrs[kk + j], SS);
      erased[kk + j] = (bad_par[(size_t)pidx] != 0);
    }
    size_t stripe_bytes = (size_t)(kk + m) * SS;
    memcpy(&saved[0], &mem[0], stripe_bytes);

    auto stripe_crc_of = [&]() -> uint32_t {
      uint32_t c = INIT_CRC;
      for (int q = 0; q < kk; q++) {
        uint64_t idx = (uint64_t)q * S + st;
        c = UpdateCRC(ptrs[q], (uint)sector_len(idx), c);
      }
      return c ^ INIT_CRC;
    };

    bool fixed = false;
    if (data_already_intact) {
      // Data is proven intact; clear false DataChecks flags and recompute
      // any damaged parity directly from data!
      if (bad_data_cnt > 0) {
        res.bad_data_sectors -= (uint64_t)bad_data_cnt;
        res.bad_record_parts += (uint64_t)bad_data_cnt;
      }
      for (int q = 0; q < kk; q++) {
        uint64_t idx = (uint64_t)q * S + st;
        if (bad[(size_t)idx]) {
          put_check(data_checks, W, idx,
                    (uint32_t)CalcCRC(ptrs[q], (uint)sector_len(idx)));
          bad[(size_t)idx] = 0;
        }
      }
      for (int q = 0; q < kk; q++)
        present[q] = true;
      for (int j = 0; j < m; j++)
        present[kk + j] = false;
      fixed = rs_recover(kk, m, ptrs, present, SS);
    } else if (bad_data_cnt + bad_par_cnt <= m) {
      for (int try_idx = -1; try_idx < kk + m; try_idx++) {
        if (try_idx >= 0 &&
            (erased[try_idx] || bad_data_cnt + bad_par_cnt + 1 > m))
          continue;
        memcpy(&mem[0], &saved[0], stripe_bytes);
        for (int q = 0; q < kk + m; q++)
          present[q] = !erased[q] && (q != try_idx);
        if (rs_recover(kk, m, ptrs, present, SS) &&
            (!tab_ok || stripe_crc_of() == stripe_crc[(size_t)st])) {
          fixed = true;
          break;
        }
        if (!tab_ok)
          break;
      }
    } else if (tab_ok && bad_data_cnt <= m) {
      // ParityChecks itself may have been damaged (e.g. EOF burst).
      // Try trusting parity sectors (all present, then dropping 1 parity sector
      // from m-1 down to 0) and verify strictly against the 32-bit stripe CRC.
      for (int drop_par = -1; drop_par < m; drop_par++) {
        int dp = (drop_par < 0) ? -1 : (m - 1 - drop_par);
        if (dp >= 0 && bad_data_cnt + 1 > m)
          break;
        memcpy(&mem[0], &saved[0], stripe_bytes);
        for (int q = 0; q < kk; q++)
          present[q] = !erased[q];
        for (int j = 0; j < m; j++)
          present[kk + j] = (j != dp);
        if (rs_recover(kk, m, ptrs, present, SS) &&
            stripe_crc_of() == stripe_crc[(size_t)st]) {
          // Ensure any trailing padding of a partial last sector is zeroed
          // before regenerating parity sectors from the verified data.
          for (int q = 0; q < kk; q++) {
            size_t slen = sector_len((uint64_t)q * S + st);
            if (slen < SS)
              memset(ptrs[q] + slen, 0, SS - slen);
          }
          // Recompute all parity sectors from the verified data so any
          // undetected parity damage is also healed.
          for (int q = 0; q < kk; q++)
            present[q] = true;
          for (int j = 0; j < m; j++)
            present[kk + j] = false;
          rs_recover(kk, m, ptrs, present, SS);
          fixed = true;
          break;
        }
      }
    }

    if (!fixed) {
      if (per_stripe[(size_t)st] == 0) {
        res.unrecoverable_sectors++;
      } else {
        for (int q = 0; q < kk; q++) {
          uint64_t idx = (uint64_t)q * S + st;
          if (bad[(size_t)idx])
            res.unrecoverable_sectors++;
        }
      }
      continue;
    }

    if (!tab_ok)
      stripe_crc[(size_t)st] = stripe_crc_of();

    // Write back repaired data sectors
    for (int q = 0; q < kk; q++) {
      uint64_t idx = (uint64_t)q * S + st;
      size_t slen = sector_len(idx);
      bool changed = (memcmp(ptrs[q], &saved[(size_t)q * SS], slen) != 0);
      if (!bad[(size_t)idx] && !changed)
        continue;
      if (!bad[(size_t)idx]) {
        bad[(size_t)idx] = 1;
        res.bad_data_sectors++;
      }
      put_check(data_checks, W, idx, (uint32_t)CalcCRC(ptrs[q], (uint)slen));
      if (changed || f.total_size < expected_total_size) {
        if (!ensure_out()) {
          outp.unlink_all();
          res.wrote_output = false;
          return false;
        }
        if (!write_virtual(idx * (uint64_t)SS, ptrs[q], slen)) {
          res.error_message = "write error while repairing data sector";
          outp.unlink_all();
          res.wrote_output = false;
          return false;
        }
      }
      res.repaired_data_sectors++;
    }

    // Write back repaired parity sectors
    for (int j = 0; j < m; j++) {
      uint64_t pidx = (uint64_t)j * S + st;
      bool changed =
          (memcmp(ptrs[kk + j], &saved[(size_t)(kk + j) * SS], SS) != 0);
      if (changed || bad_par[(size_t)pidx]) {
        if (!bad_par[(size_t)pidx] && changed)
          res.bad_record_parts++;
        if (changed) {
          if (!ensure_out()) {
            outp.unlink_all();
            res.wrote_output = false;
            return false;
          }
          if (!outp.write_at(rec_pos + off_parity + pidx * (uint64_t)SS,
                             ptrs[kk + j], SS)) {
            res.error_message = "write error while repairing parity sector";
            outp.unlink_all();
            res.wrote_output = false;
            return false;
          }
        }
        put_check(par_checks, W, pidx, (uint32_t)CalcCRC(ptrs[kk + j], (uint)SS));
      }
    }
  }
  mem.clear();
  saved.clear();

  // If any sector was unrecoverable, do not leave a half-repaired archive behind
  if (res.unrecoverable_sectors > 0) {
    if (outp.opened) {
      outp.unlink_all();
      res.wrote_output = false;
      res.output_path.clear();
    }
    res.intact = false;
    res.repaired_all = false;
    return false;
  }

  // Verify & repair the RECOVERY_BLOCK framing (RecDesc A, StripeTable A,
  // Checks, StripeTable B, RecDesc B) and its LOCAL_BLOCK_DESCRIPTOR!
  uint8_t want_desc_start[64], want_desc_end[64];
  d.flags = kRecFlagStart;
  encode_rec_desc(want_desc_start, d);
  d.flags = kRecFlagEnd;
  encode_rec_desc(want_desc_end, d);
  std::vector<uint8_t> want_tab;
  build_stripe_table(stripe_crc, want_tab);

  auto region_differs = [&](uint64_t pos, const uint8_t *want,
                            size_t len) -> bool {
    std::vector<uint8_t> cur(len);
    size_t got = f.read_at(pos, &cur[0], len);
    return got != len || memcmp(&cur[0], want, len) != 0;
  };

  bool framing_diff =
      (f.total_size != expected_total_size) ||
      region_differs(rec_pos, want_desc_start, kRecDescSize) ||
      region_differs(rec_pos + off_tab_a, &want_tab[0], want_tab.size()) ||
      (!data_checks.empty() &&
       region_differs(rec_pos + off_data_checks, &data_checks[0],
                      data_checks.size())) ||
      (!par_checks.empty() &&
       region_differs(rec_pos + off_par_checks, &par_checks[0],
                      par_checks.size())) ||
      region_differs(rec_pos + off_tab_b, &want_tab[0], want_tab.size()) ||
      region_differs(rec_pos + d.rec_len - kRecDescSize, want_desc_end,
                     kRecDescSize);

  // Compute exact CRC of the repaired RECOVERY_BLOCK payload to verify/rebuild
  // its LOCAL_BLOCK_DESCRIPTOR.
  uint32_t payload_crc = INIT_CRC;
  payload_crc = UpdateCRC(want_desc_start, kRecDescSize, payload_crc);
  payload_crc = UpdateCRC(&want_tab[0], (uint)want_tab.size(), payload_crc);
  if (!data_checks.empty())
    payload_crc =
        UpdateCRC(&data_checks[0], (uint)data_checks.size(), payload_crc);
  {
    std::vector<uint8_t> pbuf(256u << 10);
    for (uint64_t off = 0; off < parity_bytes;) {
      size_t take = (size_t)std::min<uint64_t>(pbuf.size(), parity_bytes - off);
      if (outp.opened) {
        size_t done = 0;
        size_t vi = 0;
        uint64_t pos = rec_pos + off_parity + off;
        while (vi + 1 < outp.vols.size() && outp.vols[vi + 1].offset <= pos)
          vi++;
        while (done < take && vi < outp.vols.size()) {
          uint64_t loff = (pos + done) - outp.vols[vi].offset;
          size_t t = take - done;
          if (outp.vols[vi].limit > 0)
            t = (size_t)std::min<uint64_t>(t, outp.vols[vi].limit - loff);
          fflush(outp.vols[vi].f);
          MultiVolFile::fseek64(outp.vols[vi].f, loff);
          size_t nr = fread(&pbuf[done], 1, t, outp.vols[vi].f);
          done += nr;
          vi++;
        }
      } else {
        f.read_at(rec_pos + off_parity + off, &pbuf[0], take);
      }
      payload_crc = UpdateCRC(&pbuf[0], (uint)take, payload_crc);
      off += take;
    }
  }
  if (!par_checks.empty())
    payload_crc =
        UpdateCRC(&par_checks[0], (uint)par_checks.size(), payload_crc);
  payload_crc = UpdateCRC(&want_tab[0], (uint)want_tab.size(), payload_crc);
  payload_crc = UpdateCRC(want_desc_end, kRecDescSize, payload_crc);
  payload_crc ^= INIT_CRC;

  std::vector<uint8_t> want_local_descr;
  recovery_encode_local_descr(d.rec_len, payload_crc, want_local_descr);
  if (region_differs(rec_pos + d.rec_len, &want_local_descr[0],
                     want_local_descr.size())) {
    framing_diff = true;
  }

  if (framing_diff) {
    if (res.bad_record_parts == 0)
      res.bad_record_parts = 1;
    if (!ensure_out()) {
      outp.unlink_all();
      res.wrote_output = false;
      return false;
    }
    bool ok =
        outp.write_at(rec_pos, want_desc_start, kRecDescSize) &&
        outp.write_at(rec_pos + off_tab_a, &want_tab[0], want_tab.size()) &&
        (data_checks.empty() ||
         outp.write_at(rec_pos + off_data_checks, &data_checks[0],
                       data_checks.size())) &&
        (par_checks.empty() ||
         outp.write_at(rec_pos + off_par_checks, &par_checks[0],
                       par_checks.size())) &&
        outp.write_at(rec_pos + off_tab_b, &want_tab[0], want_tab.size()) &&
        outp.write_at(rec_pos + d.rec_len - kRecDescSize, want_desc_end,
                      kRecDescSize) &&
        outp.write_at(rec_pos + d.rec_len, &want_local_descr[0],
                      want_local_descr.size());
    if (!ok) {
      res.error_message = "write error while repairing recovery record framing";
      outp.unlink_all();
      res.wrote_output = false;
      return false;
    }
  }

  outp.close();
  res.intact = (!res.wrote_output && res.bad_data_sectors == 0 &&
                res.bad_record_parts == 0);
  res.repaired_all = true;
  return true;
}
