#ifndef FREEARC_C_CLS_H
#define FREEARC_C_CLS_H

#include "../Compression.h"

#ifdef __cplusplus
extern "C" {
#endif

void SetClsSearchDirs(const char *ini_dir, const char *exe_dir);
void SetClsExplicitDir(const char *dir);
int  RefreshClsCompressors(void);
void CleanupClsCompressors(void);
void UnwindClsThreadState(void);
int  GetClsStreamMode(const char *method_name);
int  GetClsPluginPath(const char *method_name, char *buf, int cap);
int  ProbeClsPlugin(const char *method_name, const void *buf, int len);
int  ListClsPlugins(void);
int  ShowClsPluginInfo(const char *method_name);

#ifdef __cplusplus
}

struct ClsPluginInfo;

class CLS_METHOD : public COMPRESSION_METHOD {
public:
  const ClsPluginInfo *plugin;
  char name[128];
  char params[MAX_METHOD_STRLEN];
  MemSize cmem;
  MemSize dmem;
  MemSize dict;
  MemSize block_size;
  int threads_x100;
  int decomp_ver;
  int expand_data;
  bool prepared;

  CLS_METHOD(const ClsPluginInfo *plug, const char *method_name,
             const char *method_params);
  virtual ~CLS_METHOD();

  int prepare_method(void);

  virtual int doit(char *what, int param, void *data, CALLBACK_FUNC *cb);
  virtual int decompress(CALLBACK_FUNC *cb, void *data);
#ifndef FREEARC_DECOMPRESS_ONLY
  virtual int compress(CALLBACK_FUNC *cb, void *data);
  virtual void ShowCompressionMethod(char *buf);
  virtual MemSize GetCompressionMem(void);
  virtual MemSize GetDictionary(void) { return dict; }
  virtual MemSize GetBlockSize(void) { return block_size; }
  virtual void SetCompressionMem(MemSize mem);
  virtual void SetDecompressionMem(MemSize mem);
  virtual void SetDictionary(MemSize d) { dict = d; }
  virtual void SetBlockSize(MemSize bs) { block_size = bs; }
#endif
  virtual MemSize GetDecompressionMem(void);
};

COMPRESSION_METHOD *parse_CLS_dispatch(char **parameters);

#endif // __cplusplus

#endif // FREEARC_C_CLS_H
