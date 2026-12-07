#include "../Compression.h"
#include "libGRZip.h"

// Decompression memory of one thread: 3 block-sized buffers (compressed input,
// decompressed output, LZP scratch) + the inverse-BWT work tables, i.e. the LF table
// (4 bytes/byte) and the unrolled table (8 bytes/byte) which live at the same time
// while the second one is built = 15 bytes per block byte, plus room for
// LZP_MaxMatchLen in each buffer. If the unrolled table cannot be allocated the
// decoder falls back to the one-step loop (4 bytes/byte) and needs less.
#define GRZ_DEC_Scale  15
#define GRZ_DEC_Slack  (128*1024)

int __cdecl grzip_compress   (int Method,
                      int BlockSize,
                      int EnableLZP,
                      int MinMatchLen,
                      int HashSizeLog,
                      int AlternativeBWTSort,
                      int AdaptiveBlockSize,
                      int DeltaFilter,
                      CALLBACK_FUNC *callback,
                      void *auxdata);

int __cdecl grzip_decompress (CALLBACK_FUNC *callback,
                      void *auxdata);


#ifdef __cplusplus

// Реализация стандартного интерфейса методов сжатия COMPRESSION_METHOD
class GRZIP_METHOD : public COMPRESSION_METHOD
{
public:
  // Параметры этого метода сжатия
  MemSize BlockSize;        // Размер блока данных, обрабатываемых совместно
  int     Method;
  int     EnableLZP;
  int     MinMatchLen;
  int     HashSizeLog;
  int     AlternativeBWTSort;
  int     AdaptiveBlockSize;
  int     DeltaFilter;

  // Конструктор, присваивающий параметрам метода сжатия значения по умолчанию
  GRZIP_METHOD();

  // Функции распаковки и упаковки
  virtual int decompress (CALLBACK_FUNC *callback, void *auxdata);
#ifndef FREEARC_DECOMPRESS_ONLY
  virtual int compress   (CALLBACK_FUNC *callback, void *auxdata);

  // Записать в buf[MAX_METHOD_STRLEN] строку, описывающую метод сжатия и его параметры (функция, обратная к parse_GRZIP)
  virtual void ShowCompressionMethod (char *buf);

  // Получить/установить объём памяти, используемой при упаковке/распаковке, размер словаря или размер блока
  virtual uint64  GetCompressionMem64   (void)         {return (uint64)BlockSize*9ull*(uint64)(compress_all_at_once ? 1 : mymax(1, GetCompressionThreads()));}
  virtual MemSize GetCompressionMem     (void)         {return clamp_mem32(GetCompressionMem64());}
  virtual MemSize GetDictionary         (void)         {return BlockSize;}
  virtual MemSize GetBlockSize          (void)         {return BlockSize;}
  virtual void    SetCompressionMem     (MemSize mem)  {SetBlockSize (mem/9/mymax(1, compress_all_at_once ? 1 : GetCompressionThreads()));}
  // Mirrors GetDecompressionMem: 15*BlockSize per thread (see the note there)
  virtual void    SetDecompressionMem   (MemSize mem)  {MemSize PerThread = mem/mymax(1, compress_all_at_once ? 1 : GetCompressionThreads());
                                                        SetBlockSize (PerThread > GRZ_DEC_Slack? (PerThread-GRZ_DEC_Slack)/GRZ_DEC_Scale : 1);}
  virtual void    SetDictionary         (MemSize dict) {SetBlockSize (dict);}
  virtual void    SetBlockSize          (MemSize bs);
#endif
  // Peak decompression memory of one thread, in bytes:
  //   InBuf + OutBuf + LZPBuffer = 3*BlockSize (plus LZP_MaxMatchLen each)
  //   inverse-BWT work tables   = 4*Size (LF) + 8*Size (unrolled) = 12*BlockSize,
  //                               both live at the same time while the unrolled
  //                               table is built; if it cannot be allocated the
  //                               decoder falls back to the one-step loop.
  virtual int     doit (char *what, int param, void *data, CALLBACK_FUNC *callback);
  virtual uint64  GetDecompressionMem64 (void)         {int t = compress_all_at_once ? 1
                                                                  : (decompress_block_threads > 0 ? decompress_block_threads : mymax(1, GetCompressionThreads()));
                                                        return ((uint64)BlockSize*GRZ_DEC_Scale + GRZ_DEC_Slack)*(uint64)t;}
  virtual MemSize GetDecompressionMem   (void)         {return clamp_mem32(GetDecompressionMem64());}
};

// Разборщик строки метода сжатия GRZIP
COMPRESSION_METHOD* parse_GRZIP (char** parameters);

#endif  // __cplusplus
