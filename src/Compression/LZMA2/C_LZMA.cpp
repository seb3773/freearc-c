// C_LZMA.cpp - ��������� FreeArc � ��������� ������ LZMA

#ifdef WIN32
#include <windows.h>
#include <initguid.h>
#else
#define INITGUID
#endif

#ifndef FREEARC_NO_MF_MT
#define COMPRESS_MF_MT
#endif

// Match finder classes
#define MF_HashChain  0
#define MF_BinaryTree 1
#define MF_HashTable  2

extern "C" {
#include "C_LZMA.h"
}

enum
{
  kBT2,
  kBT3,
  kBT4,
  kHC4,
  kHT4
};

static const char *kMatchFinderIDs[] =
{
  "BT2",
  "BT3",
  "BT4",
  "HC4",
  "HT4"
};

static int FindMatchFinder(const char *s)
{
  for (int m = 0; m < (int)(sizeof(kMatchFinderIDs) / sizeof(kMatchFinderIDs[0])); m++)
    if (!strcasecmp(kMatchFinderIDs[m], s))
      return m;
  return -1;
}

// ������� � ���� .o ���� ��� ����������� ������������
#include "C/Types.h"
#ifndef FREEARC_DECOMPRESS_ONLY
namespace LzmaEncoder {
#include "C/LzFind.c"
#include "C/LzmaEnc.c"
#undef SKIP_HEADER
#undef SKIP_FOOTER
#ifdef COMPRESS_MF_MT
#include "C/Threads.c"
#include "C/LzFindMt.c"
#endif
}
using namespace LzmaEncoder;
#endif

#ifndef FREEARC_DECOMPRESS_ONLY
#include "sdk25/lzma_fastenc.h"
#endif

static void *SzAlloc(void *p, size_t size) { p = p; return BigAlloc(size); }
static void SzFree(void *p, void *address) { p = p; BigFree(address); }
static ISzAlloc g_Alloc = { SzAlloc, SzFree };

int SRes_to_FreeArc (SRes res)
{
  if (res == SZ_ERROR_DATA)         return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
  if (res == SZ_ERROR_MEM)          return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
  if (res == SZ_ERROR_UNSUPPORTED)  return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
  if (res == SZ_ERROR_PARAM)        return FREEARC_ERRCODE_INVALID_COMPRESSOR;
  if (res == SZ_ERROR_INPUT_EOF)    return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
  if (res == SZ_ERROR_OUTPUT_EOF)   return FREEARC_ERRCODE_OUTBLOCK_TOO_SMALL;
  if (res == SZ_ERROR_READ)         return FREEARC_ERRCODE_READ;
  if (res == SZ_ERROR_WRITE)        return FREEARC_ERRCODE_WRITE;
  if (res != SZ_OK)
    //fprintf(stderr, "\nEncoder error = %X\n", (unsigned int)res);
    return FREEARC_ERRCODE_GENERAL;
  return FREEARC_OK;
}


// Input buffer size for decompressor (fixed 256 KiB avoids 2x dict RSS in 4x4 mode)
uint RangeDecoderBufferSize (uint dict)
{(void)dict; return LARGE_BUFFER_SIZE;}




#ifndef FREEARC_DECOMPRESS_ONLY

typedef struct
{
  SRes (*Read)(void *p, void *buf, size_t *size);
    /* if (input(*size) != 0 && output(*size) == 0) means end_of_stream.
       (output(*size) < input(*size)) is allowed */
  CALLBACK_FUNC *callback;
  void *auxdata;
  bool first_read;
  int errcode;
} CallbackInStream;

typedef struct
{
  size_t (*Write)(void *p, const void *buf, size_t size);
    /* Returns: result - the number of actually written bytes.
       (result < size) means error */
  CALLBACK_FUNC *callback;
  void *auxdata;
  int errcode;
} CallbackOutStream;


SRes CallbackRead(void *p, void *buf, size_t *size)
{
  CallbackInStream *s = (CallbackInStream*) p;
  SRes res;
  if (compress_all_at_once) {
    // Read whole buffer at the first call
    res  =  s->first_read? s->callback ("read", buf, *size, s->auxdata)
                         : 0;
    s->first_read = FALSE;
  } else {
    // Read data by the BUFFER_SIZE chunks
    res  =  s->callback ("read", buf, mymin(*size, BUFFER_SIZE), s->auxdata);
  }
  if (res >= 0)  {*size = res; return SZ_OK;}
  else           {*size = 0;   s->errcode = res; return res;}
}

size_t CallbackWrite(void *p, const void *buf, size_t size)
{
  CallbackOutStream *s = (CallbackOutStream*) p;
  int res = s->callback ("write", (void*)buf, size, s->auxdata);
  if (res < 0) {s->errcode = res; return 0;}
  else         return size;
}



static int nbx_lzma_num_threads (int algorithm)
{
  if (!algorithm || GetCompressionThreads() <= 1)
    return 1;
  // When 4x4 already runs enough worker threads to occupy most/all hardware
  // threads (2 * workers > total_threads), keep each inner LZMA job single-
  // threaded so we saturate cores 1:1 without MatchFinderMt sleep/sync/RAM overhead.
  if (compress_all_at_once && compress_4x4_workers >= 2 &&
      2 * compress_4x4_workers > GetCompressionThreads())
    return 1;
  return 2;
}

static void FillLzmaEncProps (CLzmaEncProps *props,
                              unsigned dictionarySize, int hashSize, int algorithm, int numFastBytes,
                              int matchFinder, int matchFinderCycles,
                              int posStateBits, int litContextBits, int litPosBits)
{
  LzmaEncProps_Init(props);
  props->dictSize = dictionarySize;
  props->mc = matchFinderCycles;
  props->lc = litContextBits;
  props->lp = litPosBits;
  props->pb = posStateBits;
  props->algo = algorithm;
  props->fb = numFastBytes;
  props->hashSize = hashSize;
  switch (matchFinder)
  {
    case kHC4:  props->btMode = MF_HashChain ;  props->numHashBytes = 4; break;
    case kBT2:  props->btMode = MF_BinaryTree;  props->numHashBytes = 2; break;
    case kBT3:  props->btMode = MF_BinaryTree;  props->numHashBytes = 3; break;
    case kBT4:  props->btMode = MF_BinaryTree;  props->numHashBytes = 4; break;
    case kHT4:  props->btMode = MF_HashTable;   props->numHashBytes = 4; break;
  }
  props->numThreads = (compress_all_at_once && nobitexact_speed_mode) ? nbx_lzma_num_threads(algorithm) : GetCompressionThreads();
  props->writeEndMark = 1;
  LzmaEncProps_Normalize(props);
}

// -nobitexact: binary-tree match finders (BT2/BT3/BT4, used by "max" profiles) are served by the
// LZMA SDK 25.01 encoder: its optimal parser and its multithreaded match finder (batched
// GetMatchesSpecN, larger sync blocks) are faster than the 2009 code, and it finds slightly better
// matches. The output is a standard LZMA stream with end marker, decoded by the existing decoder.
// HT4 (FreeArc-specific hash table match finder) and HC4 stay on the 2009 encoder.
static bool lzma_use_fastenc (const CLzmaEncProps *props)
{
  return nobitexact_speed_mode
      && props->btMode == MF_BinaryTree
      && props->numHashBytes >= 2 && props->numHashBytes <= 4
      && (props->algo == 0 || props->algo == 1)
      && props->fb >= 5 && props->fb <= LZMA_MATCH_LEN_MAX
      && props->lc <= 8 && props->lp <= 4 && props->pb <= 4
      && props->dictSize >= (1 << 12) && (uint64)props->dictSize <= ((uint64)15 << 28);
}

static void *FastEncBigAlloc (size_t size)  {return BigAlloc (size);}
static void  FastEncBigFree  (void *address) {BigFree (address);}

static lzfe *lzma_fastenc_create (const CLzmaEncProps *props, int numThreads)
{
  lzfe_props fp;
  fp.dictSize     = props->dictSize;
  fp.lc           = props->lc;
  fp.lp           = props->lp;
  fp.pb           = props->pb;
  fp.algo         = props->algo;
  fp.fb           = props->fb;
  fp.btMode       = 1;
  fp.numHashBytes = props->numHashBytes;
  fp.mc           = props->mc;
  fp.numThreads   = numThreads > 1 ? 2 : 1;
  return lzfe_create (&fp, FastEncBigAlloc, FastEncBigFree);
}

static int  FastEncRead  (void *aux, void *buf, size_t *size)       {return CallbackRead (aux, buf, size);}
static size_t FastEncWrite (void *aux, const void *buf, size_t size) {return CallbackWrite (aux, buf, size);}

// Per-job encoder state kept by 4x4 between its chunks (CodecState)
struct LzmaCodecState
{
  lzfe          *fast;   // SDK 25.01 encoder, or NULL
  CLzmaEncHandle enc;    // 2009 encoder, or NULL
};

int lzma_compress  ( unsigned dictionarySize,
                     int hashSize,
                     int algorithm,
                     int numFastBytes,
                     int matchFinder,
                     int matchFinderCycles,
                     int posStateBits,
                     int litContextBits,
                     int litPosBits,
                     CALLBACK_FUNC *callback,
                     void *auxdata )
{
  CallbackInStream  inStream;    inStream.Read  = CallbackRead;    inStream.callback = callback;   inStream.auxdata = auxdata;   inStream.errcode = FREEARC_OK;  inStream.first_read = TRUE;
  CallbackOutStream outStream;  outStream.Write = CallbackWrite;  outStream.callback = callback;  outStream.auxdata = auxdata;  outStream.errcode = FREEARC_OK;

  CLzmaEncHandle enc;
  SRes res;
  CLzmaEncProps props;
  FillLzmaEncProps (&props, dictionarySize, hashSize, algorithm, numFastBytes,
                    matchFinder, matchFinderCycles, posStateBits, litContextBits, litPosBits);

  if (lzma_use_fastenc (&props)) {
    lzfe *fe = lzma_fastenc_create (&props, props.numThreads);
    if (fe == NULL)  return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
    res = (SRes) lzfe_encode_stream (fe, FastEncRead, &inStream, FastEncWrite, &outStream);
    lzfe_destroy (fe);
    if (inStream.errcode)   return inStream.errcode;
    if (outStream.errcode)  return outStream.errcode;
    return SRes_to_FreeArc(res);
  }

  enc = LzmaEnc_Create(&g_Alloc);
  if (enc == 0)   return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
  res = LzmaEnc_SetProps(enc, &props);
  if (res == SZ_OK)
    res = LzmaEnc_Encode(enc, (ISeqOutStream*)&outStream, (ISeqInStream*)&inStream, NULL, &g_Alloc, &g_Alloc);
  LzmaEnc_Destroy(enc, &g_Alloc, &g_Alloc);

  // ������� ��� ������ ��������/��������� ������ ��� �������������� ��� ������ �� 7z � fa
  if (inStream.errcode)
    return inStream.errcode;
  if (outStream.errcode)
    return outStream.errcode;
  return SRes_to_FreeArc(res);
}

int lzma_compress2  (unsigned dictionarySize,
                     int hashSize,
                     int algorithm,
                     int numFastBytes,
                     int matchFinder,
                     int matchFinderCycles,
                     int posStateBits,
                     int litContextBits,
                     int litPosBits,
                     void *input, int inputSize, void *output, int *outputSize,
                     CALLBACK_FUNC *callback,
                     void *auxdata,
                     void **CodecState)
{
  if (!input && !callback) {
    if (CodecState && *CodecState) {
      LzmaCodecState *st = (LzmaCodecState*) *CodecState;
      if (st->fast)  lzfe_destroy (st->fast);
      if (st->enc)   LzmaEnc_Destroy(st->enc, &g_Alloc, &g_Alloc);
      delete st;
      *CodecState = NULL;
    }
    return FREEARC_OK;
  }

  CallbackInStream  inStream;    inStream.Read  = CallbackRead;    inStream.callback = callback;   inStream.auxdata = auxdata;   inStream.errcode = FREEARC_OK;  inStream.first_read = TRUE;
  CallbackOutStream outStream;  outStream.Write = CallbackWrite;  outStream.callback = callback;  outStream.auxdata = auxdata;  outStream.errcode = FREEARC_OK;

  SRes res = SZ_OK;
  const int writeEndMark = 1;
  LzmaCodecState local = {NULL, NULL};
  LzmaCodecState *st = (CodecState && *CodecState) ? (LzmaCodecState*) *CodecState : &local;

  if (!st->fast && !st->enc) {
    CLzmaEncProps props;
    FillLzmaEncProps (&props, dictionarySize, hashSize, algorithm, numFastBytes,
                      matchFinder, matchFinderCycles, posStateBits, litContextBits, litPosBits);
    if (input && output && outputSize)
      // Memory-to-memory mode is used by 4x4. In -nobitexact mode keep 1 thread per
      // 4x4 worker when 4x4 already saturates most cores, and 2 threads when running
      // fewer concurrent chunks (e.g. small blocks or -t1).
      // In bit-exact mode match legacy 0.67 GetCompressionThreads() behavior.
      props.numThreads = nobitexact_speed_mode ? nbx_lzma_num_threads(algorithm) : GetCompressionThreads();
    if (lzma_use_fastenc (&props)) {
      st->fast = lzma_fastenc_create (&props, props.numThreads);
      if (st->fast == NULL)  return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
    } else {
      st->enc = LzmaEnc_Create(&g_Alloc);
      if (st->enc == 0)   return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
      res = LzmaEnc_SetProps(st->enc, &props);
      if (res != SZ_OK) {
        LzmaEnc_Destroy(st->enc, &g_Alloc, &g_Alloc);
        st->enc = NULL;
      }
    }
  }

  if (res == SZ_OK) {
    if (input && output && outputSize) {
      SizeT outsize = *outputSize;
      if (st->fast) {
        size_t ol = outsize;
        res = (SRes) lzfe_encode_mem (st->fast, (unsigned char*)output, &ol, (const unsigned char*)input, inputSize);
        outsize = ol;
      } else {
        res = LzmaEnc_MemEncode(st->enc, (Byte*)output, &outsize, (const Byte*)input, inputSize, writeEndMark, NULL, &g_Alloc, &g_Alloc);
      }
      *outputSize = (int) outsize;
    } else {
      if (st->fast)
        res = (SRes) lzfe_encode_stream (st->fast, FastEncRead, &inStream, FastEncWrite, &outStream);
      else
        res = LzmaEnc_Encode(st->enc, (ISeqOutStream*)&outStream, (ISeqInStream*)&inStream, NULL, &g_Alloc, &g_Alloc);
    }
  }

  if (CodecState) {
    if (!*CodecState && (st->fast || st->enc)) {
      LzmaCodecState *keep = new LzmaCodecState;
      *keep = *st;
      *CodecState = keep;
    }
  } else {
    if (st->fast)  lzfe_destroy (st->fast);
    if (st->enc)   LzmaEnc_Destroy(st->enc, &g_Alloc, &g_Alloc);
  }

  if (inStream.errcode)  return inStream.errcode;
  if (outStream.errcode) return outStream.errcode;
  return SRes_to_FreeArc(res);
}

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)


#include "sdk25/lzma_fastdec.h"

int lzma_decompress( unsigned dictionarySize,
                     int hashSize,
                     int algorithm,
                     int numFastBytes,
                     int matchFinder,
                     int matchFinderCycles,
                     int posStateBits,
                     int litContextBits,
                     int litPosBits,
                     CALLBACK_FUNC *callback,
                     void *auxdata )
{
  int errcode = FREEARC_OK;
  size_t _inPos = 0, _inSize = 0, _inBufferSize = (size_t)RangeDecoderBufferSize(dictionarySize);
  if (_inBufferSize == 0)  return FREEARC_ERRCODE_INVALID_COMPRESSOR;
  Byte  *_inBuf = (Byte*) MyAlloc(_inBufferSize);
  if (_inBuf == NULL)  return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
  lzfd *d = lzfd_create (litContextBits, litPosBits, posStateBits, dictionarySize);
  if (!d)  {MyFree(_inBuf); return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;}

  for (;;)
  {
    if (_inPos == _inSize)
    {
      int req = (_inBufferSize > (size_t)INT_MAX) ? INT_MAX : (int)_inBufferSize;
      errcode = callback ("read", _inBuf, req, auxdata);
      if (errcode < 0)  break;
      _inSize = (size_t)errcode;
      _inPos = 0;
    }
    size_t oldDicPos = lzfd_dicPos (d);
    size_t curSize   = mymin (lzfd_dicBufSize (d) - oldDicPos, (size_t)LARGE_BUFFER_SIZE);
    size_t inSizeProcessed = _inSize - _inPos;
    int mark = 0;
    int bad = lzfd_decode (d, oldDicPos + curSize, _inBuf + _inPos, &inSizeProcessed, &mark);
    _inPos += (UInt32)inSizeProcessed;
    size_t outSizeProcessed = lzfd_dicPos (d) - oldDicPos;

    errcode = callback ("write", lzfd_dic (d) + oldDicPos, (int)outSizeProcessed, auxdata);
    if (bad)          {errcode = FREEARC_ERRCODE_BAD_COMPRESSED_DATA; break;}
    if (errcode < 0)  break;

    if (inSizeProcessed == 0 && outSizeProcessed == 0)
      {errcode = mark ? FREEARC_OK : FREEARC_ERRCODE_BAD_COMPRESSED_DATA; break;}

    if (lzfd_dicPos (d) == lzfd_dicBufSize (d))
      lzfd_resetDicPos (d);
  }
  lzfd_destroy (d);
  MyFree(_inBuf);
  return errcode;
}


/*-------------------------------------------------*/
/* ���������� ������ LZMA_METHOD                  */
/*-------------------------------------------------*/

// ���� ������ str ���������� �� start, �� ���������� ����� �������, ����� - NULL
char* start_from (char* str, char* start)
{
  while (*start && *str==*start)  str++, start++;
  return *start? NULL : str;
}

// �����������, ������������� ���������� ������ ������ �������� �� ���������
LZMA_METHOD::LZMA_METHOD()
{
  dictionarySize    = 64*mb;
  hashSize          = 0;
  algorithm         = 1;
  numFastBytes      = 32;
  matchFinder       = kHT4;
  matchFinderCycles = 0;    // ���������� LZMA ��������� ���������� ������ �������������, ������ �� matchFinder � numFastBytes
  posStateBits      = 2;
  litContextBits    = 3;
  litPosBits        = 0;
}

// ������� ����������
int LZMA_METHOD::decompress (CALLBACK_FUNC *callback, void *auxdata)
{
  // Use faster function from DLL if possible
  STATIC_DLL_FUNC(f, "lzma_decompress");
  if (!f) f = (FARPROC) lzma_decompress;

  return ((int (*)(unsigned, int, int, int, int, int, int, int, int, CALLBACK_FUNC*, void*)) f)
                         (dictionarySize,
                          hashSize,
                          algorithm,
                          numFastBytes,
                          matchFinder,
                          matchFinderCycles,
                          posStateBits,
                          litContextBits,
                          litPosBits,
                          callback,
                          auxdata);
}

int LZMA_METHOD::DeCompressMem (COMPRESSION direction, void *input, int inputSize, void *output, int *outputSize, CALLBACK_FUNC *callback, void *auxdata, void **CodecState)
{
#ifndef FREEARC_DECOMPRESS_ONLY
  if (direction==COMPRESS) {
    SetDictionary (dictionarySize);
    if (algorithm && GetCompressionThreads()>1)
        addtime = -1;
    return lzma_compress2 (dictionarySize,
                           hashSize,
                           algorithm,
                           numFastBytes,
                           matchFinder,
                           matchFinderCycles,
                           posStateBits,
                           litContextBits,
                           litPosBits,
                           input, inputSize, output, outputSize,
                           callback,
                           auxdata,
                           CodecState);
  }
#endif
  if (direction==COMPRESS)  return FREEARC_ERRCODE_ONLY_DECOMPRESS;
  return COMPRESSION_METHOD::DeCompressMem (direction, input, inputSize, output, outputSize, callback, auxdata, CodecState);
}

#ifndef FREEARC_DECOMPRESS_ONLY

// ������� ��������
int LZMA_METHOD::compress (CALLBACK_FUNC *callback, void *auxdata)
{
  // Use faster function from DLL if possible
  STATIC_DLL_FUNC(f, "lzma_compress");
  if (!f) f = (FARPROC) lzma_compress;

  SetDictionary (dictionarySize);   // ��������� ������ ������� ����� ������ ������� � 4�� ������ :)
  // ���� LZMA ����� ������������ multithreading ��������,
  // �� ��� ������ ������� ����� ������ �� ��������� ����� - ������ �����
  // ������� ������������ wall clock time ����� �������� ��������
  if (algorithm && GetCompressionThreads()>1)
      addtime = -1;   // ��� ������ �� ������������� wall clock time
  return ((int (*)(unsigned, int, int, int, int, int, int, int, int, CALLBACK_FUNC*, void*)) f)
                         (dictionarySize,
                          hashSize,
                          algorithm,
                          numFastBytes,
                          matchFinder,
                          matchFinderCycles,
                          posStateBits,
                          litContextBits,
                          litPosBits,
                          callback,
                          auxdata);
}


// �������� � buf[MAX_METHOD_STRLEN] ������, ����������� ����� ������ � ��� ��������� (�������, �������� � parse_LZMA)
void LZMA_METHOD::ShowCompressionMethod (char *buf)
{
  char DictionaryStr[100], HashStr[100], fcStr[100], pbStr[100], lcStr[100], lpStr[100], algStr[100];
  showMem (dictionarySize, DictionaryStr);
  MemSize hs = hashSize;
  if (hashSize)  CalcCompressionMemories (NULL, &hs);
  showMem (hs, HashStr);
  LZMA_METHOD defaults;
  sprintf (fcStr, matchFinderCycles!=defaults.matchFinderCycles? ":mc%d" : "", matchFinderCycles);
  sprintf (pbStr, posStateBits     !=defaults.posStateBits     ? ":pb%d" : "", posStateBits);
  sprintf (lcStr, litContextBits   !=defaults.litContextBits   ? ":lc%d" : "", litContextBits);
  sprintf (lpStr, litPosBits       !=defaults.litPosBits       ? ":lp%d" : "", litPosBits);
  matchFinder==kHT4? (algorithm==2? sprintf (algStr, "a%d", algorithm)
                                  : sprintf (algStr, algorithm==0? "fast" : "normal"))
                   : sprintf (algStr, "%s:%s", algorithm==0? "fast": algorithm==1? "normal": "max", kMatchFinderIDs [matchFinder]);
  for (char *p=algStr; *p; p++)   *p = tolower(*p);  // strlwr(algStr);
  sprintf (buf, "lzma:%s%s%s:%s:%d%s%s%s%s",
                      DictionaryStr,
                      hashSize? ":h" : "",
                      hashSize? HashStr : "",
                      algStr,
                      numFastBytes,
                      fcStr,
                      pbStr,
                      lcStr,
                      lpStr);
  //printf("\n%s\n",buf);
}

MemSize LZMA_METHOD::GetCompressionMem (void)
{
  MemSize mem;
  CalcCompressionMemories (&mem, NULL);
  return mem;
}

uint64 LZMA_METHOD::GetCompressionMem64 (void)
{
  uint64 mem64 = 0;
  CalcCompressionMemories (NULL, NULL, &mem64);
  return mem64;
}

static MemSize mtbuf (int algo, int threads)  {return  (algo && (threads!=1)?  (compress_all_at_once? 4*mb : 6*mb) : 0);}

void LZMA_METHOD::CalcCompressionMemories (MemSize *pmem, MemSize *phashSize, uint64 *pmem64)
{
  CLzmaEncProps props;
  LzmaEncProps_Init(&props);
  props.dictSize = dictionarySize;
  props.mc = matchFinderCycles;
  props.lc = litContextBits;
  props.lp = litPosBits;
  props.pb = posStateBits;
  props.algo = algorithm;
  props.fb = numFastBytes;
  props.hashSize = hashSize;
  switch (matchFinder)
  {
    case kHC4:  props.btMode = MF_HashChain ;  props.numHashBytes = 4; break;
    case kBT2:  props.btMode = MF_BinaryTree;  props.numHashBytes = 2; break;
    case kBT3:  props.btMode = MF_BinaryTree;  props.numHashBytes = 3; break;
    case kBT4:  props.btMode = MF_BinaryTree;  props.numHashBytes = 4; break;
    case kHT4:  props.btMode = MF_HashTable;   props.numHashBytes = 4; break;
  }
  props.numThreads = (compress_all_at_once && nobitexact_speed_mode) ? nbx_lzma_num_threads(algorithm) : GetCompressionThreads();
  props.writeEndMark = 1;
  LzmaEncProps_Normalize(&props);
  if (lzma_use_fastenc (&props))   // the SDK 25.01 encoder sizes its hash tables itself
    props.hashSize = (UInt32) lzfe_hash_bytes (props.dictSize, 1, props.numHashBytes);

  uint64 sizeReserv  =  matchFinder==kHT4?  (props.dictSize <= 768*mb           ?  props.dictSize/4  :  props.dictSize/8)
                                          :  (props.dictSize <= ((UInt32)2 << 30)?  props.dictSize/2  :  props.dictSize/4);
  uint64 sons  =  (matchFinder==kHT4? 0 : matchFinder==kHC4? 1 : 2);
  uint64 hash_memory  =  props.hashSize + sons*sizeof(CLzRef)*props.dictSize + RC_BUF_SIZE(props.dictSize) + 768*kb + mtbuf(props.algo,props.numThreads);
  uint64 buf_memory  =  uint64(props.dictSize) + sizeReserv + 1*mb;
  uint64 total64 = hash_memory + (compress_all_at_once? 0 : buf_memory);

  if (pmem)  *pmem  =  MemSize (mymin ((MemSize)-1, total64));
  if (pmem64) *pmem64 = total64;
  if (phashSize)  *phashSize = props.hashSize;
}

static MemSize calcDictSize64 (LZMA_METHOD *p, MemSize oldDictionarySize, uint64 mem)
{
  double mem4 = mymax (double(mem) - p->hashSize - (compress_all_at_once? 0:1*mb) - mtbuf(p->algorithm,GetCompressionThreads()) - 1*mb, 0);
  double buf_k = compress_all_at_once? 0 : (p->matchFinder==kHT4? 1.25:1.5);
  switch (p->matchFinder) {
    case kBT2:    buf_k += 8;                    break;
    case kBT3:    buf_k += (p->hashSize? 8:10);  break;
    case kBT4:    buf_k += (p->hashSize? 8:10);  break;
    case kHC4:    buf_k += (p->hashSize? 4:6);   break;
    case kHT4:    buf_k += (p->hashSize? 0:1);   break;
  }
  if (!buf_k) return oldDictionarySize;
  double raw = floor(mem4/buf_k);
  const double max_dict = (double)((uint64)15 << 28); // LZMA1 3.75 GiB ceiling
  if (raw > max_dict) raw = max_dict;
  return (MemSize)raw;
}

MemSize calcDictSize (LZMA_METHOD *p, MemSize oldDictionarySize, MemSize mem)
{
  return calcDictSize64 (p, oldDictionarySize, (uint64)mem);
}

void LZMA_METHOD::SetCompressionMem (MemSize mem)
{
  SetCompressionMem64 ((uint64)mem);
}

void LZMA_METHOD::SetCompressionMem64 (uint64 mem)
{
  if (mem==0)  return;
  if (compress_all_at_once && matchFinder==kHT4) {
    double hs = floor(mymax(double(mem/mb)-mtbuf(algorithm,GetCompressionThreads())/mb-1,1));
    const double max_hs_mb = (double)(((uint64)(MemSize)-1) / mb);
    if (hs > max_hs_mb) hs = max_hs_mb;
    hashSize = MemSize(hs)*mb;
  } else {
    hashSize = 0;
    SetDictionary(calcDictSize64(this,dictionarySize,mem));
  }
}

void LZMA_METHOD::SetDecompressionMem (MemSize mem)
{
  if (mem<=0)  return;
  SetDictionary (mem);
}

void LZMA_METHOD::SetDictionary (MemSize mem)
{
  if (mem<=0)  return;
  dictionarySize = mem;
#ifndef FREEARC_64BIT
  dictionarySize = mymin (dictionarySize, rounddown_mem (calcDictSize (this, dictionarySize, UINT_MAX)));
#endif
  dictionarySize = rounddown_mem (mymax (32*kb, dictionarySize));
}

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)

uint64 LZMA_METHOD::GetDecompressionMem64 (void)
{
  return (uint64)dictionarySize + (uint64)RangeDecoderBufferSize(dictionarySize);
}

MemSize LZMA_METHOD::GetDecompressionMem (void)
{
  uint64 m = GetDecompressionMem64();
  return m > (uint64)MemSize(-1) ? MemSize(-1) : (MemSize)m;
}

// ������������ ������ ���� LZMA_METHOD � ��������� ����������� ��������
// ��� ���������� NULL, ���� ��� ������ ����� ������ ��� �������� ������ � ����������
COMPRESSION_METHOD* parse_LZMA (char** parameters)
{
  if (strcmp (parameters[0], "lzma") == 0) {
    // ���� �������� ������ (������� ��������) - "lzma", �� ������� ��������� ���������

    LZMA_METHOD *p = new LZMA_METHOD;
    p->matchFinder = INT_MAX;
    int error = 0;  // ������� ����, ��� ��� ������� ���������� ��������� ������

    // �������� ��� ��������� ������ (��� ������ ������ ��� ������������� ������ ��� ������� ���������� ���������)
    while (*++parameters) {
      char *param = *parameters;  bool optional = param[0]=='*';  optional && param++;
           if (start_from (param, "d"))    p->dictionarySize    = parseMem (param+1, &error);
      else if (start_from (param, "h"))   {MemSize h            = parseMem (param+1, &error);
                                           if (error)  goto unnamed;  else p->hashSize = h;}
      else if (start_from (param, "a"))    p->algorithm         = parseInt (param+1, &error);
      else if (start_from (param, "fb"))   p->numFastBytes      = parseInt (param+2, &error);
      else if (start_from (param, "mc"))   p->matchFinderCycles = parseInt (param+2, &error);
      else if (start_from (param, "lc"))   p->litContextBits    = parseInt (param+2, &error);
      else if (start_from (param, "lp"))   p->litPosBits        = parseInt (param+2, &error);
      else if (start_from (param, "pb"))   p->posStateBits      = parseInt (param+2, &error);
      else if (start_from (param, "mf"))   p->matchFinder       = FindMatchFinder (param[2]=='='? param+3 : param+2);
      else if (strequ (param, "fastest"))  p->algorithm = 0,  p->matchFinder==INT_MAX && (p->matchFinder = kHT4),  p->numFastBytes = 32,   p->matchFinderCycles = 1;
      else if (strequ (param, "fast"))     p->algorithm = 0,  p->matchFinder==INT_MAX && (p->matchFinder = kHT4),  p->numFastBytes = 32,   p->matchFinderCycles = 0;
      else if (strequ (param, "normal"))   p->algorithm = 1,  p->matchFinder==INT_MAX && (p->matchFinder = kHT4),  p->numFastBytes = 32,   p->matchFinderCycles = 0;
      else if (strequ (param, "max"))      p->algorithm = 1,  p->matchFinder==INT_MAX && (p->matchFinder = kBT4),  p->numFastBytes = 128,  p->matchFinderCycles = 0;
      else if (strequ (param, "ultra"))    p->algorithm = 1,  p->matchFinder==INT_MAX && (p->matchFinder = kBT4),  p->numFastBytes = 128,  p->matchFinderCycles = 128;
      else {
unnamed:// ���� �� ��������, ���� � ��������� ������� ��� ������������
        // ��� ����� ���� ������ - ��� MatchFinder'�, ����� ����� - �������� numFastBytes,
        // ��� ����������� ������ - �������� dictionarySize
        error = 0;
        int n = FindMatchFinder (param);
        if (n>=0)
          p->matchFinder = n;
        else {
          n = parseInt (param, &error);
          if (!error)  p->numFastBytes = n;
          else         {error=0; MemSize n = parseMem (param, &error);
                        if (!error)  p->dictionarySize = n;}
        }
      }
      if (!optional)
        if (error || p->matchFinder<0)  {delete p; return NULL;}  // ������ ��� �������� ���������� ������
    }
    if (p->dictionarySize == 0)  {delete p; return NULL;}
    if (p->numFastBytes < 5 || p->numFastBytes > 273)  {delete p; return NULL;}
    if (p->matchFinderCycles < 0 || p->matchFinderCycles > (1 << 26))  {delete p; return NULL;}
    if (p->litContextBits < 0 || p->litContextBits > 8 ||
        p->litPosBits < 0 || p->litPosBits > 4 ||
        p->posStateBits < 0 || p->posStateBits > 4 ||
        p->algorithm < 0)
      {delete p; return NULL;}
    if (p->matchFinder == INT_MAX)
      p->matchFinder = kHT4;   // default match finder
    return p;
  } else
    return NULL;   // ��� �� ����� lzma
}

static int LZMA_x = AddCompressionMethod (parse_LZMA);   // �������������� ������ ������ LZMA
