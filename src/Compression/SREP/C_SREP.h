#ifndef FREEARC_C_SREP_H
#define FREEARC_C_SREP_H

#include "../Compression.h"

#ifdef __cplusplus
extern "C" {
#endif

COMPRESSION_METHOD *parse_SREP(char **parameters);

#ifdef __cplusplus
}
#endif

#ifdef __cplusplus

class SREP_METHOD : public COMPRESSION_METHOD {
public:
  char MethodStr[MAX_METHOD_STRLEN];
  uint64 HintedMem;
#ifndef FREEARC_DECOMPRESS_ONLY
  uint64 DictSize;
  uint64 CompMemLimit;
#endif
  uint64 DecompMemLimit;

  SREP_METHOD();

  virtual int decompress(CALLBACK_FUNC *callback, void *auxdata);
#ifndef FREEARC_DECOMPRESS_ONLY
  virtual int compress(CALLBACK_FUNC *callback, void *auxdata);
  virtual void ShowCompressionMethod(char *buf);

  virtual MemSize GetCompressionMem(void) {
    return clamp_mem32(GetCompressionMem64());
  }
  virtual uint64 GetCompressionMem64(void);
  virtual MemSize GetDictionary(void) { return clamp_mem32(DictSize); }
  virtual MemSize GetBlockSize(void) { return 0; }
  virtual void SetCompressionMem(MemSize mem);
  virtual void SetCompressionMem64(uint64 mem);
  virtual void SetDecompressionMem(MemSize mem) { DecompMemLimit = mem; }
  virtual void SetDictionary(MemSize dict) { DictSize = dict; }
  virtual void SetBlockSize(MemSize bs) { (void)bs; }
#endif
  virtual MemSize GetDecompressionMem(void) {
    return clamp_mem32(GetDecompressionMem64());
  }
  virtual uint64 GetDecompressionMem64(void);
};

#endif // __cplusplus
#endif // FREEARC_C_SREP_H

