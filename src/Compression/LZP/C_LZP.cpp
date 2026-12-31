/* Quick&dirty LZP compresion algorithm, developed by Dmitry Shkarin.
   Original code: http://www.compression.ru/ds/lzp.rar
   In turn, this code is based on LZP preprocessor in GRZipII compression
     algorithm, developed by Ilya Grebnov, Ilya.Grebnov@magicssoft.ru.
   Original code: http://magicssoft.ru/content/download/GRZipII/GRZipIISRC.zip
*/

extern "C" {
#include "C_LZP.h"
}
#if defined(__linux__)
#include <sys/mman.h>
#endif

/* Buffers kept on the worker thread. lzp_decompress used to mmap and munmap
   the input, the output and the hash table on every block. */
static void lzp_hint_hugepage(void *p, size_t n)
{
#if defined(__linux__) && defined(MADV_HUGEPAGE)
    if (p && n >= (size_t)(2u << 20))
        (void)madvise(p, n, MADV_HUGEPAGE);
#else
    (void)p; (void)n;
#endif
}
struct LzpTlsBuf {
    BYTE *p;
    size_t cap;
    LzpTlsBuf() : p(0), cap(0) {}
    ~LzpTlsBuf() { BigFree(p); p = NULL; cap = 0; }
    BYTE *acquire(size_t need) {
        if (need == 0) return NULL;
        if (p && cap >= need) return p;
        BYTE *np = (BYTE *)BigAlloc(need);
        if (!np) return NULL;
        BigFree(p);
        p = np;
        cap = need;
        lzp_hint_hugepage(p, cap);
        return p;
    }
};
struct LzpTls {
    LzpTlsBuf in, out, ht;
};
static thread_local LzpTls lzp_tls;


/* 32-bit Rotates */
#if defined(FREEARC_WIN)

/* intrinsic rotate */
#include <stdlib.h>
#pragma intrinsic(_lrotr,_lrotl)
#define ROR(x,n) _lrotr(x,n)

#elif !defined(__STRICT_ANSI__) && defined(__GNUC__) && (defined(__i386__) || defined(__x86_64__)) && !defined(INTEL_CC) && !defined(LTC_NO_ASM)

static inline unsigned ROR(unsigned word, int i)
{
   asm ("rorl %%cl,%0"
      :"=r" (word)
      :"0" (word),"c" (i));
   return word;
}

#else

/* rotates the hard way */
#define ROR(x, y) ( ((((unsigned long)(x)&0xFFFFFFFFUL)>>(unsigned long)((y)&31)) | ((unsigned long)(x)<<(unsigned long)(32-((y)&31)))) & 0xFFFFFFFFUL)

#endif


/*------------------------------------------------------------------------------------*/
/* ������ ��������/����������, ���������� � ������������ ������ ����� ������ � ������ */
/*------------------------------------------------------------------------------------*/

/*                          tuned for PPMd
static const BYTE MO2MML[4] = {5,11,19,44};
static inline UINT GetMinMatchLen(UINT MaxOrder) {
    return (MaxOrder < 6)?(MO2MML[MaxOrder-2]):(CLAMP(10*MaxOrder-15,51,475));
}
*/
enum { LZP_MATCH_FLAG=0xB5 };

static inline UINT& lzpC(BYTE* p) { return *(UINT*)(p-4); }
static inline UINT  lzpH(UINT c,BYTE* p,int HashMask) {
//    return (c+11*(c >> 15)+13*lzpC(p-1)) & HashMask;
    return (c+5*ROR(c,17)+3*lzpC(p-1)) & HashMask;
}
#define LZP_INIT(HashSize,Pattern)                                               \
    UINT i, k, n1=1, n=1, HashMask=HashSize-1;                                   \
    BYTE *p, *InEnd=In+Size, *OutStart=Out;                                      \
    BYTE **HTable = (BYTE**) BigAlloc (HashSize * sizeof(BYTE*));                  \
    if (HTable==NULL)  return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;                 \
    for (i=0;i < HashSize;i++)              HTable[i]=Pattern+5;                 \
    lzpC(Out+4)=lzpC(In+4);                 lzpC(Out+8)=lzpC(In+8);              \
    i=lzpC(Out += 12)=lzpC(In += 12);       k=lzpH(i,Out,HashMask);

#ifndef FREEARC_DECOMPRESS_ONLY

/*
 * Optimized LZP encoder (bit-exact with the original Shkarin/Grebnov code kept in
 * LZPEncodeLegacy below and selectable with -DFREEARC_LZP_LEGACY_ENCODER).
 *
 * - Hash table stores 32-bit offsets from the start of the input block instead of raw
 *   64-bit pointers (Size is an UINT, so every position fits). The table shrinks by half,
 *   which lowers cache/TLB misses on the per-byte random lookup.
 * - Match length is computed 8 bytes at a time with XOR + count-trailing-zeros
 *   (little-endian targets), instead of 4-byte steps followed by a byte loop.
 *   Both compute the exact common prefix length capped at the end of input.
 * - The rotate used by the hash is written in portable C so the compiler emits a
 *   plain ROR and can schedule it (the inline asm version was opaque to the optimizer).
 * - Two-stage software prefetch: the hash bucket of the position LZP_PF bytes ahead,
 *   then the input bytes referenced by the bucket of the position LZP_PF2 bytes ahead.
 *   Prefetches are hints only; table contents and output are unaffected.
 *
 * The memory estimates of LZP_METHOD (GetCompressionMem/SetCompressionMem) intentionally still
 * count 8 bytes per hash bucket: they drive the automatic HashSizeLog/BlockSize selection, which
 * must stay identical to legacy FreeArc for archive parity.
 */
// Prefetch distances (bytes ahead): LZP_PF prefetches the hash bucket, LZP_PF2 (shorter, so
// the bucket is already cached) prefetches the input bytes the bucket currently points to.
// Tuned on the bench corpus; 0 disables a stage. Results do not depend on these values.
#ifndef LZP_PF
#define LZP_PF 64
#endif
#ifndef LZP_PF2
#define LZP_PF2 16
#endif

#if defined(__GNUC__) || defined(__clang__)
#define LZP_PREFETCH(addr)  __builtin_prefetch (addr)
#else
#define LZP_PREFETCH(addr)  ((void)0)
#endif

static inline UINT lzpLoad32 (const BYTE *p)            { UINT x; memcpy (&x, p, 4); return x; }
static inline UINT lzpRor17  (UINT c)                   { return (c >> 17) | (c << 15); }
// Hash of the context ending just before position p, given c = 4 bytes p[-4..-1]
static inline UINT lzpHash   (UINT c, const BYTE *p, UINT HashMask)
{
    return (c + 5*lzpRor17(c) + 3*lzpLoad32(p-5)) & HashMask;
}

// Length of the common prefix of a[] and b[], at most avail bytes. b < a, both readable up to a+avail.
static inline UINT lzpMatchLen (const BYTE *a, const BYTE *b, size_t avail)
{
    size_t j = 0;
#if defined(FREEARC_INTEL_BYTE_ORDER) && defined(__GNUC__)
    while (j + 8 <= avail) {
        unsigned long long x, y;
        memcpy (&x, a+j, 8);  memcpy (&y, b+j, 8);
        if (x != y)  return (UINT)(j + (__builtin_ctzll (x ^ y) >> 3));
        j += 8;
    }
#endif
    while (j < avail && a[j] == b[j])  j++;
    return (UINT)j;
}

int LZPEncode(BYTE* In,UINT Size,BYTE* Out,int MinLen,int HashSize,int Barrier,int SmallestLen)
{
    BYTE* OutEnd=Out+Size;   if (Size<32)  return 0;
    UINT i, k, n1=1, n=1, HashMask=HashSize-1;
    BYTE *InEnd=In+Size, *OutStart=Out, *Base=In;
    UINT *HTable = (UINT*) BigAlloc (HashSize * sizeof(UINT));
    if (HTable==NULL)  return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
    for (i=0;i < (UINT)HashSize;i++)        HTable[i]=5;          // == Pattern+5 of the original code
    memcpy (Out, In, 12);   Out += 12;   In += 12;
    i=lzpLoad32(In-4);                      k=lzpHash(i,In,HashMask);
    do {
        BYTE *p = Base + HTable[k];         int ml;
#if LZP_PF > 0
        if (In+LZP_PF <= InEnd)
            LZP_PREFETCH (&HTable[lzpHash(lzpLoad32(In+LZP_PF-4), In+LZP_PF, HashMask)]);
#endif
#if LZP_PF2 > 0
        if (In+LZP_PF2 <= InEnd)
            LZP_PREFETCH (Base + HTable[lzpHash(lzpLoad32(In+LZP_PF2-4), In+LZP_PF2, HashMask)] - 4);
#endif
        if ( !--n )  { HTable[k]=(UINT)(In-Base);  n=n1; }
        if (i != lzpLoad32(p-4))            *Out++ = *In++;
        else if ((ml = In-p>Barrier? SmallestLen:MinLen), (In+ml <= InEnd && lzpLoad32(p+ml-4) == lzpLoad32(In+ml-4))) {
            i = lzpMatchLen (In, p, InEnd-In);
            if (i < (UINT)ml)               goto MATCH_NOT_FOUND;
            HTable[k]=(UINT)(In-Base);      n1 += (In-p > (n1+1)*HashSize && n1 < 7);
            *Out++ = LZP_MATCH_FLAG;        In += (k=i);
            for (i -= ml;i>=254 && Out<OutEnd;i -= 254)
                    *--OutEnd = 0;
            *--OutEnd = i+1;
            while(int(k -= 2*n1+1) > 0)     HTable[lzpHash(lzpLoad32(In-k-4),In-k,HashMask)]=(UINT)(In-k-Base);
        } else {
MATCH_NOT_FOUND:
            if ((*Out++ = *In++) == LZP_MATCH_FLAG)
                    *--OutEnd = 255;
        }
        k=lzpHash(i=lzpLoad32(In-4),In,HashMask);
    } while (In<InEnd && Out<OutEnd);
    BigFree(HTable);
    if (Out >= OutEnd)       return 0;
    memmove(Out,OutEnd,OutStart+Size-OutEnd);
    return Size-(OutEnd-Out);
}

#ifdef FREEARC_LZP_LEGACY_ENCODER
#define LZPEncode LZPEncodeLegacy
#endif
// Original encoder, kept as the reference implementation (enable with -DFREEARC_LZP_LEGACY_ENCODER)
int LZPEncodeLegacy(BYTE* In,UINT Size,BYTE* Out,int MinLen,int HashSize,int Barrier,int SmallestLen)
{
    BYTE* OutEnd=Out+Size;   if (Size<32)  return 0;
    LZP_INIT(HashSize,In);
    do {
        p=HTable[k];                        int ml;
        if ( !--n )  { HTable[k]=In;        n=n1; }
        if (i != lzpC(p))                   *Out++ = *In++;
        else if ((ml = In-p>Barrier? SmallestLen:MinLen), (In+ml <= InEnd && lzpC(p+ml) == lzpC(In+ml))) {
            for (i=4;In+i <= InEnd && lzpC(p+i) == lzpC(In+i);i += 4)
                    ;
            for (i -= 4;In+i < InEnd && In[i] == p[i];i++)
                    ;
            if (i < ml)                     goto MATCH_NOT_FOUND;
            HTable[k]=In;                   n1 += (In-p > (n1+1)*HashSize && n1 < 7);
            *Out++ = LZP_MATCH_FLAG;        In += (k=i);
            for (i -= ml;i>=254 && Out<OutEnd;i -= 254)
                    *--OutEnd = 0;
            *--OutEnd = i+1;
            while(int(k -= 2*n1+1) > 0)     HTable[lzpH(lzpC(In-k),In-k,HashMask)]=In-k;
        } else {
MATCH_NOT_FOUND:
            if ((*Out++ = *In++) == LZP_MATCH_FLAG)
                    *--OutEnd = 255;
        }
        k=lzpH(i=lzpC(In),In,HashMask);
    } while (In<InEnd && Out<OutEnd);
    BigFree(HTable);
    if (Out >= OutEnd)       return 0;
    memmove(Out,OutEnd,OutStart+Size-OutEnd);
    return Size-(OutEnd-Out);
}
#endif  // !defined (FREEARC_DECOMPRESS_ONLY)

#if defined(__GNUC__) || defined(__clang__)
#define LZP_DEC_PREFETCH_R(addr) __builtin_prefetch((addr), 0, 3)
#define LZP_DEC_PREFETCH_W(addr) __builtin_prefetch((addr), 1, 3)
#else
#define LZP_DEC_PREFETCH_R(addr) ((void)0)
#define LZP_DEC_PREFETCH_W(addr) ((void)0)
#endif

static inline UINT lzpDecLoad32 (const BYTE *p) { UINT x; memcpy (&x, p, 4); return x; }
static inline UINT lzpDecRor17  (UINT c)        { return (c >> 17) | (c << 15); }
static inline UINT lzpDecHash   (UINT c, const BYTE *p, UINT HashMask)
{
    return (c + 5u * lzpDecRor17(c) + 3u * lzpDecLoad32(p - 5)) & HashMask;
}

/* Copy len bytes from p to Out and apply the same HTable stores as the
   original byte loop using compact 32-bit offsets from OutStart. */
static inline void lzpApplyHashUpdates(BYTE *base, const BYTE *OutStart, UINT len, UINT n1, UINT *HTable, UINT HashMask)
{
    const UINT period = 2u * n1 + 1u;
    if (len >= 5)
        LZP_DEC_PREFETCH_R(&HTable[lzpDecHash(lzpDecLoad32(base + len - 4), base + len, HashMask)]);
    if (period >= len) return;
    enum { PIPE = 4 };
    UINT hs[PIPE] = {0, 0, 0, 0};
    BYTE *ps[PIPE] = {0, 0, 0, 0};
    int n = 0;
    UINT u = period;
    for (; n < PIPE && u < len; ++n, u += period) {
        ps[n] = base + u;
        hs[n] = lzpDecHash(lzpDecLoad32(ps[n] - 4), ps[n], HashMask);
        LZP_DEC_PREFETCH_W(&HTable[hs[n]]);
    }
    if (n < PIPE) {
        for (int i = 0; i < n; i++) HTable[hs[i]] = (UINT)(ps[i] - OutStart);
        return;
    }
    int rd = 0;
    while (u < len) {
        HTable[hs[rd]] = (UINT)(ps[rd] - OutStart);
        BYTE *at = base + u;
        UINT h = lzpDecHash(lzpDecLoad32(at - 4), at, HashMask);
        LZP_DEC_PREFETCH_W(&HTable[h]);
        hs[rd] = h;
        ps[rd] = at;
        rd = (rd + 1) & (PIPE - 1);
        u += period;
    }
    for (int i = 0; i < PIPE; i++) {
        HTable[hs[rd]] = (UINT)(ps[rd] - OutStart);
        rd = (rd + 1) & (PIPE - 1);
    }
}

static inline void lzpDecodeMatch(BYTE *&Out, const BYTE *OutStart, BYTE *&p, UINT len, UINT n1, UINT *HTable, UINT HashMask)
{
    size_t dist = (p < Out) ? (size_t)(Out - p) : 0;
    if (dist < 4 || len < 8) {
        UINT k = 2u * n1 + 2u;
        UINT i = len;
        do {
            if ( !--k ) { k = 2u * n1 + 1u; HTable[lzpDecHash(lzpDecLoad32(Out - 4), Out, HashMask)] = (UINT)(Out - OutStart); }
            *Out++ = *p++;
        } while ( --i );
        return;
    }
    if (dist >= len)
        LZP_DEC_PREFETCH_R(&HTable[lzpDecHash(lzpDecLoad32(p + len - 4), p + len, HashMask)]);
    BYTE *base = Out;
    UINT done = 0;
    if (dist >= 8) {
        while (done < len) {
            size_t left = (size_t)(len - done);
            size_t ncopy = dist < left ? dist : left;
            memcpy(Out, p, ncopy);
            Out += ncopy;
            p += ncopy;
            done += (UINT)ncopy;
        }
    } else {
        /* Distance 4..7: four-byte chunks never reach back into the bytes
           just written. The tail is shorter than a word. */
        while (len - done >= 4) {
            uint32_t w;
            memcpy(&w, p, 4);
            memcpy(Out, &w, 4);
            Out += 4;
            p += 4;
            done += 4;
        }
        while (done < len) { *Out++ = *p++; done++; }
    }
    lzpApplyHashUpdates(base, OutStart, len, n1, HTable, HashMask);
}

int LZPDecode(BYTE* In,UINT Size,BYTE* Out,UINT OutCap,int MinLen,int HashSize,int Barrier,int SmallestLen)
{
    UINT i, n1=1, n=1, HashMask=(UINT)HashSize-1u;
    if (Size < 12u || OutCap < 12u || HashSize <= 0 || (HashSize & (HashSize - 1)) != 0)
        return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
    BYTE *p, *InEnd=In+Size, *OutStart=Out, *OutEnd=Out+OutCap;
    BYTE *OutSafe = (OutCap > 32u) ? (OutEnd - 16u) : OutStart;
    UINT *HTable = (UINT*) lzp_tls.ht.acquire((size_t)HashSize * sizeof(UINT));
    if (HTable==NULL)  return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
    for (i=0;i < (UINT)HashSize;i++)        HTable[i]=5u;
    memcpy(Out, In, 12);
    Out += 12;
    In  += 12;
    while (In < InEnd) {
#if defined(FREEARC_INTEL_BYTE_ORDER) && (defined(__GNUC__) || defined(__clang__))
        if (n >= 2u && (size_t)(InEnd - In) >= 8u && Out < OutSafe) {
            uint64_t w;
            memcpy(&w, In, 8);
            uint64_t x = w ^ 0xB5B5B5B5B5B5B5B5ULL;
            uint64_t z = (x - 0x0101010101010101ULL) & ~x & 0x8080808080808080ULL;
            uint64_t mask_n = (1ULL << (n * 8u)) - 1ULL;
            uint64_t hits = z & mask_n;
            if (!hits) {
                for (UINT t = 0; t < n; t++) Out[t] = (BYTE)(w >> (t * 8u));
                Out += n;
                In  += n;
                BYTE *upd = Out - 1;
                UINT kh = lzpDecHash(lzpDecLoad32(upd - 4), upd, HashMask);
                HTable[kh] = (UINT)(upd - OutStart);
                n = n1;
                if ((size_t)(InEnd - In) >= 24u) {
                    LZP_DEC_PREFETCH_W(&HTable[lzpDecHash(lzpDecLoad32(In + 12), In + 16, HashMask)]);
                }
                continue;
            }
            UINT idx = (UINT)(__builtin_ctzll(hits) >> 3);
            if (idx > 0u) {
                for (UINT t = 0; t < idx; t++) Out[t] = (BYTE)(w >> (t * 8u));
                Out += idx;
                In  += idx;
                n   -= idx;
            }
        }
#endif
        if (Out >= OutEnd) return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
        BYTE c = *In++;
        UINT hval = lzpDecLoad32(Out - 4);
        UINT kh = lzpDecHash(hval, Out, HashMask);
        if (c != LZP_MATCH_FLAG) {
            if (!--n) { HTable[kh] = (UINT)(Out - OutStart); n = n1; }
            *Out++ = c;
        } else {
            p = OutStart + HTable[kh];
            if (!--n) { HTable[kh] = (UINT)(Out - OutStart); n = n1; }
            if (InEnd <= In) return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
            if (hval != lzpDecLoad32(p - 4) || *--InEnd == 255) {
                *Out++ = c;
            } else {
                HTable[kh] = (UINT)(Out - OutStart);
                n1 += ((size_t)(Out - p) > (size_t)(n1 + 1u) * (size_t)HashSize && n1 < 7u);
                for (i = (UINT)((Out - p > Barrier ? SmallestLen : MinLen) - 1); *InEnd == 0; ) {
                    if (InEnd <= In) return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
                    InEnd--;
                    if (i > UINT_MAX - 254u) return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
                    i += 254u;
                }
                if (i > (UINT)(OutEnd - Out) || *InEnd > (UINT)(OutEnd - Out) - i)
                    return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
                i += *InEnd;
                lzpDecodeMatch(Out, OutStart, p, i, n1, HTable, HashMask);
            }
        }
    }
    return (int)(Out - OutStart);
}



/*-------------------------------------------------------------------------*/
/* ������ ��������/����������, ������������ callbacks ��� �����/������     */
/*-------------------------------------------------------------------------*/

#ifndef FREEARC_DECOMPRESS_ONLY
int lzp_compress (MemSize BlockSize, int MinCompression, int MinMatchLen, int HashSizeLog, int Barrier, int SmallestLen, CALLBACK_FUNC *callback, void *auxdata)
{
    int errcode = FREEARC_OK;   // Error code returned by last operation or FREEARC_OK
    BYTE* In = NULL;  // ��������� �� ������� ������
    BYTE* Out= NULL;  // ��������� �� �������� ������
    if (BlockSize == 0) return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    while (1)
    {
        int InSize, OutSize;     // ���������� ���� �� ������� � �������� ������, ��������������
        BIGALLOC (BYTE, In, BlockSize+2);
    	READ_LEN_OR_EOF (InSize, In, BlockSize);
        //In = (BYTE*) realloc(In,InSize);   -- impossible since we used BigAlloc
        BIGALLOC (BYTE, Out, InSize+2);
        OutSize = LZPEncode (In, InSize, Out, MinMatchLen, 1<<HashSizeLog, Barrier, SmallestLen);
        if (OutSize<0)  {errcode=OutSize; goto finished;}
        if (OutSize==0  ||  MinCompression>0 && OutSize>=(double(InSize)*MinCompression)/100) {
            // ��������� ������ [���������� ������] �� �������, ������� ������ ��� �������� ������
            BigFreeAndNil(Out);
            WRITE4 (-InSize);      // ������������� ����� � �������� ����� ����� - ������� Stored �����
            WRITE  (In, InSize);
            BigFreeAndNil(In);
        } else {
            // ������ ������� ���������, ����� ���������� ������� ����� ������ ��� ���������� ��
            // (����� ���������� ������ ������ ��� ���������� ��������� � ������� ���������� ������)
            BigFreeAndNil(In);
            WRITE4 (OutSize);
            WRITE  (Out, OutSize);
            BigFreeAndNil(Out);
        }
    }
finished:
    BigFreeAndNil(In); BigFreeAndNil(Out);
    return errcode;
}
#endif  // !defined (FREEARC_DECOMPRESS_ONLY)


int lzp_decompress (MemSize BlockSize, int MinCompression, int MinMatchLen, int HashSizeLog, int Barrier, int SmallestLen, CALLBACK_FUNC *callback, void *auxdata)
{
    int errcode = FREEARC_OK;   // Error code returned by last operation or FREEARC_OK
    // In/Out live in lzp_tls and are reused across blocks and 4x4 chunks.
    // They are released when this worker thread exits.
    for(;;) {
        int InSize, OutSize;
        BYTE *In = NULL;
        BYTE *Out = NULL;
        READ4_OR_EOF (InSize);
        if (InSize<0) {
            if (InSize == INT_MIN) { errcode = FREEARC_ERRCODE_BAD_COMPRESSED_DATA; goto finished; }
            InSize = -InSize;
            if ((uint32)InSize > 1024u*mb || (BlockSize > 0 && (uint32)InSize > BlockSize)) { errcode = FREEARC_ERRCODE_BAD_COMPRESSED_DATA; goto finished; }
            In = lzp_tls.in.acquire((size_t)InSize);
            if (InSize && !In) { errcode = FREEARC_ERRCODE_NOT_ENOUGH_MEMORY; goto finished; }
            READ  (In, InSize);
            WRITE (In, InSize);
        } else {
            if (BlockSize == 0 || BlockSize > 1024u*mb || (uint32)InSize > 1024u*mb || HashSizeLog < 1 || HashSizeLog > 26) { errcode = FREEARC_ERRCODE_BAD_COMPRESSED_DATA; goto finished; }
            In  = lzp_tls.in.acquire((size_t)InSize);
            Out = lzp_tls.out.acquire((size_t)BlockSize);
            if ((InSize && !In) || (BlockSize && !Out)) {
                errcode = FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
                goto finished;
            }
            READ  (In, InSize);
            OutSize = LZPDecode (In, (UINT)InSize, Out, (UINT)BlockSize, MinMatchLen, 1<<HashSizeLog, Barrier, SmallestLen);
            if (OutSize < 0) { errcode = OutSize; goto finished; }
            WRITE (Out, OutSize);
        }
    }
finished:
    return errcode;
}


/*-------------------------------------------------*/
/* ���������� ������ LZP_METHOD                    */
/*-------------------------------------------------*/

// �����������, ������������� ���������� ������ ������ �������� �� ���������
LZP_METHOD::LZP_METHOD()
{
  BlockSize      = 8*mb;
  MinCompression = 100;
  MinMatchLen    = 64;
  HashSizeLog    = 18;
  Barrier        = INT_MAX;
  SmallestLen    = 32;
}

// ������� ����������
int LZP_METHOD::decompress (CALLBACK_FUNC *callback, void *auxdata)
{
  // Use faster function from DLL if possible
  STATIC_DLL_FUNC(f, "lzp_decompress");
  if (!f) f = (FARPROC) lzp_decompress;

  return ((int (*)(MemSize, int, int, int, int, int, CALLBACK_FUNC*, void*)) f)
            (BlockSize, MinCompression, MinMatchLen, HashSizeLog, Barrier, SmallestLen, callback, auxdata);
}

#ifndef FREEARC_DECOMPRESS_ONLY

// ������� ��������
int LZP_METHOD::compress (CALLBACK_FUNC *callback, void *auxdata)
{
  // Use faster function from DLL if possible
  STATIC_DLL_FUNC(f, "lzp_compress");
  if (!f) f = (FARPROC) lzp_compress;

  return ((int (*)(MemSize, int, int, int, int, int, CALLBACK_FUNC*, void*)) f)
            (BlockSize, MinCompression, MinMatchLen, HashSizeLog, Barrier, SmallestLen, callback, auxdata);
}

// ���������� ������ ����� � ��������� ������ ����, ���� �� ������� ����� ��� ������ ���������� �����
void LZP_METHOD::SetBlockSize (MemSize bs)
{
  if (bs>0) {
    BlockSize   = bs;
    HashSizeLog = (BlockSize > 1) ? mymin (HashSizeLog, 1+lb(BlockSize-1)) : 1;
  }
}

// �������� � buf[MAX_METHOD_STRLEN] ������, ����������� ����� ������ � ��� ��������� (�������, �������� � parse_LZP)
void LZP_METHOD::ShowCompressionMethod (char *buf)
{
    LZP_METHOD defaults; char BlockSizeStr[100], MinCompressionStr[100], BarrierTempStr[100], BarrierStr[100], SmallestLenStr[100];
    showMem (BlockSize, BlockSizeStr);
    showMem (Barrier,   BarrierTempStr);
    sprintf (MinCompressionStr, MinCompression!=defaults.MinCompression? ":%d%%" : "", MinCompression);
    sprintf (BarrierStr, Barrier!=defaults.Barrier? ":d%s" : "", BarrierTempStr);
    sprintf (SmallestLenStr, SmallestLen!=defaults.SmallestLen? ":s%d" : "", SmallestLen);
    sprintf (buf, "lzp:%s%s:%d:h%d%s%s", BlockSizeStr, MinCompressionStr, MinMatchLen, HashSizeLog, BarrierStr, SmallestLenStr);
}

// ������������� ���������� ������, ������� ������ �������������� ��� �������� � ����������
void LZP_METHOD::SetCompressionMem (MemSize mem)
{
  if (mem < 64) {
    HashSizeLog = 1;
    SetBlockSize(1);
    return;
  }
  uint64 hashsize = (1ull << mymin(HashSizeLog, 26)) * sizeof(BYTE*);
  // ���� ��� �������� ������� ����� ����� - �������� ������� ���. ����� ����� ��������� ����������
  if (hashsize > mem/4) {
    HashSizeLog = mymax(1, mymin(26, lb(mem/16)));
    if (GetCompressionMem() <= mem)  return;
    hashsize = (1ull << HashSizeLog) * sizeof(BYTE*);
  }
  SetBlockSize (mem > hashsize ? (MemSize)((mem - hashsize) / 2) : 1);
}


#endif  // !defined (FREEARC_DECOMPRESS_ONLY)

// ������������ ������ ���� LZP_METHOD � ��������� ����������� ��������
// ��� ���������� NULL, ���� ��� ������ ����� ������ ��� �������� ������ � ����������
COMPRESSION_METHOD* parse_LZP (char** parameters)
{
  if (strcmp (parameters[0], "lzp") == 0) {
    // ���� �������� ������ (������� ��������) - "lzp", �� ������� ��������� ���������

    LZP_METHOD *p = new LZP_METHOD;
    int error = 0;  // ������� ����, ��� ��� ������� ���������� ��������� ������

    // �������� ��� ��������� ������ (��� ������ ������ ��� ������������� ������ ��� ������� ���������� ���������)
    while (*++parameters && !error)
    {
      char* param = *parameters;
      switch (*param) {                    // ���������, ���������� ��������
        case 'b':  p->BlockSize   = parseMem (param+1, &error); continue;
        case 'l':  p->MinMatchLen = parseInt (param+1, &error); continue;
        case 'h':  p->HashSizeLog = parseInt (param+1, &error); continue;
        case 'd':  p->Barrier     = parseMem (param+1, &error); continue;
        case 's':  p->SmallestLen = parseInt (param+1, &error); continue;
      }
      // ���� �������� ������������� ������ ��������. �� ��������� ���������� ��� ��� "N%"
      if (last_char(param) == '%') {
        size_t plen = strlen(param);
        if (plen >= 100) { error = 1; continue; }
        char str[100]; memcpy(str, param, plen); str[plen - 1] = '\0';
        int n = parseInt (str, &error);
        if (!error) { p->MinCompression = n; continue; }
        error=0;
      }
      // ���� �� ��������, ���� � ��������� �� ������� ��� ��������
      // ���� ���� �������� ������� ��������� ��� ����� ����� (�.�. � ��� - ������ �����),
      // �� �������� ��� �������� ���� MinMatchLen, ����� ��������� ��������� ��� ��� BlockSize
      int n = parseInt (param, &error);
      if (!error) p->MinMatchLen = n;
      else        error=0, p->BlockSize = parseMem (param, &error);
    }
    if (error || p->BlockSize == 0 || p->BlockSize > 1024u*mb ||
        p->HashSizeLog < 1 || p->HashSizeLog > 26 ||
        p->MinMatchLen < 4 || p->SmallestLen < 4)
      {delete p; return NULL;}  // ������ ��� �������� ���������� ������
    return p;
  } else
    return NULL;   // ��� �� ����� lzp
}

static int LZP_x = AddCompressionMethod (parse_LZP);   // �������������� ������ ������ LZP
