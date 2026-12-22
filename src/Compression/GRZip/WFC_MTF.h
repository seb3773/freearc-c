/*-------------------------------------------------*/
/* GRZipII/libGRZip compressor           WFC_MTF.h */
/* MTF and WFC Common Tables                       */
/*-------------------------------------------------*/

/*--
  This file is a part of GRZipII and/or libGRZip, a program
  and library for lossless, block-sorting data compression.

  Copyright (C) 2002-2003 Grebnov Ilya. All rights reserved.

  This library is free software; you can redistribute it and/or
  modify it under the terms of the GNU Lesser General Public
  License as published by the Free Software Foundation; either
  version 2.1 of the License, or (at your option) any later version.

  This library is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
  Lesser General Public License for more details.

  Grebnov Ilya, Ivanovo, Russian Federation.
  Ilya.Grebnov@magicssoft.ru, http://magicssoft.ru/

  This program is based on (at least) the work of:
  Juergen Abel, Jon L. Bentley, Edgar Binder, 
  Charles Bloom, Mike Burrows, Andrey Cadach,
  Damien Debin, Sebastian Deorowicz, Peter Fenwick,
  Michael Schindler, Robert Sedgewick, Julian Seward,
  David Wheeler, Vadim Yoockin.

  For more information on these sources, see the manual.
--*/

#ifndef GRZip_WFC_MTF_Common_Tables_H
#define GRZip_WFC_MTF_Common_Tables_H

#include "libGRZip.h"

#define MaxByte    256

uint32 WFCMTF_Rank2GrNum[MaxByte] = {00,00,00,
 00,00,01,01,01,01,02,02,02,02,02,02,02,02,03,03,03,03,03,03,03,03,03,
 03,03,03,03,03,03,03,04,04,04,04,04,04,04,04,04,04,04,04,04,04,04,04,
 04,04,04,04,04,04,04,04,04,04,04,04,04,04,04,04,05,05,05,05,05,05,05,
 05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,
 05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,05,
 05,05,05,05,05,05,05,05,05,05,05,06,06,06,06,06,06,06,06,06,06,06,06,
 06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,
 06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,
 06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,
 06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,
 06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06,06};


uint32 WFCMTF_Rank2GrPos[MaxByte] = {
   0,  0,  0,  0,  1,  0,  1,  2,  3,  0,  1,  2,  3,  4,  5,  6,  7,  0,
   1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15,  0,  1,  2,
   3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
  21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31,  0,  1,  2,  3,  4,  5,  6,
   7,  8,  9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24,
  25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42,
  43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57, 58, 59, 60,
  61, 62, 63,  0,  1,  2,  3,  4,  5,  6,  7,  8,  9, 10, 11, 12, 13, 14,
  15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32,
  33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50,
  51, 52, 53, 54, 55, 56, 57, 58, 59, 60, 61, 62, 63, 64, 65, 66, 67, 68,
  69, 70, 71, 72, 73, 74, 75, 76, 77, 78, 79, 80, 81, 82, 83, 84, 85, 86,
  87, 88, 89, 90, 91, 92, 93, 94, 95, 96, 97, 98, 99,100,101,102,103,104,
 105,106,107,108,109,110,111,112,113,114,115,116,117,118,119,120,121,122,
 123,124,125,126};

uint32 WFCMTF_Rank2Mask[MaxByte] = {
   0,  0,  0,  1,  1,  2,  2,  2,  2,  4,  4,  4,  4,  4,  4,  4,  4,  8,
   8,  8,  8,  8,  8,  8,  8,  8,  8,  8,  8,  8,  8,  8,  8, 16, 16, 16,
  16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16,
  16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 16, 32, 32, 32, 32, 32, 32, 32,
  32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32,
  32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32,
  32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32,
  32, 32, 32, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64,
  64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64,
  64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64,
  64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64,
  64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64,
  64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64,
  64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64,
  64, 64, 64, 64};

uint32 WFCMTF_GrNum2GrBegin[7]={  3,  5,  9, 17, 33, 65,129};

uint32 WFCMTF_Log2RLESize[GRZ_Log2MaxBlockSize+1]={1, 2,
       4, 8, 16, 32, 64, 128, 256, 512, 1024, 2048, 4096, 8192, 16384,
       32768, 65536, 131072, 262144, 524288, 1048576, 2097152, 4194304};

#define GRZ_ARI_RENORM()                                     \
  while (Range < ARI_RangeTOP) {                             \
    if (__builtin_expect(Input >= InputEnd, 0)) goto bad_data; \
    ARICode = (ARICode << 8) | ARI_InTgtByte(); Range <<= 8; \
  }

/* Bit-exact L0 rank decode: 1 division instead of 2 and lazy bucket loads (rank 0 is ~70%). */
#define GRZ_ARI_DECODE_L0()                                                        \
  do {                                                                             \
    VCtx = &Model_L0_1[PredChar][0];                                               \
    UCtx = &Model_L0_2[4 * CtxL0 + (CtxRLE & 3)][0];                               \
    uint32 l0_tot = Model_L0_0[4] + UCtx[4] + VCtx[4];                             \
    uint32 l0_r   = Range / l0_tot;                                                \
    uint32 l0_f0  = Model_L0_0[0] + UCtx[0] + VCtx[0];                             \
    uint32 l0_c0  = l0_f0 * l0_r;                                                  \
    if (__builtin_expect(ARICode < l0_c0, 1)) {                                    \
      WFCMTF_Rank = 0;                                                             \
      Range = l0_c0;                                                               \
    } else {                                                                       \
      uint32 l0_f1 = Model_L0_0[1] + UCtx[1] + VCtx[1];                            \
      uint32 l0_c1 = l0_c0 + l0_f1 * l0_r;                                         \
      if (ARICode < l0_c1) {                                                       \
        WFCMTF_Rank = 1;                                                           \
        ARICode -= l0_c0;                                                          \
        Range = l0_f1 * l0_r;                                                      \
      } else {                                                                     \
        uint32 l0_f2 = Model_L0_0[2] + UCtx[2] + VCtx[2];                          \
        uint32 l0_c2 = l0_c1 + l0_f2 * l0_r;                                       \
        if (ARICode < l0_c2) {                                                     \
          WFCMTF_Rank = 2;                                                         \
          ARICode -= l0_c1;                                                        \
          Range = l0_f2 * l0_r;                                                    \
        } else {                                                                   \
          WFCMTF_Rank = 3;                                                         \
          ARICode -= l0_c2;                                                        \
          Range = (l0_tot - (l0_f0 + l0_f1 + l0_f2)) * l0_r;                       \
        }                                                                          \
      }                                                                            \
    }                                                                              \
    GRZ_ARI_RENORM();                                                              \
    Model_L0_0[WFCMTF_Rank] += 2; UCtx[WFCMTF_Rank] += 2; VCtx[WFCMTF_Rank] += 2;  \
    Model_L0_0[4] += 2; UCtx[4] += 2; VCtx[4] += 2;                                \
    Update_Model_L0();                                                             \
  } while (0)

/* Bit-exact binary decode for Model_MaxFreq = 2^Model_NumBits: division-free. */
#define GRZ_ARI_DECODE_BIT(prob_expr, on0, on1)                                    \
  do {                                                                             \
    uint32 ab_prob  = (uint32)(prob_expr);                                         \
    uint32 ab_r     = Range >> Model_NumBits;                                      \
    uint32 ab_bound = ab_prob * ab_r;                                              \
    if (ARICode < ab_bound) {                                                      \
      Range = ab_bound;                                                            \
      on0;                                                                         \
    } else {                                                                       \
      ARICode -= ab_bound;                                                         \
      Range = (Model_MaxFreq - ab_prob) * ab_r;                                    \
      on1;                                                                         \
    }                                                                              \
    GRZ_ARI_RENORM();                                                              \
  } while (0)

#undef MaxByte

#endif

/*-------------------------------------------------*/
/* End                                   WFC_MTF.h */
/*-------------------------------------------------*/
