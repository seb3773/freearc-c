/* Encoder-only features for -nobitexact routing ($mm and $incomp). No decoder impact. */
#ifndef NBX_FEAT_H
#define NBX_FEAT_H

#include <stddef.h>

struct NbxFeat {
  int h0_q8;
  int hd1_q8;
  int hd2_q8;
  int hd3_q8;
  int hd4_q8;
  int hd8_q8;
  int ascii_pct;
  int incomp;
  int mm_chan;
  int mm_word;
  int mm_float;
};

void nbx_analyze(const unsigned char *b, size_t n, struct NbxFeat *out);

#endif

