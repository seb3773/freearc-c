#include "Compression.h"
#include "MultiThreading.h"
#include "LZMA/Windows/Synchronization.cpp"
#include "CLS/C_CLS.h"
#ifndef FREEARC_DECOMPRESS_ONLY
#include "External/C_External.h"
#endif

// ����������� ������ �������� ������� ������ � ���������� ����� ������ � ��������
int timed_decompress (COMPRESSION_METHOD *compressor, CALLBACK_FUNC *callback, void *auxdata)
{
  //SET_JMP_POINT( FREEARC_ERRCODE_GENERAL);
  double time0 = GetThreadCPUTime();
  int result = compressor->decompress (callback, auxdata);
  double time1 = GetThreadCPUTime(), t;
  if (time0>=0 && time1>=0 && compressor->addtime>=0)
    t = compressor->addtime + time1 - time0;
  else
    t = -1;
  callback ("time", &t, 0, auxdata);
  return result;
}

// ����������� ������ �������� ������� ������
extern "C" COMPRESSION_METHOD* parse_SREP (char** parameters);
static COMPRESSION_METHOD *ParseCompressionMethodEx (char *method, bool allow_internal_srep,
                                                     bool inherit_srep_ext = false);

int Decompress (char *method, CALLBACK_FUNC *callback, void *auxdata)
{
  COMPRESSION_METHOD *compressor = ParseCompressionMethodEx (method, !GetSrepExternalMode());
  if (compressor){
    int result = timed_decompress (compressor, callback, auxdata);
    delete compressor;
    return result;}
  else
    return FREEARC_ERRCODE_INVALID_COMPRESSOR;
}

// ��������� �� �������� ������ ����������� ������ ������ � ����������� ������ ���� �������
int DecompressWithHeader (CALLBACK_FUNC *callback, void *auxdata)
{
  char method [MAX_METHOD_STRLEN];
  for (int i=0; i<MAX_METHOD_STRLEN; i++)
  {
    // ����������� ������ ������� ������, ���� �� ������ ������ ����� ������
    int r = callback ("read", &method[i], 1, auxdata);
    if (r <= 0)
      return r < 0 ? r : FREEARC_ERRCODE_READ;
    if (method[i]=='\0')
      return Decompress (method, callback, auxdata);
  }
  return FREEARC_ERRCODE_INVALID_COMPRESSOR;  // ���� �� ��������, ���� � ������ MAX_METHOD_STRLEN �������� ������� ������ �� ������� ������� '\0'
}

// Callback-������� ������/������ ��� (���)������� � ������
void *readPtr;    // ������� ������� �������� ������
int   readLeft;   // ������� ���� ��� �������� �� ������� ������
void *writePtr;   // ������� ������� ������������ ������
int   writeLeft;  // ������� ���� ��� �������� � �������� ������
int ReadWriteMem (const char *what, void *buf, int size, void *callback)
{
  if (strequ(what,"read")) {
    int read_bytes = readLeft<size ? readLeft : size;
    memcpy (buf, readPtr, read_bytes);
    readPtr   = (uint8*)readPtr+read_bytes;
    readLeft -= read_bytes;
    return read_bytes;
  } else if (strequ(what,"write")) {
    if (size>writeLeft)  return FREEARC_ERRCODE_OUTBLOCK_TOO_SMALL;
    memcpy (writePtr, buf, size);
    writePtr   = (uint8*)writePtr+size;
    writeLeft -= size;
    return size;
  } else {
    return FREEARC_ERRCODE_NOT_IMPLEMENTED;
  }
}

// ����������� ������ � ������, ������� � �������� ����� �� ����� outputSize ����.
// ���������� ��� ������ ��� ���������� ����, ���������� � �������� �����
#ifdef FREEARC_DLL
int ReadWriteMemBuf (const char *what, void *buf, int size, void *_membuf);
int DecompressMem (char *method, void *input, int inputSize, void *output, int outputSize)
{
  MemBuf membuf(input, inputSize, output, outputSize);
  int result = strchr (method, COMPRESSION_METHODS_DELIMITER)
                 ? MultiDecompress (method, ReadWriteMemBuf, &membuf)
                 : Decompress (method, ReadWriteMemBuf, &membuf);
  return result<0 ? result : membuf.written();
}
#else
int DecompressMem (char *method, void *input, int inputSize, void *output, int outputSize)
{
  readPtr=input, readLeft=inputSize, writePtr=output, writeLeft=outputSize;
  int result = strchr (method, COMPRESSION_METHODS_DELIMITER)
                 ? MultiDecompress (method, ReadWriteMem, 0)
                 : Decompress (method, ReadWriteMem, 0);
  return result<0 ? result : outputSize-writeLeft;
}
#endif

// ����������� ������ � ������, ������� � �������� ����� �� ����� outputSize ����.
// ���������� ��� ������ ��� ���������� ����, ���������� � �������� �����
int DecompressMemWithHeader (void *input, int inputSize, void *output, int outputSize)
{
  readPtr=input, readLeft=inputSize, writePtr=output, writeLeft=outputSize;
  int result = DecompressWithHeader (ReadWriteMem, 0);
  return result<0 ? result : outputSize-writeLeft;
}

#ifndef FREEARC_DECOMPRESS_ONLY

// ��������� ������ �������� ������� ������ � ���������� ����� ������ � ��������
int timed_compress (COMPRESSION_METHOD *compressor, CALLBACK_FUNC *callback, void *auxdata)
{
  //SET_JMP_POINT( FREEARC_ERRCODE_GENERAL);
  double time0 = GetThreadCPUTime();
  int result = compressor->compress (callback, auxdata);
  double time1 = GetThreadCPUTime(), t;
  if (time0>=0 && time1>=0 && compressor->addtime>=0)
    t = compressor->addtime + time1 - time0;
  else
    t = -1;
  callback ("time", &t, 0, auxdata);
  return result;
}

// ��������� ������ �������� ������� ������
int Compress (char *method, CALLBACK_FUNC *callback, void *auxdata)
{
  COMPRESSION_METHOD *compressor = ParseCompressionMethodEx (method, !GetSrepExternalMode(), true);
  if (compressor){
    int result = timed_compress (compressor, callback, auxdata);
    delete compressor;
    return result;}
  else
    return FREEARC_ERRCODE_INVALID_COMPRESSOR;
}

// �������� � �������� ����� ����������� ������ ������ � ��������� ������ ���� �������
int CompressWithHeader (char *method, CALLBACK_FUNC *callback, void *auxdata)
{
  COMPRESSION_METHOD *compressor = ParseCompressionMethodEx (method, !GetSrepExternalMode(), true);
  if (compressor){
    char canonical_method [MAX_METHOD_STRLEN];
    compressor->ShowCompressionMethod (canonical_method);
    int result = callback ("write", canonical_method, strlen(canonical_method)+1, auxdata);
    if (result>=0) result = timed_compress (compressor, callback, auxdata);
    delete compressor;
    return result;}
  else
    return FREEARC_ERRCODE_INVALID_COMPRESSOR;
}

// ��������� ������ � ������, ������� � �������� ����� �� ����� outputSize ����.
// ���������� ��� ������ ��� ���������� ����, ���������� � �������� �����
int CompressMem (char *method, void *input, int inputSize, void *output, int outputSize)
{
  readPtr=input, readLeft=inputSize, writePtr=output, writeLeft=outputSize;
  int result = Compress (method, ReadWriteMem, 0);
  return result<0 ? result : outputSize-writeLeft;
}

// ��������� ������ � ������, ������� � �������� ����� �� ����� outputSize ����.
// ���������� ��� ������ ��� ���������� ����, ���������� � �������� �����
int CompressMemWithHeader (char *method, void *input, int inputSize, void *output, int outputSize)
{
  readPtr=input, readLeft=inputSize, writePtr=output, writeLeft=outputSize;
  int result = CompressWithHeader (method, ReadWriteMem, 0);
  return result<0 ? result : outputSize-writeLeft;
}

// ������� � canonical_method ������������ ������������� ������ ������ in_method
int CanonizeCompressionMethod (char *method, char *canonical_method)
{
  COMPRESSION_METHOD *compressor = ParseCompressionMethodEx (method, !GetSrepExternalMode(), true);
  if (compressor){
    compressor->ShowCompressionMethod (canonical_method);
    delete compressor;
    return FREEARC_OK;}
  else
    return FREEARC_ERRCODE_INVALID_COMPRESSOR;
}


#define Generate_Getter(GETTER)                                              \
  MemSize GETTER (char *method)                                              \
  {                                                                          \
    COMPRESSION_METHOD *compressor = ParseCompressionMethodEx (method, !GetSrepExternalMode(), true); \
    if (compressor){                                                         \
      MemSize bytes = compressor->GETTER();                                  \
      delete compressor;                                                     \
      return bytes;}                                                         \
    else                                                                     \
      return (MemSize)FREEARC_ERRCODE_INVALID_COMPRESSOR;                    \
  }                                                                          \

#define Generate_Setter(SETTER)                                              \
  int SETTER (char *in_method, MemSize bytes, char *out_method)              \
  {                                                                          \
    COMPRESSION_METHOD *compressor = ParseCompressionMethodEx (in_method, !GetSrepExternalMode(), true); \
    if (compressor){                                                         \
      compressor->SETTER (bytes);                                            \
      compressor->ShowCompressionMethod (out_method);                        \
      delete compressor;                                                     \
      return FREEARC_OK;}                                                    \
    else                                                                     \
      return FREEARC_ERRCODE_INVALID_COMPRESSOR;                             \
  }                                                                          \

// ���������� � ������, ����������� ��� ��������/����������, ������� ������� � ������� �����.
Generate_Getter(GetCompressionMem)
Generate_Getter(GetDictionary)
Generate_Getter(GetBlockSize)

uint64 GetCompressionMem64 (char *method)
{
  COMPRESSION_METHOD *compressor = ParseCompressionMethodEx (method, !GetSrepExternalMode(), true);
  if (compressor){
    uint64 bytes = compressor->GetCompressionMem64();
    delete compressor;
    return bytes;}
  else
    return 0;
}

// ���������� � out_method ����� ����� ������, ����������� �� �������������
// ���������������� ���������� ������ ��� ��������/���������� ��� �������/������� �����
Generate_Setter(SetCompressionMem)
int SetCompressionMem64 (char *in_method, uint64 mem, char *out_method)
{
  COMPRESSION_METHOD *compressor = ParseCompressionMethodEx (in_method, !GetSrepExternalMode(), true);
  if (compressor){
    compressor->SetCompressionMem64 (mem);
    compressor->ShowCompressionMethod (out_method);
    delete compressor;
    return FREEARC_OK;}
  else
    return FREEARC_ERRCODE_INVALID_COMPRESSOR;
}
Generate_Setter(SetDecompressionMem)
Generate_Setter(SetDictionary)
Generate_Setter(SetBlockSize)

// ���������� � out_method ����� ����� ������, ��������, ���� ����������,
// ������������ ���������� ������ / ��� ������� / ������ �����
Generate_Setter(LimitCompressionMem)
int LimitCompressionMem64 (char *in_method, uint64 mem, char *out_method)
{
  COMPRESSION_METHOD *compressor = ParseCompressionMethodEx (in_method, !GetSrepExternalMode(), true);
  if (compressor){
    compressor->LimitCompressionMem64 (mem);
    compressor->ShowCompressionMethod (out_method);
    delete compressor;
    return FREEARC_OK;}
  else
    return FREEARC_ERRCODE_INVALID_COMPRESSOR;
}
Generate_Setter(LimitDecompressionMem)
Generate_Setter(LimitDictionary)
Generate_Setter(LimitBlockSize)

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)


// ���������� � ������, ����������� ��� ����������
MemSize GetDecompressionMem (char *method)
{
  COMPRESSION_METHOD *compressor = ParseCompressionMethod (method);
  if (compressor){
    MemSize bytes = compressor->GetDecompressionMem();
    delete compressor;
    return bytes;}
  else
    return (MemSize)FREEARC_ERRCODE_INVALID_COMPRESSOR;
}

uint64 GetDecompressionMem64 (char *method)
{
  COMPRESSION_METHOD *compressor = ParseCompressionMethod (method);
  if (compressor){
    uint64 bytes = compressor->GetDecompressionMem64();
    delete compressor;
    return bytes;}
  else
    return 0;
}


// ������������� �����. ���������:
//   what: "compress", "decompress", "setCompressionMem", "limitDictionary"...
//   data: ������ ��� �������� � �������, ��������� �� ���������� ����������� ��������
//   param&result: ������� �������� ��������, ��� ���������� ��� ������ �������������� ��������
// �������������� ��������� ��������������� � NULL/0. result<0 - ��� ������
int COMPRESSION_METHOD::doit (char *what, int param, void *data, CALLBACK_FUNC *callback)
{
       if (strequ (what, "encryption?"))           return 0;        // ��� �������� ����������?
  else if (strequ (what, "GetCompressionMem"))     return 0;        // ����� ������, ����������� ��� ��������
  else if (strequ (what, "GetDecompressionMem"))   return 0;        // ����� ������, ����������� ��� ����������
  else                                             return FREEARC_ERRCODE_NOT_IMPLEMENTED;
}

int ReadWriteMemBuf (const char *what, void *buf, int size, void *_membuf)
{
  MemBuf *membuf = (MemBuf*)_membuf;
  if (strequ(what,"read")  &&  membuf->readPtr) {
    if (size <= 0 || membuf->readLeft <= 0)  return 0;
    int read_bytes = membuf->readLeft<size ? membuf->readLeft : size;
    memcpy (buf, membuf->readPtr, read_bytes);
    membuf->readPtr  += read_bytes;
    membuf->readLeft -= read_bytes;
    return read_bytes;
  } else if (strequ(what,"write")  &&  membuf->writePtr) {
    if (size <= 0)  return 0;
    if (size > membuf->writeLeft)  return FREEARC_ERRCODE_OUTBLOCK_TOO_SMALL;
    memcpy (membuf->writePtr, buf, size);
    membuf->writePtr  += size;
    membuf->writeLeft -= size;
    return size;
  } else {
    return (membuf->callback? membuf->callback (what, buf, size, membuf->auxdata)
                            : FREEARC_ERRCODE_NOT_IMPLEMENTED);
  }
}

int COMPRESSION_METHOD::DeCompressMem (COMPRESSION direction, void *input, int inputSize, void *output, int *outputSize, CALLBACK_FUNC *callback, void *auxdata, void **CodecState)
{
  if (!input && !callback)  return FREEARC_OK;
  int cap = outputSize ? *outputSize : 0;
  MemBuf membuf(input, inputSize, output, cap, callback, auxdata);
  int result  =  (direction==COMPRESS?
#ifndef FREEARC_DECOMPRESS_ONLY
                                       compress   (ReadWriteMemBuf, &membuf)
#else
                                       FREEARC_ERRCODE_ONLY_DECOMPRESS
#endif
                                     : decompress (ReadWriteMemBuf, &membuf));
  if (outputSize) *outputSize = membuf.written();
  return result;
}


// ****************************************************************************************************************************
// ���������� ������, ������ �������� �������                                                                                 *
// ****************************************************************************************************************************

// ��������� ������ ������ ������
struct Params
{
  CThread             thread;         // OS thread executing this (de)compression algorithm
  int                 thread_num;     // Number of method in chain (0..N-1)
  int                 threads_total;  // Total amount of methods in chain (N)
  CMETHOD             method;         // String denoting (de)compression method with its parameters
  CALLBACK_FUNC*      callback;       // Original callback (function that reads data in first method and write data in last one)
  void*               auxdata;        // Original callback parameter
  BYTE*               buf;            // Buffer that points to data sent from i'th thread to i+1'th
  int                 size;           // Amount of data in the buf (atomic release/acquire)
  int                 eof;            // Set to 1 by stage i when it finishes (no more data)
  int                 cancelled;      // Set to 1 by stage i+1 when it aborts (stop upstream)
  CManualResetEvent*  done;           // Set when (de)compression is finished or error was found
  int*                retcode;        // Overall multi_decompress return code
  CCriticalSection*   retcode_cs;     // Ensure single-threaded access to retcode
  CSemaphore          read;
  CSemaphore          write;
  struct CoalesceBuffer *coalesce;    // -nobitexact write coalescing buffer of this compression stage (or NULL)
  int                 block_threads;  // Caller TLS decompress_block_threads propagated to stage threads

  // Abort multi_decompress and set its exit code
  void SetExitCode (int code)
  {
    CCriticalSectionLock lock(*retcode_cs);
    if (*retcode == 0)  *retcode = code;   // Save into retcode first error code signalled (subsequent error codes may be sequels of the first one)
    done->Set();
  }
};
static DWORD WINAPI multi_decompress_thread (void *paramPtr);
static int multi_decompress_callback (const char *what, void *buf, int size, void *paramPtr);

// Stage-to-stage transport is one rendezvous per write. Gathering small writes into 1 MB
// pieces keeps the byte stream identical and cuts the futex wake-ups between stages.
const int MULTI_COMPRESS_COALESCE_SIZE = 1*mb;
// LZMA decode emits 256 KB writes. Passing those through avoids a second copy;
// smaller writes still gather so REP-style literal runs do not wake the next stage.
const int MULTI_DECOMPRESS_PASSTHRU = 128*kb;
struct CoalesceBuffer
{
  BYTE *buf;
  int   fill;
};
static int multi_coalesce_flush (Params *param);
static int multi_coalesce_callback (const char *what, void *buf, int size, void *paramPtr);


// ����������� ������, ������ �������� �������
static inline void clib_secure_zero_str(char *s) {
  if (!s) return;
  volatile unsigned char *p = (volatile unsigned char *)s;
  while (*p) *p++ = 0;
}

static bool has_dup_non_ts_cls (CMETHOD *cm, int N)
{
  if (N <= 1) return false;
  void *seen[MAX_METHODS_IN_COMPRESSOR];
  int nseen = 0;
  for (int i = 0; i < N; i++) {
    COMPRESSION_METHOD *m = ParseCompressionMethod (cm[i]);
    if (!m) continue;
    void *pid = NULL;
    bool non_ts = (m->doit ((char*)"cls_non_ts_id", 0, &pid, NULL) == 1 && pid != NULL);
    delete m;
    if (non_ts) {
      for (int j = 0; j < nseen; j++) {
        if (seen[j] == pid)
          return true;
      }
      if (nseen < MAX_METHODS_IN_COMPRESSOR)
        seen[nseen++] = pid;
    }
  }
  return false;
}

int MultiDecompress (char *_method, CALLBACK_FUNC *callback, void *auxdata)
{
  char *method = strdup_msg(_method);
  if (!method) return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;

  // �������� ���������� �� ��������� ��������� � �������� ��� ������� �� ��� ��������� ����
  CMETHOD cm[MAX_METHODS_IN_COMPRESSOR];
  Params  param[MAX_METHODS_IN_COMPRESSOR];
  int N = split (method, COMPRESSION_METHODS_DELIMITER, cm, MAX_METHODS_IN_COMPRESSOR);

  CManualResetEvent  done;           // Set when (de)compression is finished or error was found
  int                retcode = 0;    // multi_decompress return code
  CCriticalSection   retcode_cs;     // Ensure single-threaded access to retcode

  // Create semaphores for inter-thread communication
  for (int i=0; i<N; i++)
  {
    param[i].read .Create(0,1);
    param[i].write.Create(0,1);
  }
  int cur_block_threads = decompress_block_threads;
  if (N <= 0 || has_dup_non_ts_cls (cm, N)) { clib_secure_zero_str(method); FreeAndNil(method); return FREEARC_ERRCODE_INVALID_COMPRESSOR; }
  for (int i = 0; i < N; i++) {
    COMPRESSION_METHOD *chk = ParseCompressionMethod (cm[i]);
    if (!chk) {
      clib_secure_zero_str(method);
      FreeAndNil(method);
      return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    }
    delete chk;
  }
  // Start N threads
  int started = 0;
  bool spawn_failed = false;
  for (int i=0; i<N; i++)
  {
    param[i].thread_num    = i;
    param[i].threads_total = N;
    param[i].method        = cm[N-1-i];    // ��� ���������� ������� ���� ����� ������ :D
    param[i].callback      = callback;
    param[i].auxdata       = auxdata;
    param[i].done          = &done;
    param[i].retcode       = &retcode;
    param[i].retcode_cs    = &retcode_cs;
    param[i].coalesce      = NULL;
    param[i].buf           = NULL;
    param[i].size          = 0;
    param[i].eof           = 0;
    param[i].cancelled     = 0;
    param[i].block_threads = cur_block_threads;
    if (!param[i].thread.Create (multi_decompress_thread, &param[i])) {
      spawn_failed = true;
      break;
    }
    started++;
  }

  if (spawn_failed) {
    param[0].SetExitCode(FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);
    for (int i=0; i<N; i++) {
      __atomic_store_n(&param[i].eof, 1, __ATOMIC_RELEASE);
      __atomic_store_n(&param[i].cancelled, 1, __ATOMIC_RELEASE);
      param[i].read.Release();
      param[i].write.Release();
    }
  } else {
    done.Lock();    // wait for error or finish of last thread
  }

  // Wait until all started threads will be finished and return errcode or 0 at success
  for (int i=0; i<started; i++)
    param[i].thread.Wait();
    //printf("\nreleased %d    ", i);
  clib_secure_zero_str(method);
  FreeAndNil(method);
  return retcode;
}


// ���� ���� ���������� � multi_decompress
static DWORD WINAPI multi_decompress_thread (void *paramPtr)
{
  Params *param = (Params*) paramPtr;
  decompress_block_threads = param->block_threads;
  // �� ��������� ���� thread, ���� �� ������� ����� �� ����������� (��� �������� ������)
  if (param->thread_num > 0)
    param->read.Lock(),           // ������� ���������� �� ������ (��������� ������ � ������)
    param->read.Release();        // ���������� ���������� �� ������
  //printf("\nstarted %d    ", param->thread_num);
  CoalesceBuffer cb;
  cb.buf = NULL;
  cb.fill = 0;
  if (param->thread_num < param->threads_total-1)
    param->coalesce = &cb;
#ifdef FREEARC_DLL
  int ret;
  if (!jmpready && setjmp(jumper) != 0) {
    jmpready = FALSE;
    UnwindClsThreadState();
    ret = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
  } else {
    jmpready = TRUE;
    ret = Decompress (param->method, multi_coalesce_callback, param);
    jmpready = FALSE;
  }
#else
  int ret = Decompress (param->method, multi_coalesce_callback, param);
#endif
  if (param->coalesce) {
    int r = multi_coalesce_flush (param);
    param->coalesce = NULL;
    if (r<0 && ret>=0 && r!=FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED) ret = r;
  }
  free (cb.buf);
  // Abort multi_decompress if decompress() returned error code
  if (ret<0)
    param->SetExitCode (ret);
  // Tell the previous thread that no more data required
  if (param->thread_num > 0)
    __atomic_store_n (&param[-1].cancelled, 1, __ATOMIC_RELEASE),
    param[-1].write.Release();
  // Tell the next thread that no more data will be supplied to it
  if (param->thread_num < param->threads_total-1)
    __atomic_store_n (&param->eof, 1, __ATOMIC_RELEASE),
    param[+1].read.Release();
  // If the last thread finished then no more data will be output, so we can finish multi_decompress
  if (param->thread_num == param->threads_total-1)
    param->SetExitCode(0);
  //printf("\nfinished %d    ", param->thread_num);
  ppmd_release_thread_arenas();
  return 0;
}


// Callback-������� ������/������ ��� multi_decompress_thread
static int multi_decompress_callback (const char *what, void *_buf, int size, void *paramPtr)
{
  Params *param = (Params*) paramPtr;
  BYTE *buf = (BYTE*)_buf;
  //printf("\n%s %d........  ", what, param->thread_num);

  // ������ ������ � ��������� ����
  if (strequ(what,"write")  &&  param->thread_num < param->threads_total-1)
  {
    if (__atomic_load_n (&param->cancelled, __ATOMIC_ACQUIRE))
      return FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED;
    param->buf = buf;
    __atomic_store_n (&param->size, size, __ATOMIC_RELEASE);
    param[+1].read.Release();
    param->write.Lock();
    if (__atomic_load_n (&param->cancelled, __ATOMIC_ACQUIRE))
      return FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED;
    return size;
  }
  else if (strequ(what,"read")  &&  param->thread_num > 0)
  {
    int prev=0;
loop:
    param->read.Lock();
    int avail = __atomic_load_n (&param[-1].size, __ATOMIC_ACQUIRE);
    if (__atomic_load_n (&param[-1].eof, __ATOMIC_ACQUIRE) && avail <= 0)
    {
      param->read.Release();
      return prev;
    }
    else if (size <= avail)
    {
      memcpy (buf, param[-1].buf, size);
      param[-1].buf  += size;
      __atomic_store_n (&param[-1].size, avail - size, __ATOMIC_RELEASE);
      param->read.Release();
      return prev+size;
    }
    else
    {
      if (avail > 0)
      {
        memcpy (buf, param[-1].buf, avail);
        buf  += avail;
        size -= avail;
        prev += avail;
      }
      __atomic_store_n (&param[-1].size, 0, __ATOMIC_RELEASE);
      param[-1].write.Release();
      goto loop;
    }
  }

  // ������ � ������ �����, ������ � ���������,
  // � ����� ��� ����������� ����� ������� ���������� �� ���������� � ������������ callback
  else
  {
    int n = param->callback (what, buf, size, param->auxdata);
    //printf("\n%s %d -> %d  ", what, param->thread_num, n);
    return n;
  }
}

static int multi_coalesce_flush (Params *param)
{
  CoalesceBuffer *cb = param->coalesce;
  if (!cb || cb->fill == 0)  return 0;
  int n = cb->fill;
  cb->fill = 0;
  int ret = multi_decompress_callback ("write", cb->buf, n, param);
  return ret<0? ret : 0;
}

static int multi_coalesce_callback (const char *what, void *_buf, int size, void *paramPtr)
{
  Params *param = (Params*) paramPtr;
  CoalesceBuffer *cb = param->coalesce;
  if (cb && strequ(what,"write") && param->thread_num < param->threads_total-1)
  {
    if (size >= MULTI_DECOMPRESS_PASSTHRU)
    {
      int ret = multi_coalesce_flush (param);
      if (ret<0)  return ret;
      return multi_decompress_callback (what, _buf, size, param);
    }
    if (size > 0 && !cb->buf) {
      cb->buf = (BYTE*) malloc (MULTI_COMPRESS_COALESCE_SIZE);
      if (!cb->buf)
        return multi_decompress_callback (what, _buf, size, param);
    }
    if (size > 0 && cb->fill + size > MULTI_COMPRESS_COALESCE_SIZE)
    {
      int ret = multi_coalesce_flush (param);
      if (ret<0)  return ret;
    }
    if (size > 0) {
      memcpy (cb->buf + cb->fill, _buf, size);
      cb->fill += size;
    }
    return size;
  }
  return multi_decompress_callback (what, _buf, size, param);
}

#ifndef FREEARC_DECOMPRESS_ONLY

static DWORD WINAPI multi_compress_thread (void *paramPtr);

// -nobitexact: write coalescing between the stages of a compression chain.
// The stage-to-stage transport is a rendezvous (producer and consumer threads are woken up for
// every "write" call). Some filters emit many small writes (e.g. REP writes every literal run
// separately), so the handoffs - two futex wake-ups each - dominate the cost of fast chains.
// Small writes are therefore gathered into a per-stage buffer and handed over in large pieces.
// The byte stream seen by the next stage is unchanged.

static int multi_compress_flush (Params *param, CoalesceBuffer *cb)
{
  if (cb->fill == 0)  return 0;
  int n = cb->fill;
  cb->fill = 0;
  int ret = multi_decompress_callback ("write", cb->buf, n, param);
  return ret<0? ret : 0;
}

int MultiCompress (char *_method, CALLBACK_FUNC *callback, void *auxdata)
{
  if (strchr (_method, COMPRESSION_METHODS_DELIMITER) == NULL)
    return Compress (_method, callback, auxdata);

  char *method = strdup_msg(_method);
  if (!method) return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
  CMETHOD cm[MAX_METHODS_IN_COMPRESSOR];
  Params  param[MAX_METHODS_IN_COMPRESSOR];
  int N = split (method, COMPRESSION_METHODS_DELIMITER, cm, MAX_METHODS_IN_COMPRESSOR);
  if (N <= 0 || has_dup_non_ts_cls (cm, N)) { clib_secure_zero_str(method); FreeAndNil(method); return FREEARC_ERRCODE_INVALID_COMPRESSOR; }

  CManualResetEvent  done;
  int                retcode = 0;
  CCriticalSection   retcode_cs;

  for (int i=0; i<N; i++)
  {
    param[i].read .Create(0,1);
    param[i].write.Create(0,1);
  }
  int started = 0;
  bool spawn_failed = false;
  for (int i=0; i<N; i++)
  {
    param[i].thread_num    = i;
    param[i].threads_total = N;
    param[i].method        = cm[i];
    param[i].callback      = callback;
    param[i].auxdata       = auxdata;
    param[i].done          = &done;
    param[i].retcode       = &retcode;
    param[i].retcode_cs    = &retcode_cs;
    param[i].buf           = NULL;
    param[i].size          = 0;
    param[i].eof           = 0;
    param[i].cancelled     = 0;
    param[i].coalesce      = NULL;
    if (!param[i].thread.Create (multi_compress_thread, &param[i])) {
      spawn_failed = true;
      break;
    }
    started++;
  }

  if (spawn_failed) {
    param[0].SetExitCode(FREEARC_ERRCODE_NOT_ENOUGH_MEMORY);
    for (int i=0; i<N; i++) {
      __atomic_store_n(&param[i].eof, 1, __ATOMIC_RELEASE);
      __atomic_store_n(&param[i].cancelled, 1, __ATOMIC_RELEASE);
      param[i].read.Release();
      param[i].write.Release();
    }
  } else {
    done.Lock();
  }

  for (int i=0; i<started; i++)
    param[i].thread.Wait();
  clib_secure_zero_str(method);
  FreeAndNil(method);
  return retcode;
}

// The coalescing state belongs to the compression stage (Params), not to a thread: some codecs
// write from several threads (e.g. 4x4 writes its stream header from its main thread and the
// compressed chunks from its writer thread). With a thread-local buffer, writes coming from the
// other thread bypassed the bytes still pending in the buffer and the stream was reordered
// (corrupted archives whenever 4x4 was followed by another stage, e.g. with -p encryption).
static int multi_compress_callback (const char *what, void *_buf, int size, void *paramPtr)
{
  Params *param = (Params*) paramPtr;
  CoalesceBuffer *cb = param->coalesce;
  if (cb  &&  strequ(what,"write")  &&  param->thread_num < param->threads_total-1)
  {
    if (size >= MULTI_COMPRESS_COALESCE_SIZE/2)
    {
      // Large write: flush pending bytes, then hand the caller's buffer over directly
      int ret = multi_compress_flush (param, cb);
      if (ret<0)  return ret;
      return multi_decompress_callback (what, _buf, size, param);
    }
    if (size > 0 && !cb->buf) {
      cb->buf = (BYTE*) malloc (MULTI_COMPRESS_COALESCE_SIZE);
      if (!cb->buf)
        return multi_decompress_callback (what, _buf, size, param);
    }
    if (size > 0 && cb->fill + size > MULTI_COMPRESS_COALESCE_SIZE)
    {
      int ret = multi_compress_flush (param, cb);
      if (ret<0)  return ret;
    }
    if (size > 0) {
      memcpy (cb->buf + cb->fill, _buf, size);
      cb->fill += size;
    }
    return size;
  }
  return multi_decompress_callback (what, _buf, size, param);
}

static DWORD WINAPI multi_compress_thread (void *paramPtr)
{
  Params *param = (Params*) paramPtr;
  if (param->thread_num > 0)
    param->read.Lock(),
    param->read.Release();
  int ret;
  if (nobitexact_speed_mode  &&  param->thread_num < param->threads_total-1)
  {
    CoalesceBuffer cb;
    cb.buf  = NULL;
    cb.fill = 0;
    param->coalesce = &cb;
    ret = Compress (param->method, multi_compress_callback, param);
    param->coalesce = NULL;
    if (ret>=0 && cb.buf)
    {
      int r = multi_compress_flush (param, &cb);
      if (r<0 && r!=FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED)  ret = r;
    }
    free (cb.buf);
  }
  else
    ret = Compress (param->method, multi_decompress_callback, param);
  if (ret<0)
    param->SetExitCode (ret);
  if (param->thread_num > 0)
    __atomic_store_n (&param[-1].cancelled, 1, __ATOMIC_RELEASE),
    param[-1].write.Release();
  if (param->thread_num < param->threads_total-1)
    __atomic_store_n (&param->eof, 1, __ATOMIC_RELEASE),
    param[+1].read.Release();
  if (param->thread_num == param->threads_total-1)
    param->SetExitCode(0);
  ppmd_release_thread_arenas();
  return 0;
}

#endif


// ****************************************************************************************************************************
// �������                                                                                                                    *
// ****************************************************************************************************************************

// ������� COMPRESSOR �� ��������� ��������� ������/����������
//void splitCompressor (COMPRESSOR c, ARRAY<CMETHOD> &cm)

// ��������� ������ what ������ ������ method
int CompressionService (char *method, char *what, int param, void *data, CALLBACK_FUNC *callback)
{
  COMPRESSION_METHOD *compressor = ParseCompressionMethod (method);
  if (compressor){
    int result = compressor->doit (what, param, data, callback);
    delete compressor;
    return result;}
  else
    return FREEARC_ERRCODE_INVALID_COMPRESSOR;
}

void HideEncryptionKeys (char *compressor, char *out_compressor)
{
  if (!out_compressor) return;
  if (!compressor) { out_compressor[0] = 0; return; }
  char *o = out_compressor;
  const char *p = compressor;
  while (*p)
  {
    if (*p == ':' && (p[1] == 'k' || p[1] == 'K'))
    {
      p += 2;
      while (*p && *p != ':' && *p != COMPRESSION_METHODS_DELIMITER) p++;
      continue;
    }
    *o++ = *p++;
  }
  *o = 0;
}

int ApplyPasswordBytesToCompressor (char *compressor, const char *password, size_t pwd_len, char *out_compressor)
{
  if (!out_compressor)
    return FREEARC_ERRCODE_INVALID_COMPRESSOR;
  if (!compressor || !*compressor)
  {
    out_compressor[0] = 0;
    return FREEARC_OK;
  }
  if (!strchr (compressor, COMPRESSION_METHODS_DELIMITER))
    return InjectDecryptionKeyEx (compressor, password, pwd_len, out_compressor);

  char *copy = strdup_msg (compressor);
  size_t copy_len = strlen (copy);
  auto wipe_buf = [](char *p, size_t n) {
    volatile char *vp = (volatile char *)p;
    for (size_t k = 0; k < n; k++) vp[k] = 0;
  };
  CMETHOD arr[MAX_METHODS_IN_COMPRESSOR];
  int N = split (copy, COMPRESSION_METHODS_DELIMITER, arr, MAX_METHODS_IN_COMPRESSOR);
  // Pre-validate encryption stage count & cumulative Argon2id memory BEFORE running any KDF (CRY-02, CORE-P1-03).
  {
    int enc_stages = 0;
    uint64 total_kdf_bytes = 0;
    uint64 mem_limit = GetEncryptionRuntimeDecompLimit();
    for (int i = 0; i < N; i++) {
      COMPRESSION_METHOD *cm_chk = ParseCompressionMethod (arr[i]);
      bool is_enc = cm_chk && (cm_chk->doit ((char*)"encryption?", 0, NULL, NULL) == 1);
      if (is_enc) {
        enc_stages++;
        if (enc_stages > 4) {
          delete cm_chk;
          wipe_buf (copy, copy_len);
          free (copy);
          return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
        }
        uint64 stage_bytes = cm_chk->GetDecompressionMem64();
        total_kdf_bytes += stage_bytes;
        uint64 cap = (mem_limit > 0) ? mem_limit : (256ULL * 1024ULL * 1024ULL);
        if (stage_bytes > 0 && total_kdf_bytes > cap) {
          delete cm_chk;
          wipe_buf (copy, copy_len);
          free (copy);
          return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
        }
      }
      delete cm_chk;
    }
  }
  out_compressor[0] = 0;
  int remaining = MAX_METHOD_STRLEN;
  for (int i = 0; i < N; i++)
  {
    char part[MAX_METHOD_STRLEN];
    int rc = InjectDecryptionKeyEx (arr[i], password, pwd_len, part);
    if (rc < 0) {
      wipe_buf (part, sizeof(part));
      wipe_buf (out_compressor, MAX_METHOD_STRLEN);
      wipe_buf (copy, copy_len);
      free (copy);
      return rc;
    }
    int need = (int) strlen (part) + (i ? 1 : 0);
    if (need >= remaining) {
      wipe_buf (part, sizeof(part));
      wipe_buf (out_compressor, MAX_METHOD_STRLEN);
      wipe_buf (copy, copy_len);
      free (copy);
      return FREEARC_ERRCODE_INVALID_COMPRESSOR;
    }
    if (i) strcat (out_compressor, "+");
    strcat (out_compressor, part);
    wipe_buf (part, sizeof(part));
    remaining -= need;
  }
  wipe_buf (copy, copy_len);
  free (copy);
  return FREEARC_OK;
}

int ApplyPasswordToCompressor (char *compressor, char *password, char *out_compressor)
{
  return ApplyPasswordBytesToCompressor (compressor, password, password ? strlen(password) : 0, out_compressor);
}

// ���������, ��� ������ ���������� �������� �������� ����������
int compressorIsEncrypted (COMPRESSOR c)
{
  if (!c || !*c) return FALSE;
  char *copy = strdup_msg (c);
  CMETHOD arr[MAX_METHODS_IN_COMPRESSOR];
  split (copy, COMPRESSION_METHODS_DELIMITER, arr, MAX_METHODS_IN_COMPRESSOR);
  int enc = FALSE;
  for (CMETHOD *cm=arr; *cm; cm++)
    if (CompressionService (*cm, "encryption?") == 1)  { enc = TRUE; break; }
  free (copy);
  return enc;
}

// ���������, ������� ������ ����� ��� ���������� ������, ������ ���� ������������
MemSize compressorGetDecompressionMem (COMPRESSOR c)
{
  if (!c || !*c) return 0;
  char *copy = strdup_msg (c);
  CMETHOD arr[MAX_METHODS_IN_COMPRESSOR];
  split (copy, COMPRESSION_METHODS_DELIMITER, arr, MAX_METHODS_IN_COMPRESSOR);
  MemSize sum=0;
  for (CMETHOD *cm=arr; *cm; cm++)
    sum += CompressionService (*cm, "GetDecompressionMem");
  free (copy);
  return sum;
}


// Get/set number of threads used for (de)compression. 0 means "autodetect"
static volatile int CompressionThreads = 1;
int  __cdecl GetCompressionThreads (void)         {return __atomic_load_n(&CompressionThreads, __ATOMIC_RELAXED);}
void __cdecl SetCompressionThreads (int threads)
{
  if (threads <= 0) threads = 1;
  else if (threads > 256) threads = 256;
  __atomic_store_n(&CompressionThreads, threads, __ATOMIC_RELAXED);
#ifndef FREEARC_DLL
  STATIC_DLL_FUNC(f, "SetCompressionThreads");
  if (f)  ((void (__cdecl *)(int)) f) (threads);
#endif
}


// Load accelerated function from facompress.dll
FARPROC LoadFromDLL (char *funcname)
{
#ifdef FREEARC_WIN  // Non-Windows platforms aren't yet supported
  static volatile LONG state = 0L;
  static HMODULE dll = NULL;

  if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) != 2L)
  {
    for (;;) {
      LONG expected = 0L;
      if (__atomic_compare_exchange_n(&state, &expected, 1L, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        // Get program's executable filename
        wchar_t path[MY_FILENAME_MAX];
        DWORD n = GetModuleFileNameW (NULL, path, MY_FILENAME_MAX);
        HMODULE loaded_dll = NULL;
        if (n > 0 && n < MY_FILENAME_MAX) {
          // Replace basename part with "facompress.dll"
          wchar_t *basename = wcsrchr (path, L'\\');
          if (basename && (size_t)(basename + 1 - path) + 15 < MY_FILENAME_MAX) {
            wcscpy (basename + 1, L"facompress.dll");
            loaded_dll = LoadLibraryW(path);
          }
        }
        __atomic_store_n(&dll, loaded_dll, __ATOMIC_RELAXED);
        __atomic_store_n(&state, 2L, __ATOMIC_RELEASE);
        break;
      }
      if (__atomic_load_n(&state, __ATOMIC_ACQUIRE) == 2L)
        break;
      Sleep(0);
    }
  }

  HMODULE h = __atomic_load_n(&dll, __ATOMIC_RELAXED);
  return h ? GetProcAddress (h, funcname) : NULL;
#else
  (void)funcname;
  return NULL;
#endif
}

// This function cleans up the Compression Library
extern "C" void ClearEncryptionKdfCache (void);
extern "C" void FreeExternalCompressorBatches (void);
void compressionLib_cleanup (void)
{
  removeTemporaryFiles();
  CleanupClsCompressors();
  ClearEncryptionKdfCache();
}


// ****************************************************************************************************************************
// ��������� ������� ������������������ ����������� ������� ������ � ����� � ���� ������� ���������� ����� ����������� ������ *
// ****************************************************************************************************************************

#ifdef FREEARC_WIN
static volatile LONG g_cm_table_lock_owner = 0L;
static int g_cm_table_lock_depth = 0;
struct CmTableLock {
  CmTableLock() {
    LONG tid = (LONG)GetCurrentThreadId();
    if (tid == 0L) tid = 1L;
    if (__atomic_load_n(&g_cm_table_lock_owner, __ATOMIC_RELAXED) == tid) {
      g_cm_table_lock_depth++;
      return;
    }
    for (;;) {
      LONG expected = 0L;
      if (__atomic_compare_exchange_n(&g_cm_table_lock_owner, &expected, tid, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        g_cm_table_lock_depth = 1;
        return;
      }
      Sleep(0);
    }
  }
  ~CmTableLock() {
    if (--g_cm_table_lock_depth == 0)
      __atomic_store_n(&g_cm_table_lock_owner, 0L, __ATOMIC_RELEASE);
  }
};
#else
#include <pthread.h>
static pthread_mutex_t g_cm_table_mtx;
static pthread_once_t g_cm_table_once = PTHREAD_ONCE_INIT;
static void init_cm_table_mtx(void) {
  pthread_mutexattr_t attr;
  pthread_mutexattr_init(&attr);
  pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
  pthread_mutex_init(&g_cm_table_mtx, &attr);
  pthread_mutexattr_destroy(&attr);
}
struct CmTableLock {
  CmTableLock() {
    pthread_once(&g_cm_table_once, init_cm_table_mtx);
    pthread_mutex_lock(&g_cm_table_mtx);
  }
  ~CmTableLock() {
    pthread_mutex_unlock(&g_cm_table_mtx);
  }
};
#endif

template <class PARSER>
struct Parser
{
  PARSER  parser;
  void*   data;
};


int cmCount = 0;                                       // ���-�� ������������������ ������� ������
Parser<CM_PARSER>  cmTable[MAX_COMPRESSION_METHODS];   // �������, � ������� ������������ ��� ������������������ ������� ������� ������

// �������� ����� ����� � ������ �������������� ������� ������
int AddCompressionMethod (CM_PARSER parser)
{
  CmTableLock lock;
  CHECK (cmCount < elements(cmTable), (s,"INTERNAL ERROR: Overflow of compression methods table"));
  cmTable[cmCount++].parser = parser;
  return 0;
}


int cmExternalCount = 0;                                       // ���-�� ������������������ ������� ������� ������
Parser<CM_PARSER2> cmExternalTable[MAX_COMPRESSION_METHODS];   // �������, � ������� ������������ ��� ������������������ ������� ������� ������� ������

// �������� ������� ������� �����������
void ClearExternalCompressorsTable (void)
{
  CmTableLock lock;
  static int builtins = -1;  if (builtins<0)  builtins=cmExternalCount;
  cmExternalCount = builtins;
  FreeExternalCompressorBatches();  // ������� ������ ���������� �������� ������� �����������
}

// �������� ������ ������ � �������������� ����������, ������� ������ ���� ������� ����� �������
int AddExternalCompressionMethod (CM_PARSER2 parser, void *data)
{
  CmTableLock lock;
  CHECK (cmExternalCount < elements(cmExternalTable), (s,"INTERNAL ERROR: Overflow of external compression methods table"));
  cmExternalTable[cmExternalCount].parser = parser;
  cmExternalTable[cmExternalCount].data   = data;
  cmExternalCount++;
  return 0;
}


// ��������������� ������ ������ COMPRESSION_METHOD, ����������� �����, �������� � ���� ������ `method`
#ifndef FREEARC_DECOMPRESS_ONLY
static void append_srep_tokens(const char *src, char *storage, size_t cap, size_t *used,
                               char **out_params, int *out_count, int max_params,
                               bool from_packcmd) {
  if (!src || !*src)
    return;
  const char *p = src;
  bool first_word = from_packcmd;
  while (*p) {
    while (*p == ' ' || *p == '\t' || *p == ':')
      p++;
    if (!*p)
      break;
    const char *start = p;
    while (*p && *p != ' ' && *p != '\t' && *p != ':')
      p++;
    size_t len = (size_t)(p - start);
    if (first_word) {
      first_word = false;
      continue;
    }
    if (from_packcmd) {
      if (start[0] == '{' || start[0] == '$' || start[0] == '<')
        continue;
      if (start[0] != '-')
        continue;
    }
    if (start[0] == '-') {
      start++;
      len--;
    }
    if (len == 0)
      continue;
    if (*out_count >= max_params - 1 || *used + len + 1 > cap)
      return;
    memcpy(storage + *used, start, len);
    storage[*used + len] = '\0';
    out_params[(*out_count)++] = storage + *used;
    *used += len + 1;
  }
}
#endif

static COMPRESSION_METHOD *ParseCompressionMethodEx (char* method, bool allow_internal_srep,
                                                     bool inherit_srep_ext)
{
  char* parameters [MAX_PARAMETERS];
  char  local_method [MAX_METHOD_STRLEN];
  struct LocalMethodWiper {
    char *p;
    size_t n;
    ~LocalMethodWiper() {
      volatile char *vp = (volatile char *)p;
      for (size_t k = 0; k < n; k++) vp[k] = 0;
    }
  } _lm_wiper = {local_method, sizeof(local_method)};
  strncopy (local_method, method, sizeof (local_method));
  split (local_method, COMPRESSION_METHOD_PARAMETERS_DELIMITER, parameters, MAX_PARAMETERS);

  // Built-in SREP encoder/decoder takes priority over [External compressor:srep] unless --external-srep is requested.
  if (allow_internal_srep && parameters[0] && strcasecmp (parameters[0], "srep") == 0) {
#ifndef FREEARC_DECOMPRESS_ONLY
     if (inherit_srep_ext) {
       char *merged[MAX_PARAMETERS];
       char storage[MAX_METHOD_STRLEN];
       size_t used = 0;
       int mc = 0;
       merged[mc++] = parameters[0];
       {
         CmTableLock lock;
         iterate_var (i, cmExternalCount) {
           EXTERNAL_METHOD *ext = (EXTERNAL_METHOD *)cmExternalTable[i].data;
           if (ext && ext->name && strcasecmp (ext->name, "srep") == 0) {
             append_srep_tokens (ext->packcmd, storage, sizeof(storage), &used, merged, &mc, MAX_PARAMETERS, true);
             if (!parameters[1] && ext->defaultopt && ext->defaultopt[0])
               append_srep_tokens (ext->defaultopt, storage, sizeof(storage), &used, merged, &mc, MAX_PARAMETERS, false);
             break;
           }
         }
       }
       for (int j = 1; parameters[j] && mc < MAX_PARAMETERS - 1; j++)
         merged[mc++] = parameters[j];
       merged[mc] = NULL;
       COMPRESSION_METHOD *m = parse_SREP (merged);
       if (m)  return m;
     }
#else
     (void)inherit_srep_ext;
#endif
     COMPRESSION_METHOD *m = parse_SREP (parameters);
     if (m)  return m;
  }

  {
    CmTableLock lock;
    iterate_var (i, cmExternalCount)  {
       COMPRESSION_METHOD *m = (*cmExternalTable[i].parser) (parameters, cmExternalTable[i].data);
       if (m)  return m;
    }
    iterate_var (i, cmCount)  {
       if (GetSrepExternalMode() && parameters[0] && strcasecmp (parameters[0], "srep") == 0 &&
           cmTable[i].parser == parse_SREP)
         continue;
       COMPRESSION_METHOD *m = (*cmTable[i].parser) (parameters);
       if (m)  return m;
    }
  }

  if (COMPRESSION_METHOD *m = parse_CLS_dispatch (parameters)) {
     return m;
  }
  return NULL;
}

COMPRESSION_METHOD *ParseCompressionMethod (char* method)
{
  return ParseCompressionMethodEx (method, !GetSrepExternalMode(), false);
}

// ***********************************************************************************************************************
// ���������� ������ STORING                                                                                             *
// ***********************************************************************************************************************

// ������� "(���)�������", ���������� ������ ���� � ����
int copy_data (CALLBACK_FUNC *callback, void *auxdata)
{
  char buf[BUFFER_SIZE]; int len;
  while ((len = callback ("read", buf, BUFFER_SIZE, auxdata)) > 0) {
    if ((len = callback ("write", buf, len, auxdata)) < 0)  break;
  }
  return len;
}

// ������� ����������
int STORING_METHOD::decompress (CALLBACK_FUNC *callback, void *auxdata)
{
  return copy_data (callback, auxdata);
}

#ifndef FREEARC_DECOMPRESS_ONLY

// ������� ��������
int STORING_METHOD::compress (CALLBACK_FUNC *callback, void *auxdata)
{
  return copy_data (callback, auxdata);
}

// �������� � buf[MAX_METHOD_STRLEN] ������, ����������� ����� ������ (�������, �������� � parse_STORING)
void STORING_METHOD::ShowCompressionMethod (char *buf)
{
  sprintf (buf, "storing");
}

#endif  // !defined (FREEARC_DECOMPRESS_ONLY)

// ������������ ������ ���� STORING_METHOD ��� ���������� NULL, ���� ��� ������ ����� ������
COMPRESSION_METHOD* parse_STORING (char** parameters)
{
  if (strcmp (parameters[0], "storing") == 0
      &&  parameters[1]==NULL )
    // ���� �������� ������ - "storing" � ���������� � ���� ���, �� ��� ��� �����
    return new STORING_METHOD;
  else
    return NULL;   // ��� �� ����� storing
}

static int STORING_x = AddCompressionMethod (parse_STORING);   // �������������� ������ ������ STORING_METHOD

