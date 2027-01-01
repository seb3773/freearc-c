/*-------------------------------------------------*/
/* GRZipII/libGRZip compressor          libGRZip.c */
/* libGRZip Compression(Decompression) Functions   */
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
  Ilya.Grebnov@magicssoft.ru, http://magicssoft.ru/

  This program is based on (at least) the work of:
  Juergen Abel, Jon L. Bentley, Edgar Binder,
  Charles Bloom, Mike Burrows, Andrey Cadach,
  Damien Debin, Sebastian Deorowicz, Peter Fenwick,
  George Plechanov, Michael Schindler, Robert Sedgewick,
  Julian Seward, David Wheeler, Vadim Yoockin.

  Normal compression mode:
    Compression     memory use : [7-9]*BlockLen  + 1Mb
    Decompression   memory use : 5*BlockLen      + 1Mb
  Fast compression mode:
    Compression     memory use : 5*BlockLen      + 1Mb
    Decompression   memory use : 5.125*BlockLen  + 1Mb

  For more information on these sources, see the manual.
--*/

#include <math.h>
#include <stdlib.h>
#include <string.h>

extern "C" {
#include "C_GRZip.h"
}
#include "../MultiThreading.h"
#include "libGRZip.h"

#if defined(__linux__)
#include <sys/mman.h>
#define GRZ_HAVE_MMAP 1
#endif

struct GRZipWorkSlot {
  void   *ptr;
  size_t  cap;
  bool    mmap_huge;
  bool    in_use;
};

struct GRZipDecScratch {
  GRZipWorkSlot bwt_T;
  GRZipWorkSlot bwt_E;
  GRZipWorkSlot lzp_buf;
  GRZipWorkSlot rec_buf;
  GRZipWorkSlot wfc_buf;
  GRZipWorkSlot rle1_buf;
  GRZipWorkSlot lzp_ht;
  GRZipWorkSlot st4_ctx2;
  GRZipWorkSlot st4_flag;
  GRZipWorkSlot st4_table;
};

static thread_local GRZipDecScratch *tl_grz_scratch = NULL;

static inline void * grz_alloc_raw(size_t bytes, bool prefer_huge)
{
#ifdef GRZ_HAVE_MMAP
  if (prefer_huge) {
    size_t page = (size_t)4096, map_sz = (bytes + page - 1) & ~(page - 1);
    void *p = mmap(NULL, map_sz, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return NULL;
#ifdef MADV_HUGEPAGE
    madvise(p, map_sz, MADV_HUGEPAGE);
#endif
    return p;
  }
#else
  (void)prefer_huge;
#endif
  return BigAlloc((UINT)bytes);
}

static inline void grz_free_raw(void *p, size_t bytes, bool prefer_huge)
{
  if (!p) return;
#ifdef GRZ_HAVE_MMAP
  if (prefer_huge) {
    size_t page = (size_t)4096, map_sz = (bytes + page - 1) & ~(page - 1);
    munmap(p, map_sz);
    return;
  }
#else
  (void)prefer_huge;
  (void)bytes;
#endif
  BigFree(p);
}

static inline void * grz_slot_acquire(GRZipWorkSlot *slot, size_t bytes, bool prefer_huge)
{
  if (!slot || slot->in_use)
    return grz_alloc_raw(bytes, prefer_huge);
  if (slot->ptr && slot->cap >= bytes && slot->mmap_huge == prefer_huge) {
    slot->in_use = true;
    return slot->ptr;
  }
  if (slot->ptr) {
    grz_free_raw(slot->ptr, slot->cap, slot->mmap_huge);
    slot->ptr = NULL;
    slot->cap = 0;
  }
  void *p = grz_alloc_raw(bytes, prefer_huge);
  if (!p) return NULL;
  slot->ptr = p;
  slot->cap = bytes;
  slot->mmap_huge = prefer_huge;
  slot->in_use = true;
  return p;
}

static inline void grz_slot_release(GRZipWorkSlot *slot, void *p, size_t bytes, bool prefer_huge)
{
  if (!p) return;
  if (slot && p == slot->ptr) {
    slot->in_use = false;
    return;
  }
  grz_free_raw(p, bytes, prefer_huge);
}

static void grz_scratch_free_all(GRZipDecScratch *s)
{
  if (!s) return;
  GRZipWorkSlot *slots[] = {
    &s->bwt_T, &s->bwt_E, &s->lzp_buf, &s->rec_buf,
    &s->wfc_buf, &s->rle1_buf, &s->lzp_ht,
    &s->st4_ctx2, &s->st4_flag, &s->st4_table
  };
  for (size_t i = 0; i < sizeof(slots) / sizeof(slots[0]); i++) {
    if (slots[i]->ptr) {
      grz_free_raw(slots[i]->ptr, slots[i]->cap, slots[i]->mmap_huge);
      slots[i]->ptr = NULL;
      slots[i]->cap = 0;
      slots[i]->in_use = false;
    }
  }
}

#define GRZ_SLOT_PTR(name) (tl_grz_scratch ? &tl_grz_scratch->name : NULL)

#include "LZP.c"
#include "BWT.c"
#include "ST4.c"
#include "MTF_Ari.c"
#include "WFC_Ari.c"
#include "Rec_Flt.c"

const sint32 RESERVED = 0;  // неиспользуемые байты в заголовке заполняются этим значением

#ifndef FREEARC_DECOMPRESS_ONLY

sint32 GRZip_StoreBlock(uint8 * Input ,sint32 Size,
                        uint8 * Output,sint32 Mode)
{
  setvalue32(Output+4, (uint32)(sint32)-1);
  setvalue32(Output+8, (uint32)DisableAllButLZP(Mode));
  setvalue32(Output+12, 0);
  setvalue32(Output+16, (uint32)Size);
  memcpy(Output+28,Input,Size);
  setvalue32(Output+20, (uint32)RESERVED);
  setvalue32(Output+24, (uint32)RESERVED);
  return (Size+28);
}

sint32 GRZip_CompressBlock(uint8 * Input ,sint32 Size,
                           uint8 * Output,sint32 Mode)
{
  sint32 SSize=Size;

  setvalue32(Output, (uint32)Size);

  if ((Size<32)||(Size>GRZ_MaxBlockSize))
    return(GRZip_StoreBlock(Input,Size,Output,0));

  if (Size<1024) Mode|=GRZ_Compression_ST4;

  if ((Size>1024)&&((Mode&GRZ_Disable_DeltaFlt)==0))
  {
    sint32 RecMode=GRZip_Rec_Test(Input,Size);
    if (RecMode)
    {
      sint32 NewSize;
      uint8 * Buffer=(uint8 *)BigAlloc(Size+LZP_MaxMatchLen);
      if (Buffer==NULL) return(GRZip_StoreBlock(Input,Size,Output,0));
      GRZip_Rec_Encode(Input,Size,Buffer,RecMode); Mode+=GRZ_Disable_DeltaFlt;
      if ((RecMode&1)==1)
      {
        sint32 PartSize=(Size>>1);
        sint32 Result=GRZip_CompressBlock(Buffer,PartSize,Output+28,Mode);
        if (Result<0) {BigFree(Buffer);return(GRZip_StoreBlock(Input,Size,Output,0));}
        NewSize=Result;
        Result=GRZip_CompressBlock(Buffer+PartSize,Size-PartSize,Output+28+NewSize,Mode);
        if (Result<0) {BigFree(Buffer);return(GRZip_StoreBlock(Input,Size,Output,0));}
        NewSize+=Result;
      }
      if ((RecMode&1)==0)
      {
        sint32 PartSize=(Size>>2);
        sint32 Result=GRZip_CompressBlock(Buffer,PartSize,Output+28,Mode);
        if (Result<0) {BigFree(Buffer);return(GRZip_StoreBlock(Input,Size,Output,0));}
        NewSize=Result;
        Result=GRZip_CompressBlock(Buffer+PartSize,PartSize,Output+28+NewSize,Mode);
        if (Result<0) {BigFree(Buffer);return(GRZip_StoreBlock(Input,Size,Output,0));}
        NewSize+=Result;
        Result=GRZip_CompressBlock(Buffer+2*PartSize,PartSize,Output+28+NewSize,Mode);
        if (Result<0) {BigFree(Buffer);return(GRZip_StoreBlock(Input,Size,Output,0));}
        NewSize+=Result;
        Result=GRZip_CompressBlock(Buffer+3*PartSize,Size-3*PartSize,Output+28+NewSize,Mode);
        if (Result<0) {BigFree(Buffer);return(GRZip_StoreBlock(Input,Size,Output,0));}
        NewSize+=Result;
      }
      BigFree(Buffer);

      if (NewSize>=Size) return(GRZip_StoreBlock(Input,Size,Output,0));

      setvalue32(Output+4, (uint32)(sint32)-2);
      setvalue32(Output+8, (uint32)RecMode);
      setvalue32(Output+16, (uint32)NewSize);
      setvalue32(Output+20, (uint32)RESERVED);
      setvalue32(Output+24, (uint32)RESERVED);

      return (NewSize+28);
    }
  }

  uint8 * LZPBuffer=(uint8 *)BigAlloc(Size+LZP_MaxMatchLen);
  if (LZPBuffer==NULL) return(GRZip_StoreBlock(Input,Size,Output,0));

  if (LZP_Enabled(Mode))
  {
    sint32 Result=GRZip_LZP_Encode(Input,Size,LZPBuffer,Get_LZP_MinMatchLen(Mode),Get_LZP_HT_Size(Mode));
    if (Result==GRZ_NOT_ENOUGH_MEMORY)
    {
      BigFree(LZPBuffer);
      return(GRZip_StoreBlock(Input,Size,Output,0));
    };
    if (Result==GRZ_NOT_COMPRESSIBLE)
    {
      Mode=Disable_LZP(Mode);
      memcpy(LZPBuffer,Input,Size);
      setvalue32(Output+8, (uint32)Size);
    }
    else
     { setvalue32(Output+8, (uint32)Result); Size=Result;}
  }
  else
  {
    memcpy(LZPBuffer,Input,Size);
    setvalue32(Output+8, (uint32)Size);
  }
  sint32 Result;

  for (Result=0;Result<8;Result++) LZPBuffer[Result+Size]=0;
  Size=(Size+7)&(~7);

  if (Mode&GRZ_Compression_ST4)
    Result=GRZip_ST4_Encode(LZPBuffer,Size,LZPBuffer);
  else
    // In -nobitexact mode, skip FastBWT and go straight to StrongBWT (libsais_bwt
    // when GRZ_USE_LIBSAIS is defined): still 100% wire-compatible with FreeArc 0.67
    // decoders (StrongBWT_Flag is already handled there), O(n) worst-case, ~5*n RAM.
    // FastBWT_SimpleCmp requires Size >= 32 (8-word unrolled loop).
    Result=GRZip_BWT_Encode(LZPBuffer,Size,LZPBuffer,(nobitexact_speed_mode || Size<32) ? 0 : (Mode&GRZ_BWTSorting_Fast));

  if (Result==GRZ_NOT_ENOUGH_MEMORY)
  {
    if (LZP_Enabled(Mode))
    {
      sint32 Result=GRZip_LZP_Encode(Input,SSize,LZPBuffer,Get_LZP_MinMatchLen(Mode),Get_LZP_HT_Size(Mode));
      if (Result<0)
      {
        BigFree(LZPBuffer);
        return(GRZip_StoreBlock(Input,SSize,Output,0));
      };
      Result=GRZip_StoreBlock(LZPBuffer,Result,Output,Mode);
      BigFree(LZPBuffer);
      return (Result);
    }
    BigFree(LZPBuffer);
    return(GRZip_StoreBlock(Input,SSize,Output,0));
  };

  setvalue32(Output+12, (uint32)Result);

  if (Mode&GRZ_Compression_MTF)
    Result=GRZip_MTF_Ari_Encode(LZPBuffer,Size,Output+28);
  else
    Result=GRZip_WFC_Ari_Encode(LZPBuffer,Size,Output+28);

  if ((Result==GRZ_NOT_ENOUGH_MEMORY)||(Result==GRZ_NOT_COMPRESSIBLE))
  {
    if (LZP_Enabled(Mode))
    {
      sint32 Result=GRZip_LZP_Encode(Input,SSize,LZPBuffer,Get_LZP_MinMatchLen(Mode),Get_LZP_HT_Size(Mode));
      if (Result<0)
      {
        BigFree(LZPBuffer);
        return(GRZip_StoreBlock(Input,SSize,Output,0));
      };
      Result=GRZip_StoreBlock(LZPBuffer,Result,Output,Mode);
      BigFree(LZPBuffer);
      return (Result);
    }
    BigFree(LZPBuffer);
    return(GRZip_StoreBlock(Input,SSize,Output,0));
  };

  setvalue32(Output+4, (uint32)Mode);
  setvalue32(Output+16, (uint32)Result);
  setvalue32(Output+20, (uint32)RESERVED);
  setvalue32(Output+24, (uint32)RESERVED);

  BigFree(LZPBuffer);
  return (Result+28);
}

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)

sint32 GRZip_CheckBlockSign(uint8 * Input,sint32 Size)
{
  if (Size<28) return (GRZ_UNEXPECTED_EOF);
  if ((sint32)value32(Input+24)!=RESERVED)
    return (GRZ_CRC_ERROR);
  return (GRZ_NO_ERROR);
}

static inline bool GRZ_Valid_LZP_Mode(sint32 Mode, int max_ht_bits = 24)
{
  if (Mode < 0) return false;
  uint32 um = (uint32)Mode;
  uint32 ht_bits = (um >> 8) & 0xFFu;
  uint32 mml = (um >> 16) % 32767u;
  if (max_ht_bits < 1) max_ht_bits = 1;
  if (max_ht_bits > 24) max_ht_bits = 24;
  if (ht_bits < 1 || ht_bits > (uint32)max_ht_bits) return false;
  if (mml < 4 || mml >= LZP_MaxMatchLen) return false;
  return true;
}

static sint32 GRZip_DecompressBlock_Depth(uint8 * Input,sint32 Size,uint8 * Output,int depth,int max_ht_bits = 24)
{
  if (depth > 8) return (GRZ_CRC_ERROR);
  if (Size<28) return (GRZ_UNEXPECTED_EOF);
  if ((sint32)value32(Input+24)!=RESERVED)
    return (GRZ_CRC_ERROR);
  sint32 Result=(sint32)value32(Input+16);
  if (Result < 0 || Result > Size - 28) return (GRZ_UNEXPECTED_EOF);
  if ((sint32)value32(Input+20)!=RESERVED)
    return (GRZ_CRC_ERROR);
  sint32 OrigSize=(sint32)value32(Input);
  sint32 Mode=(sint32)value32(Input+4);
  if (OrigSize < 0 || OrigSize > GRZ_MaxBlockSize)
    return (GRZ_CRC_ERROR);
  if (Mode==-1)
  {
    Mode=(sint32)value32(Input+8);
    if (Mode==0)
    {
      if (Result > OrigSize) return (GRZ_CRC_ERROR);
      memcpy(Output,Input+28,Result);
      return (Result);
    }
    if (!GRZ_Valid_LZP_Mode(Mode, max_ht_bits)) return (GRZ_CRC_ERROR);
    Result=GRZip_LZP_Decode(Input+28,Result,Output,(uint32)OrigSize,Get_LZP_MinMatchLen(Mode),Get_LZP_HT_Size(Mode));
    return (Result);
  }

  if (Mode==-2)
  {
    sint32 RecMode=(sint32)value32(Input+8);
              Size=(sint32)value32(Input);
    if (RecMode < 1 || RecMode > 4) return (GRZ_CRC_ERROR);
    if (Size <= 0 || Size > GRZ_MaxBlockSize) return (GRZ_CRC_ERROR);

    size_t RecBufSize = (size_t)Size + LZP_MaxMatchLen;
    GRZipWorkSlot *rec_slot = GRZ_SLOT_PTR(rec_buf);
    uint8 * Buffer=(uint8 *)grz_slot_acquire(rec_slot, RecBufSize, false);
    if (Buffer==NULL) return(GRZ_NOT_ENOUGH_MEMORY);

    uint8 * Tmp=(Input+28);
    sint32  RemIn = Result;
    sint32  OutputPos=0;
    int     nparts = ((RecMode&1)==1) ? 2 : 4;
    for (int part = 0; part < nparts; part++)
    {
      if (RemIn < 28) {grz_slot_release(rec_slot, Buffer, RecBufSize, false); return GRZ_UNEXPECTED_EOF;}
      sint32 SubComp = (sint32)value32(Tmp+16);
      sint32 SubOrig = (sint32)value32(Tmp);
      if (SubComp < 0 || SubComp > RemIn - 28 || SubOrig < 0 || SubOrig > Size - OutputPos)
        {grz_slot_release(rec_slot, Buffer, RecBufSize, false); return GRZ_CRC_ERROR;}
      sint32 SubRes = GRZip_DecompressBlock_Depth(Tmp, SubComp+28, Buffer+OutputPos, depth+1, max_ht_bits);
      if (SubRes < 0 || SubRes > Size - OutputPos)
        {grz_slot_release(rec_slot, Buffer, RecBufSize, false); return SubRes < 0 ? SubRes : GRZ_CRC_ERROR;}
      OutputPos += SubRes;
      Tmp += SubComp + 28;
      RemIn -= SubComp + 28;
    }
    if (OutputPos != Size)
    {
      grz_slot_release(rec_slot, Buffer, RecBufSize, false);
      return (GRZ_CRC_ERROR);
    }
    GRZip_Rec_Decode(Buffer,Size,Output,RecMode);
    grz_slot_release(rec_slot, Buffer, RecBufSize, false);
    return (Size);
  }

  if (Mode < 0) return (GRZ_CRC_ERROR);
  if (LZP_Enabled(Mode) && !GRZ_Valid_LZP_Mode(Mode, max_ht_bits)) return (GRZ_CRC_ERROR);
  sint32 LZPOrig = (sint32)value32(Input+8);
  if (LZPOrig < 0 || LZPOrig > GRZ_MaxBlockSize) return (GRZ_CRC_ERROR);
  if (!LZP_Enabled(Mode) && LZPOrig != OrigSize) return (GRZ_CRC_ERROR);
  sint32 LZPAligned = (LZPOrig + 7) & ~7;
  size_t LZPBufferSize = (size_t)LZPAligned + LZP_MaxMatchLen;
  GRZipWorkSlot *lzp_slot = GRZ_SLOT_PTR(lzp_buf);
  uint8 * LZPBuffer=(uint8 *)grz_slot_acquire(lzp_slot, LZPBufferSize, false);
  if (LZPBuffer==NULL) return(GRZ_NOT_ENOUGH_MEMORY);

  sint32 TSize;

  if (Mode&GRZ_Compression_MTF)
    TSize=GRZip_MTF_Ari_Decode(Input+28,(uint32)Result,(uint32)LZPAligned,LZPBuffer);
  else
    TSize=GRZip_WFC_Ari_Decode(Input+28,(uint32)Result,(uint32)LZPAligned,LZPBuffer);

  if (TSize < LZPOrig || TSize > LZPAligned)
  {
    grz_slot_release(lzp_slot, LZPBuffer, LZPBufferSize, false);
    return (TSize < 0 ? TSize : GRZ_CRC_ERROR);
  }

  Result=(sint32)value32(Input+12);

  if (Mode&GRZ_Compression_ST4)
    Result=GRZip_ST4_Decode(LZPBuffer,TSize,Result);
  else
    Result=GRZip_BWT_Decode(LZPBuffer,TSize,Result);

  if (Result < 0)
  {
    grz_slot_release(lzp_slot, LZPBuffer, LZPBufferSize, false);
    return(Result);
  }

  TSize=LZPOrig;

  if (LZP_Enabled(Mode))
  {
    sint32 Result=GRZip_LZP_Decode(LZPBuffer,TSize,Output,(uint32)OrigSize,Get_LZP_MinMatchLen(Mode),Get_LZP_HT_Size(Mode));
    if (Result < 0 || Result != OrigSize)
    {
      grz_slot_release(lzp_slot, LZPBuffer, LZPBufferSize, false);
      return(Result < 0 ? Result : GRZ_CRC_ERROR);
    }
  }
  else
    memcpy(Output,LZPBuffer,TSize);

  grz_slot_release(lzp_slot, LZPBuffer, LZPBufferSize, false);
  return ((sint32)value32(Input));
}

sint32 GRZip_DecompressBlock(uint8 * Input,sint32 Size,uint8 * Output)
{
  return GRZip_DecompressBlock_Depth(Input, Size, Output, 0, 24);
}

#ifndef FREEARC_DECOMPRESS_ONLY

#define ABS_MaxByte      256
#define ABS_MinBlockSize 24*1024

sint32 GRZip_GetAdaptiveBlockSize(uint8 * Input,sint32 Size)
{
  sint32  TotFreq[ABS_MaxByte];
  sint32     Freq[ABS_MaxByte];

  if (Size<=ABS_MinBlockSize) return Size;

  memset(TotFreq,0,ABS_MaxByte*sizeof(sint32));

  uint8 * SInput=Input;
  uint8 * InputEnd=Input+ABS_MinBlockSize;
  while  (Input<InputEnd) TotFreq[*Input++]++;

  sint32 Pos=ABS_MinBlockSize,BlockSize=ABS_MinBlockSize/2;

  while (Pos+BlockSize<Size)
  {
    memset(Freq,0,ABS_MaxByte*sizeof(sint32));

    sint32 i=0,Sum=BlockSize+(Pos>>1);

    uint8 * Ptr=SInput+Pos;
    uint8 * PtrEnd=Ptr+BlockSize;
    while (Ptr<PtrEnd) Freq[*Ptr++]++;

    double AvgSize=0,RealSize=0;
    for (i=0;i<ABS_MaxByte;i++)
      if (Freq[i])
      {
        sint32 Fr=Freq[i];
        RealSize-=Fr*log10((double)Fr/BlockSize);
        AvgSize-=Fr*log10((double)(Fr+(TotFreq[i]>>1))/Sum);
      }

    if (AvgSize>1.25*RealSize)
       if (BlockSize<256)
         return Pos;
       else
         {BlockSize>>=1;continue;}

    for (i=0;i<ABS_MaxByte;i++) TotFreq[i]+=Freq[i];
    Pos+=BlockSize;
  }
  return Size;
}

#undef ABS_MaxByte
#undef ABS_MinBlockSize


/*-------------------------------------------------*/
/* Multithreaded grzip_compress/grzip_decompress   */
/*-------------------------------------------------*/
struct GRZipMTCompressor;

// Single GRZip compression thread
struct GRZipCompressionThread : WorkerThread
{
    GRZipMTCompressor* compressor;
    int init();
    int process();
    int done();
};

// Multi-threaded GRZip compressor
struct GRZipMTCompressor : MTCompressor<GRZipCompressionThread>
{
    sint32  Mode;
    int     BlockSize;
    int     AdaptiveBlockSize;       // использовать переменный размер блока

    GRZipMTCompressor (int Method,
                       int BlockSize,
                       int EnableLZP,
                       int MinMatchLen,
                       int HashSizeLog,
                       int AlternativeBWTSort,
                       int AdaptiveBlockSize,
                       int DeltaFilter,
                       CALLBACK_FUNC *callback,
                       void *auxdata)
    {
        switch (Method)
        {
            case 1:  Mode = GRZ_Compression_BWT + GRZ_Compression_WFC; break;
            case 2:  Mode = GRZ_Compression_BWT + GRZ_Compression_MTF; break;
            case 3:  Mode = GRZ_Compression_ST4 + GRZ_Compression_WFC; break;
            case 4:  Mode = GRZ_Compression_ST4 + GRZ_Compression_MTF; break;
            default: SetErrCode (FREEARC_ERRCODE_INVALID_COMPRESSOR);        ////
        }
        Mode += EnableLZP? Encode_LZP_HT_Size(HashSizeLog)+Encode_LZP_MinMatchLen(MinMatchLen) : GRZ_Disable_LZP;
        Mode += AlternativeBWTSort? GRZ_BWTSorting_Strong : GRZ_BWTSorting_Fast;
        Mode += DeltaFilter? GRZ_Enable_DeltaFlt : GRZ_Disable_DeltaFlt;
        this->AdaptiveBlockSize = AdaptiveBlockSize;
        this->BlockSize = mymin (BlockSize, GRZ_MaxBlockSize);
        this->callback  = callback;
        this->auxdata   = auxdata;
    }

    virtual int GetWorkerThreads()        {return compress_all_at_once ? 1 : (decompress_block_threads > 0 ? decompress_block_threads : mymax(1, GetCompressionThreads()));}
    virtual int GetNumExtraBuffers(int w) {return compress_all_at_once ? 1 : (w/2 + 1);}

    int main_cycle()
    {
        GRZipCompressionThread *job = FreeJobs.Get();   // Acquire first compression job
        if (job == NULL)  return errcode < 0 ? errcode : 0;
        char* RemainderPos = NULL; int RemainderSize=0; // остаток данных с предыдущего раза - адрес и количество
        while ( (job->InSize = callback ("read", job->InBuf + RemainderSize, BlockSize - RemainderSize, auxdata)) >= 0 )
        {
          if ((job->InSize+=RemainderSize)==0)     return 0;  // Данных больше нет
          if (errcode < 0)                         return 0;  // Error in other thread
          RemainderSize=0;
          if (AdaptiveBlockSize)
          {  // Пошукаем статистику прочитанных данных - может, нет смысла сжимать их общим блоком
             sint32 NewSize = GRZip_GetAdaptiveBlockSize ((uint8*) job->InBuf, job->InSize);
             // Принято решение сжать только первые NewSize байт. Остальное оставим на следующий раз
             RemainderPos=job->InBuf+NewSize; RemainderSize=job->InSize-NewSize; job->InSize=NewSize;
          }
          WriterJobs.Put(job);
          job->StartOperation.Signal();
          job = FreeJobs.Get();                     // Acquire next compression job
          if (job == NULL)  return errcode < 0 ? errcode : 0;
          // Перенесём необработанный остаток данных в начало буфера
          if (RemainderSize>0)   memmove(job->InBuf, RemainderPos, RemainderSize);
        }
        return job->InSize;
    }
};

int GRZipCompressionThread::init()                   // Alloc resources
{
    compressor = (GRZipMTCompressor*) task;
    InBuf   = (char*) BigAlloc (compressor->BlockSize + LZP_MaxMatchLen);
    OutBuf  = (char*) BigAlloc (compressor->BlockSize + LZP_MaxMatchLen);
    return (InBuf && OutBuf? 0 : FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);
}

int GRZipCompressionThread::process()                // Perform one compression operation
{
    int res = GRZip_CompressBlock ((uint8*)InBuf, InSize, (uint8*)OutBuf, compressor->Mode);
    return (res == GRZ_NOT_ENOUGH_MEMORY? FREEARC_ERRCODE_NOT_ENOUGH_MEMORY :
            res <  0?                     FREEARC_ERRCODE_GENERAL :
                                          res);
}

int GRZipCompressionThread::done()                   // Free resources
{
    BigFree(OutBuf);  OutBuf = NULL;
    BigFree(InBuf);   InBuf  = NULL;
    return 0;
}


int __cdecl grzip_compress (int Method,
                    int BlockSize,
                    int EnableLZP,
                    int MinMatchLen,
                    int HashSizeLog,
                    int AlternativeBWTSort,
                    int AdaptiveBlockSize,
                    int DeltaFilter,
                    CALLBACK_FUNC *callback,
                    void *auxdata)
{
  if (BlockSize <= 0) return FREEARC_ERRCODE_INVALID_COMPRESSOR;
  GRZipMTCompressor grz (Method,
                         BlockSize,
                         EnableLZP,
                         MinMatchLen,
                         HashSizeLog,
                         AlternativeBWTSort,
                         AdaptiveBlockSize,
                         DeltaFilter,
                         callback,
                         auxdata);
  return grz.run();
}

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)


struct GRZipScratchPool {
  Mutex mutex;
  GRZipDecScratch *items;
  bool *busy;
  int count;

  GRZipScratchPool() : items(NULL), busy(NULL), count(0) {}
  ~GRZipScratchPool() { destroy(); }

  void init(int n) {
    destroy();
    if (n <= 0) return;
    items = new GRZipDecScratch[n];
    busy  = new bool[n];
    count = n;
    memset(items, 0, (size_t)n * sizeof(GRZipDecScratch));
    memset(busy,  0, (size_t)n * sizeof(bool));
  }

  GRZipDecScratch *acquire() {
    Lock _(mutex);
    for (int i = 0; i < count; i++) {
      if (!busy[i]) {
        busy[i] = true;
        return &items[i];
      }
    }
    return NULL;
  }

  void release(GRZipDecScratch *s) {
    if (!s) return;
    Lock _(mutex);
    for (int i = 0; i < count; i++) {
      if (&items[i] == s) {
        busy[i] = false;
        return;
      }
    }
  }

  void destroy() {
    if (items) {
      for (int i = 0; i < count; i++)
        grz_scratch_free_all(&items[i]);
      delete[] items;
      items = NULL;
    }
    delete[] busy;
    busy = NULL;
    count = 0;
  }
};

// Single GRZip decompression thread
struct GRZipDecompressionThread : WorkerThread
{
    GRZipScratchPool *scratch_pool;
    int max_ht_bits;

    GRZipDecompressionThread() : scratch_pool(NULL), max_ht_bits(24) {}

    int process()
    {
        struct ScratchGuard {
            GRZipScratchPool *pool;
            GRZipDecScratch  *held;
            GRZipDecScratch  *prev;
            ScratchGuard(GRZipScratchPool *p) : pool(p), held(p ? p->acquire() : NULL), prev(tl_grz_scratch) {
                tl_grz_scratch = held;
            }
            ~ScratchGuard() {
                tl_grz_scratch = prev;
                if (pool && held) pool->release(held);
            }
        } guard(scratch_pool);
        int res = GRZip_DecompressBlock_Depth ((uint8*)InBuf, InSize+28, (uint8*)OutBuf, 0, max_ht_bits);
        return (res == GRZ_NOT_ENOUGH_MEMORY? FREEARC_ERRCODE_NOT_ENOUGH_MEMORY :
                res <  0?                     FREEARC_ERRCODE_GENERAL :
                                              res);
    }
    int init()
    {
        InBuf = NULL;
        OutBuf = NULL;
        return 0;
    }
    int after_write()
    {
        BigFree(OutBuf);  OutBuf = NULL;
        BigFree(InBuf);   InBuf = NULL;
        return 0;
    }
    int done()
    {
        return after_write();
    }
};

// Multi-threaded GRZip decompressor
struct GRZipMTDecompressor : MTCompressor<GRZipDecompressionThread>
{
    GRZipScratchPool scratch_pool;
    int max_ht_bits;

    GRZipMTDecompressor (CALLBACK_FUNC *callback, void *auxdata, int _max_ht_bits = 24)
    {
        this->callback    = callback;
        this->auxdata     = auxdata;
        this->max_ht_bits = _max_ht_bits;
    }

    virtual int GetWorkerThreads()        {return compress_all_at_once ? 1 : (decompress_block_threads > 0 ? decompress_block_threads : mymax(1, GetCompressionThreads()));}
    virtual int GetNumExtraBuffers(int w) {return compress_all_at_once ? 0 : (w/2 + 1);}

    int main_cycle()
    {
        scratch_pool.init(mymax(1, GetWorkerThreads()));
        uint8 BlockSign[28];
        while (1)
        {
            sint32 NumRead=callback("read",BlockSign,28,auxdata);
            if (NumRead==0)                                          return FREEARC_OK;    // Конец данных
            if (NumRead!=28)                                         return NumRead<0? NumRead:FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
            if (GRZip_CheckBlockSign(BlockSign,28)!=GRZ_NO_ERROR)    return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;

            sint32 blk_orig = (sint32)value32(BlockSign);
            sint32 blk_comp = (sint32)value32(BlockSign+16);
            if (blk_orig <= 0 || blk_orig > GRZ_MaxBlockSize ||
                blk_comp < 0 || blk_comp > GRZ_MaxBlockSize + 65536)
                return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;

            GRZipDecompressionThread *job = FreeJobs.Get();
            if (job == NULL || errcode < 0)                          return errcode < 0 ? errcode : 0;
            job->scratch_pool = &scratch_pool;
            job->max_ht_bits  = max_ht_bits;
            job->InBuf = (char*) BigAlloc ((size_t)blk_comp + LZP_MaxMatchLen + 28);
            if (job->InBuf==NULL)                                    { job->after_write(); return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY; }
            memcpy(job->InBuf,BlockSign,28);
            job->OutBuf = (char*) BigAlloc ((size_t)blk_orig + LZP_MaxMatchLen);
            if (job->OutBuf==NULL)                                   { job->after_write(); return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY; }
            job->InSize = callback("read",job->InBuf+28,blk_comp,auxdata);
            if (job->InSize != blk_comp)                             { int r = job->InSize; job->after_write(); return r<0? r : FREEARC_ERRCODE_BAD_COMPRESSED_DATA; }
            memset(job->InBuf+28+blk_comp, 0, 16);
            WriterJobs.Put(job);
            job->StartOperation.Signal();
        }
    }
};


int __cdecl grzip_decompress (CALLBACK_FUNC *callback, void *auxdata)
{
  GRZipMTDecompressor grz (callback, auxdata, 24);
  return grz.run();
}

static int grzip_decompress_bounded (CALLBACK_FUNC *callback, void *auxdata, int max_ht_bits)
{
  GRZipMTDecompressor grz (callback, auxdata, max_ht_bits);
  return grz.run();
}


/*-------------------------------------------------*/
/* Реализация класса GRZIP_METHOD                  */
/*-------------------------------------------------*/
// Конструктор, присваивающий параметрам метода сжатия значения по умолчанию
GRZIP_METHOD::GRZIP_METHOD()
{
  Method              = 1;
  BlockSize           = 8*mb;
  EnableLZP           = 1;
  MinMatchLen         = 32;
  HashSizeLog         = 15;
  AlternativeBWTSort  = 0;
  AdaptiveBlockSize   = 0;
  DeltaFilter         = 0;
}

int GRZIP_METHOD::doit (char *what, int param, void *data, CALLBACK_FUNC *callback)
{
  if (strequ (what, "get_block_size")) {
    MemSize eff = AdaptiveBlockSize ? mymax ((MemSize)(1*mb), BlockSize / 2) : BlockSize;
    return (int) mymin ((uint64)eff, (uint64)(1024*mb - 1));
  }
  return COMPRESSION_METHOD::doit (what, param, data, callback);
}

// Функция распаковки
int GRZIP_METHOD::decompress (CALLBACK_FUNC *callback, void *auxdata)
{
  int max_ht_bits = (BlockSize > 1) ? mymin(24, 1 + lb(BlockSize - 1)) : 1;
  return grzip_decompress_bounded (callback, auxdata, max_ht_bits);
}

#ifndef FREEARC_DECOMPRESS_ONLY

// Функция упаковки
int GRZIP_METHOD::compress (CALLBACK_FUNC *callback, void *auxdata)
{
  // Use faster function from DLL if possible
  STATIC_DLL_FUNC(f, "grzip_compress");
  if (!f) f = (FARPROC) grzip_compress;

  return ((int (__cdecl *)(int, int, int, int, int, int, int, int, CALLBACK_FUNC*, void*)) f)
                        (Method,
                         BlockSize,
                         EnableLZP,
                         MinMatchLen,
                         HashSizeLog,
                         AlternativeBWTSort,
                         AdaptiveBlockSize,
                         DeltaFilter,
                         callback,
                         auxdata);
}

// Установить размер блока и уменьшить размер хэша, если он слишком велик для такого маленького блока
void GRZIP_METHOD::SetBlockSize (MemSize bs)
{
  if (bs>0) {
    BlockSize   = mymin (bs, GRZ_MaxBlockSize);
    HashSizeLog = (BlockSize > 1) ? mymin (HashSizeLog, 1+lb(BlockSize-1)) : 1;
  }
}

// Записать в buf[MAX_METHOD_STRLEN] строку, описывающую метод сжатия и его параметры (функция, обратная к parse_GRZIP)
void GRZIP_METHOD::ShowCompressionMethod (char *buf)
{
  char LZP_Str[100], BlockSizeStr[100];
  sprintf (LZP_Str, "l%d:h%d", MinMatchLen, HashSizeLog);
  showMem (BlockSize, BlockSizeStr);
  sprintf (buf, "grzip:%s:m%d:%s%s%s%s", BlockSizeStr,
                                         Method,
                                         EnableLZP?          LZP_Str : "l",
                                         AlternativeBWTSort? ":s" : "",
                                         AdaptiveBlockSize?  ":a" : "",
                                         DeltaFilter?        ":d" : "");
}

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)

// Конструирует объект типа GRZIP_METHOD с заданными параметрами упаковки
// или возвращает NULL, если это другой метод сжатия или допущена ошибка при задании параметров
COMPRESSION_METHOD* parse_GRZIP (char** parameters)
{
  if (strcmp (parameters[0], "grzip") == 0) {
    // Если название метода (нулевой параметр) - "grzip", то разберём остальные параметры

    GRZIP_METHOD *p = new GRZIP_METHOD;
    int error = 0;  // Признак того, что при разборе параметров произошла ошибка

    while (!error && *++parameters)  // Переберём все параметры метода
    {
      char *param = *parameters;
      if (strlen(param)==1) switch (*param) {    // Однобуквенные параметры
        case 's':  p->AlternativeBWTSort  = 1; continue;
        case 'a':  p->AdaptiveBlockSize   = 1; continue;
        case 'l':  p->EnableLZP           = 0; continue;
        case 'd':  p->DeltaFilter         = 1; continue;
        case 'p':  p->AdaptiveBlockSize=0; p->EnableLZP=0; p->DeltaFilter=1; continue;
      }
      else switch (*param) {                    // Параметры, содержащие значения
        case 'm':  p->Method      = parseInt (param+1, &error); continue;
        case 'b':  p->BlockSize   = parseMem (param+1, &error); continue;
        case 'l':  p->MinMatchLen = parseInt (param+1, &error); continue;
        case 'h':  p->HashSizeLog = parseInt (param+1, &error); continue;
      }
      // Сюда мы попадаем, если в параметре не указано его название
      // Если этот параметр удастся разобрать как целое число (т.е. в нём - только цифры),
      // то присвоим его значение полю MinMatchLen, иначе попробуем разобрать его как BlockSize
      int n = parseInt (param, &error);
      if (!error) p->MinMatchLen = n;
      else        error=0, p->BlockSize = parseMem (param, &error);
    }
    if (error || p->BlockSize == 0 || p->Method < 1 || p->Method > 4 ||
        p->MinMatchLen < 4 || p->MinMatchLen >= LZP_MaxMatchLen - 1 ||
        p->HashSizeLog < 1 || p->HashSizeLog > 24)
      {delete p; return NULL;}  // Ошибка при парсинге параметров метода
    int max_ht_bits = (p->BlockSize > 1) ? mymin(24, 1 + lb(p->BlockSize - 1)) : 1;
    if (p->HashSizeLog > max_ht_bits)
      p->HashSizeLog = max_ht_bits;
    return p;
  } else
    return NULL;   // Это не метод grzip
}

static int GRZIP_x = AddCompressionMethod (parse_GRZIP);   // Зарегистрируем парсер метода GRZIP

/*-------------------------------------------------*/
/* End                                  libGRZip.c */
/*-------------------------------------------------*/
