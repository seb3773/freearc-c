# Free Pascal 64-Bit CLS v0.10 Plugin Template

This folder provides a ready-to-compile Free Pascal (`fpc` / Lazarus) template targeting **FreeArc-c** using the canonical ABI unit [`src/Compression/_CLS/cls.pas`](../../../src/Compression/_CLS/cls.pas).

## Quick Build

```bash
# Linux x86_64 (.so)
make

# Windows x64 (.dll) — native on Windows FPC, or cross-compiled with x86_64-win64 RTL
make win64

# Linux ARM64 (.so) — native on aarch64 FPC, or cross-compiled with aarch64-linux RTL
make arm64
```

Manual `fpc` command lines:

```bash
# Linux x86_64
fpc -Mobjfpc -Sh -O3 -Cg -CX -XX -Xs -k-z -knoexecstack -Fu../../../src/Compression/_CLS -ocls-xor.so cls-xor.lpr

# Windows x64
fpc -Twin64 -Px86_64 -Mobjfpc -Sh -O3 -CX -XX -Xs -Fu../../../src/Compression/_CLS -ocls-xor.dll cls-xor.lpr
```

## Test with FreeArc-c

Drop `cls-xor.so` (or `cls-xor.dll`) beside `arc` and `unarc`, then run:

```bash
arc a -cfg- -mxor:0x55+lzma test.arc input/
arc a -cfg- -mt4 -m4x4:b128k:xor:0x55 parallel.arc input/
unarc x -cfg- -y -dpout/ test.arc
```

## Checklist for Porting Existing Delphi / Pascal CLS Plugins to FreeArc-c

1. **Include `cls.pas` (never hardcode constants)**: Legacy snippets frequently contain wrong opcode numbers (`CLS_COMPRESS = 4`, etc.). `cls.pas` mirrors `cls.h` verbatim.
2. **Use `cint` (`ctypes`) and `cdecl`**: Keep `TClsCallback` and `ClsMain` `cdecl` across all 64-bit targets, use `PtrUInt`/`PtrInt` instead of `Integer` for pointer math, and export `ClsMain` explicitly (`exports ClsMain name 'ClsMain';`).
3. **Thread safety on Linux (`cthreads`)**: If your plugin sets `CLS_THREAD_SAFE = 1` (e.g., for `-m4x4`), `{$IFDEF UNIX} cthreads, {$ENDIF}` must be the first unit in the library `uses` clause so C++-spawned threads have valid FPC TLS/heap state. Otherwise set `CLS_THREAD_SAFE = 0` so FreeArc-c serializes calls automatically.
4. **Trap all Pascal exceptions**: Surround `ClsMain` with `try ... except` and map failures to negative CLS error codes (`CLS_ERROR_NOT_ENOUGH_MEMORY`, `CLS_ERROR_GENERAL`).
5. **Propagate negative write codes**: Never turn `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`) from `CLS_FULL_WRITE` into `CLS_ERROR_WRITE` (`-5`).
6. **Avoid `libcls-*.so` prefix on Linux**: Always pass `-ocls-<method>.so` and `-Cg -k-z -knoexecstack` to `fpc`.

