// cls-xtool - binary ABI shared by the host and external _PrecompFuncs plugins.
// Matches PrecompUtils.pas (host _PrecompFuncs, 43 callbacks + Reserved[0..84])
// and PrecompDLL.pas (plugin-facing packed LStrInfo1/2/3 with Option: Word).
#pragma once
#include <cstdint>
#include <cstddef>

#ifdef _WIN32
using XChar = char16_t;
#define XT_CALL __cdecl
#else
using XChar = char;
#define XT_CALL
#endif

constexpr int XPRECOMP_FCOUNT = 128;

#pragma pack(push, 1)
struct LStrInfo1 {
  int64_t Position;
  int32_t OldSize;
  int32_t NewSize;
  int32_t Resource;
  uint16_t Option;
};
struct LStrInfo2 {
  int32_t OldSize;
  int32_t NewSize;
  int32_t Resource;
  uint16_t Option;
};
struct LStrInfo3 {
  int32_t OldSize;
  int32_t NewSize;
  int32_t ExtSize;
  int32_t Resource;
  uint16_t Option;
};
struct XDepthInfo {
  char Codec[32];
  int32_t OldSize;
  int32_t NewSize;
};
// Host-side _StrInfo1/2/3 (PrecompUtils.pas) for reference/compatibility tests.
struct HostStrInfo1 {
  int64_t Position;
  int32_t OldSize;
  int32_t NewSize;
  int32_t Resource;
  int32_t Status;
  int32_t Option;
};
struct HostStrInfo2 {
  int32_t OldSize;
  int32_t NewSize;
  int32_t Resource;
  int32_t Status;
  int32_t Option;
};
struct HostStrInfo3 {
  int32_t OldSize;
  int32_t NewSize;
  int32_t ExtSize;
  int32_t Resource;
  int32_t Option;
};
#pragma pack(pop)

struct XPrecompStr {
  XChar data[256];
};

using XHandle = uintptr_t;

struct XPrecompFuncs {
  void* (XT_CALL* Allocator)(int Index, int Size);
  XPrecompStr (XT_CALL* GetCodec)(const XChar* Cmd, int Index, bool Param);
  XPrecompStr (XT_CALL* GetParam)(const XChar* Cmd, int Index, const XChar* Param);
  void (XT_CALL* AddDepthStream)(int Instance, int64_t Position, int OldSize, int NewSize,
                                 const XChar* Codec, int Option, int Resource);
  int (XT_CALL* Compress)(const XChar* Codec, void* InBuff, int InSize, void* OutBuff,
                          int OutSize, void* DictBuff, int DictSize);
  int (XT_CALL* Decompress)(const XChar* Codec, void* InBuff, int InSize, void* OutBuff,
                            int OutSize, void* DictBuff, int DictSize);
  bool (XT_CALL* Encrypt)(const XChar* Codec, void* InBuff, int InSize, void* KeyBuff,
                          int KeySize);
  bool (XT_CALL* Decrypt)(const XChar* Codec, void* InBuff, int InSize, void* KeyBuff,
                          int KeySize);
  bool (XT_CALL* Hash)(const XChar* Codec, void* InBuff, int InSize, void* HashBuff,
                       int HashSize);
  int (XT_CALL* EncodePatch)(void* OldBuff, int OldSize, void* NewBuff, int NewSize,
                             void* PatchBuff, int PatchSize);
  int (XT_CALL* DecodePatch)(void* PatchBuff, int PatchSize, void* OldBuff, int OldSize,
                             void* NewBuff, int NewSize);
  int (XT_CALL* AddResource)(const XChar* FileName);
  bool (XT_CALL* GetResource)(int ID, void* Data, int* Size);
  bool (XT_CALL* SearchBinary)(void* SrcMem, intptr_t SrcPos, intptr_t SrcSize, void* SearchMem,
                               intptr_t SearchSize, intptr_t* ResultPos);
  void (XT_CALL* SwapBinary)(void* Source, void* Dest, intptr_t Size);
  int8_t (XT_CALL* Swap16)(int8_t Value);
  int32_t (XT_CALL* Swap32)(int32_t Value);
  int64_t (XT_CALL* Swap64)(int64_t Value);
  XHandle (XT_CALL* FileOpen)(const XChar* FileName, bool Create);
  void (XT_CALL* FileClose)(XHandle Handle);
  int64_t (XT_CALL* FileSeek)(XHandle Handle, int64_t Offset, int Origin);
  int64_t (XT_CALL* FileSize)(XHandle Handle);
  int (XT_CALL* FileRead)(XHandle Handle, void* Buffer, int Count);
  int (XT_CALL* FileWrite)(XHandle Handle, void* Buffer, int Count);
  XPrecompStr (XT_CALL* IniRead)(const XChar* Section, const XChar* Key, const XChar* Default,
                                 const XChar* FileName);
  void (XT_CALL* IniWrite)(const XChar* Section, const XChar* Key, const XChar* Value,
                           const XChar* FileName);
  bool (XT_CALL* Exec)(const XChar* Executable, const XChar* CommandLine, const XChar* WorkDir);
  bool (XT_CALL* ExecStdin)(const XChar* Executable, const XChar* CommandLine, const XChar* WorkDir,
                            void* InBuff, int InSize);
  bool (XT_CALL* ExecStdout)(int Instance, const XChar* Executable, const XChar* CommandLine,
                             const XChar* WorkDir, void* Output);
  bool (XT_CALL* ExecStdio)(int Instance, const XChar* Executable, const XChar* CommandLine,
                            const XChar* WorkDir, void* InBuff, int InSize, void* Output);
  bool (XT_CALL* ExecStdioSync)(int Instance, const XChar* Executable, const XChar* CommandLine,
                                const XChar* WorkDir, void* InBuff, int InSize, void* Output);
  XPrecompStr (XT_CALL* GetDepthCodec)(const XChar* Cmd);
  int (XT_CALL* ReadFuture)(int Index, intptr_t Position, void* Buffer, int Count);
  void (XT_CALL* LogScan1)(const XChar* Codec, int64_t Position, int InSize, int OutSize);
  void (XT_CALL* LogScan2)(const XChar* Codec, int InSize, int OutSize);
  void (XT_CALL* LogProcess)(const XChar* Codec, const XChar* Method, int Size1, int Size2,
                             int Size3, bool Status);
  void (XT_CALL* LogRestore)(const XChar* Codec, const XChar* Method, int Size1, int Size2,
                             int Size3, bool Status);
  void (XT_CALL* LogPatch1)(int OldSize, int NewSize, int PatchSize, bool Status);
  void (XT_CALL* LogPatch2)(int OldSize, int NewSize, int PatchSize, bool Status);
  bool (XT_CALL* AcceptPatch)(int OldSize, int NewSize, int PatchSize);
  void (XT_CALL* Transfer)(int Instance, const XChar* Codec);
  void* (XT_CALL* Storage)(int Instance, int* Size);
  int (XT_CALL* AddResourceEx)(void* Data, int Size);
  void* Reserved[XPRECOMP_FCOUNT - 43];
};

using XPrecompOutput = void (XT_CALL*)(int Instance, const void* Buffer, int Size);
using XPrecompAdd = void (XT_CALL*)(int Instance, LStrInfo1* Info, const XChar* Codec,
                                    const void* Reserved);
using XPrecompInitFn = bool (XT_CALL*)(const XChar* Command, int Count, XPrecompFuncs* Funcs);
using XPrecompFreeFn = void (XT_CALL*)(XPrecompFuncs* Funcs);
using XPrecompCodecFn = const XChar* (XT_CALL*)(int Index);
using XPrecompScan1Fn = void (XT_CALL*)(int Instance, const void* Input, intptr_t Size,
                                        intptr_t SizeEx, XPrecompOutput Output, XPrecompAdd Add,
                                        XPrecompFuncs* Funcs);
using XPrecompScan2Fn = bool (XT_CALL*)(int Instance, const void* Input, intptr_t Size,
                                        LStrInfo2* StreamInfo, XPrecompOutput Output,
                                        XPrecompFuncs* Funcs);
using XPrecompProcessFn = bool (XT_CALL*)(int Instance, const void* OldInput, const void* NewInput,
                                          LStrInfo2* StreamInfo, XPrecompOutput Output,
                                          XPrecompFuncs* Funcs);
using XPrecompRestoreFn = bool (XT_CALL*)(int Instance, const void* Input, const void* InputExt,
                                          LStrInfo3 StreamInfo, XPrecompOutput Output,
                                          XPrecompFuncs* Funcs);

#ifdef _WIN32
#define XT_PLUGIN_EXPORT extern "C" __declspec(dllexport)
#else
#define XT_PLUGIN_EXPORT extern "C" __attribute__((visibility("default")))
#endif
