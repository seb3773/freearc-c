/* mcm1_rules.h - shared MCM1 v1 container rules (C and C++).
 *
 * Single source of truth for the mode, memory level, profile and filter
 * encoding rules used by the encoder, the decoder and verify_harness.c.
 */
#ifndef MCM1_RULES_H
#define MCM1_RULES_H

#include <stdint.h>

#define MCM1_MAGIC "MCM1"
#define MCM1_IO_QUANTUM 262144u
#define MCM1_VERSION 1
#define MCM1_HEADER_SIZE 12
#define MCM1_RECORD_SIZE 20

#define MCM1_REC_RAW 0x00
#define MCM1_REC_MCM 0x01
#define MCM1_REC_END 0xFF

#define MCM1_MODE_T 0
#define MCM1_MODE_F 1
#define MCM1_MODE_M 2
#define MCM1_MODE_H 3
#define MCM1_MODE_X 4
#define MCM1_MODE_S 5
#define MCM1_MODE_COUNT 6
#define MCM1_MEM_LEVEL_MAX 10

#define MCM1_PROF_NONE 0
#define MCM1_PROF_TEXT 1
#define MCM1_PROF_BINARY 2
#define MCM1_PROF_SIMPLE 3

#define MCM1_FILT_NONE 0
#define MCM1_FILT_X86 1
#define MCM1_FILT_DICT 2
#define MCM1_FILT_INVALID 3

#define MCM1_FILTERS_LZP_MASK 0x01u
#define MCM1_FILTERS_TYPE_SHIFT 1
#define MCM1_FILTERS_TYPE_MASK 0x06u
#define MCM1_FILTERS_PROFILE_SHIFT 3
#define MCM1_FILTERS_PROFILE_MASK 0x18u
#define MCM1_FILTERS_RESERVED_MASK 0xE0u

static inline int mcm1_mode_valid(int mode) {
  return mode >= MCM1_MODE_T && mode < MCM1_MODE_COUNT;
}

static inline int mcm1_mem_valid(int mem_level) {
  return mem_level >= 0 && mem_level <= MCM1_MEM_LEVEL_MAX;
}

static inline unsigned char mcm1_make_filters(int pcode, int ftype, int lzp) {
  return (unsigned char)((lzp ? 1u : 0u) |
                         ((unsigned int)ftype << MCM1_FILTERS_TYPE_SHIFT) |
                         ((unsigned int)pcode << MCM1_FILTERS_PROFILE_SHIFT));
}

static inline int mcm1_filters_valid(int mode, unsigned char fbits) {
  if ((fbits & MCM1_FILTERS_RESERVED_MASK) != 0) return 0;
  const int ftype = (fbits >> MCM1_FILTERS_TYPE_SHIFT) & 3;
  const int pcode = (fbits >> MCM1_FILTERS_PROFILE_SHIFT) & 3;
  const int combo_ok =
      (pcode == MCM1_PROF_TEXT &&
       (ftype == MCM1_FILT_NONE || ftype == MCM1_FILT_DICT)) ||
      (pcode == MCM1_PROF_BINARY &&
       (ftype == MCM1_FILT_NONE || ftype == MCM1_FILT_X86)) ||
      (pcode == MCM1_PROF_SIMPLE && ftype == MCM1_FILT_NONE);
  if (!combo_ok) return 0;
  if ((mode == MCM1_MODE_S) != (pcode == MCM1_PROF_SIMPLE)) return 0;
  return 1;
}

static inline int mcm1_subheader_valid(int mode, int mem_level,
                                       unsigned char fbits) {
  return mcm1_mode_valid(mode) && mcm1_mem_valid(mem_level) &&
         mcm1_filters_valid(mode, fbits);
}

/* Upper bound on the filtered byte stream for a chunk. Used by both the
 * encoder (buffer bound) and the decoder (anti-bomb bound). */
static inline uint64_t mcm1_max_filtered_len(uint64_t raw_len) {
  return 2ULL * raw_len + 65536ULL + 4096ULL;
}

/* Chooses the canonical profile/filter pair for a chunk. Mode s always uses
 * the simple profile and no filter; other modes use the text profile with
 * the dictionary filter or the binary profile with the E8E9 filter when
 * filt is enabled, and no filter when filt=0. */
static inline int mcm1_choose_filters(int mode, int is_text, int filt_enabled,
                                      int *pcode_out, int *ftype_out) {
  int pcode;
  int ftype;
  if (mode == MCM1_MODE_S) {
    pcode = MCM1_PROF_SIMPLE;
    ftype = MCM1_FILT_NONE;
  } else {
    pcode = is_text ? MCM1_PROF_TEXT : MCM1_PROF_BINARY;
    if (!filt_enabled) {
      ftype = MCM1_FILT_NONE;
    } else {
      ftype = is_text ? MCM1_FILT_DICT : MCM1_FILT_X86;
    }
  }
  if (!mcm1_filters_valid(mode, mcm1_make_filters(pcode, ftype, 0))) return 0;
  *pcode_out = pcode;
  *ftype_out = ftype;
  return 1;
}

#endif
