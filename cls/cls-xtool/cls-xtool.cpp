// cls-xtool.cpp - FreeArc CLS v0.10 native port of xtool + xtool-plugins.
#include <climits>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

#include "xtool_base.hpp"
#include "xtool_engine.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

namespace xtool {

std::string cls_module_dir() {
#ifdef _WIN32
  static const int kModuleAnchor = 0;
  HMODULE hm = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          (LPCWSTR)&kModuleAnchor, &hm) ||
      !hm)
    return ".";
  wchar_t buf[4096];
  DWORD n = GetModuleFileNameW(hm, buf, 4096);
  if (n == 0 || n >= 4096) return ".";
  return path_dirname(wide_to_utf8(buf));
#else
  Dl_info info;
  if (dladdr((void*)&cls_module_dir, &info) && info.dli_fname)
    return path_dirname(std::string(info.dli_fname));
  return ".";
#endif
}

} // namespace xtool

namespace {

int handle_compress(CLS_CALLBACK* callback, void* instance) {
  char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
  int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
  param_str[CLS_MAX_PARAMSTR_SIZE - 1] = 0;
  try {
    xtool::Prepared prep;
    rc = xtool::engine_prepare(param_str, prep);
    if (rc != CLS_OK) return rc;
    xtool::engine_compress(prep, callback, instance);
    return CLS_OK;
  } catch (const xtool::Error& e) {
    return e.code;
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}

int handle_decompress(CLS_CALLBACK* callback, void* instance) {
  char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
  int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
  if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
  param_str[CLS_MAX_PARAMSTR_SIZE - 1] = 0;
  try {
    xtool::Prepared prep;
    rc = xtool::engine_prepare(param_str, prep, true);
    if (rc != CLS_OK) return rc;
    xtool::engine_decompress(prep, callback, instance);
    return CLS_OK;
  } catch (const xtool::Error& e) {
    return e.code;
  } catch (const std::bad_alloc&) {
    return CLS_ERROR_NOT_ENOUGH_MEMORY;
  } catch (...) {
    return CLS_ERROR_GENERAL;
  }
}

} // namespace

extern "C" CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void* instance) {
  if (op != CLS_DONE && !callback) return CLS_ERROR_GENERAL;
  switch (op) {
    case CLS_INIT:
      callback(instance, CLS_ID, (void*)"cls.xtool.10", 0);
      callback(instance, CLS_VERSION, (void*)"1.0.0", 0);
      (void)callback(instance, CLS_DESC, (void *)"XTool-style stream precompressor (zlib/lz4/zstd)", 0);
      (void)callback(instance, CLS_HELP, (void *)"Usage: -mxtool[:m=codecs][:d=N][:b=SZ][:c=SZ][:s=SZ][:t=N][:dd=0|1][:oodle=path]", 0);
      callback(instance, CLS_THREAD_SAFE, nullptr, 1);
      return CLS_OK;
    case CLS_DONE:
    case CLS_FLUSH:
      return CLS_OK;
    case CLS_PREPARE_METHOD: {
      char param_str[CLS_MAX_PARAMSTR_SIZE] = "";
      int rc = callback(instance, CLS_GET_PARAMSTR, param_str, sizeof(param_str));
      if (rc < 0 && rc != CLS_ERROR_NOT_IMPLEMENTED) return rc;
      param_str[CLS_MAX_PARAMSTR_SIZE - 1] = 0;
      try {
        xtool::Prepared prep;
        /* Keep for_decompress=true in CLS_PREPARE_METHOD because the host invokes it
         * for both compress and extract without distinguishing them, and extract may
         * run without external ini=/db= files. handle_compress still validates strictly. */
        int pr = xtool::engine_prepare(param_str, prep, true);
        if (pr != CLS_OK) return pr;
        uint64_t bs = prep.opt.chunk_size;
        uint64_t mem = bs * 4ULL + (64ULL << 20);
        if (mem > (uint64_t)INT_MAX) mem = (uint64_t)INT_MAX;
        uint64_t dmem = bs * 3ULL + (64ULL << 20);
        if (dmem > (uint64_t)INT_MAX) dmem = (uint64_t)INT_MAX;
        callback(instance, CLS_MEMORY, nullptr, (int)mem);
        callback(instance, CLS_DECOMPRESSION_MEMORY, nullptr, (int)dmem);
        callback(instance, CLS_EXPAND_DATA, nullptr, 1);
        return CLS_OK;
      } catch (const std::bad_alloc&) {
        return CLS_ERROR_NOT_ENOUGH_MEMORY;
      } catch (...) {
        return CLS_ERROR_GENERAL;
      }
    }
    case CLS_COMPRESS:
      return handle_compress(callback, instance);
    case CLS_DECOMPRESS:
      return handle_decompress(callback, instance);
    default:
      return CLS_ERROR_NOT_IMPLEMENTED;
  }
}
