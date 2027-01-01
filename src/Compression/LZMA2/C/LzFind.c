/* LzFind.c -- Match finder for LZ algorithms
(c) 2009-04-22 Igor Pavlov
(c) 2008,2009,2013 Bulat Ziganshin
This code made available under GPL license.
For a commercial license write to Bulat.Ziganshin@gmail.com
*/

#include <string.h>

#include "LzFind.h"
#include "LzHash.h"

/* PERF (x86-64 assembly, FA_MF_ASM): the binary-tree walk (GetMatchesSpec1 /
 * SkipMatchesSpec) and the HT4 row search (Ht_GetMatchesSpec) are implemented in
 * ../asm/LzFind_x86_64.S (System V + Microsoft x64 ABIs). The kernels return
 * exactly the same matches/distances and leave son[]/hash[] in exactly the same
 * state as the C code below (verified bit-exact), which stays the reference and
 * the portable fallback (ARM64, other CPUs, or build with MF_ASM=0).
 * FA_MF_ASM is defined by the Makefile only for x86-64 encoder objects that
 * link the assembly. Arguments are passed as one argument block so that the
 * same assembly entry works for both ABIs. */
#if defined(FA_MF_ASM) && !(defined(__x86_64__) || defined(_M_X64))
#  undef FA_MF_ASM
#endif
#ifdef FA_MF_ASM
typedef struct
{
  const Byte *cur;          /*  0 */
  CLzRef     *son;          /*  8 */
  UInt32     *distances;    /* 16 */
  UInt32      lenLimit;     /* 24 */
  UInt32      curMatch;     /* 28 */
  UInt32      pos;          /* 32 */
  UInt32      cyclicBufferPos;  /* 36 */
  UInt32      cyclicBufferSize; /* 40 */
  UInt32      cutValue;     /* 44 */
  UInt32      maxLen;       /* 48 */
} LzfBtArgs;
typedef struct
{
  CLzRef     *row;          /*  0  first entry of the hash row */
  const Byte *cur;          /*  8 */
  UInt32     *distances;    /* 16 */
  UInt32      n;            /* 24  cutValue (row length), >= 1 */
  UInt32      tag;          /* 28 */
  UInt32      tagMask;      /* 32 */
  UInt32      newEntry;     /* 36  saveMatch(pos,tag) */
  UInt32      cyclicBufferSize; /* 40 */
  UInt32      lenLimit;     /* 44 */
  UInt32      maxLen;       /* 48 */
} LzfHtArgs;
#ifndef LZF_ASM_ABI      /* bench/mf_bench_build.sh sets __attribute__((ms_abi)) to test the Win64 entry on Linux */
#define LZF_ASM_ABI
#endif
#ifdef __cplusplus
extern "C" {
#endif
LZF_ASM_ABI UInt32 *lzf_bt_getmatches (const LzfBtArgs *a);
LZF_ASM_ABI void    lzf_bt_skip       (const LzfBtArgs *a);
LZF_ASM_ABI UInt32 *lzf_ht_getmatches (const LzfHtArgs *a);
LZF_ASM_ABI void    fa_x86_64_cpu_init (void);
#ifdef __cplusplus
}
#endif
#if defined(__cplusplus) && __cplusplus >= 201103L
#include <stddef.h>
static_assert (offsetof(LzfBtArgs, distances) == 16 && offsetof(LzfBtArgs, maxLen) == 48, "LzfBtArgs layout (LzFind_x86_64.S)");
static_assert (offsetof(LzfHtArgs, n) == 24 && offsetof(LzfHtArgs, maxLen) == 48, "LzfHtArgs layout (LzFind_x86_64.S)");
#endif
#endif

#define kEmptyHashValue 0
#define kNormalizeStepMin (64*mb)
#define kMaxPossibleValForNormalize ((UInt32)-1)

#if 1  /* store a few bits of hashed string in every HT4 hash entry, making search ~20% faster */
#define getMatch(p,x)            ((x) & (p)->MatchMask)
#define getTag(p,x)              ((x) & (p)->TagMask)
static inline UInt32 lzf_read_u32(const void *ptr) { UInt32 v; memcpy(&v, ptr, sizeof(v)); return v; }
#define computeTag(p,ptr)        (((lzf_read_u32(ptr)) * (UInt32)123456791)  &  (p)->TagMask)
#define saveMatch(pos,tag)       ((pos) + (tag))
#define kMaxValForNormalize(p)   ((p)->MatchMask)
#else
#define getMatch(p,x)            (x)
#define getTag(p,x)              0
#define computeTag(p,ptr)        0
#define saveMatch(pos,tag)       (pos)
#define kMaxValForNormalize(p)   kMaxPossibleValForNormalize
#endif

static void LzInWindow_Free(CMatchFinder *p, ISzAlloc *alloc)
{
  if (!p->directInput)
  {
    alloc->Free(alloc, p->bufferBase);
    p->bufferBase = 0;
  }
}

/* keepSizeBefore + keepSizeAfter + keepSizeReserv must be < 4G) */

static int LzInWindow_Create(CMatchFinder *p, UInt32 keepSizeReserv, ISzAlloc *alloc)
{
  UInt32 blockSize = p->keepSizeBefore + p->keepSizeAfter + keepSizeReserv;
  if (p->directInput)
  {
    p->blockSize = blockSize;
    return 1;
  }
  if (p->bufferBase == 0 || p->blockSize != blockSize)
  {
    LzInWindow_Free(p, alloc);
    p->blockSize = blockSize;
    p->bufferBase = (Byte *)alloc->Alloc(alloc, (size_t)blockSize);
  }
  return (p->bufferBase != 0);
}

Byte *MatchFinder_GetPointerToCurrentPos(CMatchFinder *p) { return p->buffer; }
Byte MatchFinder_GetIndexByte(CMatchFinder *p, Int32 index) { return p->buffer[index]; }

UInt32 MatchFinder_GetNumAvailableBytes(CMatchFinder *p) { return p->streamPos - p->pos; }

void MatchFinder_ReduceOffsets(CMatchFinder *p, UInt32 subValue)
{
  p->posLimit -= subValue;
  p->pos -= subValue;
  p->streamPos -= subValue;
}

static void MatchFinder_ReadBlock(CMatchFinder *p)
{
  if (p->streamEndWasReached || p->result != SZ_OK)
    return;
  if (p->directInput)
  {
    UInt32 curSize = 0xFFFFFFFF - p->streamPos;
    if (curSize > p->directInputRem)
      curSize = (UInt32)p->directInputRem;
    p->directInputRem -= curSize;
    p->streamPos += curSize;
    if (p->directInputRem == 0)
      p->streamEndWasReached = 1;
    return;
  }
  for (;;)
  {
    Byte *dest = p->buffer + (p->streamPos - p->pos);
    size_t size = (p->bufferBase + p->blockSize - dest);
    if (size == 0)
      return;
    p->result = p->stream->Read(p->stream, dest, &size);
    if (p->result != SZ_OK)
      return;
    if (size == 0)
    {
      p->streamEndWasReached = 1;
      return;
    }
    p->streamPos += (UInt32)size;
    if (p->streamPos - p->pos > p->keepSizeAfter)
      return;
  }
}

void MatchFinder_MoveBlock(CMatchFinder *p)
{
  memmove(p->bufferBase,
    p->buffer - p->keepSizeBefore,
    (size_t)(p->streamPos - p->pos + p->keepSizeBefore));
  p->buffer = p->bufferBase + p->keepSizeBefore;
}

int MatchFinder_NeedMove(CMatchFinder *p)
{
  if (p->directInput)
    return 0;
  /* if (p->streamEndWasReached) return 0; */
  return ((size_t)(p->bufferBase + p->blockSize - p->buffer) <= p->keepSizeAfter);
}

void MatchFinder_ReadIfRequired(CMatchFinder *p)
{
  if (p->streamEndWasReached)
    return;
  if (p->keepSizeAfter >= p->streamPos - p->pos)
    MatchFinder_ReadBlock(p);
}

static void MatchFinder_CheckAndMoveAndRead(CMatchFinder *p)
{
  if (MatchFinder_NeedMove(p))
    MatchFinder_MoveBlock(p);
  MatchFinder_ReadBlock(p);
}

static void MatchFinder_SetDefaultSettings(CMatchFinder *p)
{
  p->cutValue = 32;
  p->btMode = MF_BinaryTree;
  p->numHashBytes = 4;
  p->bigHash = 0;
}

#define kCrcPoly 0xEDB88320

void MatchFinder_Construct(CMatchFinder *p)
{
  UInt32 i;
  p->bufferBase = 0;
  p->directInput = 0;
  p->hash = 0;
  p->son = 0;
  MatchFinder_SetDefaultSettings(p);
#ifdef FA_MF_ASM
  fa_x86_64_cpu_init();
#endif

  for (i = 0; i < 256; i++)
  {
    UInt32 r = i;
    int j;
    for (j = 0; j < 8; j++)
      r = (r >> 1) ^ (kCrcPoly & ~((r & 1) - 1));
    p->crc[i] = r;
  }
}

static void MatchFinder_FreeThisClassMemory(CMatchFinder *p, ISzAlloc *alloc)
{
  alloc->Free(alloc, p->hash);
  alloc->Free(alloc, p->son);
  p->hash = 0;
  p->son  = 0;
}

void MatchFinder_Free(CMatchFinder *p, ISzAlloc *alloc)
{
  MatchFinder_FreeThisClassMemory(p, alloc);
  LzInWindow_Free(p, alloc);
}

static CLzRef* AllocRefs(size_t num, ISzAlloc *alloc)
{
  size_t sizeInBytes = num * sizeof(CLzRef);
  if (sizeInBytes / sizeof(CLzRef) != num)
    return 0;
  return (CLzRef *)alloc->Alloc(alloc, sizeInBytes);
}

int MatchFinder_Create(CMatchFinder *p, UInt32 historySize, UInt32 hashSize,
    UInt32 keepAddBufferBefore, UInt32 matchMaxLen, UInt32 keepAddBufferAfter,
    ISzAlloc *alloc)
{
  UInt32 sizeReserv, historyAddSize;  int matchBits;

  sizeReserv = (keepAddBufferBefore + matchMaxLen + keepAddBufferAfter) / 2 + (1 << 19);
  /* we need one additional byte, since we use MoveBlock after pos++ and before dictionary using */
  p->keepSizeBefore = historySize + keepAddBufferBefore + 1;
  p->keepSizeAfter  = matchMaxLen + keepAddBufferAfter;

  if (p->keepSizeBefore + sizeReserv + p->keepSizeAfter  >  kMaxPossibleValForNormalize - kNormalizeStepMin)
  {
    MatchFinder_Free(p, alloc);
    return 0;
  }

  /* Additional buffer space to make sure that we always have at least historySize available */
  if (p->btMode == MF_HashTable)
    historyAddSize  =  historySize < 1*gb?  historySize/4  :  historySize/8;
  else
    historyAddSize  =  historySize < 1*gb?  historySize/2  :  historySize/4;

  /* The entire buffer cannot be larger than kMaxPossibleValForNormalize-kNormalizeStepMin bytes */
  sizeReserv  +=  mymin (historyAddSize,  kMaxPossibleValForNormalize - kNormalizeStepMin - (p->keepSizeBefore + sizeReserv + p->keepSizeAfter));

  /* Number of bits occupied by match index in hash tables, +1 to reduce number of MatchFinder_Normalize() calls */
  matchBits    = p->btMode != MF_HashTable ?  32  :  mymax(26, 1 + 1+lb((p->keepSizeBefore + sizeReserv + p->keepSizeAfter)));
  p->MatchMask = matchBits >= 32 ?  (UInt32)-1  :  ((UInt32)1<<matchBits)-1;
  p->TagMask   = ~p->MatchMask;

  p->matchMaxLen = matchMaxLen;
  hashSize /= sizeof(CLzRef);                                      // convert bytes to hashtable entries
  if (p->btMode==MF_HashTable && (p->cutValue == 0 || hashSize / p->cutValue < 2))
    return 0;
  p->hashMask =  p->btMode==MF_HashTable? hashSize/p->cutValue-1   // every hash slot contains cutValue entries with the same hash value
                                        : hashSize-1;
  p->fixedHashSize = 0;
  if (p->numHashBytes > 2)   p->fixedHashSize += kHash2Size;
  if (p->numHashBytes > 3)   p->fixedHashSize += kHash3Size;
  if (p->numHashBytes > 4)   p->fixedHashSize += kHash4Size;

  {
    UInt32 prevHashSizeSum = p->hashSizeSum;
    size_t prevNumSons     = p->numSons;
    p->historySize = historySize;
    p->hashSizeSum = hashSize + p->fixedHashSize;
    p->cyclicBufferSize = historySize + 1;
    p->numSons = p->btMode==MF_BinaryTree ? p->cyclicBufferSize * size_t(2)
               : p->btMode==MF_HashChain  ? p->cyclicBufferSize
                                          : 0;

    if (p->hash != 0 && prevHashSizeSum == p->hashSizeSum &&
       (p->son  != 0 || prevNumSons == 0) && prevNumSons == p->numSons)
    {
      if (LzInWindow_Create(p, sizeReserv, alloc))
        return 1;
    }
    else
    {
      MatchFinder_FreeThisClassMemory(p, alloc);

      // Allocate larger block first (either dictionary or hash+son)
      if (p->keepSizeBefore + p->keepSizeAfter + sizeReserv  >  (p->hashSizeSum + p->numSons) * sizeof(CLzRef))
      {
        if (LzInWindow_Create(p, sizeReserv, alloc))
        {
          p->hash = AllocRefs(p->hashSizeSum, alloc);
          p->son  = p->numSons? AllocRefs(p->numSons, alloc) : 0;
          if (p->hash != 0  &&  (p->numSons==0 || p->son!=0))
            return 1;
        }
      }
      else
      {
        p->son  = p->numSons? AllocRefs(p->numSons, alloc) : 0;
        p->hash = AllocRefs(p->hashSizeSum, alloc);
        if (p->hash != 0  &&  (p->numSons==0 || p->son!=0))
          if (LzInWindow_Create(p, sizeReserv, alloc))
            return 1;
      }
    }
  }

  MatchFinder_Free(p, alloc);
  return 0;
}

static void MatchFinder_SetLimits(CMatchFinder *p)
{
  UInt32 limit = kMaxValForNormalize(p) - p->pos;
  UInt32 limit2 = p->cyclicBufferSize - p->cyclicBufferPos;
  if (limit2 < limit)
    limit = limit2;
  limit2 = p->streamPos - p->pos;
  if (limit2 <= p->keepSizeAfter)
  {
    if (limit2 > 0)
      limit2 = 1;
  }
  else
    limit2 -= p->keepSizeAfter;
  if (limit2 < limit)
    limit = limit2;
  {
    UInt32 lenLimit = p->streamPos - p->pos;
    if (lenLimit > p->matchMaxLen)
      lenLimit = p->matchMaxLen;
    p->lenLimit = lenLimit;
  }
  p->posLimit = p->pos + limit;
}

void MatchFinder_Init(CMatchFinder *p)
{
  UInt32 i;
  for (i = 0; i < p->hashSizeSum; i++)
    p->hash[i] = kEmptyHashValue;
  p->cyclicBufferPos = 0;
  p->buffer = p->bufferBase;
  p->pos = p->streamPos = p->cyclicBufferSize;
  p->result = SZ_OK;
  p->streamEndWasReached = 0;
  MatchFinder_ReadBlock(p);
  MatchFinder_SetLimits(p);
}

static UInt32 MatchFinder_GetSubValue(CMatchFinder *p)
{
  return p->pos - p->historySize - 1;
}

void MatchFinder_Normalize3(CMatchFinder *p, UInt32 subValue, CLzRef *items, size_t numItems, int btMode)
{
  size_t i;
  if (btMode==MF_HashTable)
  {
    for (i = 0; i < numItems; i++)
    {
      UInt32 value = items[i];
      if (getMatch(p,value) <= subValue)
        value = kEmptyHashValue;
      else
        value -= subValue;
      items[i] = value;
    }
  }
  else
  {
    for (i = 0; i < numItems; i++)
    {
      UInt32 value = items[i];
      if (value <= subValue)
        value = kEmptyHashValue;
      else
        value -= subValue;
      items[i] = value;
    }
  }
}

static void MatchFinder_Normalize(CMatchFinder *p)
{
  UInt32 subValue = MatchFinder_GetSubValue(p);
  MatchFinder_Normalize3(p, subValue, p->hash, p->hashSizeSum, p->btMode);
  MatchFinder_Normalize3(p, subValue, p->son,  p->numSons,     p->btMode);
  MatchFinder_ReduceOffsets(p, subValue);
}

static void MatchFinder_CheckLimits(CMatchFinder *p)
{
  if (p->pos == kMaxValForNormalize(p))
    MatchFinder_Normalize(p);
  if (!p->streamEndWasReached && p->keepSizeAfter == p->streamPos - p->pos)
    MatchFinder_CheckAndMoveAndRead(p);
  if (p->cyclicBufferPos == p->cyclicBufferSize)
    p->cyclicBufferPos = 0;
  MatchFinder_SetLimits(p);
}

static UInt32 * Hc_GetMatchesSpec(UInt32 lenLimit, UInt32 curMatch, UInt32 pos, const Byte *cur, CLzRef *son,
    UInt32 _cyclicBufferPos, UInt32 _cyclicBufferSize, UInt32 cutValue,
    UInt32 *distances, UInt32 maxLen)
{
  son[_cyclicBufferPos] = curMatch;
  for (;;)
  {
    UInt32 delta = pos - curMatch;
    if (cutValue-- == 0 || delta >= _cyclicBufferSize)
      return distances;
    {
      const Byte *pb = cur - delta;
      curMatch = son[_cyclicBufferPos - delta + ((delta > _cyclicBufferPos) ? _cyclicBufferSize : 0)];
      if (pb[maxLen] == cur[maxLen] && *pb == *cur)
      {
        UInt32 len = LzExt (pb, cur, 1, lenLimit);
        if (maxLen < len)
        {
          *distances++ = maxLen = len;
          *distances++ = delta - 1;
          if (len == lenLimit)
            return distances;
        }
      }
    }
  }
}


/* PERF: Bit-exact Ht_GetMatchesSpec, rewritten in two phases.
 * The original code traverses a row of cutValue entries, shifting by one slot at each step
 * (head insertion), inspecting only entries with matching tags.
 * Here: (1) entries with matching tags are identified via SIMD comparison (SSE2) as a bitmask,
 * then processed in the SAME order with identical early-exit conditions
 * (break on delta >= cyclicBufferSize or len == lenLimit); (2) row shifting is performed
 * with a single memmove of entries [0..k-1] -> [1..k] (where k = break index or cutValue-1),
 * overwriting the old entry k exactly as in the original code. */
#if defined(__SSE2__)
#include <emmintrin.h>
#endif
#define HT_SIMD_MIN_ROW 8
static inline UInt32 Ht_TagBits32 (const UInt32 *r, UInt32 cnt, UInt32 tagMask, UInt32 tag)
{
  UInt32 bits = 0, j = 0;
#if defined(__SSE2__)
  const __m128i m = _mm_set1_epi32 ((int)tagMask), t = _mm_set1_epi32 ((int)tag);
  for (; j + 4 <= cnt; j += 4)
    bits |= (UInt32)_mm_movemask_ps (_mm_castsi128_ps (_mm_cmpeq_epi32 (
              _mm_and_si128 (_mm_loadu_si128 ((const __m128i*)(r + j)), m), t))) << j;
#endif
  for (; j < cnt; j++)
    bits |= (UInt32)((r[j] & tagMask) == tag) << j;
  return bits;
}

static UInt32 * Ht_GetMatchesSpec(CMatchFinder *p, UInt32 lenLimit, UInt32 *curMatchPtr, UInt32 pos, const Byte *cur, CLzRef *son,
    UInt32 _cyclicBufferPos, UInt32 _cyclicBufferSize, UInt32 cutValue,
    UInt32 *distances, UInt32 maxLen)
{
#ifdef FA_MF_ASM
  /* Long rows only. Measured on the match finder alone (bench/mf_bench, paired runs):
     mc8 +10%, mc32 +3% (the inlined C code wins: no call/setup, and its 4-byte row
     stores forward better), mc64 -4%, mc128 -9%, mc256 -8% (the 32-entry tag scan and the
     vector row shift win). The default bit-exact profiles (mc4/mc8/mc32) therefore keep the C code. */
  if (cutValue >= 64)
  {
    LzfHtArgs a;
    a.row = curMatchPtr;  a.cur = cur;  a.distances = distances;  a.n = cutValue;
    a.tag = computeTag(p,cur);  a.tagMask = p->TagMask;  a.newEntry = saveMatch(pos,a.tag);
    a.cyclicBufferSize = _cyclicBufferSize;  a.lenLimit = lenLimit;  a.maxLen = maxLen;
    (void)son;  (void)_cyclicBufferPos;
    return lzf_ht_getmatches (&a);
  }
#endif
  if (cutValue <= HT_SIMD_MIN_ROW)
  {
    /* short rows (e.g. mc4 in -m3): original loop, memmove call would have higher overhead */
    UInt32 *lastMatchPtr = curMatchPtr + cutValue;
    UInt32 tag = computeTag(p,cur);
    UInt32 prevMatch = saveMatch(pos,tag);
    do {
      UInt32 curMatch = *curMatchPtr;   *curMatchPtr++ = prevMatch;   prevMatch = curMatch;
      if (getTag(p,curMatch) != tag)   continue;
      curMatch = getMatch(p,curMatch);
      UInt32 delta = pos - curMatch;
      if (delta >= _cyclicBufferSize)
        break;
      const Byte *pb = cur - delta;
      if (pb[maxLen] == cur[maxLen]  &&  lzf_read_u32(pb) == lzf_read_u32(cur))
      {
        UInt32 len = LzExt (pb, cur, sizeof(UInt32), lenLimit);
        if (len == lenLimit)
        {
          *distances++ = len;
          *distances++ = delta - 1;
          break;
        }
        if (len > maxLen)
        {
          *distances++ = maxLen = len;
          *distances++ = delta - 1;
        }
      }
    } while (curMatchPtr < lastMatchPtr);
    return distances;
  }
  UInt32 *row = curMatchPtr;
  UInt32 n = cutValue;
  UInt32 tag = computeTag(p,cur);
  UInt32 newEntry = saveMatch(pos,tag);
  UInt32 last = n - 1;                              /* break index */
  UInt32 base;
  for (base = 0; base < n; base += 32)
  {
    UInt32 cnt = n - base;  if (cnt > 32) cnt = 32;
    UInt32 bits = Ht_TagBits32 (row + base, cnt, p->TagMask, tag);
    while (bits)
    {
      UInt32 i = base + (UInt32)__builtin_ctz (bits);   bits &= bits - 1;
      UInt32 curMatch = getMatch(p,row[i]);
      UInt32 delta = pos - curMatch;
      if (delta >= _cyclicBufferSize)  { last = i;  goto done; }
      const Byte *pb = cur - delta;
      if (pb[maxLen] == cur[maxLen]  &&  lzf_read_u32(pb) == lzf_read_u32(cur))
      {
        UInt32 len = LzExt (pb, cur, sizeof(UInt32), lenLimit);
        if (len == lenLimit)
        {
          *distances++ = len;
          *distances++ = delta - 1;
          last = i;  goto done;
        }
        if (len > maxLen)
        {
          *distances++ = maxLen = len;
          *distances++ = delta - 1;
        }
      }
    }
  }
done:
  memmove (row + 1, row, (size_t)last * sizeof(UInt32));
  row[0] = newEntry;
  return distances;
}

UInt32 * GetMatchesSpec1(UInt32 lenLimit, UInt32 curMatch, UInt32 pos, const Byte *cur, CLzRef *son,
    UInt32 _cyclicBufferPos, UInt32 _cyclicBufferSize, UInt32 cutValue,
    UInt32 *distances, UInt32 maxLen)
{
#ifdef FA_MF_ASM
  {
    LzfBtArgs a;
    a.cur = cur;  a.son = son;  a.distances = distances;  a.lenLimit = lenLimit;  a.curMatch = curMatch;
    a.pos = pos;  a.cyclicBufferPos = _cyclicBufferPos;  a.cyclicBufferSize = _cyclicBufferSize;
    a.cutValue = cutValue;  a.maxLen = maxLen;
    return lzf_bt_getmatches (&a);
  }
#endif
  CLzRef *ptr0 = son + ((size_t)_cyclicBufferPos << 1) + 1;
  CLzRef *ptr1 = son + ((size_t)_cyclicBufferPos << 1);
  UInt32 len0 = 0, len1 = 0;
  for (;;)
  {
    UInt32 delta = pos - curMatch;
    if (cutValue-- == 0 || delta >= _cyclicBufferSize)
    {
      *ptr0 = *ptr1 = kEmptyHashValue;
      return distances;
    }
    {
      size_t index = (_cyclicBufferPos - delta + ((delta > _cyclicBufferPos) ? _cyclicBufferSize : 0));
      CLzRef *pair = son + (index << 1);  prefetch(*pair);
      const Byte *pb = cur - delta;
      UInt32 len = (len0 < len1 ? len0 : len1);
      if (pb[len] == cur[len])
      {
        if (++len != lenLimit && pb[len] == cur[len])
          len = LzExt (pb, cur, len+1, lenLimit);
        if (maxLen < len)
        {
          *distances++ = maxLen = len;
          *distances++ = delta - 1;
          if (len == lenLimit)
          {
            *ptr1 = pair[0];
            *ptr0 = pair[1];
            return distances;
          }
        }
      }
      if (pb[len] < cur[len])
      {
        *ptr1 = curMatch;
        ptr1 = pair + 1;
        curMatch = *ptr1;
        len1 = len;
      }
      else
      {
        *ptr0 = curMatch;
        ptr0 = pair;
        curMatch = *ptr0;
        len0 = len;
      }
    }
  }
}

static void SkipMatchesSpec(UInt32 lenLimit, UInt32 curMatch, UInt32 pos, const Byte *cur, CLzRef *son,
    UInt32 _cyclicBufferPos, UInt32 _cyclicBufferSize, UInt32 cutValue)
{
#ifdef FA_MF_ASM
  {
    LzfBtArgs a;
    a.cur = cur;  a.son = son;  a.distances = 0;  a.lenLimit = lenLimit;  a.curMatch = curMatch;
    a.pos = pos;  a.cyclicBufferPos = _cyclicBufferPos;  a.cyclicBufferSize = _cyclicBufferSize;
    a.cutValue = cutValue;  a.maxLen = 0;
    lzf_bt_skip (&a);
    return;
  }
#endif
  CLzRef *ptr0 = son + ((size_t)_cyclicBufferPos << 1) + 1;
  CLzRef *ptr1 = son + ((size_t)_cyclicBufferPos << 1);
  UInt32 len0 = 0, len1 = 0;
  for (;;)
  {
    UInt32 delta = pos - curMatch;
    if (cutValue-- == 0 || delta >= _cyclicBufferSize)
    {
      *ptr0 = *ptr1 = kEmptyHashValue;
      return;
    }
    {
      size_t index = (_cyclicBufferPos - delta + ((delta > _cyclicBufferPos) ? _cyclicBufferSize : 0));
      CLzRef *pair = son + (index << 1);  prefetch(*pair);
      const Byte *pb = cur - delta;
      UInt32 len = (len0 < len1 ? len0 : len1);
      if (pb[len] == cur[len])
      {
        len = LzExt (pb, cur, len+1, lenLimit);
        {
          if (len == lenLimit)
          {
            *ptr1 = pair[0];
            *ptr0 = pair[1];
            return;
          }
        }
      }
      if (pb[len] < cur[len])
      {
        *ptr1 = curMatch;
        ptr1 = pair + 1;
        curMatch = *ptr1;
        len1 = len;
      }
      else
      {
        *ptr0 = curMatch;
        ptr0 = pair;
        curMatch = *ptr0;
        len0 = len;
      }
    }
  }
}

#define MOVE_POS \
  ++p->cyclicBufferPos; \
  p->buffer++; \
  if (++p->pos == p->posLimit) MatchFinder_CheckLimits(p);

#define MOVE_POS_RET MOVE_POS return offset;

static void MatchFinder_MovePos(CMatchFinder *p) { MOVE_POS; }

#define GET_MATCHES_HEADER2(minLen, ret_op) \
  UInt32 lenLimit; UInt32 hashValue; const Byte *cur; UInt32 curMatch; \
  lenLimit = p->lenLimit; { if (lenLimit < minLen) { MatchFinder_MovePos(p); ret_op; }} \
  cur = p->buffer;

#define GET_MATCHES_HEADER(minLen) GET_MATCHES_HEADER2(minLen, return 0)
#define SKIP_HEADER(minLen)        GET_MATCHES_HEADER2(minLen, continue)

#define MF_PARAMS(p) p->pos, p->buffer, p->son, p->cyclicBufferPos, p->cyclicBufferSize, p->cutValue

#define GET_MATCHES_FOOTER(offset, maxLen) \
  offset = (UInt32)(GetMatchesSpec1(lenLimit, curMatch, MF_PARAMS(p), \
  distances + offset, maxLen) - distances); MOVE_POS_RET;

#define SKIP_FOOTER \
  SkipMatchesSpec(lenLimit, curMatch, MF_PARAMS(p)); MOVE_POS;

static UInt32 Bt2_MatchFinder_GetMatches(CMatchFinder *p, UInt32 *distances)
{
  UInt32 offset;
  GET_MATCHES_HEADER(2)
  HASH2_CALC;
  curMatch = p->hash[hashValue];
  p->hash[hashValue] = p->pos;
  offset = 0;
  GET_MATCHES_FOOTER(offset, 1)
}

UInt32 Bt3Zip_MatchFinder_GetMatches(CMatchFinder *p, UInt32 *distances)
{
  UInt32 offset;
  GET_MATCHES_HEADER(3)
  HASH_ZIP_CALC;
  curMatch = p->hash[hashValue];
  p->hash[hashValue] = p->pos;
  offset = 0;
  GET_MATCHES_FOOTER(offset, 2)
}

static UInt32 Bt3_MatchFinder_GetMatches(CMatchFinder *p, UInt32 *distances)
{
  UInt32 hash2Value, delta2, maxLen, offset;
  GET_MATCHES_HEADER(3)

  HASH3_CALC;

  delta2 = p->pos - p->hash[hash2Value];
  curMatch = p->hash[kFix3HashSize + hashValue];

  p->hash[hash2Value] =
  p->hash[kFix3HashSize + hashValue] = p->pos;


  maxLen = 2;
  offset = 0;
  if (delta2 < p->cyclicBufferSize && *(cur - delta2) == *cur)
  {
    maxLen = LzExt (cur - delta2, cur, maxLen, lenLimit);
    distances[0] = maxLen;
    distances[1] = delta2 - 1;
    offset = 2;
    if (maxLen == lenLimit)
    {
      SkipMatchesSpec(lenLimit, curMatch, MF_PARAMS(p));
      MOVE_POS_RET;
    }
  }
  GET_MATCHES_FOOTER(offset, maxLen)
}

/* PERF (FA_MF_ASM): software-pipelined prefetching for the BT4 tree walk. The walk itself is
 * a chain of dependent cache misses that cannot be prefetched, but its STARTING points can:
 * at position pos we prefetch the hash4 head of pos+2, and - using the (already prefetched)
 * head of pos+1 - the son[] pair and the data of the root candidate of pos+1. These are pure
 * memory hints computed with plain reads (a stale head only makes a hint useless), so the
 * output is unchanged. Measured: -20% match finder time for BT4 on 6-12 MB inputs.
 * Only bytes inside lenLimit (i.e. available input) are read. */
#if (defined(FA_MF_ASM) || defined(LZF_PREFETCH_AHEAD)) && !defined(LZF_NO_PREFETCH_AHEAD)
#define LZF_PF_DIST 2
static inline void Bt4_PrefetchAhead (const CMatchFinder *p, const Byte *cur, UInt32 lenLimit)
{
  if (lenLimit >= 4 + LZF_PF_DIST)
  {
    {
      const Byte *c = cur + LZF_PF_DIST;
      UInt32 t = p->crc[c[0]] ^ c[1];
      UInt32 hv = (t ^ ((UInt32)c[2] << 8) ^ (p->crc[c[3]] << 5)) & p->hashMask;
      prefetch (p->hash[kFix4HashSize + hv]);
    }
    {
      const Byte *c = cur + 1;
      UInt32 t = p->crc[c[0]] ^ c[1];
      UInt32 hv = (t ^ ((UInt32)c[2] << 8) ^ (p->crc[c[3]] << 5)) & p->hashMask;
      UInt32 cm = p->hash[kFix4HashSize + hv];
      UInt32 delta = p->pos + 1 - cm;
      if (delta < p->cyclicBufferSize)
      {
        UInt32 cbp = p->cyclicBufferPos + 1;
        size_t index = (cbp - delta + ((delta > cbp) ? p->cyclicBufferSize : 0));
        prefetch (p->son[index << 1]);
        prefetch (*(c - delta));
      }
    }
  }
}
#else
#define Bt4_PrefetchAhead(p,cur,lenLimit)
#endif

static UInt32 Bt4_MatchFinder_GetMatches(CMatchFinder *p, UInt32 *distances)
{
  UInt32 hash2Value, hash3Value, delta2, delta3, maxLen, offset;
  GET_MATCHES_HEADER(4)

  HASH4_CALC;
  Bt4_PrefetchAhead (p, cur, lenLimit);

  delta2 = p->pos - p->hash[                hash2Value];
  delta3 = p->pos - p->hash[kFix3HashSize + hash3Value];
  curMatch = p->hash[kFix4HashSize + hashValue];

  p->hash[                hash2Value] =
  p->hash[kFix3HashSize + hash3Value] =
  p->hash[kFix4HashSize + hashValue] = p->pos;

  maxLen = 1;
  offset = 0;
  if (delta2 < p->cyclicBufferSize && *(cur - delta2) == *cur)
  {
    distances[0] = maxLen = 2;
    distances[1] = delta2 - 1;
    offset = 2;
  }
  if (delta2 != delta3 && delta3 < p->cyclicBufferSize && *(cur - delta3) == *cur)
  {
    maxLen = 3;
    distances[offset + 1] = delta3 - 1;
    offset += 2;
    delta2 = delta3;
  }
  if (offset != 0)
  {
    maxLen = LzExt (cur - delta2, cur, maxLen, lenLimit);
    distances[offset - 2] = maxLen;
    if (maxLen == lenLimit)
    {
      SkipMatchesSpec(lenLimit, curMatch, MF_PARAMS(p));
      MOVE_POS_RET;
    }
  }
  if (maxLen < 3)
    maxLen = 3;
  GET_MATCHES_FOOTER(offset, maxLen)
}

static UInt32 Hc4_MatchFinder_GetMatches(CMatchFinder *p, UInt32 *distances)
{
  UInt32 hash2Value, hash3Value, delta2, delta3, maxLen, offset;
  GET_MATCHES_HEADER(4)

  HASH4_CALC;

  delta2 = p->pos - p->hash[                hash2Value];
  delta3 = p->pos - p->hash[kFix3HashSize + hash3Value];
  curMatch = p->hash[kFix4HashSize + hashValue];

  p->hash[                hash2Value] =
  p->hash[kFix3HashSize + hash3Value] =
  p->hash[kFix4HashSize + hashValue] = p->pos;

  maxLen = 1;
  offset = 0;
  if (delta2 < p->cyclicBufferSize && *(cur - delta2) == *cur)
  {
    distances[0] = maxLen = 2;
    distances[1] = delta2 - 1;
    offset = 2;
  }
  if (delta2 != delta3 && delta3 < p->cyclicBufferSize && *(cur - delta3) == *cur)
  {
    maxLen = 3;
    distances[offset + 1] = delta3 - 1;
    offset += 2;
    delta2 = delta3;
  }
  if (offset != 0)
  {
    maxLen = LzExt (cur - delta2, cur, maxLen, lenLimit);
    distances[offset - 2] = maxLen;
    if (maxLen == lenLimit)
    {
      p->son[p->cyclicBufferPos] = curMatch;
      MOVE_POS_RET;
    }
  }
  if (maxLen < 3)
    maxLen = 3;
  offset = (UInt32)(Hc_GetMatchesSpec(lenLimit, curMatch, MF_PARAMS(p),
    distances + offset, maxLen) - (distances));
  MOVE_POS_RET
}

/* PERF: software prefetch of the HT4 hash row used by the NEXT position (cur+1).
 * The encoder visits positions sequentially (GetMatches or Skip for every byte), and the
 * row load is a random access into a table of tens of MB, i.e. a cache miss nearly every
 * time. Issuing the prefetch one position ahead overlaps that miss with the work done for
 * the current position. This is a pure memory hint: no data is modified, so the output is
 * unchanged. cur[4] is only read when at least 5 bytes are available (lenLimit >= 5). */
#ifndef prefetch
#  if defined(__GNUC__) || defined(__clang__)
#    define prefetch(var)   __builtin_prefetch(&(var))
#  elif defined(_MSC_VER)
#    include <xmmintrin.h>
#    define prefetch(var)   (_mm_prefetch((char*)&(var),_MM_HINT_T0))
#  else
#    define prefetch(var)   ((void)0)
#  endif
#endif

static inline void Ht4_PrefetchNextRow (const CMatchFinder *p, const Byte *cur, UInt32 lenLimit)
{
  if (lenLimit >= 5)
  {
    UInt32 t = p->crc[cur[1]] ^ cur[2];
    UInt32 hv = (t ^ ((UInt32)cur[3] << 8) ^ (p->crc[cur[4]] << 5)) & p->hashMask;
    const UInt32 *r = &p->hash[kFix4HashSize + (size_t)hv * p->cutValue];
    prefetch (*r);
    if (p->cutValue > 16)  prefetch (*(r + 16));
    prefetch (*(r + p->cutValue - 1));
  }
}

static UInt32 Ht4_MatchFinder_GetMatches(CMatchFinder *p, UInt32 *distances)
{
  UInt32 hash2Value, hash3Value, delta2, delta3, maxLen, offset;
  GET_MATCHES_HEADER(4)

  HASH4_CALC;
  Ht4_PrefetchNextRow (p, cur, lenLimit);

  delta2 = p->pos - p->hash[                hash2Value];
  delta3 = p->pos - p->hash[kFix3HashSize + hash3Value];

  p->hash[                hash2Value] =
  p->hash[kFix3HashSize + hash3Value] = p->pos;

  maxLen = 1;
  offset = 0;
  if (delta2 < p->cyclicBufferSize && *(cur - delta2) == *cur)
  {
    distances[0] = maxLen = 2;
    distances[1] = delta2 - 1;
    offset = 2;
  }
  if (delta2 != delta3 && delta3 < p->cyclicBufferSize && *(cur - delta3) == *cur)
  {
    maxLen = 3;
    distances[offset + 1] = delta3 - 1;
    offset += 2;
    delta2 = delta3;
  }
  if (offset != 0)
  {
    maxLen = LzExt (cur - delta2, cur, maxLen, lenLimit);
    distances[offset - 2] = maxLen;
    if (maxLen == lenLimit)
    {
      (void)curMatch;  ////p->son[p->cyclicBufferPos] = curMatch;
      MOVE_POS_RET;
    }
  }
  if (maxLen < 3)
    maxLen = 3;
  UInt32 *curMatchPtr = &(p->hash[kFix4HashSize + hashValue*p->cutValue]);   // First entry in hash table to check
  offset = (UInt32)(Ht_GetMatchesSpec(p, lenLimit, curMatchPtr, MF_PARAMS(p),
    distances + offset, maxLen) - (distances));
  MOVE_POS_RET
}

UInt32 Hc3Zip_MatchFinder_GetMatches(CMatchFinder *p, UInt32 *distances)
{
  UInt32 offset;
  GET_MATCHES_HEADER(3)
  HASH_ZIP_CALC;
  curMatch = p->hash[hashValue];
  p->hash[hashValue] = p->pos;
  offset = (UInt32)(Hc_GetMatchesSpec(lenLimit, curMatch, MF_PARAMS(p),
    distances, 2) - (distances));
  MOVE_POS_RET
}

static void Bt2_MatchFinder_Skip(CMatchFinder *p, UInt32 num)
{
  do
  {
    SKIP_HEADER(2)
    HASH2_CALC;
    curMatch = p->hash[hashValue];
    p->hash[hashValue] = p->pos;
    SKIP_FOOTER
  }
  while (--num != 0);
}

void Bt3Zip_MatchFinder_Skip(CMatchFinder *p, UInt32 num)
{
  do
  {
    SKIP_HEADER(3)
    HASH_ZIP_CALC;
    curMatch = p->hash[hashValue];
    p->hash[hashValue] = p->pos;
    SKIP_FOOTER
  }
  while (--num != 0);
}

static void Bt3_MatchFinder_Skip(CMatchFinder *p, UInt32 num)
{
  do
  {
    UInt32 hash2Value;
    SKIP_HEADER(3)
    HASH3_CALC;
    curMatch = p->hash[kFix3HashSize + hashValue];
    p->hash[hash2Value] =
    p->hash[kFix3HashSize + hashValue] = p->pos;
    SKIP_FOOTER
  }
  while (--num != 0);
}

static void Bt4_MatchFinder_Skip(CMatchFinder *p, UInt32 num)
{
  do
  {
    UInt32 hash2Value, hash3Value;
    SKIP_HEADER(4)
    HASH4_CALC;
    Bt4_PrefetchAhead (p, cur, lenLimit);
    curMatch = p->hash[kFix4HashSize + hashValue];
    p->hash[                hash2Value] =
    p->hash[kFix3HashSize + hash3Value] = p->pos;
    p->hash[kFix4HashSize + hashValue] = p->pos;
    SKIP_FOOTER
  }
  while (--num != 0);
}

static void Hc4_MatchFinder_Skip(CMatchFinder *p, UInt32 num)
{
  do
  {
    UInt32 hash2Value, hash3Value;
    SKIP_HEADER(4)
    HASH4_CALC;
    curMatch = p->hash[kFix4HashSize + hashValue];
    p->hash[                hash2Value] =
    p->hash[kFix3HashSize + hash3Value] =
    p->hash[kFix4HashSize + hashValue] = p->pos;
    p->son[p->cyclicBufferPos] = curMatch;
    MOVE_POS
  }
  while (--num != 0);
}

static void Ht4_MatchFinder_Skip(CMatchFinder *p, UInt32 num)
{
  do
  {
    UInt32 hash2Value, hash3Value;
    SKIP_HEADER(4)   (void)curMatch;
    HASH4_CALC;
    Ht4_PrefetchNextRow (p, cur, lenLimit);
    p->hash[                hash2Value] =
    p->hash[kFix3HashSize + hash3Value] = p->pos;
    {
      UInt32 *curMatchPtr  = &(p->hash[kFix4HashSize + hashValue * p->cutValue]);   // First entry in hash table to check
      UInt32 half = p->cutValue/2;                                                  // do{}while: at least 1
      if (half > HT_SIMD_MIN_ROW)
      {
        memmove (curMatchPtr + 1, curMatchPtr, (size_t)(half - 1) * sizeof(UInt32));
        curMatchPtr[0] = saveMatch (p->pos, computeTag(p,cur));
      }
      else
      {
        UInt32 *lastMatchPtr = curMatchPtr + half;
        UInt32 prevMatch = saveMatch (p->pos, computeTag(p,cur));
        do {
          UInt32 curMatch = *curMatchPtr;   *curMatchPtr++ = prevMatch;   prevMatch = curMatch;
        } while (curMatchPtr < lastMatchPtr);
      }
    }
    MOVE_POS
  }
  while (--num != 0);
}

void Hc3Zip_MatchFinder_Skip(CMatchFinder *p, UInt32 num)
{
  do
  {
    SKIP_HEADER(3)
    HASH_ZIP_CALC;
    curMatch = p->hash[hashValue];
    p->hash[hashValue] = p->pos;
    p->son[p->cyclicBufferPos] = curMatch;
    MOVE_POS
  }
  while (--num != 0);
}

void MatchFinder_CreateVTable(CMatchFinder *p, IMatchFinder *vTable)
{
  vTable->Init = (Mf_Init_Func)MatchFinder_Init;
  vTable->GetIndexByte = (Mf_GetIndexByte_Func)MatchFinder_GetIndexByte;
  vTable->GetNumAvailableBytes = (Mf_GetNumAvailableBytes_Func)MatchFinder_GetNumAvailableBytes;
  vTable->GetPointerToCurrentPos = (Mf_GetPointerToCurrentPos_Func)MatchFinder_GetPointerToCurrentPos;
  if (p->btMode==MF_HashChain)
  {
    vTable->GetMatches = (Mf_GetMatches_Func)Hc4_MatchFinder_GetMatches;
    vTable->Skip = (Mf_Skip_Func)Hc4_MatchFinder_Skip;
  }
  else if (p->btMode==MF_HashTable)
  {
    vTable->GetMatches = (Mf_GetMatches_Func)Ht4_MatchFinder_GetMatches;
    vTable->Skip = (Mf_Skip_Func)Ht4_MatchFinder_Skip;
  }
  else if (p->numHashBytes == 2)
  {
    vTable->GetMatches = (Mf_GetMatches_Func)Bt2_MatchFinder_GetMatches;
    vTable->Skip = (Mf_Skip_Func)Bt2_MatchFinder_Skip;
  }
  else if (p->numHashBytes == 3)
  {
    vTable->GetMatches = (Mf_GetMatches_Func)Bt3_MatchFinder_GetMatches;
    vTable->Skip = (Mf_Skip_Func)Bt3_MatchFinder_Skip;
  }
  else
  {
    vTable->GetMatches = (Mf_GetMatches_Func)Bt4_MatchFinder_GetMatches;
    vTable->Skip = (Mf_Skip_Func)Bt4_MatchFinder_Skip;
  }
}
