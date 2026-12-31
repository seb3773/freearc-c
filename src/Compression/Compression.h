#ifndef FREEARC_COMPRESSION_H
#define FREEARC_COMPRESSION_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <time.h>

#include "Common.h"


#ifdef __cplusplus
extern "C" {
#endif

//���� ������
#define FREEARC_OK                               0     /* ALL RIGHT */
#define FREEARC_ERRCODE_GENERAL                  (-1)  /* Some error when (de)compressing */
#define FREEARC_ERRCODE_INVALID_COMPRESSOR       (-2)  /* Invalid compression method or parameters */
#define FREEARC_ERRCODE_ONLY_DECOMPRESS          (-3)  /* Program builded with FREEARC_DECOMPRESS_ONLY, so don't try to use compress */
#define FREEARC_ERRCODE_OUTBLOCK_TOO_SMALL       (-4)  /* Output block size in (de)compressMem is not enough for all output data */
#define FREEARC_ERRCODE_NOT_ENOUGH_MEMORY        (-5)  /* Can't allocate memory needed for (de)compression */
#define FREEARC_ERRCODE_READ                     (-6)  /* Error when reading data */
#define FREEARC_ERRCODE_BAD_COMPRESSED_DATA      (-7)  /* Data can't be decompressed */
#define FREEARC_ERRCODE_NOT_IMPLEMENTED          (-8)  /* Requested feature isn't supported */
#define FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED    (-9)  /* Required part of data was already decompressed */
#define FREEARC_ERRCODE_OPERATION_TERMINATED    (-10)  /* Operation terminated by user */
#define FREEARC_ERRCODE_WRITE                   (-11)  /* Error when writing data */


// ��������� ��� ������� ������ ������� ������
#define b_ (1u)
#define kb (1024*b_)
#define mb (1024*kb)
#define gb (1024*mb)

// ���������� ����, ������� ������ ��������/������������ �� ���� ��� �� ���� �����������
#define BUFFER_SIZE (256*kb)

// ���������� ����, ������� ������ ��������/������������ �� ���� ��� � ������� ������� � ��� ���������� ������������� ����������
#define LARGE_BUFFER_SIZE (256*kb)

// ���������� ����, ������� ������ ��������/������������ �� ���� ��� � ����� ������� ������� (storing, tornado � ���� ��������)
// ���� ����� ������������ ������ �� disk seek operations - ��� �������, ��� ������������ �� ���������� �/� � ������ ������ ;)
#define HUGE_BUFFER_SIZE (8*mb)

// �������������� ����������� ��� �������� �������� �������� ����� ������� ������
#define COMPRESSION_METHODS_DELIMITER            '+'   /* ����������� ���������� ������ � ��������� �������� ����������� */
#define COMPRESSION_METHOD_PARAMETERS_DELIMITER  ':'   /* ����������� ���������� � ��������� �������� ������ ������ */
#define MAX_COMPRESSION_METHODS    1000        /* ������ ���� �� ������ ����� ������� ������, �������������� � ������� AddCompressionMethod */
#define MAX_PARAMETERS             200         /* ������ ���� �� ������ ������������� ���-�� ���������� (���������� �����������), ������� ����� ����� ����� ������ */
#define MAX_METHOD_STRLEN          2048        /* ������������ ����� ������, ����������� ����� ������ */
#define MAX_METHODS_IN_COMPRESSOR  100         /* ������������ ����� ������� � ����� ����������� */
#define MAX_EXTERNAL_COMPRESSOR_SECTION_LENGTH 2048  /* ������������ ����� ������ [External compressor] */


// ****************************************************************************************************************************
// ������� ������/������ ������ � ������� ������ ******************************************************************************
// ****************************************************************************************************************************

// ��� ������� ��� �������� �������
typedef int CALLBACK_FUNC (const char *what, void *data, int size, void *auxdata);

// ������� ��� ������/������ �(�)������ ������� � ���������, ��� �������� ����� ������� ������, ������� ���� ���������
#define checked_read(ptr,size)         if ((x = callback("read" ,ptr,size,auxdata)) != size) {x>=0 && (x=FREEARC_ERRCODE_READ);  goto finished;}
#define checked_write(ptr,size)        if ((x = callback("write",ptr,size,auxdata)) != size) {x>=0 && (x=FREEARC_ERRCODE_WRITE); goto finished;}
// ������ ��� ������ ������� ������� � ��������� �� ������ � ����� ������� ������
#define checked_eof_read(ptr,size)     if ((x = callback("read", ptr,size,auxdata)) != size) {x>0  && (x=FREEARC_ERRCODE_READ);  goto finished;}

// Auxiliary code to read/write data blocks and 4-byte headers
#define INIT() callback ("init", NULL, 0, auxdata)
#define DONE() callback ("done", NULL, 0, auxdata)

#define MALLOC(type, ptr, size)                                            \
{                                                                          \
    (ptr) = (type*) malloc ((size) * sizeof(type));                        \
    if ((ptr) == NULL) {                                                   \
        errcode = FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;                       \
        goto finished;                                                     \
    }                                                                      \
}

#define BIGALLOC(type, ptr, size)                                          \
{                                                                          \
    (ptr) = (type*) BigAlloc ((size) * sizeof(type));                      \
    if ((ptr) == NULL) {                                                   \
        errcode = FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;                       \
        goto finished;                                                     \
    }                                                                      \
}

#define READ(buf, size)                                                    \
{                                                                          \
    void *localBuf = (buf);                                                \
    uint64 rawSize = (uint64)(size);                                       \
    if (rawSize > (uint64)INT_MAX) {                                       \
        errcode = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;                     \
        goto finished;                                                     \
    }                                                                      \
    int localSize  = (int)rawSize;                                         \
    if (localSize  &&  (errcode=callback("read",localBuf,localSize,auxdata)) != localSize) { \
        if (errcode>=0) errcode=FREEARC_ERRCODE_READ;                      \
        goto finished;                                                     \
    }                                                                      \
}

#define READ_LEN(len, buf, size)                                           \
{                                                                          \
    if ((errcode=(len)=callback("read",buf,size,auxdata)) < 0) {           \
        goto finished;                                                     \
    }                                                                      \
}

#define READ_LEN_OR_EOF(len, buf, size)                                    \
{                                                                          \
    if ((errcode=(len)=callback("read",buf,size,auxdata)) <= 0) {          \
        goto finished;                                                     \
    }                                                                      \
}

#define WRITE(buf, size)                                                   \
{                                                                          \
    void *localBuf = (buf);                                                \
    int localSize  = (size);                                               \
    /* "write" callback on success guarantees to write all the data and may return 0 */ \
    if (localSize && (errcode=callback("write",localBuf,localSize,auxdata))<0)  \
        goto finished;                                                     \
}

#define READ4(var)                                                         \
{                                                                          \
    unsigned char localHeader[4];                                          \
    READ (localHeader, 4);                                                 \
    (var) = value32 (localHeader);                                         \
}

#define READ4_OR_EOF(var)                                                  \
{                                                                          \
    int localHeaderSize;                                                   \
    unsigned char localHeader[4];                                          \
    READ_LEN_OR_EOF (localHeaderSize, localHeader, 4);                     \
    if (localHeaderSize!=4)  {errcode=FREEARC_ERRCODE_READ; goto finished;}\
    (var) = value32 (localHeader);                                         \
}

#define WRITE4(value)                                                      \
{                                                                          \
    unsigned char localHeader[4];                                          \
    setvalue32 (localHeader, value);                                       \
    WRITE (localHeader, 4);                                                \
}

#define QUASIWRITE(size)                                                   \
{                                                                          \
    int64 localSize = (size);                                              \
    callback ("quasiwrite", &localSize, size, auxdata);                    \
}

#define ReturnErrorCode(x)                                                 \
{                                                                          \
    errcode = (x);                                                         \
    goto finished;                                                         \
}                                                                          \


// Buffered data output
#ifndef FREEARC_STANDALONE_TORNADO
#define FOPEN()   Buffer fbuffer(BUFFER_SIZE)
#define FWRITE(buf, size)                                                  \
{                                                                          \
    void *flocalBuf = (buf);                                               \
    int flocalSize = (size);                                               \
    int rem = fbuffer.remainingSpace();                                    \
    if (flocalSize>=4096) {                                                \
        FFLUSH();                                                          \
        WRITE(flocalBuf, flocalSize);                                      \
    } else if (flocalSize < rem) {                                         \
        fbuffer.put (flocalBuf, flocalSize);                               \
    } else {                                                               \
        fbuffer.put (flocalBuf, rem);                                      \
        FFLUSH();                                                          \
        fbuffer.put ((byte*)flocalBuf+rem, flocalSize-rem);                \
    }                                                                      \
}
#define FWRITE4(value)                                                     \
{                                                                          \
    unsigned char flocalHeader[4];                                         \
    setvalue32 (flocalHeader, value);                                      \
    FWRITE (flocalHeader, 4);                                              \
}
#define FFLUSH()  { WRITE (fbuffer.buf, fbuffer.len());  fbuffer.empty(); }
#define FCLOSE()  { if (errcode >= 0) { FFLUSH(); }  fbuffer.free(); }
#endif // !FREEARC_STANDALONE_TORNADO


// ****************************************************************************************************************************
// ������� ********************************************************************************************************************
// ****************************************************************************************************************************

// �������� ������/����������, �������������� � ���� ������
typedef char *CMETHOD;

// ������������������ ���������� ������/����������, �������������� � ���� "exe+rep+lzma+aes"
typedef char *COMPRESSOR;

// ��������� ������ what ������ ������ method
int CompressionService (char *method, char *what, DEFAULT(int param,0), DEFAULT(void *data,NULL), DEFAULT(CALLBACK_FUNC *callback,NULL));

// ���������, ��� ������ ���������� �������� �������� ����������
int compressorIsEncrypted (COMPRESSOR c);
// ���������, ������� ������ ����� ��� ���������� ������, ������ ���� ������������
MemSize compressorGetDecompressionMem (COMPRESSOR c);

// Get/set number of threads used for (de)compression
int  __cdecl GetCompressionThreads (void);
void __cdecl SetCompressionThreads (int threads);

// Load (accelerated) function from facompress.dll
FARPROC LoadFromDLL (char *funcname);
#ifdef FREEARC_WIN
static inline FARPROC LoadFromDLLOnce (FARPROC *slot, volatile LONG *state, const char *funcname)
{
  if (__atomic_load_n (state, __ATOMIC_ACQUIRE) == 2L)
    return __atomic_load_n (slot, __ATOMIC_RELAXED);
  for (;;) {
    LONG expected = 0L;
    if (__atomic_compare_exchange_n (state, &expected, 1L, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
      FARPROC fn = LoadFromDLL ((char *)funcname);
      __atomic_store_n (slot, fn, __ATOMIC_RELAXED);
      __atomic_store_n (state, 2L, __ATOMIC_RELEASE);
      return fn;
    }
    if (__atomic_load_n (state, __ATOMIC_ACQUIRE) == 2L)
      return __atomic_load_n (slot, __ATOMIC_RELAXED);
    Sleep (0);
  }
}
#define STATIC_DLL_FUNC(var, name) \
  static FARPROC var##_cache = NULL; \
  static volatile LONG var##_state = 0L; \
  FARPROC var = (__atomic_load_n (&var##_state, __ATOMIC_ACQUIRE) == 2L) \
                  ? __atomic_load_n (&var##_cache, __ATOMIC_RELAXED) \
                  : LoadFromDLLOnce (&var##_cache, &var##_state, (name))
#else
#define STATIC_DLL_FUNC(var, name) FARPROC var = NULL
#endif

// Thread-local storage qualifier (GCC/Clang/MinGW and MSVC)
#ifndef FA_THREAD_LOCAL
#  if defined(_MSC_VER)
#    define FA_THREAD_LOCAL __declspec(thread)
#  else
#    define FA_THREAD_LOCAL __thread
#  endif
#endif

// Used in 4x4 only: read entire input buffer before compression begins, allocate output buffer large enough to hold entire compressed output.
// Thread-local (see Common.cpp).
extern FA_THREAD_LOCAL int compress_all_at_once;

// Number of active 4x4 worker threads in the current 4x4 compression/probe context (0 outside 4x4).
// Thread-local (see Common.cpp).
extern FA_THREAD_LOCAL int compress_4x4_workers;

// Per-block worker thread budget assigned by ExtractDirBlockParallel (0 = default GetCompressionThreads()).
// Thread-local (see Common.cpp).
extern FA_THREAD_LOCAL int decompress_block_threads;

// Non-zero in -nobitexact mode: speed-oriented encoder paths are allowed (see Common.cpp)
extern int nobitexact_speed_mode;

// Built-in SREP runtime controls (defined in Compression/SREP/C_SREP.cpp)
void   SetSrepExternalMode        (int enable);
int    GetSrepExternalMode        (void);
void   SetSrepRuntimeDecompLimit  (uint64 limit);
uint64 GetSrepRuntimeDecompLimit  (void);
void   SetEncryptionRuntimeDecompLimit (uint64 limit);
uint64 GetEncryptionRuntimeDecompLimit (void);
#ifndef FREEARC_DECOMPRESS_ONLY
void   SetSrepRuntimeCompLimit    (uint64 limit);
uint64 GetSrepRuntimeCompLimit    (void);
#endif

// This function should cleanup Compression Library
void compressionLib_cleanup (void);


// ****************************************************************************************************************************
// ������� ������ � ���������� ������ *****************************************************************************************
// ****************************************************************************************************************************

// ����������� ������, ����������� �������� �������
int Decompress (char *method, CALLBACK_FUNC *callback, void *auxdata);
// ����������� ������, ������ �������� �������
int MultiDecompress (char *method, CALLBACK_FUNC *callback, void *auxdata);
// ��������� �� �������� ������ ����������� ������ ������ � ����������� ������ ���� �������
int DecompressWithHeader (CALLBACK_FUNC *callback, void *auxdata);
// ����������� ������ � ������, ������� � �������� ����� �� ����� outputSize ����.
// ���������� ��� ������ ��� ���������� ����, ���������� � �������� �����
int DecompressMem (char *method, void *input, int inputSize, void *output, int outputSize);
int DecompressMemWithHeader     (void *input, int inputSize, void *output, int outputSize);

#ifndef FREEARC_DECOMPRESS_ONLY
// ��������� ������ �������� �������
int Compress   (char *method, CALLBACK_FUNC *callback, void *auxdata);
int MultiCompress (char *method, CALLBACK_FUNC *callback, void *auxdata);
// �������� � �������� ����� ����������� ������ ������ � ��������� ������ ���� �������
int CompressWithHeader (char *method, CALLBACK_FUNC *callback, void *auxdata);
// ��������� ������ � ������, ������� � �������� ����� �� ����� outputSize ����.
// ���������� ��� ������ ��� ���������� ����, ���������� � �������� �����
int CompressMem           (char *method, void *input, int inputSize, void *output, int outputSize);
int CompressMemWithHeader (char *method, void *input, int inputSize, void *output, int outputSize);
// ������� � out_method ������������ ������������� ������ ������ in_method (��������� ParseCompressionMethod + ShowCompressionMethod)
int CanonizeCompressionMethod (char *in_method, char *out_method);
// ���������� � ������, ����������� ��� ��������/����������, ������� ������� � ������� �����.
MemSize GetCompressionMem   (char *method);
uint64  GetCompressionMem64 (char *method);
MemSize GetDictionary       (char *method);
MemSize GetBlockSize        (char *method);
// ���������� � out_method ����� ����� ������, ����������� �� �������������
// ���������������� ���������� ������/�������/������� �����
int SetCompressionMem   (char *in_method, MemSize mem,  char *out_method);
int SetCompressionMem64 (char *in_method, uint64 mem,   char *out_method);
int SetDecompressionMem (char *in_method, MemSize mem,  char *out_method);
int SetDictionary       (char *in_method, MemSize dict, char *out_method);
int SetBlockSize        (char *in_method, MemSize bs,   char *out_method);
// ���������� � out_method ����� ����� ������, ��������, ���� ����������,
// ������������ ���������� ������ / ��� ������� / ������ �����
int LimitCompressionMem   (char *in_method, MemSize mem,  char *out_method);
int LimitCompressionMem64 (char *in_method, uint64 mem,   char *out_method);
int LimitDecompressionMem (char *in_method, MemSize mem,  char *out_method);
int LimitDictionary       (char *in_method, MemSize dict, char *out_method);
int LimitBlockSize        (char *in_method, MemSize bs,   char *out_method);
#endif
MemSize GetDecompressionMem   (char *method);
uint64  GetDecompressionMem64 (char *method);

// ������� "(���)�������", ���������� ������ ���� � ����
int copy_data   (CALLBACK_FUNC *callback, void *auxdata);


// ****************************************************************************************************************************
// �����, ����������� ��������� � ������ ������ *******************************************************************************
// ****************************************************************************************************************************

#ifdef __cplusplus

static inline MemSize clamp_mem32 (uint64 v) {
  uint64 cap = (uint64)(MemSize)-1;
  return (MemSize)(v > cap ? cap : v);
}

enum COMPRESSION { COMPRESS, DECOMPRESS };

struct MemBuf
{
  MemBuf (void *input, int inputSize, void *output, int outputSize, CALLBACK_FUNC *_callback=0, void *_auxdata=0)
  {
    readPtr=(BYTE*)input, readLeft=inputSize, writePtr=(BYTE*)output, writeLeft=writeBufferSize=outputSize, callback=_callback, auxdata=_auxdata;
  }
  int written()  {return writeBufferSize-writeLeft;}
  BYTE *readPtr;
  int   readLeft;
  BYTE *writePtr;
  int   writeLeft;
  int   writeBufferSize;
  CALLBACK_FUNC *callback;
  void *auxdata;
};

int ReadWriteMemBuf (const char *what, void *buf, int size, void *_membuf);

class COMPRESSION_METHOD
{
public:
  virtual int DeCompressMem (COMPRESSION direction, void *input, int inputSize, void *output, int *outputSize, CALLBACK_FUNC *callback=0, void *auxdata=0, void **CodecState=0);
  virtual int decompress (CALLBACK_FUNC *callback, void *auxdata) = 0;
#ifndef FREEARC_DECOMPRESS_ONLY
  virtual int compress   (CALLBACK_FUNC *callback, void *auxdata) = 0;

  // �������� � buf[MAX_METHOD_STRLEN] ������, ����������� ����� ������ � ��� ��������� (�������, �������� � ParseCompressionMethod)
  virtual void ShowCompressionMethod (char *buf) = 0;

  // ���������� � ������, ����������� ��� ��������/����������,
  // ������� ������� (�� ���� ��������� ������ ����������� �������� � ������ ������� ������ - ��� lz/bs ����),
  // � ������� ����� (�� ���� ������� �������� ������ ����� ����� �������� � ���� �����-���� - ��� bs ���� � lzp)
  virtual MemSize GetCompressionMem   (void)         = 0;
  virtual uint64  GetCompressionMem64 (void)         {return (uint64)GetCompressionMem();}
  virtual MemSize GetDictionary       (void)         = 0;
  virtual MemSize GetBlockSize        (void)         = 0;
  // ��������� ����� ������ �� ������������� ��������� ���-�� ������, ������� ��� ������� �����
  virtual void    SetCompressionMem   (MemSize mem)  = 0;
  virtual void    SetCompressionMem64 (uint64 mem)   {SetCompressionMem(clamp_mem32(mem));}
  virtual void    SetDecompressionMem (MemSize mem)  = 0;
  virtual void    SetDictionary       (MemSize dict) = 0;
  virtual void    SetBlockSize        (MemSize bs)   = 0;
  // ���������� ������������ ��� ��������/���������� ������, ��� ������� / ������ �����
  void LimitCompressionMem   (MemSize mem)  {if (GetCompressionMem64()   > (uint64)mem)   SetCompressionMem(mem);}
  void LimitCompressionMem64 (uint64 mem)   {if (GetCompressionMem64()   > mem)           SetCompressionMem64(mem);}
  void LimitDecompressionMem (MemSize mem)  {if (GetDecompressionMem64() > (uint64)mem)   SetDecompressionMem(mem);}
  void LimitDictionary       (MemSize dict) {if (GetDictionary()       > dict)  SetDictionary(dict);}
  void LimitBlockSize        (MemSize bs)   {if (GetBlockSize()        > bs)    SetBlockSize(bs);}
#endif
  virtual MemSize GetDecompressionMem   (void)         = 0;
  virtual uint64  GetDecompressionMem64 (void)         {return (uint64)GetDecompressionMem();}

  // ������������� �����. ���������:
  //   what: "compress", "decompress", "setCompressionMem", "limitDictionary"...
  //   data: ������ ��� �������� � �������, ��������� �� ���������� ����������� ��������
  //   param&result: ������� �������� ��������, ��� ���������� ��� ������ �������������� ��������
  // �������������� ��������� ��������������� � NULL/0. result<0 - ��� ������
  virtual int doit (char *what, int param, void *data, CALLBACK_FUNC *callback);

  double addtime;  // �������������� �����, ����������� �� ������ (�� ������� ����������, �������������� threads � �.�.)
  COMPRESSION_METHOD() {addtime=0;}
  virtual ~COMPRESSION_METHOD() {}
//  Debugging code:  char buf[100]; ShowCompressionMethod(buf); printf("%s : %u => %u\n", buf, GetCompressionMem(), mem);
};


// ****************************************************************************************************************************
// ������� COMPRESSION_METHOD *************************************************************************************************
// ****************************************************************************************************************************

// ��������������� ������ ������ - ���������� COMPRESSION_METHOD,
// ����������� ����� ������, �������� � ���� ������ `method`
COMPRESSION_METHOD *ParseCompressionMethod (char* method);

typedef COMPRESSION_METHOD* (*CM_PARSER) (char** parameters);
typedef COMPRESSION_METHOD* (*CM_PARSER2) (char** parameters, void *data);
int AddCompressionMethod         (CM_PARSER parser);  // �������� ������ ������ ������ � ������ �������������� ������� ������
int AddExternalCompressionMethod (CM_PARSER2 parser2, void *data);  // �������� ������ �������� ������ ������ � �������������� ����������, ������� ������ ���� ������� ����� �������
#endif  // __cplusplus
void ClearExternalCompressorsTable (void);                          // �������� ������� ������� �����������
#ifdef __cplusplus


// ****************************************************************************************************************************
// ����� "������" STORING *****************************************************************************************************
// ****************************************************************************************************************************

// ���������� ������ "������" STORING
class STORING_METHOD : public COMPRESSION_METHOD
{
public:
  // ������� ���������� � ��������
  virtual int decompress (CALLBACK_FUNC *callback, void *auxdata);
#ifndef FREEARC_DECOMPRESS_ONLY
  virtual int compress   (CALLBACK_FUNC *callback, void *auxdata);

  // �������� � buf[MAX_METHOD_STRLEN] ������, ����������� ����� ������ (�������, �������� � parse_STORING)
  virtual void ShowCompressionMethod (char *buf);

  // ��������/���������� ����� ������, ������������ ��� ��������/����������, ������ ������� ��� ������ �����
  virtual MemSize GetCompressionMem   (void)    {return BUFFER_SIZE;}
  virtual MemSize GetDictionary       (void)    {return 0;}
  virtual MemSize GetBlockSize        (void)    {return 0;}
  virtual void    SetCompressionMem   (MemSize) {}
  virtual void    SetDecompressionMem (MemSize) {}
  virtual void    SetDictionary       (MemSize) {}
  virtual void    SetBlockSize        (MemSize) {}
#endif
  virtual MemSize GetDecompressionMem (void)    {return BUFFER_SIZE;}
};

// ��������� ������ ������ ������ STORING
COMPRESSION_METHOD* parse_STORING (char** parameters);

#endif  // __cplusplus



// ****************************************************************************************************************************
// ENCRYPTION ROUTINES *****************************************************************************************************
// ****************************************************************************************************************************

// Generates key based on password and salt using given number of hashing iterations
void Pbkdf2Hmac (const BYTE *pwd, int pwdSize, const BYTE *salt, int saltSize,
                 int numIterations, BYTE *key, int keySize);

#ifndef FREEARC_DECOMPRESS_ONLY
int GenerateEncryptionMethod (char *algorithm, char *password, char *out_method);
int GenerateEncryptionMethodEx (char *algorithm, const char *password, size_t pwd_len, char *out_method);
#endif
int InjectDecryptionKey (char *method, char *password, char *out_method);
int InjectDecryptionKeyEx (char *method, const char *password, size_t pwd_len, char *out_method);
int ApplyPasswordToCompressor (char *compressor, char *password, char *out_compressor);
int ApplyPasswordBytesToCompressor (char *compressor, const char *password, size_t pwd_len, char *out_compressor);
void HideEncryptionKeys (char *compressor, char *out_compressor);

int fortuna_size (void);


#ifdef __cplusplus
}       // extern "C"
#endif

#endif  // FREEARC_COMPRESSION_H
