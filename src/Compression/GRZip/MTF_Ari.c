#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif
/*-------------------------------------------------*/
/* GRZipII/libGRZip compressor           MTF_Ari.c */
/* RLE + MTF + Entropy Coder Functions             */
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
  grib@crazy.ru

  This program is based on (at least) the work of:
  Juergen Abel, Jon L. Bentley, Edgar Binder,
  Charles Bloom, Mike Burrows, Andrey Cadach,
  Damien Debin, Sebastian Deorowicz, Peter Fenwick,
  Michael Schindler, Robert Sedgewick, Julian Seward,
  David Wheeler, Vadim Yoockin.

  For more information on these sources, see the manual.
--*/

#include <stdlib.h>
#include "libGRZip.h"
#include "WFC_MTF.h"

#define ARI_MaxByte            256

#define ARI_RangeTOP           (1<<24)

#define ARI_OutTgtByte(B)      (*Output++=B)

#define Model_NumBits          11
#define Model_MaxFreq          (1<<Model_NumBits)

#define M_Log2RLE_Shift_0      6
#define M_Log2RLE_Shift_1      3
#define M_Log2RLE_Shift_2      6

#define M_L1_Shift_0           4
#define M_L1_Shift_1           6

#define M_L2_Shift             7

#define ModelL0_0MaxFreq       58
#define ModelL0_1MaxFreq       62
#define ModelL0_2MaxFreq       204

#define ARI_ShiftLow()                              \
{                                                   \
  if ((Low^0xFF000000)>0xFFFFFF)                    \
  {                                                 \
    ARI_OutTgtByte((uint8)(Cache+(Low>>32)));       \
    sint32 c = (sint32)(0xFF+(Low>>32));            \
    while (FFNum) ARI_OutTgtByte(c), FFNum--;       \
    Cache = (uint32)(Low)>>24;                      \
  } else FFNum++;                                   \
  Low = (uint32)(Low)<<8;                           \
}

#define UpdateVCtx_1(P,NumShiftBits)                \
{                                                   \
  VCtx[P]-=(VCtx[P]>>NumShiftBits);                 \
}

#define UpdateVCtx_0(P,NumShiftBits)                \
{                                                   \
  VCtx[P]+=((Model_MaxFreq-VCtx[P])>>NumShiftBits); \
}

#define UpdateUCtx_1(P,NumShiftBits)                \
{                                                   \
  UCtx[P]-=(UCtx[P]>>NumShiftBits);                 \
}

#define UpdateUCtx_0(P,NumShiftBits)                \
{                                                   \
  UCtx[P]+=((Model_MaxFreq-UCtx[P])>>NumShiftBits); \
}

#define Update_Model_L0()                           \
{                                                   \
  if (Model_L0_0[4]>ModelL0_0MaxFreq)               \
  {                                                 \
    sint32 Sum=(Model_L0_0[0]=(Model_L0_0[0]+1)>>1);\
    Sum+=(Model_L0_0[1]=(Model_L0_0[1]+1)>>1);      \
    Sum+=(Model_L0_0[2]=(Model_L0_0[2]+1)>>1);      \
    Sum+=(Model_L0_0[3]=(Model_L0_0[3]+1)>>1);      \
    Model_L0_0[4]=Sum;                              \
  }                                                 \
  if (VCtx[4]>ModelL0_1MaxFreq)                     \
  {                                                 \
    sint32 Sum=(VCtx[0]>>=1);                       \
    Sum+=(VCtx[1]>>=1);Sum+=(VCtx[2]>>=1);          \
    Sum+=(VCtx[3]>>=1);VCtx[4]=Sum;                 \
  }                                                 \
  if (UCtx[4]>ModelL0_2MaxFreq)                     \
  {                                                 \
    sint32 Sum=(UCtx[0]>>=1);                       \
    Sum+=(UCtx[1]>>=1);Sum+=(UCtx[2]>>=1);          \
    Sum+=(UCtx[3]>>=1);UCtx[4]=Sum;                 \
  }                                                 \
}                                                   \

#define Init_Models()                               \
  uint32  MTF_List[ARI_MaxByte];                    \
                                                    \
  uint32  Model_L0_0[5];                            \
  uint32  Model_L0_1[ARI_MaxByte][5];               \
  uint32  Model_L0_2[4*ARI_MaxByte][5];             \
                                                    \
  uint32  Model_L1_0[8];                            \
  uint32  Model_L1_1[8][8];                         \
                                                    \
  uint32  Model_L2_0[8][128];                       \
                                                    \
  uint32  Model_Log2RLE_0[64][GRZ_Log2MaxBlockSize+1];\
  uint32  Model_Log2RLE_2[GRZ_Log2MaxBlockSize+1][GRZ_Log2MaxBlockSize+1];\
                                                    \
  uint32* Model_Log2RLE_1;                          \
                                                    \
  GRZipWorkSlot * rle1_slot=GRZ_SLOT_PTR(rle1_buf); \
  size_t rle1_bytes=(size_t)ARI_MaxByte*(GRZ_Log2MaxBlockSize+1)*sizeof(uint32);\
  Model_Log2RLE_1=(uint32*)grz_slot_acquire(rle1_slot,rle1_bytes,false);\
  if (Model_Log2RLE_1==NULL) return (GRZ_NOT_ENOUGH_MEMORY);\
                                                    \
  sint32 i,j,CtxRLE=0,CtxL0=0,CtxL1=0,CtxL2;        \
                                                    \
  for (i=0;i<ARI_MaxByte;i++) MTF_List[i]=i;        \
                                                    \
  Model_L0_0[0]=Model_L0_0[1]=1;                    \
  Model_L0_0[2]=Model_L0_0[3]=1;                    \
  Model_L0_0[4]=4;                                  \
                                                    \
  Model_L1_0[0]=Model_L1_0[1]=Model_MaxFreq>>1;     \
  Model_L1_0[2]=Model_L1_0[3]=Model_MaxFreq>>1;     \
  Model_L1_0[4]=Model_L1_0[5]=Model_MaxFreq>>1;     \
  Model_L1_0[6]=Model_L1_0[7]=Model_MaxFreq>>1;     \
                                                    \
  memset(Model_L0_1,0,5*ARI_MaxByte*sizeof(uint32));\
  memset(Model_L0_2,0,4*5*ARI_MaxByte*sizeof(uint32));\
                                                    \
  for (i=0;i<8;i++)                                 \
    for (j=0;j<128;j++)                             \
      Model_L2_0[i][j]=Model_MaxFreq>>1;            \
                                                    \
  for (i=0;i<7;i++)                                 \
  {                                                 \
    Model_L1_1[i][0]=Model_L1_1[i][1]=Model_MaxFreq>>1;\
    Model_L1_1[i][2]=Model_L1_1[i][3]=Model_MaxFreq>>1;\
    Model_L1_1[i][4]=Model_L1_1[i][5]=Model_MaxFreq>>1;\
    Model_L1_1[i][6]=Model_L1_1[i][7]=Model_MaxFreq>>1;\
  }                                                 \
                                                    \
  for (j=0;j<64;j++)                                \
    for (i=0;i<=GRZ_Log2MaxBlockSize;i++)           \
      Model_Log2RLE_0[j][i]=Model_MaxFreq>>1;       \
                                                    \
  for (j=0;j<=GRZ_Log2MaxBlockSize;j++)             \
    for (i=0;i<=GRZ_Log2MaxBlockSize;i++)           \
      Model_Log2RLE_2[j][i]=Model_MaxFreq>>1;       \
                                                    \
  uint32* VCtx;                                     \
  uint32* UCtx;                                     \
                                                    \
  for (UCtx=Model_Log2RLE_1,i=0;i<ARI_MaxByte;i++)  \
    for (j=0;j<=GRZ_Log2MaxBlockSize;j++)           \
      *UCtx++=Model_MaxFreq>>1;                     \


#ifndef FREEARC_DECOMPRESS_ONLY

sint32 GRZip_MTF_Ari_Encode(uint8* Input,sint32 Size,uint8* Output)
{
  if (Size < 24) return GRZ_NOT_COMPRESSIBLE;
  uint8 * InputEnd=Input+Size;
  uint8 * OutputEnd=Output+Size-24;

  sint64 Low=0;
  uint32 FFNum=0;
  uint32 Cache=0;
  uint32 Range=(uint32)(-1);

#define ARI_Encode(TFreq,TCumFreq,TTotFreq)                \
{                                                          \
  sint32 AFreq=TFreq;                                      \
  sint32 ACumFreq=TCumFreq;                                \
  sint32 ATotFreq=TTotFreq;                                \
  Low+=ACumFreq*(Range/=ATotFreq);                         \
  Range*=AFreq;                                            \
  while(Range<ARI_RangeTOP) {ARI_ShiftLow();Range<<=8;}    \
}                                                          \

/* PERF: ARI_Encode_1/_0(V) + UpdateVCtx_1/_0 without branches (unpredictable bit),
   identical arithmetic: Model_MaxFreq = 2^Model_NumBits; bit=1: -(V>>S) == ((2^S-1)-V)>>S
   (arithmetic shift). */
#define ARI_EncodeBit_BL(V,Bit,S)                                          \
{                                                                          \
  uint32 wfcM_=0u-(uint32)(Bit);                                              \
  uint32 wfcF_=(V);                                                           \
  uint32 wfcR_=Range>>Model_NumBits;                                          \
  Low+=(uint32)((wfcF_*wfcR_)&wfcM_);                                               \
  Range=(wfcF_^((wfcF_^(Model_MaxFreq-wfcF_))&wfcM_))*wfcR_;                              \
  while(Range<ARI_RangeTOP) {ARI_ShiftLow();Range<<=8;}                    \
  (V)=wfcF_+(uint32)((sint32)((Model_MaxFreq-(wfcM_&(Model_MaxFreq-((1u<<(S))-1))))-wfcF_)>>(S)); \
}

#define ARI_Encode_0(FFreq0)                               \
{                                                          \
  sint32 FTFreq0=FFreq0;                                   \
  ARI_Encode(FTFreq0,0,Model_MaxFreq)                      \
}                                                          \

#define ARI_Encode_1(FFreq0)                               \
{                                                          \
  sint32 FTFreq0=FFreq0;                                   \
  ARI_Encode(Model_MaxFreq-FTFreq0,FTFreq0,Model_MaxFreq)  \
}                                                          \

  Init_Models();

#if defined(__SSE2__) || defined(__aarch64__) || defined(_M_ARM64)
  /* PERF: MTF list in bytes (aligned, 16-byte guard prefix): rank found by
     SIMD eq search, shift using 16-byte blocks (loadu at -1) from top to bottom.
     Same list, same rank as scalar MTF_List/MTF_Pos implementation. */
  uint8 MTFL_Buf[16+ARI_MaxByte] __attribute__((aligned(16)));
  uint8* MTFL=MTFL_Buf+16;
  for (i=0; i<ARI_MaxByte; i++) MTFL[i] = (uint8)i;
#else
  uint8 MTF_Pos[ARI_MaxByte];
  for (i=0; i<ARI_MaxByte; i++) MTF_Pos[i] = (uint8)i;
#endif

  uint32 Mask,Log2RunSize,RunSize,WFCMTF_Rank,PredChar,Char=0;

  while (Input<InputEnd)
  {

    if (Output>=OutputEnd)
    {
      grz_slot_release(rle1_slot,Model_Log2RLE_1,rle1_bytes,false);
      return (GRZ_NOT_COMPRESSIBLE);
    }

    PredChar=Char; Char=*Input++;

    RunSize=1;
    while ((Input<InputEnd)&&(*Input==Char)) RunSize++,Input++;

#if defined(__SSE2__)
    {
      const __m128i vc=_mm_set1_epi8((char)Char);
      uint32 k=0, m;
      while (!(m=(uint32)_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_load_si128((const __m128i*)(MTFL+k)),vc)))) k+=16;
      WFCMTF_Rank = k + (uint32)__builtin_ctz(m);
      if (WFCMTF_Rank)
      {
        MTFL[-1]=(uint8)Char;
        const __m128i iota=_mm_setr_epi8(0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15);
        sint32 kk=(sint32)(WFCMTF_Rank&~15u);
        __m128i msk=_mm_cmplt_epi8(iota,_mm_set1_epi8((char)(WFCMTF_Rank-kk+1)));
        __m128i nw=_mm_loadu_si128((const __m128i*)(MTFL+kk-1));
        __m128i od=_mm_load_si128((const __m128i*)(MTFL+kk));
        _mm_store_si128((__m128i*)(MTFL+kk),_mm_or_si128(_mm_and_si128(msk,nw),_mm_andnot_si128(msk,od)));
        for (kk-=16; kk>=0; kk-=16)
          _mm_store_si128((__m128i*)(MTFL+kk),_mm_loadu_si128((const __m128i*)(MTFL+kk-1)));
      }
    }
#elif defined(__aarch64__) || defined(_M_ARM64)
    {
      const uint8x16_t vc=vdupq_n_u8((uint8_t)Char);
      uint32 k=0;
      uint64_t lo=0, hi=0;
      for (;; k+=16) {
        uint64x2_t eq64=vreinterpretq_u64_u8(vceqq_u8(vld1q_u8(MTFL+k),vc));
        lo=vgetq_lane_u64(eq64,0);
        hi=vgetq_lane_u64(eq64,1);
        if (lo|hi) break;
      }
      WFCMTF_Rank = k + (lo ? (uint32)(__builtin_ctzll(lo)>>3) : (8u+(uint32)(__builtin_ctzll(hi)>>3)));
      if (WFCMTF_Rank)
      {
        static const int8_t kIota[16]={0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15};
        MTFL[-1]=(uint8)Char;
        const int8x16_t iota=vld1q_s8(kIota);
        sint32 kk=(sint32)(WFCMTF_Rank&~15u);
        uint8x16_t msk=vcltq_s8(iota,vdupq_n_s8((int8_t)(WFCMTF_Rank-kk+1)));
        uint8x16_t nw=vld1q_u8(MTFL+kk-1);
        uint8x16_t od=vld1q_u8(MTFL+kk);
        vst1q_u8(MTFL+kk,vbslq_u8(msk,nw,od));
        for (kk-=16; kk>=0; kk-=16)
          vst1q_u8(MTFL+kk,vld1q_u8(MTFL+kk-1));
      }
    }
#else
    WFCMTF_Rank = MTF_Pos[Char];

    if (WFCMTF_Rank)
    {
      sint32 Tmp = WFCMTF_Rank;
      do {
        MTF_Pos[MTF_List[Tmp] = MTF_List[Tmp-1]] = (uint8)Tmp;
      } while (--Tmp);
      MTF_List[0] = Char;
      MTF_Pos[Char] = 0;
    }
#endif

    WFCMTF_Rank=(WFCMTF_Rank-1)&0xFF;

    VCtx=&Model_L0_1[PredChar][0]; UCtx=&Model_L0_2[4*CtxL0+(CtxRLE&3)][0];

    if (WFCMTF_Rank<3)
     {
       uint32 Tmp,Cum=0;
       for (Tmp=0;Tmp<WFCMTF_Rank;Tmp++) Cum+=UCtx[Tmp]+VCtx[Tmp]+Model_L0_0[Tmp];
       ARI_Encode(Model_L0_0[WFCMTF_Rank]+UCtx[WFCMTF_Rank]+VCtx[WFCMTF_Rank],Cum,
                  Model_L0_0[4]+UCtx[4]+VCtx[4]);

       Model_L0_0[WFCMTF_Rank]+=2;UCtx[WFCMTF_Rank]+=2;VCtx[WFCMTF_Rank]+=2;
       Model_L0_0[4]+=2;UCtx[4]+=2;VCtx[4]+=2;
       Update_Model_L0();
     }
    else
     {
       uint32 Cum=Model_L0_0[4]+UCtx[4]+VCtx[4]-Model_L0_0[3]-UCtx[3]-VCtx[3];
       ARI_Encode(Model_L0_0[3]+UCtx[3]+VCtx[3],Cum,
                  Model_L0_0[4]+UCtx[4]+VCtx[4]);

       Model_L0_0[3]+=2;UCtx[3]+=2;VCtx[3]+=2;
       Model_L0_0[4]+=2;UCtx[4]+=2;VCtx[4]+=2;
       Update_Model_L0();

       sint32 Mask,GrNum,GrPos;

       GrNum=WFCMTF_Rank2GrNum[WFCMTF_Rank];
       GrPos=WFCMTF_Rank2GrPos[WFCMTF_Rank]; Mask=WFCMTF_Rank2Mask[WFCMTF_Rank];

       VCtx=Model_L1_0; UCtx=&Model_L1_1[CtxL1][0]; CtxL1=GrNum;

       for (i=0;i<GrNum;i++)
       {
         ARI_Encode_1((VCtx[0]+UCtx[0])>>1);
         UpdateVCtx_1(0,M_L1_Shift_0); UpdateUCtx_1(0,M_L1_Shift_1);
         VCtx++;UCtx++;
       }

       if (GrNum!=6)
       {
         ARI_Encode_0((VCtx[0]+UCtx[0])>>1);
         UpdateVCtx_0(0,M_L1_Shift_0); UpdateUCtx_0(0,M_L1_Shift_1);
       }

       VCtx=&Model_L2_0[GrNum][0];

       for (CtxL2=1,i=0;i<=GrNum;i++,Mask>>=1)
          {
            uint32 wfcB_=(GrPos&Mask)!=0;
            ARI_EncodeBit_BL(VCtx[CtxL2],wfcB_,M_L2_Shift);
            CtxL2=(CtxL2<<1)|wfcB_;
          }
     }

    if (WFCMTF_Rank>3) WFCMTF_Rank=3;
    CtxL0=((CtxL0<<2)|WFCMTF_Rank)&0xFF;

    sint32 Tmp=RunSize;

    if (Tmp==1) Log2RunSize=0;
    else
     {
       Log2RunSize=1;Mask=1;
       while (1)
       {
         if ((Tmp>>=1)==1) break;
         Log2RunSize++;Mask<<=1;
       }
     }

    VCtx=&Model_Log2RLE_0[CtxRLE+16*WFCMTF_Rank][0];
    UCtx=Model_Log2RLE_1+Char*(GRZ_Log2MaxBlockSize+1);

    for (i=0;i<Log2RunSize;i++)
    {
      ARI_Encode_1((VCtx[0]+UCtx[0])>>1);
      UpdateVCtx_1(0,M_Log2RLE_Shift_0); UpdateUCtx_1(0,M_Log2RLE_Shift_1);
      VCtx++;UCtx++;
    }

    ARI_Encode_0((VCtx[0]+UCtx[0])>>1);
    UpdateVCtx_0(0,M_Log2RLE_Shift_0); UpdateUCtx_0(0,M_Log2RLE_Shift_1);

    if (Log2RunSize<2)
      CtxRLE=(CtxRLE<<1)&0xF;
    else
      CtxRLE=((CtxRLE<<1)|1)&0xF;

    VCtx=&Model_Log2RLE_2[Log2RunSize][0];

    for (i=0;i<Log2RunSize;i++,Mask>>=1,VCtx++)
      ARI_EncodeBit_BL(VCtx[0],(RunSize&Mask)!=0,M_Log2RLE_Shift_2);
  }

  VCtx=&Model_L0_1[Char][0]; UCtx=&Model_L0_2[4*CtxL0+(CtxRLE&3)][0];
  uint32 Cum=Model_L0_0[4]+UCtx[4]+VCtx[4]-Model_L0_0[3]-UCtx[3]-VCtx[3];
  ARI_Encode(Model_L0_0[3]+UCtx[3]+VCtx[3],Cum,
             Model_L0_0[4]+UCtx[4]+VCtx[4]);

  Model_L0_0[3]+=2;UCtx[3]+=2;VCtx[3]+=2;
  Model_L0_0[4]+=2;UCtx[4]+=2;VCtx[4]+=2;
  Update_Model_L0();

  VCtx=Model_L1_0; UCtx=&Model_L1_1[CtxL1][0];

  for (i=0;i<6;i++)
  {
    ARI_Encode_1((VCtx[0]+UCtx[0])>>1);
    UpdateVCtx_1(0,M_L1_Shift_0); UpdateUCtx_1(0,M_L1_Shift_1);
    VCtx++;UCtx++;
  }

  VCtx=&Model_L2_0[6][0];

  for (Mask=64,CtxL2=1,i=0;i<=6;i++,Mask>>=1)
  {
    ARI_Encode_1(VCtx[CtxL2]);
    UpdateVCtx_1(CtxL2,M_L2_Shift);
    CtxL2=(CtxL2<<1)|1;
  }

  grz_slot_release(rle1_slot,Model_Log2RLE_1,rle1_bytes,false);
  Low+=(Range>>=1); ARI_ShiftLow(); ARI_ShiftLow();
  ARI_ShiftLow(); ARI_ShiftLow(); ARI_ShiftLow();
  return (Output+Size-OutputEnd-24);
}

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)

#undef ARI_OutTgtByte
#undef ARI_ShiftLow
#undef ARI_Encode
#undef ARI_Encode_0
#undef ARI_Encode_1
#undef ARI_EncodeBit_BL

#define ARI_InTgtByte()      (*Input++)
#define ARI_GetFreq(TotFreq) (ARICode/(Range/=(TotFreq)))

sint32 GRZip_MTF_Ari_Decode(uint8* Input,uint32 InSize,uint32 OutCap,uint8* Output)
{
  if (OutCap == 0) return GRZ_CRC_ERROR;
  if (__builtin_expect(InSize < 5, 0)) return GRZ_CRC_ERROR;
  uint8* InputEnd=Input+(size_t)InSize;
  uint8* SOutput=Output;
  uint8* OutputEnd=SOutput+OutCap;

  uint32 FFNum=0;
  uint32 Cache=0;
  uint32 ARICode=0;
  uint32 Range=(uint32)(-1);

#define ARI_Decode(TFreq,TCumFreq,TTotFreq)                \
{                                                          \
  uint32 AFreq=TFreq;                                      \
  uint32 ACumFreq=TCumFreq;                                \
  uint32 ATotFreq=TTotFreq;                                \
  ARICode-=ACumFreq*Range;                                 \
  Range*=AFreq;                                            \
  while(Range<ARI_RangeTOP)                                \
    {if (__builtin_expect(Input>=InputEnd, 0)) goto bad_data; \
     ARICode=(ARICode<<8)|ARI_InTgtByte();Range<<=8;}      \
}                                                          \

#define ARI_Decode_0(FFreq0)                               \
{                                                          \
  uint32 FAFreq=FFreq0;                                    \
  ARI_Decode(FAFreq,0,Model_MaxFreq);                      \
}                                                          \

#define ARI_Decode_1(FFreq0)                               \
{                                                          \
  uint32 FAFreq=FFreq0;                                    \
  ARI_Decode(Model_MaxFreq-FAFreq,FAFreq,Model_MaxFreq);   \
}                                                          \

  ARICode|=ARI_InTgtByte();ARICode<<=8;
  ARICode|=ARI_InTgtByte();ARICode<<=8;
  ARICode|=ARI_InTgtByte();ARICode<<=8;
  ARICode|=ARI_InTgtByte();ARICode<<=8;
  ARICode|=ARI_InTgtByte();

  Init_Models();

  uint32 Mask,Log2RunSize,RunSize,WFCMTF_Rank,PredChar,Char=0;

  while (1)
  {
    PredChar=Char;

    GRZ_ARI_DECODE_L0();

    if (WFCMTF_Rank==3)
    {

      VCtx=Model_L1_0; UCtx=&Model_L1_1[CtxL1][0];

      sint32 GrNum,GrPos=0;

      GrNum=0;

      while (GrNum!=6)
      {
        sint32 l1_hit = 0;
        GRZ_ARI_DECODE_BIT((VCtx[0]+UCtx[0])>>1,
          { UpdateVCtx_0(0,M_L1_Shift_0); UpdateUCtx_0(0,M_L1_Shift_1); l1_hit = 1; },
          { UpdateVCtx_1(0,M_L1_Shift_0); UpdateUCtx_1(0,M_L1_Shift_1); });
        if (l1_hit) break;
        VCtx++;UCtx++;
        GrNum++;
      }

      CtxL1=GrNum;

      VCtx=&Model_L2_0[GrNum][0];

      for (CtxL2=1,i=0;i<=GrNum;i++)
        GRZ_ARI_DECODE_BIT(VCtx[CtxL2],
          { UpdateVCtx_0(CtxL2,M_L2_Shift); CtxL2<<=1; GrPos<<=1; },
          { UpdateVCtx_1(CtxL2,M_L2_Shift); CtxL2=(CtxL2<<1)|1; GrPos=(GrPos<<1)|1; });
      if ((GrNum==6)&&(GrPos==127)) break;

      WFCMTF_Rank=WFCMTF_GrNum2GrBegin[GrNum]+GrPos;

    }

    WFCMTF_Rank=(WFCMTF_Rank+1)&0xFF;

    Char=MTF_List[WFCMTF_Rank];
    if (WFCMTF_Rank)
    {
      sint32 Tmp=WFCMTF_Rank;
      do MTF_List[Tmp]=MTF_List[Tmp-1]; while (--Tmp);
      MTF_List[0]=Char;
    }

    WFCMTF_Rank=(WFCMTF_Rank-1)&0xFF;

    if (WFCMTF_Rank>3) WFCMTF_Rank=3;
    CtxL0=((CtxL0<<2)|WFCMTF_Rank)&0xFF;

    VCtx=&Model_Log2RLE_0[CtxRLE+16*WFCMTF_Rank][0];
    UCtx=Model_Log2RLE_1+Char*(GRZ_Log2MaxBlockSize+1);

    Log2RunSize=0;

    while (1)
    {
      sint32 rle_hit = 0;
      GRZ_ARI_DECODE_BIT((VCtx[0]+UCtx[0])>>1,
        { UpdateVCtx_0(0,M_Log2RLE_Shift_0); UpdateUCtx_0(0,M_Log2RLE_Shift_1); rle_hit = 1; },
        { UpdateVCtx_1(0,M_Log2RLE_Shift_0); UpdateUCtx_1(0,M_Log2RLE_Shift_1); });
      if (rle_hit) break;
      VCtx++;UCtx++;
      Log2RunSize++;
      if (__builtin_expect(Log2RunSize > GRZ_Log2MaxBlockSize, 0)) goto bad_data;
    }

    if (Log2RunSize<2)
      CtxRLE=(CtxRLE<<1)&0xF;
    else
      CtxRLE=((CtxRLE<<1)|1)&0xF;

    VCtx=&Model_Log2RLE_2[Log2RunSize][0];

    RunSize=0;

    for (i=0;i<Log2RunSize;i++,VCtx++)
      GRZ_ARI_DECODE_BIT(VCtx[0],
        { UpdateVCtx_0(0,M_Log2RLE_Shift_2); RunSize<<=1; },
        { UpdateVCtx_1(0,M_Log2RLE_Shift_2); RunSize=(RunSize<<1)|1; });
    RunSize+=WFCMTF_Log2RLESize[Log2RunSize];

    if (__builtin_expect((size_t)(OutputEnd - Output) < RunSize, 0)) goto bad_data;
    while (RunSize--) *Output++=Char;

  }
  grz_slot_release(rle1_slot,Model_Log2RLE_1,rle1_bytes,false);
  return (Output-SOutput);

bad_data:
  grz_slot_release(rle1_slot,Model_Log2RLE_1,rle1_bytes,false);
  return GRZ_CRC_ERROR;
}

#undef ARI_InTgtByte
#undef ARI_GetFreq
#undef ARI_Decode
#undef ARI_Decode_0
#undef ARI_Decode_1

#undef ARI_MaxByte
#undef ARI_RangeTOP
#undef Model_NumBits
#undef Model_MaxFreq
#undef M_Log2RLE_Shift_0
#undef M_Log2RLE_Shift_1
#undef M_Log2RLE_Shift_2
#undef M_L1_Shift_0
#undef M_L1_Shift_1
#undef M_L2_Shift
#undef ModelL0_0MaxFreq
#undef ModelL0_1MaxFreq
#undef ModelL0_2MaxFreq
#undef UpdateVCtx_0
#undef UpdateVCtx_1
#undef UpdateUCtx_0
#undef UpdateUCtx_1
#undef Update_Model_L0
#undef Init_Models

/*-------------------------------------------------*/
/* End                                   MTF_Ari.c */
/*-------------------------------------------------*/
