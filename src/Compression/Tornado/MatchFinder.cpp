// (c) Bulat Ziganshin <Bulat.Ziganshin@gmail.com>
// (c) Joachim Henke
// LZ77 model *************************************************************************************

typedef uint   HashVal;      // Result of hashing function
typedef uint32 PtrVal;       // Pointers to buf stored in HTable
typedef uint32 HintVal;      // Cached bytes from buf stored in HTable

// Maximum number of bytes used for hashing in any match finder.
// If this value will be smaller than real, we can hash bytes in buf that are not yet read
// Also it's number of bytes reserved after bufend in order to simplify p+N<=bufend checks
#define MAX_HASHED_BYTES 12


#ifdef DEBUG
void check_match (BYTE *p, BYTE *q, int len)
{
    if (p==q || memcmp(p,q,len))   printf("Bad match:  ");
}
void print_literal (int pos, BYTE c)
{
    printf (isprint(c)? "%08x: '%c'\n" : "%08x: \\0x%02x\n", pos, c);
}
void print_match (int pos, int len, int dist)
{
    printf ("%08x: %3d %6d\n", pos, len, -dist);
}
#else
#define check_match(p,q,len)
#define print_literal(pos,c)
#define print_match(pos,len,dist)
#endif


#if defined(__SSE2__)
#include <emmintrin.h>
#elif defined(__aarch64__) || defined(_M_ARM64)
#include <arm_neon.h>
#endif

// Settings for 4-byte hashing
#define value(p)     value32(p)
// Just for readability
#define MINLEN       min_length()

// Checks that bigDist/64 is bigger than smallDist
static inline bool ChangePair (uint smallDist, uint bigDist)
{
    return (bigDist/64 > smallDist);
}

// Hash function hashing 4..7 bytes
inline uint hashx (int len, BYTE *p, UINT HashShift, UINT HashMask = ~0)
{
    switch(len)
    {
    case 4:  return ((value32(p)*123456791) >> HashShift) & HashMask;
    case 5:  return ((value32(p)*123456791 + value32(p+1)*789567123) >> HashShift) & HashMask;
    case 6:  return ((value32(p)*123456791 + value32(p+2)*789567123) >> HashShift) & HashMask;
    case 7:  return ((value32(p)*123456791 + value32(p+3)*789567123) >> HashShift) & HashMask;
    default: return 0;
    }
}

// Check match at q:len
inline int accept_match (int len, BYTE *p, BYTE *q, void *bufend)
{
    switch(len)
    {
    case 4:  return p-q<48*kb  && p<=bufend && val32equ(p, q)                                    ? 4 : 0;
    case 5:  return p-q<192*kb && p<=bufend && val32equ(p, q) && p[4]==q[4]                      ? 5 : 0;
    case 6:  return p-q<1*mb   && p<=bufend && val32equ(p, q) && val16equ(p+4, q+4)              ? 6 : 0;
    case 7:  return p-q<12*mb  && p<=bufend && val32equ(p, q) && val24equ(p+4, q+4)              ? 7 : 0;
    case 8:  return               p<=bufend && val32equ(p, q) && val32equ(p+4, q+4)              ? 8 : 0;
    case 9:  return               p<=bufend && val32equ(p, q) && val32equ(p+4, q+4) && p[8]==q[8]? 9 : 0;
    default: return 0;
    }
}



// ****************************************************************************
// Abstract Match Finder class which defines codebase common for all concrete Match Finders
// ****************************************************************************

struct BaseMatchFinder
{
    UINT HashSize, HashShift, HashMask;
    PtrVal *HTable;        // Hash table usd to quickly find matches
    BYTE *base;            // Base value (offsets to this ptr are stored in HTable)
    BYTE *q;               // Pointer to last match found
    int hash_row_width;

    // Empty contructor
    BaseMatchFinder() {};
    // This contructor is common for several Match Finder classes.
    BaseMatchFinder (BYTE *buf, int hashsize, int _hash_row_width, uint auxhash_size, int auxhash_row_width);
    // Returns error code if there is any problem in MF work
    int error();
    // Called on initialization and when next data chunk read into NON-SLIDING buffer
    void clear_hash (BYTE *buf);
    // Called after data was shifted 'shift' bytes backwards in SLIDING WINDOW buf[]
    void shift (BYTE *buf, int shift);
    // Minimal length of matches returned by this Match Finder
    uint min_length()     {return 4;}
    // Returns pointer of last match found (length is returned by find_matchlen() itself)
    byte *get_matchptr()  {return q;}
    // hash function
    uint hash (uint x)    {return ((x*123456791) >> HashShift) & HashMask;}
    // Invalidate previously found match
    void invalidate_match ()   {}
#ifdef FREEARC_64BIT
    // Convert 32-bit value, stored in HTable, into pointer
    BYTE *toPtr(PtrVal n) {return base+n;}
    // And back
    PtrVal fromPtr(BYTE *p) {return p-base;}
#else
    // In 32-bit world
    BYTE  *toPtr  (PtrVal n) {return (BYTE*) n;}
    PtrVal fromPtr(BYTE  *p) {return (PtrVal) p;}
#endif
};

// This contructor is common for several match finder classes.
// It allocs and inits HTable and inits Hash* fields
BaseMatchFinder::BaseMatchFinder (BYTE *buf, int hashsize, int _hash_row_width, uint, int)
{
    base      = buf;
    hash_row_width = _hash_row_width;
    size_t hs = ((size_t)1 << lb((unsigned)hashsize));
    HashSize  = (UINT)(hs / sizeof(*HTable));
    HashShift = 32-lb(HashSize);
    HashMask  = (HashSize-1) & ~(roundup_to_power_of(hash_row_width,2)-1);
    HTable    = (PtrVal*) BigAlloc (sizeof(PtrVal) * HashSize);
}

// Returns error code if there is any problem in MF work
int BaseMatchFinder::error()
{
    return HTable==NULL?  FREEARC_ERRCODE_NOT_ENOUGH_MEMORY : FREEARC_OK;
}

// Called when next data chunk read into NON-SLIDING buffer
void BaseMatchFinder::clear_hash (BYTE *buf)
{
    if (HTable)  iterate_var(i,HashSize)  HTable[i] = fromPtr(buf+1);
}

// Called after data was shifted 'shift' bytes backwards in SLIDING WINDOW buf[]
// We should make appropriate corrections in HTable. We set HTable entries minimum
// to buf+1 because with lazy matching we can extend match found one byte backward
void BaseMatchFinder::shift (BYTE *buf, int shift)
{
    iterate_var(i,HashSize)  HTable[i]  =  HTable[i] > fromPtr(buf+shift)?  HTable[i]-shift : fromPtr(buf+1);
}



// PERF (x86-64 assembly, FA_MF_ASM): match length kernels in asm/tor_match_x86_64.S
// (AVX2 32-byte / SSE2 16-byte compares, System V + Microsoft x64 ABIs). They return
// exactly what the C functions below return; the C code stays the portable fallback
// (ARM64, other CPUs, decoder-only builds, MF_ASM=0). FA_MF_ASM is defined by the
// Makefile only for x86-64 encoder objects that link the assembly.
#if defined(FA_MF_ASM) && (!(defined(__x86_64__) || defined(_M_X64)) || defined(FREEARC_DECOMPRESS_ONLY))
#  undef FA_MF_ASM
#endif
#ifdef FA_MF_ASM
extern "C" UINT tor_find_match_len (const BYTE *p, const BYTE *q, const void *bufend, UINT len);
extern "C" UINT tor_ext4           (const BYTE *p, const BYTE *q, const void *bufend, UINT len);
extern "C" void fa_x86_64_cpu_init (void);
#endif

// Legacy extension used by the caching match finders: 4-byte steps (which may stop up to
// 3 bytes past bufend - this affects the output, so it is part of the format), then bytes.
static inline UINT ext4_match_len (const BYTE *p, const BYTE *q, const void *bufend, UINT len)
{
#ifdef FA_MF_ASM
    // Short matches (the vast majority) are resolved inline exactly like the C loops; the
    // assembly kernel is only called once 8 bytes matched, where 16/32-byte compares pay off.
    if (p+len<bufend && val32equ(p+len, q+len)) {
        len += 4;
        if (p+len<bufend && val32equ(p+len, q+len))
            return tor_ext4 (p, q, bufend, len+4);
    }
    for (; p+len<bufend && p[len] == q[len];       len++);
    return len;
#else
    for (; p+len<bufend && val32equ(p+len, q+len); len+=4);
    for (; p+len<bufend && p[len] == q[len];       len++);
    return len;
#endif
}

// Fast match length computation using 64-bit comparison and CTZ
static inline UINT find_match_len_c(const BYTE *p, const BYTE *q, const void *bufend, UINT len)
{
    const BYTE *end = (const BYTE *)bufend;
    while (p + len + 8 <= end) {
        uint64 v1, v2;
        memcpy(&v1, p + len, 8);
        memcpy(&v2, q + len, 8);
        uint64 diff = v1 ^ v2;
        if (diff != 0) {
            return len + (UINT)(__builtin_ctzll(diff) >> 3);
        }
        len += 8;
    }
    while (p + len < end && p[len] == q[len]) {
        len++;
    }
    return len;
}

static inline UINT find_match_len(const BYTE *p, const BYTE *q, const void *bufend, UINT len)
{
#ifdef FA_MF_ASM
    // First 8 bytes inline (most matches end there), then the assembly kernel.
    if (p + len + 8 <= (const BYTE *)bufend) {
        uint64 v1, v2;
        memcpy(&v1, p + len, 8);
        memcpy(&v2, q + len, 8);
        uint64 diff = v1 ^ v2;
        if (diff != 0)
            return len + (UINT)(__builtin_ctzll(diff) >> 3);
        return tor_find_match_len (p, q, bufend, len + 8);
    }
    return find_match_len_c (p, q, bufend, len);
#else
    return find_match_len_c (p, q, bufend, len);
#endif
}

// ****************************************************************************
// 1-way Match Finder which holds only one entry for each hash value **********
// ****************************************************************************

struct MatchFinder1 : BaseMatchFinder
{
    MatchFinder1 (BYTE *buf, int hashsize, int hash_row_width, uint auxhash_size, int auxhash_row_width)
        : BaseMatchFinder (buf, hashsize, hash_row_width, auxhash_size, auxhash_row_width)
                     {clear_hash(buf);}
    ~MatchFinder1 () {BigFree(HTable);}

    uint find_matchlen (byte *p, void *bufend, UINT prevlen)
    {
        UINT h = hash(value(p));
        q = toPtr(HTable[h]);  HTable[h] = fromPtr(p);
        if (val32equ(p, q)) {
            return find_match_len(p, q, bufend, MINLEN-1);
        } else {
            return MINLEN-1;
        }
    }
    void update_hash (BYTE *p, UINT len, UINT step)
    {
// No hash update in fastest mode!
/*        uint h;
        h = hash(value(p+1)),  HTable[h] = p+1;
        p += len;
        h = hash(value(p-2)),  HTable[h] = p-2;
        h = hash(value(p-1)),  HTable[h] = p-1;
*/    }
};



// ****************************************************************************
// 2-way Match Finder *********************************************************
// ****************************************************************************

struct MatchFinder2 : BaseMatchFinder
{
    MatchFinder2 (BYTE *buf, int hashsize, int hash_row_width, uint auxhash_size, int auxhash_row_width)
        : BaseMatchFinder (buf, hashsize, hash_row_width, auxhash_size, auxhash_row_width)
                     {clear_hash(buf);}
    ~MatchFinder2 () {BigFree(HTable);}

    uint find_matchlen (byte *p, void *bufend, UINT prevlen)
    {
        UINT len;
        UINT h = hash(value(p));
        BYTE *q1 = toPtr (HTable[h+1]);   HTable[h+1] = HTable[h];
              q  = toPtr (HTable[h]);     HTable[h]   = fromPtr(p);
        if (val32equ(p, q)) {
            len = find_match_len(p, q, bufend, MINLEN-1);

            if (p[len] == q1[len]) {
                UINT len1 = find_match_len(p, q1, bufend, 0);
                if (len1>len)  len=len1, q=q1;
            }
            return len;
        } else if (val32equ(p, q1)) {
            q=q1;
            return find_match_len(p, q, bufend, MINLEN-1);
        } else {
            return MINLEN-1;
        }
    }

    void update_hash (BYTE *p, UINT len, UINT step)
    {   // len may be as low as 1 if LazyMatching and Hash3 are used together
        UINT h;
        h = hash(value(p+1)),  HTable[h+1] = HTable[h],  HTable[h] = fromPtr(p+1);
        p += len;
        h = hash(value(p-2)),  HTable[h+1] = HTable[h],  HTable[h] = fromPtr(p-2);
        h = hash(value(p-1)),  HTable[h+1] = HTable[h],  HTable[h] = fromPtr(p-1);
    }
};



// ****************************************************************************
// Multi-way Match Finder searching for N+ byte matches
// ****************************************************************************

template <uint N>
struct MatchFinderN : BaseMatchFinder
{
    MatchFinderN (BYTE *buf, int hashsize, int hash_row_width, uint auxhash_size, int auxhash_row_width)
        : BaseMatchFinder (buf, hashsize, hash_row_width, auxhash_size, auxhash_row_width)
                     {clear_hash(buf);}
    ~MatchFinderN () {BigFree(HTable);}

    uint find_matchlen (byte *p, void *bufend, UINT prevlen)
    {
        UINT h = hashx (N, p, HashShift, HashMask);
        UINT len = MINLEN-1;
        PtrVal x1, x0 = HTable[h];  HTable[h] = fromPtr(p);
        q = toPtr(x0);
        // Start with checking first element of hash row
        if (val32equ(p, q)) {
            len = find_match_len(p, q, bufend, MINLEN);
            if (len==4 && p-q>=48*kb  ||
                len==5 && p-q>=192*kb ||
                len==6 && p-q>=1*mb)
              len = MINLEN-1;
        }
        // Check remaining elements, searching for longer match,
        // and shift entire row toward end
        for (int j=1; j<hash_row_width; j++, x0=x1) {
            x1=HTable[h+j];  HTable[h+j]=x0;
            BYTE *q1 = toPtr(x1);
            if (val32equ(p+len+1-MINLEN, q1+len+1-MINLEN)) {
                UINT len1 = find_match_len(p, q1, bufend, 0);
                if (len1==4 && p-q1>=48*kb  ||
                    len1==5 && p-q1>=192*kb ||
                    len1==6 && p-q1>=1*mb)
                  len1 = MINLEN-1;
                if (len1 > len  &&  !(len1==len+1 && ChangePair(p-q, p-q1)) )
                    len=len1, q=q1;
            }
        }
        return len;
    }

    void update_hash1 (BYTE *p)
    {
        UINT h = hashx (N, p, HashShift, HashMask);
        for (int j=hash_row_width; --j; )
            HTable[h+j] = HTable[h+j-1];
        HTable[h] = fromPtr(p);
    }
    void update_hash (BYTE *p, UINT len, UINT step)
    {
        if (step == 0) step = 1;
        if (len>1)                          update_hash1 (p+1);
        for (UINT i=2; i+1<len; i+=step)    update_hash1 (p+i);
        if (len>3)                          update_hash1 (p+len-1);
    }
};



// ****************************************************************************
// Multi-way Match Finder searching for N-byte matches.
// Only first hash element is replaced in update_hash1()
// ****************************************************************************

template <uint N>
struct ExactMatchFinder : BaseMatchFinder
{
    ExactMatchFinder (BYTE *buf, int hashsize, int hash_row_width, uint auxhash_size, int auxhash_row_width)
        : BaseMatchFinder (buf, hashsize, hash_row_width, auxhash_size, auxhash_row_width)
                         {clear_hash(buf);}
    ~ExactMatchFinder () {BigFree(HTable);}

    uint find_matchlen (byte *p, void *bufend, UINT prevlen)
    {
        UINT h = hashx (N, p, HashShift, HashMask);
        PtrVal x1, x0 = fromPtr(p);
        // Check hash row elements, searching for N-byte match,
        // and shift entire row toward end
        for (int j=0; j<hash_row_width; j++, x0=x1) {
            x1=HTable[h+j];  HTable[h+j]=x0;
            BYTE *q1 = toPtr(x1);
            if (p-q1 > 48*kb)
                return MINLEN-1;
            if (val32equ(p, q1) && p+N <= bufend) {
                q=q1; return N;
            }
        }
        return MINLEN-1;
    }

    void update_hash1 (BYTE *p)
    {
        UINT h = hashx (N, p, HashShift, HashMask);
        HTable[h] = fromPtr(p);
    }
    void update_hash (BYTE *p, UINT len, UINT step)
    {
        if (step == 0) step = 1;
        if (len>1)                          update_hash1 (p+1);
        for (UINT i=2; i+1<len; i+=step)    update_hash1 (p+i);
        if (len>3)                          update_hash1 (p+len-1);
    }
};



// ****************************************************************************
// This matchfinder caches 4 bytes of string (p[3..6]) in hash itself,
// providing faster search in case of highly-populated hash rows.
// For efficiency reasons I suggest to use it only for hash_row_width>=4,
// buffer>=8mb and hashsize>=2mb.
// This class is compatible only with MINLEN>=4
// There are two possible implementation strategies:
//    a) guarantee that caching hash entries contains valid data and use this fact to cut off some tests
//    b) don't make such guarantees and make strict tests of actual data in buf[]
// I have not yet decided which strategy to use :)
// ****************************************************************************

// W (optional): compile-time row width (number of {ptr,key} pairs). W=0 means run-time row width (original code); W=8 selects vectorized fast path.
template <uint N, int W=0>  // N is minimum match length (4..7)
struct CachingMatchFinder : BaseMatchFinder
{
    CachingMatchFinder (BYTE *buf, int hashsize, int _hash_row_width, uint auxhash_size, int auxhash_row_width)
        : BaseMatchFinder (buf, hashsize, _hash_row_width*2, auxhash_size, auxhash_row_width)
    {
        hash_row_width = _hash_row_width;
        clear_hash(buf);
    }
    ~CachingMatchFinder() {BigFree(HTable);}

    void clear_hash (BYTE *buf);
    void shift (BYTE *buf, int shift);

    // Key value stored in hash for each string
    uint key (BYTE *p)
    {
        return value32(p+N-1);
    }

#if defined(__SSE2__) || defined(__aarch64__) || defined(_M_ARM64)
    // PERF: rows of 8 {ptr,key} pairs (tor:6 / -m2) use a vectorized,
    // branch-reduced version of the search below (see find_matchlen_v).
    // The row width must be a compile-time constant (template parameter W) so that
    // everything is inlined into the compression loop.
    uint find_matchlen (byte *p, void *bufend, UINT prevlen)
    {
        if (W==8)  return find_matchlen_v<4> (p, bufend);
        return find_matchlen_scalar (p, bufend, prevlen);
    }

    void update_hash1 (BYTE *p)
    {
        if (W==8)  update_hash1_v<2> (p);
        else       update_hash1_scalar (p);
    }

#if defined(__SSE2__)
    template <int V>
    static inline void shift_row (PtrVal *row, const __m128i *r, __m128i head)
    {
        _mm_storeu_si128 ((__m128i*)row, _mm_unpacklo_epi64 (head, r[0]));
        for (int k=1; k<V; k++)
            _mm_storeu_si128 ((__m128i*)(row+4*k), _mm_castpd_si128 (_mm_shuffle_pd (
                _mm_castsi128_pd (r[k-1]), _mm_castsi128_pd (r[k]), 1)));
    }

    // Shift the first 2*V pairs of the row (= half row of 4*V pairs)
    template <int V>
    void update_hash1_v (BYTE *p)
    {
        PtrVal *row = HTable + hash(value(p));
        __m128i r[V];
        for (int k=0; k<V; k++)  r[k] = _mm_loadu_si128 ((const __m128i*)(row+4*k));
        shift_row<V> (row, r, _mm_unpacklo_epi32 (_mm_cvtsi32_si128 (fromPtr(p)), _mm_cvtsi32_si128 (key(p))));
    }

    // Vectorized equivalent of find_matchlen_scalar() for rows of 2*V pairs.
    template <int V>
    uint find_matchlen_v (byte *p, void *bufend)
    {
        PtrVal *row = HTable + hash(value(p));
        const UINT K = key(p);
        const __m128i kv = _mm_set_epi32 (K, 0, K, 0), z = _mm_setzero_si128();
        __m128i r[V];
        uint64 Z = 0;
        for (int k=0; k<V; k++) {
            r[k] = _mm_loadu_si128 ((const __m128i*)(row+4*k));
            Z |= uint64 ((UINT) _mm_movemask_epi8 (_mm_cmpeq_epi8 (_mm_xor_si128 (r[k], kv), z))) << (16*k);
        }
        // Pointers of the pairs (read before the row is overwritten)
        PtrVal x[2*V];
        for (int j=0; j<2*V; j++)  x[j] = row[2*j];
        shift_row<V> (row, r, _mm_unpacklo_epi32 (_mm_cvtsi32_si128 (fromPtr(p)), _mm_cvtsi32_si128 (K)));
#else
    template <int V>
    static inline void shift_row (PtrVal *row, const uint32x4_t *r, uint32x2_t head)
    {
        vst1q_u32 (row, vcombine_u32 (head, vget_low_u32 (r[0])));
        for (int k=1; k<V; k++)
            vst1q_u32 (row+4*k, vextq_u32 (r[k-1], r[k], 2));
    }

    static inline uint32x2_t make_pair_u32 (PtrVal ptr, UINT k)
    {
        return vset_lane_u32 (k, vdup_n_u32 (ptr), 1);
    }

    template <int V>
    void update_hash1_v (BYTE *p)
    {
        PtrVal *row = HTable + hash(value(p));
        uint32x4_t r[V];
        for (int k=0; k<V; k++)  r[k] = vld1q_u32 (row+4*k);
        shift_row<V> (row, r, make_pair_u32 (fromPtr(p), key(p)));
    }

    template <int V>
    uint find_matchlen_v (byte *p, void *bufend)
    {
        PtrVal *row = HTable + hash(value(p));
        const UINT K = key(p);
        static const uint8_t kBitSel[16] = {1,2,4,8,16,32,64,128, 1,2,4,8,16,32,64,128};
        const uint8x16_t sel = vld1q_u8 (kBitSel);
        const uint8x16_t kv  = vreinterpretq_u8_u32 (vdupq_n_u32 (K));
        uint32x4_t r[V];
        uint8x16_t eq[V];
        for (int k=0; k<V; k++) {
            r[k] = vld1q_u32 (row+4*k);
            eq[k] = vceqq_u8 (vreinterpretq_u8_u32 (r[k]), kv);
        }
        uint64 Z = 0;
        for (int k=0; k+1<V; k+=2) {
            uint8x16_t p1 = vpaddq_u8 (vandq_u8 (eq[k], sel), vandq_u8 (eq[k+1], sel));
            uint8x16_t p2 = vpaddq_u8 (p1, p1);
            uint8x16_t p3 = vpaddq_u8 (p2, p2);
            Z |= uint64 (vgetq_lane_u32 (vreinterpretq_u32_u8 (p3), 0)) << (16*k);
        }
        if (V & 1) {
            uint8x16_t p1 = vpaddq_u8 (vandq_u8 (eq[V-1], sel), vdupq_n_u8 (0));
            uint8x16_t p2 = vpaddq_u8 (p1, p1);
            uint8x16_t p3 = vpaddq_u8 (p2, p2);
            Z |= uint64 (vgetq_lane_u16 (vreinterpretq_u16_u8 (p3), 0)) << (16*(V-1));
        }
        PtrVal x[2*V];
        for (int j=0; j<2*V; j++)  x[j] = row[2*j];
        shift_row<V> (row, r, make_pair_u32 (fromPtr(p), K));
#endif

        const uint64 M = 0x1010101010101010ull & ((uint64(1) << (16*V-1) << 1) - 1);   // bit 4 of every pair
        uint64 c1 = Z & M, c2 = c1 & (Z>>1), c3 = c2 & (Z>>2), c4 = c3 & (Z>>3);
        if (c4) {
            // len7: first pair with full key match, then remaining full-key pairs in row order
            q = toPtr (x[__builtin_ctzll(c4) >> 3]);
            c4 &= c4-1;
            UINT len = MINLEN-1;
            if (val32equ(p, q)) {
                len = mymin(MINLEN-1, 4);
                len = ext4_match_len (p, q, bufend, len);
            }
            while (c4) {
                BYTE *q1 = toPtr (x[__builtin_ctzll(c4) >> 3]);
                c4 &= c4-1;
                if (p[len] == q1[len] && val32equ(p, q1)) {
                    UINT len1 = mymin(MINLEN-1, 4);
                    len1 = ext4_match_len (p, q1, bufend, len1);
                    if (len1>len)  len=len1, q=q1;
                }
            }
            return len;
        }
        if (c3)  {q = toPtr (x[__builtin_ctzll(c3) >> 3]);  return accept_match(N+2, p, q, bufend);}
        if (c2)  {q = toPtr (x[__builtin_ctzll(c2) >> 3]);  return accept_match(N+1, p, q, bufend);}
        if (c1)  {q = toPtr (x[__builtin_ctzll(c1) >> 3]);  return accept_match(N,   p, q, bufend);}
        return MINLEN-1;
    }
#else
    uint find_matchlen (byte *p, void *bufend, UINT prevlen)   {return find_matchlen_scalar (p, bufend, prevlen);}
    void update_hash1 (BYTE *p)                                 {update_hash1_scalar (p);}
#endif

    // Original (legacy) search, used for other row widths
    uint find_matchlen_scalar (byte *p, void *bufend, UINT prevlen)
    {
        UINT len;                  // Length of largest string already found
        UINT h = hash(value(p));   // Hash key of string for which we perform match search
        // Pointers to the current hash element and end of hash row
        PtrVal *table = HTable+h, *tabend = table + hash_row_width*2;
        // x1/v1 keeps last match candidate and its key (we init them with values which would be saved in the first hash slot)
        PtrVal x1 = fromPtr(p);
        UINT   v1 = key(p);

        // Check hash elements, searching for longest match,
        // while shifting entire row contents towards end
        // (there are five loops here - one used before any match is found,
        //  three are used when a match of size 4/5/6 already found,
        //  and one used when match of size 7+ already found)
// Read next ptr/key from hash and save here previous pair (shifted from previous position)
#define next_pair()                                       \
            PtrVal x0=x1;  x1 = *table;  *table++ = x0;   \
            UINT   v0=v1;  v1 = *table;  *table++ = v0;   \
            UINT t = v1 ^ key(p);
//len0:
        while (table!=tabend) {
            next_pair();
            if ((t&0xff) == 0) {
                     if (t==0)        goto len7;
                else if (t&0xff00)    goto len4;
                else if (t&0xff0000)  goto len5;
                else                  goto len6;
            }
        }
        return MINLEN-1;

len4:   q = toPtr(x1);
        while (table!=tabend) {
            next_pair();
            if ((t&0xffff) == 0) {
                     if (t==0)        goto len7;
                else if (t&0xff0000)  goto len5;
                else                  goto len6;
            }
        }
        return accept_match(N, p, q, bufend);

len5:   q = toPtr(x1);
        while (table!=tabend) {
            next_pair();
            if ((t&0xffffff) == 0) {
                     if (t==0)        goto len7;
                else                  goto len6;
            }
        }
        return accept_match(N+1, p, q, bufend);

len6:   q = toPtr(x1);
        while (table!=tabend) {
            next_pair();
            if (t == 0)                goto len7;
        }
        return accept_match(N+2, p, q, bufend);

len7:   q = toPtr(x1);
        len = MINLEN-1;
        if (val32equ(p, q)) {
            len = mymin(MINLEN-1, 4);
            len = ext4_match_len (p, q, bufend, len);
        }

        while (table!=tabend) {
            next_pair();
            BYTE *q1 = toPtr(x1);
            if (t == 0 && p[len] == q1[len] && val32equ(p, q1)) {
                UINT len1 = mymin(MINLEN-1, 4);
                len1 = ext4_match_len (p, q1, bufend, len1);
                if (len1>len)  len=len1, q=q1;
            }
        }
        return len;
#undef next_pair
    }

    // Update half of hash row corresponding to string pointed by p
    // (hash updated via this procedure only when skipping match contents)
    void update_hash1_scalar (BYTE *p)
    {
        UINT h = hash(value(p));
        for (int j=hash_row_width; j-=2; )
            HTable[h+j]   = HTable[h+j-2],
            HTable[h+j+1] = HTable[h+j-1];
        HTable[h]   = fromPtr(p);
        HTable[h+1] = key(p);
    }
    // Skip match starting from p with length len and update hash with strings using given step
    void update_hash (BYTE *p, UINT len, UINT step)
    {
        // Update hash with strings at the start and end of match plus part of strings inside match
        if (step == 0) step = 1;
        if (len>1)                         update_hash1 (p+1);
        for (UINT i=2; i+1<len; i+=step)   update_hash1 (p+i);
        if (len>3)                         update_hash1 (p+len-1);
    }
};

template <uint N, int W>
void CachingMatchFinder<N,W>::clear_hash (BYTE *buf)
{
    if (HTable)
    {
        for (int i=0; i<HashSize; i+=2)
        {
            HTable[i]   = fromPtr(buf+1);
            HTable[i+1] = key(buf+1);
        }
    }
}

template <uint N, int W>
void CachingMatchFinder<N,W>::shift (BYTE *buf, int shift)
{
    for (int i=0; i<HashSize; i+=2)
        HTable[i]  =  HTable[i] > fromPtr(buf+shift)?  HTable[i]-shift  :  fromPtr(buf+1);
}


// *****************************************************************************************************
// One more caching match finder. This one doesn't shift data in hash rows, but keeps head index instead
// *****************************************************************************************************

// PERF (SIMD): Vectorized skipping of useless {ptr,key} pairs in a hash row.
// Returns the first pair in [t,lim) with ptr==0 OR ((key^K)&mask)==0, else lim.
// Skipped pairs would have had NO effect in the scalar loop -> processing order
// and outcome are strictly identical (bit-exact). SSE2 is baseline x86-64, no dispatch needed.
#if defined(__SSE2__)
#include <emmintrin.h>
static inline PtrVal* cmf_skip (PtrVal *t, PtrVal *lim, UINT K, UINT mask)
{
    const __m128i kv = _mm_set_epi32 (K, 0, K, 0);        // lanes: ptr0 key0 ptr1 key1
    const __m128i mv = _mm_set_epi32 (mask, -1, mask, -1);
    const __m128i z  = _mm_setzero_si128();
    while (lim - t >= 8) {                                  // 4 pairs / iteration
        __m128i a = _mm_loadu_si128 ((const __m128i*) t);
        __m128i b = _mm_loadu_si128 ((const __m128i*) (t+4));
        a = _mm_cmpeq_epi32 (_mm_and_si128 (_mm_xor_si128 (a, kv), mv), z);
        b = _mm_cmpeq_epi32 (_mm_and_si128 (_mm_xor_si128 (b, kv), mv), z);
        int m = _mm_movemask_ps (_mm_castsi128_ps (a)) | (_mm_movemask_ps (_mm_castsi128_ps (b)) << 4);
        if (m)  return t + ((__builtin_ctz(m) >> 1) << 1);
        t += 8;
    }
    for (; t < lim; t += 2)
        if (t[0]==0 || ((t[1]^K)&mask)==0)  return t;
    return t;
}
#elif defined(__aarch64__) || defined(_M_ARM64)
static inline PtrVal* cmf_skip (PtrVal *t, PtrVal *lim, UINT K, UINT mask)
{
    static const uint32_t kLo[4] = {1u, 2u, 4u, 8u};
    static const uint32_t kHi[4] = {16u, 32u, 64u, 128u};
    const uint32x4_t lo = vld1q_u32 (kLo);
    const uint32x4_t hi = vld1q_u32 (kHi);
    const uint32_t kv_arr[4] = {0u, K, 0u, K};
    const uint32_t mv_arr[4] = {0xFFFFFFFFu, mask, 0xFFFFFFFFu, mask};
    const uint32x4_t kv = vld1q_u32 (kv_arr);
    const uint32x4_t mv = vld1q_u32 (mv_arr);
    while (lim - t >= 8) {
        uint32x4_t a = vceqzq_u32 (vandq_u32 (veorq_u32 (vld1q_u32 (t),     kv), mv));
        uint32x4_t b = vceqzq_u32 (vandq_u32 (veorq_u32 (vld1q_u32 (t + 4), kv), mv));
        uint32_t m = vaddvq_u32 (vorrq_u32 (vandq_u32 (a, lo), vandq_u32 (b, hi)));
        if (m)  return t + ((__builtin_ctz (m) >> 1) << 1);
        t += 8;
    }
    for (; t < lim; t += 2)
        if (t[0]==0 || ((t[1]^K)&mask)==0)  return t;
    return t;
}
#else
static inline PtrVal* cmf_skip (PtrVal *t, PtrVal *lim, UINT K, UINT mask)
{
    for (; t < lim; t += 2)
        if (t[0]==0 || ((t[1]^K)&mask)==0)  return t;
    return t;
}
#endif
// Cyclic variant: traverses [table..rowend) then [rowstart..tabend)
static inline PtrVal* cmf_skip_cyc (PtrVal *table, PtrVal *tabend, PtrVal *rowstart, PtrVal *rowend, UINT K, UINT mask)
{
    if (table == tabend)  return table;
    if (tabend < table) {
        PtrVal *r = cmf_skip (table, rowend, K, mask);
        if (r != rowend)  return r;
        table = rowstart;
    }
    return cmf_skip (table, tabend, K, mask);
}

// Default skip policy (SSE2 / scalar): legacy code unchanged.
struct CmfSkipBase {
    static inline PtrVal* cyc (PtrVal *table, PtrVal *tabend, PtrVal *rowstart, PtrVal *rowend, UINT K, UINT mask)
    {   return cmf_skip_cyc (table, tabend, rowstart, rowend, K, mask);   }
};

#if defined(__GNUC__) && (defined(__x86_64__) || defined(__i386__)) && !defined(FREEARC_NO_AVX2)
// PERF (AVX2, runtime dispatch): Vectorized skip of unmatching {ptr,key} pairs, 4 pairs per
// ymm register, main loop processes 16 pairs with a single exit test (vptest on combined OR).
// Returns the exact same pair as cmf_skip (first pair with ptr==0 or matching key) ->
// same candidates inspected in identical order -> bit-exact. Used only via
// find_matchlen_avx2 (target avx2 + flatten), never inlined into non-AVX2 code.
#include <immintrin.h>
#define CMF_HAVE_AVX2 1
struct CmfSkipAVX2 {
    __attribute__((target("avx2")))
    static inline PtrVal* skip (PtrVal *t, PtrVal *lim, UINT K, UINT mask)
    {
        const __m256i kv = _mm256_set_epi32 (K, 0, K, 0, K, 0, K, 0);   // lanes: ptr key ptr key ...
        const __m256i mv = _mm256_set_epi32 (mask, -1, mask, -1, mask, -1, mask, -1);
        const __m256i z  = _mm256_setzero_si256();
#define CMF_CMP8(P) _mm256_cmpeq_epi32 (_mm256_and_si256 (_mm256_xor_si256 (_mm256_loadu_si256 ((const __m256i*)(P)), kv), mv), z)
        if (lim - t >= 8) {                                   // 1st block of 4 pairs: common fast exit
            UINT m = (UINT)_mm256_movemask_ps (_mm256_castsi256_ps (CMF_CMP8(t)));
            if (m)  return t + ((__builtin_ctz(m) >> 1) << 1);
            t += 8;
            while (lim - t >= 32) {                           // 16 pairs / iteration
                __m256i a = CMF_CMP8(t), b = CMF_CMP8(t+8), c = CMF_CMP8(t+16), d = CMF_CMP8(t+24);
                __m256i o = _mm256_or_si256 (_mm256_or_si256 (a, b), _mm256_or_si256 (c, d));
                if (!_mm256_testz_si256 (o, o)) {
                    UINT m = (UINT)_mm256_movemask_ps (_mm256_castsi256_ps (a))
                           | ((UINT)_mm256_movemask_ps (_mm256_castsi256_ps (b)) << 8)
                           | ((UINT)_mm256_movemask_ps (_mm256_castsi256_ps (c)) << 16)
                           | ((UINT)_mm256_movemask_ps (_mm256_castsi256_ps (d)) << 24);
                    return t + ((__builtin_ctz(m) >> 1) << 1);
                }
                t += 32;
            }
            while (lim - t >= 8) {
                UINT m = (UINT)_mm256_movemask_ps (_mm256_castsi256_ps (CMF_CMP8(t)));
                if (m)  return t + ((__builtin_ctz(m) >> 1) << 1);
                t += 8;
            }
        }
#undef CMF_CMP8
        for (; t < lim; t += 2)
            if (t[0]==0 || ((t[1]^K)&mask)==0)  return t;
        return t;
    }
    __attribute__((target("avx2")))
    static inline PtrVal* cyc (PtrVal *table, PtrVal *tabend, PtrVal *rowstart, PtrVal *rowend, UINT K, UINT mask)
    {
        if (table == tabend)  return table;
        if (tabend < table) {
            PtrVal *r = skip (table, rowend, K, mask);
            if (r != rowend)  return r;
            table = rowstart;
        }
        return skip (table, tabend, K, mask);
    }
};
static const bool cmf_use_avx2 = __builtin_cpu_supports ("avx2");
#endif

template <uint N>  // N is minimum match length (4..7)
struct CycledCachingMatchFinder : BaseMatchFinder
{
    BYTE* Head;
    UINT  HeadSize;

    CycledCachingMatchFinder (BYTE *buf, uint hashsize, int _hash_row_width, uint auxhash_size, int auxhash_row_width);
    ~CycledCachingMatchFinder()  {BigFree(Head); BigFree(HTable);}

    void clear_hash (BYTE *buf);
    void shift (BYTE *buf, int shift);

    // Key value stored in hash for each string
    uint key (BYTE *p)
    {
        return value32(p+N-1);
    }
#ifdef CMF_HAVE_AVX2
    __attribute__((target("avx2"), flatten, noinline))
    uint find_matchlen_avx2 (byte *p, void *bufend, UINT prevlen)   {return find_matchlen_t<CmfSkipAVX2> (p, bufend, prevlen);}
    uint find_matchlen (byte *p, void *bufend, UINT prevlen)
    {
        if (cmf_use_avx2)  return find_matchlen_avx2 (p, bufend, prevlen);
        return find_matchlen_t<CmfSkipBase> (p, bufend, prevlen);
    }
#else
    uint find_matchlen (byte *p, void *bufend, UINT prevlen)   {return find_matchlen_t<CmfSkipBase> (p, bufend, prevlen);}
#endif
    template <class Skip>
    uint find_matchlen_t (byte *p, void *bufend, UINT prevlen)
    {
        UINT len;                         // Length of largest string already found
        UINT h = hashx(N,p,HashShift);    // Hash key of string for which we perform match search
        UINT i = (Head[h]  =  Head[h]==0?  hash_row_width-1  :  Head[h]-1);  // index of new head of this hash row
        PtrVal x1;
        // Pointers to the current hash element and end of hash row
        PtrVal *rowstart = HTable+h*hash_row_width*2,  *rowend = rowstart + hash_row_width*2;
        PtrVal *table = rowstart + i*2,  *tabend = table;
        // Save current ptr and its key to the first hash slot
        *table++ = fromPtr(p);
        *table++ = key(p);
        if (table==rowend)  table = rowstart;
        const UINT K = key(p);

        // Check hash elements, searching for longest match
        // (there are five loops here - one used before any match is found,
        //  three are used when a match of size N/N+1/N+2 already found,
        //  and last one used when match of size >=N+3 already found)
// Read next ptr/key pair from hash
#define next_pair()                                                    \
            x1 = *table++;  if(!x1) break;                             \
            UINT v1 = *table++;                                        \
            if (table==rowend)  table = rowstart;                      \
            UINT t = v1 ^ key(p);

//len0:
        while (table!=tabend) {
            table = Skip::cyc (table, tabend, rowstart, rowend, K, 0xffu);  if (table==tabend) break;
            next_pair();
            if ((t&0xff) == 0) {
                     if (t==0)        goto len7;
                else if (t&0xff00)    goto len4;
                else if (t&0xff0000)  goto len5;
                else                  goto len6;
            }
        }
        return MINLEN-1;

len4:   q = toPtr(x1);
        while (table!=tabend) {
            table = Skip::cyc (table, tabend, rowstart, rowend, K, 0xffffu);  if (table==tabend) break;
            next_pair();
            if ((t&0xffff) == 0) {
                     if (t==0)        goto len7;
                else if (t&0xff0000)  {if (!ChangePair(p-q, p-toPtr(x1)))  goto len5;}
                else                  goto len6;
            }
        }
        return accept_match(N, p, q, bufend);

len5:   q = toPtr(x1);
        while (table!=tabend) {
            table = Skip::cyc (table, tabend, rowstart, rowend, K, 0xffffffu);  if (table==tabend) break;
            next_pair();
            if ((t&0xffffff) == 0) {
                     if (t==0)        goto len7;
                else                  {if (!ChangePair(p-q, p-toPtr(x1)))  goto len6;}
            }
        }
        return accept_match(N+1, p, q, bufend);

len6:   q = toPtr(x1);
        while (table!=tabend) {
            table = Skip::cyc (table, tabend, rowstart, rowend, K, 0xffffffffu);  if (table==tabend) break;
            next_pair();
            if (t==0) {
                BYTE *q1 = toPtr(x1);
                if (val32equ(p+N, q1+N) || !ChangePair(p-q, p-q1))  goto len7;
            }
        }
        return accept_match(N+2, p, q, bufend);

len7:   len = MINLEN-1;
        q = toPtr(x1);
        if (val32equ(p, q)) {
            len = mymin(MINLEN-1, 4);
            len = ext4_match_len (p, q, bufend, len);
        }

        while (table!=tabend) {
            table = Skip::cyc (table, tabend, rowstart, rowend, K, 0xffffffffu);  if (table==tabend) break;
            next_pair();
            BYTE *q1 = toPtr(x1);
            if (t == 0 && p[len] == q1[len] && val32equ(p, q1)) {
                UINT len1 = mymin(MINLEN-1, 4);
                len1 = ext4_match_len (p, q1, bufend, len1);
                if (len1>len  &&  !(len1==len+1 && ChangePair(p-q, p-q1)) )
                    len=len1, q=q1;
            }
        }
        return len;
#undef next_pair
    }

    // Update hash row corresponding to string pointed by p
    // (hash updated via this procedure only when skipping match contents)
    void update_hash1 (BYTE *p)
    {
        UINT h = hashx(N,p,HashShift);    // Hash key of string at p
        UINT i = (Head[h] = Head[h]==0? hash_row_width-1 : Head[h]-1);  // index of new head of this hash row
        PtrVal *table = HTable + (h*hash_row_width+i)*2;
        table[0] = fromPtr(p);
        table[1] = key(p);
    }
    // Skip match starting from p with length len and update hash with strings using given step
    void update_hash (BYTE *p, UINT len, UINT step)
    {
        for (int i=1; i<len; i++)
            update_hash1 (p+i);
    }
    // Minimal length of matches returned by this Match Finder
    uint min_length()     {return N;}
};

template <uint N>
CycledCachingMatchFinder<N>::CycledCachingMatchFinder (BYTE *buf, uint hashsize, int _hash_row_width, uint auxhash_size, int auxhash_row_width)
{
    base      = buf;
    hash_row_width = _hash_row_width;
    // Simulate 2gb:256 hash with 2040mb:255 one :)
    if (hashsize==2*gb  &&  hash_row_width == 1<<lb(hash_row_width))
        --hash_row_width;

    uint64_t denom = (uint64_t)sizeof(*HTable) * (uint64_t)hash_row_width * 2ULL;
    uint64_t q = (denom > 0) ? ((uint64_t)hashsize / denom) : 0;
    if (q < 2) q = 2;
    HeadSize  = 1 << lb((uint32)q);
    Head      = (BYTE*)  BigAlloc (HeadSize * sizeof(*Head));

    HashSize  = HeadSize * hash_row_width * 2 ;
    HTable    = (PtrVal*) BigAlloc (HashSize * sizeof(*HTable));

    HashShift = 32 - lb(HeadSize);
    if (HashShift > 31) HashShift = 31;
    HashMask  = ~0;
    clear_hash (buf);
}

template <uint N>
void CycledCachingMatchFinder<N>::clear_hash (BYTE *buf)
{
    if (HTable)  iterate_var(i,HashSize)  HTable[i]=0;
    if (Head)    iterate_var(i,HeadSize)  Head[i]=0;
}

template <uint N>
void CycledCachingMatchFinder<N>::shift (BYTE *buf, int shift)
{
    for (int i=0; i<HashSize; i+=2)
        HTable[i]  =  HTable[i] > fromPtr(buf+shift)?  HTable[i]-shift  :  0;
}


// ****************************************************************************
// This is MF transformer which makes lazy MF from ordinary one ***************
// ****************************************************************************

template <class MatchFinder>
struct LazyMatching
{
    MatchFinder mf;
    uint nextlen;
    BYTE *prevq, *nextq;

    LazyMatching (BYTE *buf, int hashsize, int hash_row_width, uint auxhash_size, int auxhash_row_width)
        : mf (buf, hashsize, hash_row_width, auxhash_size, auxhash_row_width)
    {
        nextlen = 0;
    }
    void clear_hash (BYTE *buf)
    {
        mf.clear_hash (buf);
        nextlen = 0;
    }

    void shift (BYTE *buf, int shift)
    {
        mf.shift (buf, shift);
        nextq -= shift;
    }

    int  error()          {return mf.error();}
    uint min_length()     {return mf.min_length();}
    byte *get_matchptr()  {return prevq;}

    uint find_matchlen (byte *p, void *bufend, UINT _prevlen)
    {
        // Find first match at new position
        if (!nextlen) {
            nextlen = mf.find_matchlen (p, bufend, _prevlen);
            nextq   = mf.get_matchptr();
        }
        // Copy "next match" into current one
        uint prevlen = nextlen;
             prevq   = nextq;
        // Find match at next position
        nextlen = mf.find_matchlen (p+1, bufend, prevlen);
        nextq   = mf.get_matchptr();

        uint nextdist = p+1-nextq;
        uint prevdist = p-prevq;

        // Extend match at p+1 one char backward if it's better than match at p
        if (nextlen>=MINLEN && nextq[-1]==*p &&
               (nextlen+1 >= prevlen && nextdist < prevdist ||
                nextlen+1 == prevlen + 1 && !ChangePair(prevdist, nextdist) ||
                nextlen+1 > prevlen + 1 ||
                nextlen+1 + 1 >= prevlen && prevlen >= MINLEN && ChangePair(nextdist, prevdist)))
        {
            debug (printf ("Extending %d:%d -> %d:%d\n",  nextlen, nextq-p, nextlen+1, nextq-1-p));
            prevlen = nextlen+1;
            prevq   = nextq-1;
            return prevlen;
        }

        // Truncate current match if match at next position will be better (LZMA's algorithm)
        if (nextlen >= prevlen && nextdist < prevdist/4 ||
            nextlen == prevlen + 1 && !ChangePair(prevdist, nextdist) ||
            nextlen > prevlen + 1 ||
            nextlen + 1 >= prevlen && prevlen >= MINLEN && ChangePair(nextdist, prevdist))
        {
             return MINLEN-1;
        } else {
             return prevlen;
        }
    }

    void update_hash (BYTE *p, UINT len, UINT step)
    {
        mf.update_hash (p+1, len-1, step);
        nextlen = 0;
    }

    // Invalidate previously found match
    void invalidate_match ()
    {
        mf.invalidate_match();
        nextlen = MINLEN-1;     // We can't assign 0 because pointer to p already inserted into hash - find_match may return q==p
    }
};



// ****************************************************************************
// This is MF transformer which adds separate small hashes for searching 2/3-byte strings
// ****************************************************************************

template <class MatchFinder, int HASH3_LOG, int HASH2_LOG, bool FULL_UPDATE>
struct Hash3
{
    MatchFinder mf;
    UINT HashSize, HashSize2;
    BYTE **HTable, **HTable2, *q;

    Hash3 (BYTE *buf, uint hashsize, int hash_row_width, uint auxhash_size, int auxhash_row_width);
    ~Hash3();
    int  error();
    void clear_hash  (BYTE *buf);         // Clear all hash tables
    void clear_hash3 (BYTE *buf);         // Clear only its own hash tables
    void shift (BYTE *buf, int shift);

    uint min_length()     {return 2;}
    byte *get_matchptr()  {return q;}
    uint hash (uint x)    {return (x*234567913) >> (32-HASH3_LOG);}
    uint hash2(uint x)    {return (x*123456791) >> (32-HASH2_LOG);}

    uint find_matchlen (byte *p, void *bufend, UINT prevlen)
    {
        // Find long match
        UINT len = mf.find_matchlen (p, bufend, prevlen);
               q = mf.get_matchptr();
        // If long match was not found - try to find 2/3-byte one
        if (/*prevlen<MINLEN && */  len < mf.MINLEN) {
            UINT h = hash(value24(p));
            q = HTable[h];  HTable[h] = p;
            if (p-q<6*kb && p+3<=bufend && val24equ(p, q)) {
                UINT h = hash2(value16(p));  HTable2[h] = p;
                return 3;
            } else {
                UINT h = hash2(value16(p));
                q = HTable2[h];  HTable2[h] = p;
                if (p-q<256 && p+2<=bufend && val16equ(p, q)) {
                    return 2;
                } else {
                    return MINLEN-1;
                }
            }
        }
        // Update 3-byte & 2-byte hashes
        UINT h = hash(value24(p));  HTable[h] = p;
             h = hash2(value16(p)); HTable2[h] = p;
        // And return 4+-byte match
        return len;
    }

    void update_hash1 (BYTE *p)
    {
        UINT              h = hash(value24(p));  HTable[h]  = p;
        if (FULL_UPDATE) {h = hash2(value16(p)); HTable2[h] = p;}
    }
    void update_hash (BYTE *p, UINT len, UINT step)
    {
        mf.update_hash (p, len, step);
        if (FULL_UPDATE) {
            for (int i=1; i<len; i++)
                update_hash1 (p+i);
        } else {
            if (len>1)  update_hash1 (p+1);
            if (len>3)  update_hash1 (p+len-1);
        }
    }
    // Invalidate previously found match
    void invalidate_match ()   {mf.invalidate_match();}
};

template <class MatchFinder, int HASH3_LOG, int HASH2_LOG, bool FULL_UPDATE>
Hash3<MatchFinder, HASH3_LOG, HASH2_LOG, FULL_UPDATE>
  :: Hash3 (BYTE *buf, uint hashsize, int hash_row_width, uint auxhash_size, int auxhash_row_width)
   :  mf (buf, hashsize, hash_row_width, auxhash_size, auxhash_row_width)
{
    HashSize  = 1 << HASH3_LOG;
    HashSize2 = 1 << HASH2_LOG;
    HTable  = (BYTE**) MidAlloc (sizeof(BYTE*) * HashSize);
    HTable2 = (BYTE**) MidAlloc (sizeof(BYTE*) * HashSize2);
    clear_hash3 (buf);
}

template <class MatchFinder, int HASH3_LOG, int HASH2_LOG, bool FULL_UPDATE>
Hash3<MatchFinder, HASH3_LOG, HASH2_LOG, FULL_UPDATE> :: ~Hash3()
{
    MidFree(HTable);
    MidFree(HTable2);
}

template <class MatchFinder, int HASH3_LOG, int HASH2_LOG, bool FULL_UPDATE>
int Hash3<MatchFinder, HASH3_LOG, HASH2_LOG, FULL_UPDATE> :: error()
{
    return HTable==NULL || HTable2==NULL?  FREEARC_ERRCODE_NOT_ENOUGH_MEMORY : mf.error();
}

template <class MatchFinder, int HASH3_LOG, int HASH2_LOG, bool FULL_UPDATE>
void Hash3<MatchFinder, HASH3_LOG, HASH2_LOG, FULL_UPDATE> :: clear_hash (BYTE *buf)
{
    mf.clear_hash  (buf);
    clear_hash3 (buf);
}

template <class MatchFinder, int HASH3_LOG, int HASH2_LOG, bool FULL_UPDATE>
void Hash3<MatchFinder, HASH3_LOG, HASH2_LOG, FULL_UPDATE> :: clear_hash3 (BYTE *buf)
{
    if (HTable)  iterate_var(i,HashSize)   HTable[i] =buf+1;
    if (HTable2) iterate_var(i,HashSize2)  HTable2[i]=buf+1;
}

template <class MatchFinder, int HASH3_LOG, int HASH2_LOG, bool FULL_UPDATE>
void Hash3<MatchFinder, HASH3_LOG, HASH2_LOG, FULL_UPDATE> :: shift (BYTE *buf, int shift)
{
    mf.shift (buf, shift);
    iterate_var(i,HashSize)  HTable[i] = HTable[i] >buf+shift? HTable [i]-shift : buf+1;
    iterate_var(i,HashSize2) HTable2[i]= HTable2[i]>buf+shift? HTable2[i]-shift : buf+1;
}



// ****************************************************************************
// This MF just combines any two Match Finders                              ***
//   (mf2 should provide short matches, while mf1 - longer ones)            ***
//   (mf2 isn't searched when mf1 returns match with length > mf1.MINLEN)   ***
// ****************************************************************************

template <class MatchFinder1, class MatchFinder2>
struct CombineMF
{
    MatchFinder1 mf1;
    MatchFinder2 mf2;
    BYTE *q;

    // Constructor just saves references to two matchfinders being combined
    CombineMF (BYTE *buf, uint hash_size, int hash_row_width, uint auxhash_size, int auxhash_row_width) :
        mf1(buf, hash_size, hash_row_width, 0, 0),
        mf2(buf, auxhash_size, auxhash_row_width, 0, 0)
        {};

    // Just try mf1, then mf2 and return best match found
    uint find_matchlen (byte *p, void *bufend, UINT prevlen)
    {
        uint len1 = mf1.find_matchlen (p, bufend, prevlen);
        BYTE *q1  = mf1.get_matchptr();

        if (len1 > mf1.MINLEN) {
            mf2.update_hash1(p);
            q=q1; return len1;
        }

        uint len2 = mf2.find_matchlen (p, bufend, prevlen);
        BYTE *q2  = mf2.get_matchptr();

        // If second match is longer and it's not too far while being just 1 byte longer
        if (len1>=mf1.MINLEN && len1>len2  &&  !(len2>=mf2.MINLEN && len1==len2+1 && ChangePair(p-q2, p-q1)) )
                    {q=q1; return len1;}
        else        {q=q2; return len2;}
    }

    void clear_hash (BYTE *buf)
    {
        mf1.clear_hash (buf);
        mf2.clear_hash (buf);
    }

    void shift (BYTE *buf, int shift)
    {
        mf1.shift (buf, shift);
        mf2.shift (buf, shift);
        q -= shift;
    }

    void update_hash1 (BYTE *p)
    {
        mf1.update_hash1 (p);
        mf2.update_hash1 (p);
    }

    void update_hash (BYTE *p, UINT len, UINT step)
    {
        mf1.update_hash (p, len, step);
        mf2.update_hash (p, len, step);
    }

    void invalidate_match ()
    {
        mf1.invalidate_match();
        mf2.invalidate_match();
    }

    int  error()          {return mymin (mf1.error(),      mf2.error());     }
    uint min_length()     {return mymin (mf1.min_length(), mf2.min_length());}
    byte *get_matchptr()  {return q;}
};


#undef MINLEN
