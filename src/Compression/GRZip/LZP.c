/*-------------------------------------------------*/
/* GRZipII/libGRZip compressor               LZP.c */
/* LZP Preprocessing Functions                     */
/*-------------------------------------------------*/

/*--
  This file is a part of GRZipII and/or libGRZip, a program
  and library for lossless, block-sorting data compression.

  Copyright (C) 2002-2004 Grebnov Ilya. All rights reserved.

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

  LZP memory use         : 2*BlockLen + [16-1024] Kb
  Reverse LZP memory use : 2*BlockLen + [16-1024] Kb

  For more information on these sources, see the manual.
--*/

#include <stdio.h>
#include "libGRZip.h"

#define LZP_MatchFlag    0xF2
#define LZP_RunFlag      0xF3
#define LZP_XorFlag      (uint8)(0xFF^LZP_RunFlag)

#define LZP_AllocHashTable()                                          \
  uint8 ** Contexts=(uint8 **)BigAlloc((LZP_HT_Size+1)*sizeof(uint8*));  \
  if (Contexts==NULL) return (GRZ_NOT_ENOUGH_MEMORY);                 \
  memset(Contexts,0,(LZP_HT_Size+1)*sizeof(uint8*));

#define LZP_FreeHashTable() BigFree(Contexts);

#ifndef FREEARC_DECOMPRESS_ONLY

sint32 GRZip_LZP_Encode(uint8 * Input,uint32 Size,uint8 * Output,uint32 LZP_MinMatchLen,uint32 LZP_HT_Size)
{
  LZP_AllocHashTable();

  uint8  * InputEnd=Input+Size;
  uint8  * OutputEnd=Output+Size-1;

  setvalue32(Output, value32(Input));

  uint32 Ctx=(Input[3]+(Input[2]<<8)+(Input[1]<<16)+(Input[0]<<24));

  Input+=4;
  Output+=4;

  while ((Input<InputEnd)&&(Output<OutputEnd))
  {
    uint32  HashIndex=((Ctx>>15)^Ctx^(Ctx>>3))&LZP_HT_Size;
    uint8 * Pointer=Contexts[HashIndex];
    Contexts[HashIndex]=Input;

    if (Pointer)
     {
       uint32  CommonLength=0;
       uint8 * Ptr=Input;
       if (Ptr + LZP_MinMatchLen <= InputEnd && Pointer + LZP_MinMatchLen <= InputEnd &&
           value32(Ptr+LZP_MinMatchLen-4) == value32(Pointer+LZP_MinMatchLen-4))  // а ­­пп Їа®ўҐаЄ 
         while (Ptr<InputEnd)
         {
           if (*Ptr++!=*Pointer++) break;
           CommonLength++;
         }
       if (CommonLength<LZP_MinMatchLen) CommonLength=0;
       if (CommonLength)
        {
          Input+=CommonLength;
          Ctx=(Input[-1]+(Input[-2]<<8)+(Input[-3]<<16)+(Input[-4]<<24));
          CommonLength=CommonLength-LZP_MinMatchLen+1;
          (*Output++)=LZP_MatchFlag;
          while (CommonLength>254)
          {
            (*Output++)=LZP_RunFlag;
            if (Output>=OutputEnd)
             {
               LZP_FreeHashTable();
               return (GRZ_NOT_COMPRESSIBLE);
             }
            CommonLength-=255;
          }
          (*Output++)=((uint8)(CommonLength^LZP_XorFlag));
        }
       else
        {
          uint8 Ch=((*Output++)=(*Input++));
          Ctx=(Ctx<<8)|Ch;
          if (Ch==LZP_MatchFlag) *Output++=LZP_XorFlag;
        }
     }
    else
      Ctx=(Ctx<<8)|((*Output++)=(*Input++));
  }
  LZP_FreeHashTable();
  if (Output>=OutputEnd) return (GRZ_NOT_COMPRESSIBLE);
  return (Output+Size-OutputEnd-1);
}

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)

sint32 GRZip_LZP_Decode(uint8 * Input,uint32 Size,uint8 * Output,uint32 OutCap,uint32 LZP_MinMatchLen,uint32 LZP_HT_Size)
{
  if (Size == 0 && OutCap == 0) return 0;
  if (Size < 4 || OutCap < 4) return (GRZ_CRC_ERROR);
  size_t HTBytes=(size_t)(LZP_HT_Size+1)*sizeof(uint8*);
  GRZipWorkSlot *ht_slot=GRZ_SLOT_PTR(lzp_ht);
  uint8 ** Contexts=(uint8 **)grz_slot_acquire(ht_slot,HTBytes,false);
  if (Contexts==NULL) return (GRZ_NOT_ENOUGH_MEMORY);
  memset(Contexts,0,HTBytes);
  uint8  * InputEnd=Input+Size;
  uint8  * OutputBeg=Output;
  uint8  * OutputEnd=Output+OutCap;

  setvalue32(Output, value32(Input));
  uint32 Ctx=(Input[3]+(Input[2]<<8)+(Input[1]<<16)+(Input[0]<<24));

  Input+=4;
  Output+=4;

  while (Input<InputEnd)
  {
    uint32  HashIndex=((Ctx>>15)^Ctx^(Ctx>>3))&LZP_HT_Size;
    uint8 * Pointer=Contexts[HashIndex];

    Contexts[HashIndex]=Output;

    if (Pointer)
     {
       if ((*Input++)!=LZP_MatchFlag) {
         if (__builtin_expect(Output >= OutputEnd, 0)) goto bad_data;
         Ctx=(Ctx<<8)|(*Output++=*(Input-1));
       }
       else
       {
         uint32 CommonLength=0;
         for (;;) {
           if (__builtin_expect(Input >= InputEnd, 0)) goto bad_data;
           uint8 b = *Input++;
           CommonLength += (b ^ LZP_XorFlag);
           if (b != LZP_RunFlag) break;
         }
         if (CommonLength)
          {
            uint32 mlen = CommonLength + LZP_MinMatchLen - 1;
            if (__builtin_expect(mlen < CommonLength || mlen > (uint32)(OutputEnd - Output), 0)) goto bad_data;
            while (mlen--) *Output++=*Pointer++;
            Ctx=(Output[-1]+(Output[-2]<<8)+(Output[-3]<<16)+(Output[-4]<<24));
          }
         else {
          if (__builtin_expect(Output >= OutputEnd, 0)) goto bad_data;
          Ctx=(Ctx<<8)|(*Output++=LZP_MatchFlag);
         }
       }
     }
    else {
      if (__builtin_expect(Output >= OutputEnd, 0)) goto bad_data;
      Ctx=(Ctx<<8)|((*Output++)=(*Input++));
    }
  }
  grz_slot_release(ht_slot,Contexts,HTBytes,false);
  return (Output-OutputBeg);

bad_data:
  grz_slot_release(ht_slot,Contexts,HTBytes,false);
  return (GRZ_CRC_ERROR);
}

#undef LZP_MatchFlag
#undef LZP_RunFlag
#undef LZP_XorFlag
#undef LZP_InitHashTables
#undef LZP_FreeHashTables

/*-------------------------------------------------*/
/* End                                       LZP.c */
/*-------------------------------------------------*/
