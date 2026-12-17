// Native linux32 `-cd` text-pipeline bit 0x8 — word-dictionary text transform.
// See nz_cd_texttransform_dict.h. Ported near-verbatim from the reference decoder
// nzdec_v0 (NZ_TextTransforms.cpp + extab.h / Tables.h). The tables below are copied
// verbatim from that reference (extab.h: the 6 dictionary tables; Tables.h:
// kCharacterTraits_0 / kReorderAscii / kCharacterTraits_1 / kDictionary5to8).
#include "nz_cd_texttransform_dict.h"
#include "lz0dec_min.h"
#include "nz_char_dict_big_lz0.h"

#include <algorithm>
#include <cstring>
#include <vector>

namespace nzr {
namespace cd {
namespace {

typedef std::uint8_t  uint8;
typedef std::uint16_t uint16;
typedef std::uint32_t uint32;
typedef unsigned int  uint;

// Alignment-safe 16/32-bit load/store. The reference uses raw `*(uint32*)p` casts on
// a byte buffer, which is misaligned-access UB the -O3 build miscompiles (verified via
// UBSan). memcpy lowers to the same little-endian moves on x86 with no UB.
static inline uint16 Ld16(const uint8 *p) { uint16 v; std::memcpy(&v, p, 2); return v; }
static inline uint32 Ld32(const uint8 *p) { uint32 v; std::memcpy(&v, p, 4); return v; }
static inline void   St16(uint8 *p, uint16 v) { std::memcpy(p, &v, 2); }
static inline void   St32(uint8 *p, uint32 v) { std::memcpy(p, &v, 4); }

// ===================== reference tables (verbatim) =====================
static const uint8 kCharacterTraits_0[256] = {
  0,   0,   0,   0,   0,   0,   0,   0,   0,   8,   8,   0,   0,   8,   0,   0,
  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
  8,0x10,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x80,0x10,0x80,0x10,0x80,
  4,   4,   4,   4,   4,   4,   4,   4,   4,   4,0x80,0x80,0x80,0x80,0x80,0x10,
  0x80,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,
  0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x41,0x80,0x80,0x80,   0,0x80,
  0,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,
  0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x21,0x80,0x80,0x80,   0,   0,
  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
  0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0
};

static const uint8 kReorderAscii[256] = {
  0,   1,   2,   3,   4,   5,   6,   7,   8,   9,  34,  11,  12,  13,  14,  15,
  16,  17,  18,  19,  20,  21,  22,  23,  24,  25,  26,  27,  28,  29,  30,  31,
  39,  38,  10,  35,  36,  37,  32,  44,  40,  41,  42,  43,  46,  58,  47,  45,
  48,  49,  50,  51,  52,  53,  54,  55,  56,  57,  33,  59,  60,  61,  62,  63,
  64,  65,  66,  67,  68,  69,  70,  71,  72,  73,  74,  75,  76,  77,  78,  79,
  80,  81,  82,  83,  84,  85,  86,  87,  88,  89,  90,  91,  92,  93,  94,  95,
  96, 115, 107, 122, 110, 109, 112, 118, 100, 120,  99, 106, 108, 114, 103, 104,
  102, 116,  98, 119, 105, 121, 113, 101,  97, 117, 111, 123, 124, 125, 126, 127,
  128, 129, 130, 131, 132, 133, 134, 135, 136, 137, 138, 139, 140, 141, 142, 143,
  144, 145, 146, 147, 148, 149, 150, 151, 152, 153, 154, 155, 156, 157, 158, 159,
  160, 161, 162, 163, 164, 165, 166, 167, 168, 169, 170, 171, 172, 173, 174, 175,
  176, 177, 178, 179, 180, 181, 182, 183, 184, 185, 186, 187, 188, 189, 190, 191,
  192, 193, 194, 195, 196, 197, 198, 199, 200, 201, 202, 203, 204, 205, 206, 207,
  208, 209, 210, 211, 212, 213, 214, 215, 216, 217, 218, 219, 220, 221, 222, 223,
  224, 225, 226, 227, 228, 229, 230, 231, 232, 233, 234, 235, 236, 237, 238, 239,
  240, 241, 242, 243, 244, 245, 246, 247, 248, 249, 250, 251, 252, 253, 254, 255,
};

static const int kCharacterTraits_1[256] = {
  1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 1, 1, 0, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  0, 0, 0, 1, 1, 1, 0, 0, 0, 1, 1, 1, 1, 0, 0, 0,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 0,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 1, 1, 0,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
  1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
};

static const uint8 kDictionary5to8[32] = {
  0, 'a', 'b', 'c', 'd', 'e', 'f', 'g', 'h', 'i', 'j', 'k', 'l', 'm', 'n', 'o', 'p', 'q', 'r', 's', 't', 'u', 'v', 'w', 'x', 'y', 'z'
};

// kCharDictBig_{Initial,Lo,Hi}[16384] packed via lz0 -9 --raw and shared with nz_text_transform.cpp
struct CharDictBigData {
  uint16 initial[16384];
  uint32 lo[16384];
  uint32 hi[16384];
};

static inline uint16 LoadLe16(const uint8* p) {
  return static_cast<uint16>(p[0]) | (static_cast<uint16>(p[1]) << 8);
}

static inline uint32 LoadLe32(const uint8* p) {
  return static_cast<uint32>(p[0]) |
         (static_cast<uint32>(p[1]) << 8) |
         (static_cast<uint32>(p[2]) << 16) |
         (static_cast<uint32>(p[3]) << 24);
}

const CharDictBigData& GetCharDictBig() {
  static const CharDictBigData kDict = [] {
    CharDictBigData d{};
    std::vector<uint8> raw(KCHARDICTBIGLZ0_UNCOMPRESSED_SIZE);
    const std::int64_t dec = lz0dec_min_ex(
        kCharDictBigLz0, KCHARDICTBIGLZ0_COMPRESSED_SIZE,
        raw.data(), raw.size());
    if (dec == static_cast<std::int64_t>(raw.size())) {
      const uint8* p = raw.data();
      for (int i = 0; i < 16384; ++i) d.initial[i] = LoadLe16(p + i * 2);
      p += 16384 * 2;
      for (int i = 0; i < 16384; ++i) d.lo[i] = LoadLe32(p + i * 4);
      p += 16384 * 4;
      for (int i = 0; i < 16384; ++i) d.hi[i] = LoadLe32(p + i * 4);
    }
    return d;
  }();
  return kDict;
}
static const uint16 kCharDictMid_Initial[128] = {
0x7475, 0x7473, 0x656e, 0x6f73, 0x646e, 0x6567, 0x6465, 0x656d, 0x6573, 0x6e65, 0x676e, 0x776f, 0x6572, 0x7265, 0x6e65, 0x676e,
0x6874, 0x6174, 0x6e65, 0x7974, 0x7974, 0x6e77, 0x6863, 0x796c, 0x6e65, 0x7972, 0x7365, 0x796c, 0x656c, 0x7365, 0x7473, 0x646e,
0x7473, 0x6d72, 0x646e, 0x6d6f, 0x6576, 0x676e, 0x6c6d, 0x646e, 0x656d, 0x6f74, 0x776f, 0x6e77, 0x6165, 0x646e, 0x6567, 0x7265,
0x656b, 0x736b, 0x676e, 0x6465, 0x6564, 0x7075, 0x796e, 0x6465, 0x726f, 0x6572, 0x7473, 0x6863, 0x656d, 0x6465, 0x6465, 0x7073,
0x7265, 0x7265, 0x6e65, 0x7265, 0x796c, 0x7265, 0x7265, 0x7472, 0x656c, 0x7974, 0x6c61, 0x6469, 0x656d, 0x6c61, 0x6563, 0x657a,
0x656d, 0x656e, 0x6461, 0x6572, 0x6574, 0x6c6c, 0x6863, 0x7478, 0x7269, 0x7275, 0x7369, 0x7461, 0x6e61, 0x6e65, 0x6572, 0x6573,
0x6d65, 0x7965, 0x6573, 0x6565, 0x6867, 0x656d, 0x6c61, 0x6e77, 0x7265, 0x7374, 0x6c69, 0x6465, 0x6e6f, 0x7972, 0x6c6c, 0x746e,
0x6572, 0x7461, 0x6e65, 0x6572, 0x6863, 0x656c, 0x6c6c, 0x7468, 0x646c, 0x646c, 0x646c, 0x7365, 0x6874, 0x7475, 0x6b72, 0x7372,
};

static const uint32 kCharDictMid[128] = {
0x1e208000, 0x1c909c20, 0x1ec08000, 0x18100000, 0x2af90400, 0x0322d820, 0x26110000, 0x02328800,
0x2a119440, 0x0a200000, 0x12510000, 0x18510000, 0x1e628800, 0x28608000, 0x0b7a1440, 0x132a9000,
0x1e200000, 0x13008c00, 0x24462503, 0x12300000, 0x13371480, 0x1e400000, 0x02500000, 0x24128000,
0x2c500000, 0x0b628000, 0x12c4b426, 0x12d09800, 0x02d29800, 0x181694c0, 0x24930000, 0x1e32cc00,
0x02c00000, 0x1e600000, 0x2af30000, 0x24600000, 0x02800000, 0x133abd00, 0x28800000, 0x0229d500,
0x1e372400, 0x1c900000, 0x1cb00000, 0x1ee58000, 0x24100000, 0x02c00000, 0x24160000, 0x28160000,
0x12c00000, 0x1c960000, 0x1364b000, 0x2811bd80, 0x02d00000, 0x0ab0b400, 0x02d00000, 0x132905a0,
0x1c968000, 0x1ed00000, 0x1ed00000, 0x2ad00000, 0x02e00000, 0x1a170000, 0x18c08c00, 0x04e00000,
0x04dab800, 0x2c570000, 0x28678000, 0x08c78000, 0x1cf00000, 0x11478000, 0x2cf00000, 0x03000000,
0x20f2c000, 0x245b3e00, 0x1230c800, 0x03300000, 0x03300000, 0x245b1660, 0x1c998000, 0x13300000,
0x1f300000, 0x1e56be60, 0x0b284c00, 0x0358cc00, 0x03498000, 0x13498000, 0x2b300000, 0x0b400000,
0x0a8a0000, 0x1f900000, 0x11400000, 0x11400000, 0x11400000, 0x11400000, 0x0a8a0000, 0x0a8a0000,
0x11400000, 0x11400000, 0x1e8a0000, 0x248a0000, 0x2af92280, 0x13400000, 0x28fa0000, 0x1f400000,
0x08ea8000, 0x12ea8000, 0x28ea8000, 0x27500000, 0x21500000, 0x0b600000, 0x0b700000, 0x0b700000,
0x0b700000, 0x11700000, 0x11700000, 0x0a8b8000, 0x128b8000, 0x128b8000, 0x13700000, 0x0e968000,
0x2af44c00, 0x2afb8000, 0x2af18000, 0x1e400000, 0x13700000, 0x1e8a26e0, 0x1f700000, 0x025c8000,
};

static const uint32 kCharacterDictUltrasmall[128] = {
0x03746f6e, 0x03646e61, 0x03747562, 0x03657261, 0x03736177, 0x03726f66, 0x03736168, 0x03646168,
0x03646964, 0x00000000, 0x00000000, 0x036e6163, 0x0379616d, 0x03656873, 0x03756f79, 0x036f6877,
0x03737469, 0x03726568, 0x03736968, 0x036d6968, 0x036c6c61, 0x03796e61, 0x03656e6f, 0x036f7774,
0x0374756f, 0x03776f6e, 0x03796877, 0x03656874, 0x03666572, 0x03706d61, 0x03777777, 0x036d7468,
0x00000000, 0x0377656e, 0x00000000, 0x00000000, 0x03646c6f, 0x03657375, 0x00000000, 0x00000000,
0x00000000, 0x03656573, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x036e776f,
0x03746573, 0x02006e61, 0x0200726f, 0x02006669, 0x02007361, 0x02007369, 0x02006562, 0x0200666f,
0x02006e69, 0x02006e6f, 0x02006f74, 0x02007461, 0x02007962, 0x02006f64, 0x02006568, 0x0200656d,
0x02007469, 0x02006577, 0x02007375, 0x02006f73, 0x02006f6e, 0x0200796d, 0x02007075, 0x0200746c,
0x02007467, 0x02006469, 0x02006474, 0x00000000, 0x00000000, 0x00000000, 0x03657564, 0x00000000,
0x0366666f, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x03707573, 0x03776173,
0x02007274, 0x00000000, 0x02007262, 0x00000000, 0x00000000, 0x00000000, 0x03796164, 0x00000000,
};


// ===================== end reference tables ============================

// --- word reconstruction helpers (NZ_TextTransforms.cpp 562-632) -------------
static inline uint8 *InsertLongDict(uint8 *wp, uint32 dict_index,
                                    const CharDictBigData& dict) {
  uint8 *wp_org = wp;
  wp -= 2; St16(wp, dict.initial[dict_index]);
  uint32 dict32 = dict.lo[dict_index];
  do {
    *--wp = kDictionary5to8[(dict32 >> 25) & 0x1f];
  } while ((dict32 <<= 5) & 0x3E000000);

  if (wp_org - wp == 8) {
    uint32 dict32hi = dict.hi[dict_index];
    if (dict32hi) {
      do {
        *--wp = kDictionary5to8[(dict32hi >> 25) & 0x1f];
      } while ((dict32hi <<= 5) & 0x3E000000);
    }
  }
  return wp;
}

static inline uint8 *InsertMidDict(uint8 *wp, uint32 dict_index) {
  wp -= 2; St16(wp, kCharDictMid_Initial[dict_index]);
  uint32 dict32 = kCharDictMid[dict_index];
  do {
    *--wp = kDictionary5to8[(dict32 >> 25) & 0x1f];
  } while ((dict32 <<= 5) & 0x3E000000);
  return wp;
}

static inline void CopyDictEntWithCase(uint8 *out, uint8 *wp, uint32 wl, uint32 case_mode) {
  St32(out + 0, Ld32(wp + 0));
  St32(out + 4, Ld32(wp + 4));
  if (wl > 8) {
    St32(out + 8,  Ld32(wp + 8));
    St32(out + 12, Ld32(wp + 12));
  }
  if (case_mode) {
    *out ^= 0x20;
    if (case_mode == 2) {
      St32(out + 1, Ld32(out + 1) ^ 0x20202020u);
      St32(out + 5, Ld32(out + 5) ^ 0x20202020u);
      if (wl > 9) {
        St32(out + 9,  Ld32(out + 9)  ^ 0x20202020u);
        St32(out + 13, Ld32(out + 13) ^ 0x20202020u);
      }
    }
  }
}

static uint8 *FormatIP(uint32 ip, uint8 *out) {
  uint32 num_parts = 4;
  do {
    uint32 part = ip >> 24;
    ip <<= 8;
    if (part >= 100) {
      out[0] = part / 100 + '0';
      out[1] = part / 10 % 10 + '0';
      out[2] = part % 10 + '0';
      out[3] = '.';
      out += 4;
    } else {
      if (part >= 10) {
        *out++ = part / 10 % 10 + '0';
        part %= 10;
      }
      *out = part + '0';
      out[1] = '.';
      out += 2;
    }
  } while (--num_parts);
  return out - 1;
}

// --- the dictionary expansion (NZ_TextTransforms.cpp 634-742) -----------------
static uint32 TransformText_1_Dictionary(const uint8 *in, uint in_size, uint8 *out, uint32 allocated) {
  // The reference never checks its output; on corrupt input the expansion runs past
  // the caller's buffer (ASan heap WRITE, fuzz 2026-09-03). Every write below is
  // guarded against `out_end`; an overflow returns 0 (the chunk is declined).
  // Callers hand a buffer with >= 64 bytes of slack past `allocated` (the dict copy
  // writes 8/16-byte groups and the trailing ' ' is written then dropped), so the
  // guards check the LOGICAL length against `allocated` plus that slack.
  uint8 *out_org = out;
  uint8 *const out_end = out + allocated + 40;
  if (in_size <= 1 || in[in_size - 1] != ' ')
    return 0;

  uint32 recent_ip[20];
  for (size_t i = 0; i != 20; i++)
    recent_ip[i] = (uint32)i;

  const CharDictBigData& dict = GetCharDictBig();
  uint8 case_mode = 0;
  const uint8 *in_end = in + in_size;
  while (in < in_end) {
    uint32 b = *in++, c = 0;
    if (b == 127) {
      c = *in++;
      if (c != 32) {
        if ((kCharacterTraits_0[c] & 0x20) && c <= 117) {
          uint32 ip;
          if (c == 97) {
            if (in_end - in < 4)
              break;
            ip = (in[3] | ((in[2] | (((in[0] << 8) | in[1]) << 8)) << 8)) + 0x1000000;
            in += 4;
            for (size_t i = 19; i != 0; i--)
              recent_ip[i] = recent_ip[i - 1];
            recent_ip[0] = ip;
          } else {
            size_t i = c - 98;
            ip = recent_ip[i];
            if (i) {
              do {
                recent_ip[i] = recent_ip[i - 1];
              } while (--i);
              recent_ip[0] = ip;
            }
          }
          if (in >= in_end)
            break;
          out = FormatIP(ip, out);
          c = *in++;
        }
        case_mode = 0;
        goto output_next_char;
      }
      b = *in++;
      if (b == 127) {
        if (*in++ != 32)
          break;
        b = *in++;
        case_mode = 2;
      } else {
        case_mode = 1;
      }
    } else {
      case_mode = 0;
    }
    if (b > 127) {
      c = *in++;
      // Reference scratch is buf[6+6+2+2+1]; CopyDictEntWithCase reads it 16 bytes at
      // a time (((uint32*)wp)[0..3]) which runs a few bytes past that for longer words
      // — benign at -O2 but UB the -O3 build miscompiles. Pad the scratch so every
      // 16-byte block read stays in-bounds (the extra bytes are never output).
      uint8 buf[32], *wp = buf + 6 + 6 + 2;
      uint32 dict_index;
      if (c > 127) {
        dict_index = c ^ (b << 7) ^ 0x7f7f;
        c = *in++;
        wp = InsertLongDict(wp, dict_index, dict);
      } else {
        wp = InsertMidDict(wp, b - 128);
      }
      size_t wl = buf + 6 + 6 + 2 - wp;
      if (out_end - out < 16 + 16) return 0;     // CopyDictEntWithCase writes up to 16 bytes past out-wl
      out += wl;
      CopyDictEntWithCase(out - wl, wp, (uint32)wl, case_mode);
    } else {
      uint32 dict32 = kCharacterDictUltrasmall[b];
      if (dict32 == 0 || (kCharacterTraits_0[c = *in] & 1)) {
        c = b;
        if (case_mode != 0)
          c ^= 32 * (kCharacterTraits_0[b] & 1);
      } else {
        in++;
        if (out_end - out < 4) return 0;
        St32(out, dict32);
        uint8 *old_out = out;
        out += (dict32 >> 24);
        if (case_mode != 0) {
          *old_out++ ^= 0x20;
          if (case_mode == 2) {
            while (old_out != out)
              *old_out++ ^= 0x20;
          }
        }
      }
    }
  output_next_char:
    if (out >= out_end) return 0;
    *out++ = c;
    if (kCharacterTraits_1[c]) {
      if (in >= in_end)
        break;
      for (;;) {
        c = *in++;
        if (out >= out_end) return 0;
        *out++ = c;
        if (!kCharacterTraits_1[c])
          break;
        if (case_mode == 2)
          out[-1] = c ^ (32 * (kCharacterTraits_0[c] & 1));
      }
    }
  }
  if (in > in_end || out[-1] != ' ')
    return 0;
  return (uint32)(out - 1 - out_org);
}

}  // namespace

std::uint32_t NzCdDict(const std::uint8_t* in, std::uint32_t in_size,
                       std::uint8_t* out, std::uint32_t out_cap, bool reorder_ascii) {
  // The transform PEEKS the next byte past the final literal (when it is in the
  // ultra-small dict) without bounding `in`. The binary's input buffer is zero-padded
  // there, so the working copy must carry a zero guard to reproduce that byte exactly
  // (a tight copy would expose heap garbage and the dict would mis-terminate -> 0).
  // The copy is also where the optional kReorderAscii pre-pass rewrites the input.
  // It does not bound-check `out` either, so callers size `out` with slack.
  std::vector<std::uint8_t> work(static_cast<std::size_t>(in_size) + 64, 0);
  std::memcpy(work.data(), in, in_size);
  if (reorder_ascii) {
    for (std::uint32_t i = 0; i < in_size; ++i)
      work[i] = kReorderAscii[work[i]];
  }
  return TransformText_1_Dictionary(work.data(), in_size, out, out_cap);
}

}  // namespace cd
}  // namespace nzr

// ---- shared with the compressor (nz_lzhd_text.cpp) ----
const unsigned char* nzr::cd::NzCdCharacterTraits0() { return kCharacterTraits_0; }
const unsigned char* nzr::cd::NzCdReorderAscii() { return kReorderAscii; }
// FUN_080b7020: the two per-byte tables of the dictionary's two-letter bucket
// hash -- 27 * (c - 0x60) for a lower-case first letter, c - 0x60 for a
// lower-case second letter, 0 otherwise.
std::uint32_t nzr::cd::NzCdDictBucketIndex(unsigned char c_e60, unsigned char c_a60) {
    const bool le = (kCharacterTraits_0[c_e60] & 0x20u) != 0u, la = (kCharacterTraits_0[c_a60] & 0x20u) != 0u;
    return (le ? static_cast<std::uint32_t>(c_e60) - 0x60u : 0u) + (la ? 27u * (static_cast<std::uint32_t>(c_a60) - 0x60u) : 0u);
}
// FUN_080b7680's cumulative bucket table (DAT_08189880), rebuilt from the word
// list: entry i = words in buckets below i + ..., shifted one up as the original
// memcpy does, so entry[i+1] - entry[i] is bucket i's size.
const std::uint16_t* nzr::cd::NzCdDictBucketStarts() {
    // Built once and thread-safe (a C++11 function-local static): the workers
    // of a parallel `a` reach this concurrently, and a plain `static bool` let a
    // second thread read the table while the first was still writing it.
    static const struct Holder {
        std::uint16_t table[0x2dc];
        Holder() : table{} {
        const CharDictBigData& dict = GetCharDictBig();
        std::uint16_t counts[0x2dc]; std::memset(counts, 0, sizeof(counts));
        for (int i = 0; i < 16384; ++i) {
            const std::uint32_t c0 = (dict.initial[i] >> 8) & 0xffu, c1 = dict.initial[i] & 0xffu;
            const std::uint32_t b = NzCdDictBucketIndex(static_cast<unsigned char>(c1), static_cast<unsigned char>(c0)) + 1u;
            if (b < 0x2dc) ++counts[b];
        }
        std::uint32_t acc = 0;
        for (int i = 0; i < 0x2da; ++i) { table[i] = static_cast<std::uint16_t>(acc); acc += counts[i]; }
        table[0x2da] = static_cast<std::uint16_t>(acc);
        // the original writes cumulative[i] for i < 0x2da then shifts the array by
        // one short -- ALL of it, 0x2da entries. Stopping at 0x2d9 left the last
        // entry unshifted, and the lookup reads `ends[bucket + 1]` as the end of
        // the range: the LAST bucket (728, a word whose last two letters are
        // `zz`) then got lo == hi and its single word was unreachable. `jazz`
        // came out as four literal bytes where the original codes it in two.
        for (int i = 0; i < 0x2da; ++i) table[i] = table[i + 1];
        }
    } holder;
    return holder.table;
}
void nzr::cd::NzCdDictRefArrays(NzCdDictRef* r) {
    const CharDictBigData& dict = GetCharDictBig();
    r->big_initial = dict.initial; r->big_lo = dict.lo; r->big_hi = dict.hi;
    r->mid_initial = kCharDictMid_Initial; r->mid = kCharDictMid; r->ultrasmall = kCharacterDictUltrasmall;
}
