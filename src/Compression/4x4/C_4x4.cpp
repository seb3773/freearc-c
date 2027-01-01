#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include <cmath>
#include <errno.h>
#include "C_4x4.h"
#include "../MultiThreading.h"

#define _4x4_VERSION     0
#define _4x4_HEADER_SIZE 8

static uint64 _4x4_max_out (uint64 insize)
{
  return insize + (insize/4) + 16ull*kb;
}

static MemSize _4x4_effective_block (_4x4_METHOD *method)
{
  if (method->BlockSize) return method->BlockSize;
#ifndef FREEARC_DECOMPRESS_ONLY
  MemSize dict = GetDictionary (method->Method);
  if (dict > 0 && dict < 1024*mb) return dict;
#endif
  return 8*mb;
}

struct LocalMemBuf
{
  BYTE *readPtr;
  int   readLeft;
  BYTE *writePtr;
  int   writeLeft;
};

static int local_mem_callback (const char *what, void *buf, int size, void *aux)
{
  LocalMemBuf *m = (LocalMemBuf *) aux;
  if (strequ (what, "read")) {
    int n = m->readLeft < size ? m->readLeft : size;
    if (n > 0) {
      memcpy (buf, m->readPtr, n);
      m->readPtr  += n;
      m->readLeft -= n;
    }
    return n;
  }
  if (strequ (what, "write")) {
    if (size > m->writeLeft) return FREEARC_ERRCODE_OUTBLOCK_TOO_SMALL;
    if (size > 0) {
      memcpy (m->writePtr, buf, size);
      m->writePtr  += size;
      m->writeLeft -= size;
    }
    return size;
  }
  return 0;
}

static int compress_mem_local (char *method, void *input, int inputSize, void *output, int outputSize)
{
#ifndef FREEARC_DECOMPRESS_ONLY
  LocalMemBuf m;
  m.readPtr = (BYTE *) input;  m.readLeft = inputSize;
  m.writePtr = (BYTE *) output; m.writeLeft = outputSize;
  int rc = Compress (method, local_mem_callback, &m);
  return rc < 0 ? rc : outputSize - m.writeLeft;
#else
  return FREEARC_ERRCODE_ONLY_DECOMPRESS;
#endif
}

static int decompress_mem_local (char *method, void *input, int inputSize, void *output, int outputSize)
{
  LocalMemBuf m;
  m.readPtr = (BYTE *) input;  m.readLeft = inputSize;
  m.writePtr = (BYTE *) output; m.writeLeft = outputSize;
  int rc = Decompress (method, local_mem_callback, &m);
  return rc < 0 ? rc : outputSize - m.writeLeft;
}

static double order0_compression_ratio (void *buf, size_t bufsize)
{
  if (bufsize == 0) return 1.0;
  size_t count1[256];
  size_t count2[256];
  size_t count3[256];
  size_t count4[256];
  memset (count1, 0, sizeof (count1));
  memset (count2, 0, sizeof (count2));
  memset (count3, 0, sizeof (count3));
  memset (count4, 0, sizeof (count4));

  byte *p = (byte *) buf;
  size_t i;
  for (i = 0; i + 3 < bufsize; i += 4) {
    count1[p[i]]++;
    count2[p[i+1]]++;
    count3[p[i+2]]++;
    count4[p[i+3]]++;
  }
  for (; i < bufsize; i++)
    count1[p[i]]++;

  double compressed = 0;
  double log2 = log (2.0);
  for (int c = 0; c < 256; c++) {
    size_t count = count1[c] + count2[c] + count3[c] + count4[c];
    if (count)
      compressed += count * log ((double) bufsize / (double) count) / log2 / 8.0;
  }
  return compressed / (double) bufsize;
}

static double parseDouble (char *param, int *error)
{
  if (*param == '=') param++;
  if (*param == '\0') { *error = 1; return 0; }
  char *end = NULL;
  errno = 0;
  double v = strtod (param, &end);
  if (errno != 0 || end == param || (end && *end != '\0') || !std::isfinite(v) || v < 0.0) { *error = 1; return 0; }
  return v;
}

static void join_params (char **parameters, char *out, int outsize)
{
  out[0] = 0;
  while (*parameters) {
    int used = (int) strlen (out);
    if (used && used + 1 < outsize) {
      out[used++] = COMPRESSION_METHOD_PARAMETERS_DELIMITER;
      out[used] = 0;
    }
    strncopy (out + used, *parameters, outsize - used);
    parameters++;
  }
}

struct _4x4MTCompressor;
struct _4x4Job : WorkerThread
{
  _4x4MTCompressor *compressor;
  uint32 orig_size;
  void *CodecState;
  COMPRESSION_METHOD *dec_cmethod;
  bool dec_parse_attempted;
  int InBufSize;
  int OutBufSize;
  int init();
  int process();
  int done();
};

struct _4x4MTCompressor : MTCompressor<_4x4Job>
{
  int     direction;
  char    Method[MAX_METHOD_STRLEN];
  COMPRESSION_METHOD *cmethod;
  int     BlockSize;
  bool    has_explicit_block;
  int     in_buf_size;
  int     out_buf_size;
  double  MinOrder0Ratio;
  int     num_workers;
  int     extra_buffers;
  CALLBACK_FUNC *cb;
  void    *cbdata;

  _4x4MTCompressor (int _direction, _4x4_METHOD *method, CALLBACK_FUNC *_callback, void *_auxdata)
  {
    direction = _direction;
    cb = _callback;
    cbdata = _auxdata;
    callback = _callback;
    auxdata = _auxdata;
    strncopy (Method, method->Method, MAX_METHOD_STRLEN);
    cmethod = ParseCompressionMethod (method->Method);
    has_explicit_block = (method->BlockSize != 0);
    MemSize eff = _4x4_effective_block (method);
    if (eff == 0 || eff > (MemSize)(INT_MAX - _4x4_HEADER_SIZE - 16*kb)) {
      BlockSize = 0;
      in_buf_size = 0;
      out_buf_size = 0;
      num_workers = 0;
      extra_buffers = 0;
      return;
    }
    BlockSize = (int) eff;
    in_buf_size = BlockSize;
    uint64 max_o = (uint64)_4x4_HEADER_SIZE + _4x4_max_out ((uint64)eff);
    out_buf_size = (max_o > (MemSize)INT_MAX) ? INT_MAX : (int)max_o;
    if (out_buf_size < BlockSize + _4x4_HEADER_SIZE)
      out_buf_size = BlockSize + _4x4_HEADER_SIZE;
    MinOrder0Ratio = method->MinOrder0Percents / 100.0;
    if (direction == 1) {
      if (decompress_block_threads > 0) {
        num_workers   = (method->NumThreads == 1) ? 1 : decompress_block_threads;
        extra_buffers = mymax (0, mymin (method->GetNumExtraBuffers(), num_workers));
      } else {
        int hw = mymax (1, GetCompressionThreads());
        num_workers   = (method->NumThreads == 1) ? 1
                      : (method->NumThreads > 0) ? mymin (method->NumThreads, hw) : hw;
        extra_buffers = mymax (0, method->GetNumExtraBuffers());
      }
    } else {
      num_workers   = mymax (1, method->GetNumThreads());
      extra_buffers = mymax (0, method->GetNumExtraBuffers());
    }
  }

  virtual int GetWorkerThreads()        {return num_workers;}
  virtual int GetNumExtraBuffers(int)   {return extra_buffers;}

  ~_4x4MTCompressor()
  {
    delete cmethod;
    cmethod = NULL;
  }

  int main_cycle();
};

int _4x4Job::init()
{
  compressor = (_4x4MTCompressor *) task;
  InBuf = NULL;
  OutBuf = NULL;
  InBufSize = 0;
  OutBufSize = 0;
  orig_size = 0;
  CodecState = NULL;
  dec_cmethod = NULL;
  dec_parse_attempted = false;
  if (compressor->direction == 0) {
    InBuf  = (char *) BigAlloc (compressor->in_buf_size);
    OutBuf = (char *) BigAlloc (compressor->out_buf_size);
    InBufSize = compressor->in_buf_size;
    OutBufSize = compressor->out_buf_size;
    return (InBuf && OutBuf) ? 0 : FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
  }
  return 0;
}

int _4x4Job::done()
{
  COMPRESSION_METHOD *m = (compressor && compressor->direction == 1 && dec_cmethod)
                            ? dec_cmethod
                            : (compressor ? compressor->cmethod : NULL);
  if (CodecState && m)
    m->DeCompressMem ((COMPRESSION) compressor->direction, NULL, 0, NULL, NULL, NULL, NULL, &CodecState);
  CodecState = NULL;
  delete dec_cmethod;
  dec_cmethod = NULL;
  dec_parse_attempted = false;
  BigFree (OutBuf); OutBuf = NULL; OutBufSize = 0;
  BigFree (InBuf);  InBuf  = NULL; InBufSize = 0;
  return 0;
}

static int _4x4_process_job (_4x4Job *job);

int _4x4Job::process()
{
  // compress_all_at_once & compress_4x4_workers are thread-local: enable in this worker for the duration of the job
  int save_once = compress_all_at_once;
  int save_w = compress_4x4_workers;
  compress_all_at_once = 1;
  compress_4x4_workers = compressor ? mymax(1, compressor->num_workers) : 1;
  int rc = _4x4_process_job (this);
  compress_4x4_workers = save_w;
  compress_all_at_once = save_once;
  return rc;
}

static int _4x4_process_job (_4x4Job *job)
{
  _4x4MTCompressor *compressor = job->compressor;
  char *InBuf = job->InBuf, *OutBuf = job->OutBuf;
  int InSize = job->InSize;
  void *&CodecState = job->CodecState;
  if (compressor->direction == 0) {
#ifndef FREEARC_DECOMPRESS_ONLY
    int rc = FREEARC_ERRCODE_OUTBLOCK_TOO_SMALL;
    int out_cap = InSize;
    if (out_cap > compressor->out_buf_size - _4x4_HEADER_SIZE)
      out_cap = compressor->out_buf_size - _4x4_HEADER_SIZE;
    if (compressor->cmethod &&
        (compressor->MinOrder0Ratio == 0 || InSize < (int)(32*kb) ||
         order0_compression_ratio (InBuf, InSize) < compressor->MinOrder0Ratio)) {
      int OutputSize = out_cap;
      rc = compressor->cmethod->DeCompressMem (COMPRESS, InBuf, InSize, OutBuf + _4x4_HEADER_SIZE, &OutputSize, NULL, NULL, &CodecState);
      if (rc >= 0) rc = OutputSize;
    }
    if (rc == FREEARC_ERRCODE_OUTBLOCK_TOO_SMALL || (rc >= 0 && rc >= InSize)) {
      setvalue32 (OutBuf, (uint32) -1);
      setvalue32 (OutBuf + 4, (uint32) InSize);
      memcpy (OutBuf + _4x4_HEADER_SIZE, InBuf, InSize);
      return _4x4_HEADER_SIZE + InSize;
    }
    if (rc < 0) return rc;
    setvalue32 (OutBuf, (uint32) InSize);
    setvalue32 (OutBuf + 4, (uint32) rc);
    return _4x4_HEADER_SIZE + rc;
#else
    return FREEARC_ERRCODE_ONLY_DECOMPRESS;
#endif
  }

  if ((int32) job->orig_size == -1) {
    memcpy (OutBuf, InBuf, InSize);
    return InSize;
  }
  if (!job->dec_parse_attempted) {
    job->dec_parse_attempted = true;
    if (strchr (compressor->Method, COMPRESSION_METHODS_DELIMITER) == NULL)
      job->dec_cmethod = ParseCompressionMethod (compressor->Method);
  }
  int rc;
#ifdef FREEARC_DLL
  if (!jmpready && setjmp(jumper) != 0) {
    jmpready = FALSE;
    rc = FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
  } else {
    jmpready = TRUE;
    if (job->dec_cmethod) {
      int out_sz = (int) job->orig_size;
      rc = job->dec_cmethod->DeCompressMem (DECOMPRESS, InBuf, InSize, OutBuf, &out_sz, NULL, NULL, &CodecState);
      if (rc >= 0) rc = out_sz;
    } else {
      rc = decompress_mem_local (compressor->Method, InBuf, InSize, OutBuf, (int) job->orig_size);
    }
    jmpready = FALSE;
  }
#else
  if (job->dec_cmethod) {
    int out_sz = (int) job->orig_size;
    rc = job->dec_cmethod->DeCompressMem (DECOMPRESS, InBuf, InSize, OutBuf, &out_sz, NULL, NULL, &CodecState);
    if (rc >= 0) rc = out_sz;
  } else {
    rc = decompress_mem_local (compressor->Method, InBuf, InSize, OutBuf, (int) job->orig_size);
  }
#endif
  if (rc < 0) return rc;
  if (rc != (int) job->orig_size) return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
  return rc;
}

int _4x4MTCompressor::main_cycle()
{
  if (direction == 0) {
#ifndef FREEARC_DECOMPRESS_ONLY
    unsigned char ver[_4x4_HEADER_SIZE > 4 ? 4 : 4];
    setvalue32 (ver, _4x4_VERSION);
    int w = cb ("write", ver, 4, cbdata);
    if (w < 0) return w;

    for (;;) {
      _4x4Job *job = FreeJobs.Get();
      if (job == NULL || errcode < 0) return errcode < 0 ? errcode : 0;
      int n = cb ("read", job->InBuf, BlockSize, cbdata);
      if (n < 0) return n;
      if (n == 0) return FREEARC_OK;
      job->InSize = n;
      WriterJobs.Put (job);
      job->StartOperation.Signal();
    }
#else
    return FREEARC_ERRCODE_ONLY_DECOMPRESS;
#endif
  }

  int n;
  unsigned char ver[4];
  int read_ver = 0;
  while (read_ver < 4) {
    n = cb ("read", ver + read_ver, 4 - read_ver, cbdata);
    if (n == 0 && read_ver == 0) return FREEARC_OK;
    if (n <= 0) return n < 0 ? n : FREEARC_ERRCODE_READ;
    read_ver += n;
  }
  if (value32 (ver) != _4x4_VERSION) return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;

  // When BlockSize was implicit (0), FREEARC_DECOMPRESS_ONLY falls back to
  // 8 MiB in _4x4_effective_block() because GetDictionary() is encoder-only,
  // while the encoder sized chunks to the inner codec dictionary (e.g. 96 MiB
  // for -m3/-m4/-m5). Derive the safety cap from GetDecompressionMem64() in
  // that case (matching doit("get_block_size")).
  if (BlockSize <= 0) return FREEARC_ERRCODE_INVALID_COMPRESSOR;
  uint64 max_chunk_base = (uint64)BlockSize;
#ifdef FREEARC_DECOMPRESS_ONLY
  if (!has_explicit_block) {
    uint64 tmem = ::GetDecompressionMem64 (Method);
    if (tmem > max_chunk_base)
      max_chunk_base = mymin (tmem, (uint64)(1024 * mb));
  }
#endif
  uint64 max_chunk = mymin((uint64)INT_MAX, _4x4_max_out(max_chunk_base));

  for (;;) {
    unsigned char hdr[_4x4_HEADER_SIZE];
    int read_hdr = 0;
    while (read_hdr < _4x4_HEADER_SIZE) {
      n = cb ("read", hdr + read_hdr, _4x4_HEADER_SIZE - read_hdr, cbdata);
      if (n == 0 && read_hdr == 0) return FREEARC_OK;
      if (n <= 0) return n < 0 ? n : FREEARC_ERRCODE_READ;
      read_hdr += n;
    }

    uint32 out_size = value32 (hdr);
    uint32 in_size  = value32 (hdr + 4);
    int need_in  = (int) in_size;
    int need_out = ((int32) out_size == -1) ? (int) in_size : (int) out_size;
    if (need_in <= 0 || need_out < 0) return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
    if ((uint64)need_in > max_chunk || (uint64)need_out > max_chunk) return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;

    _4x4Job *job = FreeJobs.Get();
    if (job == NULL || errcode < 0) return errcode < 0 ? errcode : 0;

    if (job->InBuf == NULL || need_in > job->InBufSize) {
      int alloc_in = need_in;
      if (alloc_in < BlockSize) alloc_in = BlockSize;
      BigFree (job->InBuf);
      job->InBuf = (char *) BigAlloc (alloc_in);
      if (!job->InBuf) return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
      job->InBufSize = alloc_in;
      if (alloc_in > in_buf_size) in_buf_size = alloc_in;
    }

    if (job->OutBuf == NULL || need_out > job->OutBufSize) {
      int alloc_out = need_out;
      if (alloc_out < BlockSize) alloc_out = BlockSize;
      BigFree (job->OutBuf);
      job->OutBuf = (char *) BigAlloc (alloc_out);
      if (!job->OutBuf) return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
      job->OutBufSize = alloc_out;
      if (alloc_out > out_buf_size) out_buf_size = alloc_out;
    }

    if (need_in > 0) {
      char *p = job->InBuf;
      int left = need_in;
      while (left > 0) {
        n = cb ("read", p, left, cbdata);
        if (n <= 0) return n < 0 ? n : FREEARC_ERRCODE_READ;
        p += n;
        left -= n;
      }
    }
    job->InSize = need_in;
    job->orig_size = out_size;
    WriterJobs.Put (job);
    job->StartOperation.Signal();
  }
}

_4x4_METHOD::_4x4_METHOD()
{
  strcpy (Method, "tor:3:1mb");
  NumThreads = 0;
  NumExtraBuffers = -1;
  BlockSize = 0;
  MinOrder0Percents = 99;
}

int _4x4_METHOD::doit (char *what, int param, void *data, CALLBACK_FUNC *callback)
{
  if (strequ (what, "has_progress?"))  return 1;
  if (strequ (what, "get_threads"))    return NumThreads;
  if (strequ (what, "get_block_size")) {
    if (BlockSize) return (int) mymin ((uint64)BlockSize, (uint64)(1024*mb - 1));
#ifndef FREEARC_DECOMPRESS_ONLY
    return (int) mymin ((uint64)_4x4_effective_block (this), (uint64)(1024*mb - 1));
#else
    int save_once = compress_all_at_once;
    compress_all_at_once = 1;
    uint64 tmem = ::GetDecompressionMem64 (Method);
    compress_all_at_once = save_once;
    return (int) mymin ((uint64)(1024*mb - 1), mymax (8ull * mb, tmem));
#endif
  }
  return COMPRESSION_METHOD::doit (what, param, data, callback);
}

int _4x4_METHOD::decompress (CALLBACK_FUNC *callback, void *auxdata)
{
  int save_once = compress_all_at_once;
  compress_all_at_once = 1;
  _4x4MTCompressor d (1, this, callback, auxdata);
  int rc = (d.BlockSize <= 0) ? FREEARC_ERRCODE_INVALID_COMPRESSOR : d.run();
  compress_all_at_once = save_once;
  return rc;
}

#ifndef FREEARC_DECOMPRESS_ONLY

int _4x4_METHOD::compress (CALLBACK_FUNC *callback, void *auxdata)
{
  int save_once = compress_all_at_once;
  compress_all_at_once = 1;
  _4x4MTCompressor c (0, this, callback, auxdata);
  int rc = (c.BlockSize <= 0) ? FREEARC_ERRCODE_INVALID_COMPRESSOR : c.run();
  compress_all_at_once = save_once;
  return rc;
}

uint64 _4x4_METHOD::GetCompressionMem64 (void)
{
  uint64 t = (uint64) mymax (1, GetNumThreads());
  uint64 i = (uint64) mymax (0, GetNumExtraBuffers());
  uint64 slots = t + i;
  uint64 bs = (uint64) _4x4_effective_block (this);
  int save_once = compress_all_at_once;
  int save_w = compress_4x4_workers;
  compress_all_at_once = 1;
  compress_4x4_workers = (int)t;
  uint64 tmem = ::GetCompressionMem64 (Method);
  compress_4x4_workers = save_w;
  compress_all_at_once = save_once;
  uint64 imem = 2ull * (_4x4_HEADER_SIZE + _4x4_max_out (bs));
  return slots * (tmem + imem);
}

MemSize _4x4_METHOD::GetCompressionMem (void)
{
  return clamp_mem32 (GetCompressionMem64());
}

MemSize _4x4_METHOD::GetDictionary (void)
{
  return ::GetDictionary (Method);
}

void _4x4_METHOD::SetCompressionMem (MemSize mem)
{
  SetCompressionMem64 ((uint64)mem);
}

void _4x4_METHOD::SetCompressionMem64 (uint64 mem)
{
  if (mem == 0) return;
  uint64 need = GetCompressionMem64();
  if (mem >= need) return;
  int t = mymax (1, GetNumThreads());
  uint64 bs = (uint64) _4x4_effective_block (this);
  int save_once = compress_all_at_once;
  int save_w = compress_4x4_workers;
  compress_all_at_once = 1;
  compress_4x4_workers = t;
  uint64 per = ::GetCompressionMem64 (Method);
  compress_4x4_workers = save_w;
  compress_all_at_once = save_once;
  uint64 imem = 2ull * (_4x4_HEADER_SIZE + _4x4_max_out (bs));
  per += imem;
  if (per == 0) per = 1;
  uint64 max_nt64 = mem / per;
  int nt = (max_nt64 >= (uint64)t) ? t : mymax (1, (int)max_nt64);
  NumThreads = nt;
  NumExtraBuffers = 0;
}

void _4x4_METHOD::SetDecompressionMem (MemSize mem)
{
  if (mem == 0) return;
  uint64 need = GetDecompressionMem64();
  if ((uint64)mem >= need) return;
  int t = mymax (1, GetNumThreads());
  uint64 bs = (uint64) _4x4_effective_block (this);
  int save_once = compress_all_at_once;
  compress_all_at_once = 1;
  uint64 inner_decomp = ::GetDecompressionMem64 (Method);
  compress_all_at_once = save_once;
  uint64 imem = 2ull * (_4x4_HEADER_SIZE + _4x4_max_out (bs));
  uint64 per = inner_decomp + imem;
  if (per == 0) per = 1;
  int max_nt = (int) ((uint64)mem / per);
  int nt = mymin (t, mymax (1, max_nt));
  if (nt < t) NumThreads = nt;
  int cur_extra = mymax (0, GetNumExtraBuffers());
  uint64 used = (uint64)nt * per;
  uint64 rem = ((uint64)mem > used) ? ((uint64)mem - used) : 0;
  uint64 avail_extra = imem > 0 ? (rem / imem) : (uint64)cur_extra;
  int ni = (avail_extra < (uint64)cur_extra) ? (int)avail_extra : cur_extra;
  if (ni != cur_extra || NumExtraBuffers >= 0) NumExtraBuffers = ni;
}

void _4x4_METHOD::SetDictionary (MemSize dict)
{
  if (dict > 0)
    ::SetDictionary (Method, dict, Method);
}

void _4x4_METHOD::ShowCompressionMethod (char *buf)
{
  _4x4_METHOD defaults;
  char ThreadsStr[100], ExtraBuffersStr[100], BlockSizeStr[100], PercentsStr[100];
  char MethodBuf[MAX_METHOD_STRLEN];
  if (::CanonizeCompressionMethod (Method, MethodBuf) != FREEARC_OK)
    strncopy (MethodBuf, Method, sizeof (MethodBuf));
  sprintf (ThreadsStr, ":t%d", NumThreads);
  sprintf (ExtraBuffersStr, ":i%d", NumExtraBuffers);
  sprintf (PercentsStr, ":r%lg", MinOrder0Percents);
  showMem (BlockSize, BlockSizeStr);
  snprintf (buf, MAX_METHOD_STRLEN, "4x4%s%s%s%s%s:%s",
            NumThreads != defaults.NumThreads ? ThreadsStr : "",
            NumExtraBuffers != defaults.NumExtraBuffers ? ExtraBuffersStr : "",
            BlockSize ? ":b" : "",
            BlockSize ? BlockSizeStr : "",
            MinOrder0Percents != defaults.MinOrder0Percents ? PercentsStr : "",
            MethodBuf);
}

#endif

uint64 _4x4_METHOD::GetDecompressionMem64 (void)
{
  uint64 t = (uint64) ((decompress_block_threads > 0)
                        ? ((NumThreads == 1) ? 1 : decompress_block_threads)
                        : mymax (1, GetNumThreads()));
  uint64 i = (uint64) mymax (0, (decompress_block_threads > 0)
                        ? mymin (GetNumExtraBuffers(), (int)t)
                        : GetNumExtraBuffers());
  uint64 bs = BlockSize ? (uint64)BlockSize : 8ull * mb;
  int save_once = compress_all_at_once;
  compress_all_at_once = 1;
  uint64 tmem = ::GetDecompressionMem64 (Method);
#ifndef FREEARC_DECOMPRESS_ONLY
  if (!BlockSize) bs = (uint64) _4x4_effective_block (this);
#else
  if (!BlockSize) bs = mymin ((uint64)(1024ull * mb - 1), mymax (8ull * mb, tmem));
#endif
  compress_all_at_once = save_once;
  uint64 imem = 2ull * (_4x4_HEADER_SIZE + _4x4_max_out (bs));
  return t * (tmem + imem) + i * imem;
}

MemSize _4x4_METHOD::GetDecompressionMem (void)
{
  return clamp_mem32 (GetDecompressionMem64());
}

COMPRESSION_METHOD* parse_4x4 (char** parameters)
{
  if (strcmp (parameters[0], "4x4") == 0) {
    _4x4_METHOD *p = new _4x4_METHOD;
    int error = 0;

    while (!error && *++parameters) {
      char *param = *parameters;
      if (!(isdigit ((unsigned char) param[0]) || (param[0] != '\0' && isdigit ((unsigned char) param[1])))) {
        join_params (parameters, p->Method, sizeof (p->Method));
        COMPRESSION_METHOD *cmethod = ParseCompressionMethod (p->Method);
        error = (cmethod == NULL);
        delete cmethod;
        break;
      }

      if (strlen (param) == 1) {
      } else switch (*param) {
        case 'b': p->BlockSize         = parseMem (param+1, &error); continue;
        case 't': p->NumThreads        = (int) parseInt (param+1, &error); continue;
        case 'i': p->NumExtraBuffers   = (int) parseInt (param+1, &error); continue;
        case 'r': p->MinOrder0Percents = parseDouble (param+1, &error); continue;
      }

      int n = (int) parseInt (param, &error);
      if (!error) p->NumThreads = n;
      else        error = 0, p->BlockSize = parseMem (param, &error);
    }
    if (error || (p->BlockSize != 0 && p->BlockSize < 1024u) || p->BlockSize > (MemSize)(INT_MAX - _4x4_HEADER_SIZE - 16*kb)) { delete p; return NULL; }
    return p;
  }
  return NULL;
}

static int _4x4_x = AddCompressionMethod (parse_4x4);
