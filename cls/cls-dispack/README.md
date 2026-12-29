# cls-dispack (64-bit CLS v0.11 — Windows x64 & Linux)

Native in-process **x86 / x86-64 machine-code precompressor** for **FreeArc-c** (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

Pure-C99 port (zero external dependencies, MIT License) of **[YadeWira/PArc](https://github.com/YadeWira/PArc)**'s clean-room `dispack` filter (`src/parc_dispack.pas` + `src/parc_dispack_walk.inc`, commit `9f160f2393a471d3db187a4eac681965717f49ce`).

- **Not wire-compatible with legacy closed-source `dispack070` streams**: uses its own hardened **`DSP1` v1** container (dual IEEE CRC-32, `REC_RAW` fallback for non-code blocks, incremental 256 KiB payload reader, trailing-data rejection).
- **Executable discovery**: automatically scans **PE32 / PE64** (i386 / AMD64, skipping .NET) and **ELF32 / ELF64** (i386 / x86-64) headers with 64 KiB cross-block look-ahead, plus a 4 KiB near-call (`E8`) density heuristic outside recognized binaries.
- **8-stream split**: `OP`, `D32`, `ADDR` (big-endian absolute / RIP-relative), `I16`, `I32`, `CALL` (BE absolute), `JMP` (BE absolute), and `RAW`. Exact round-trip guaranteed on any input via `0xD6` escapes.
- **Thread-safe**: `CLS_THREAD_SAFE = 1`, `CLS_STREAM_MODE = 13` (streaming, block-safe, deterministic), zero mutable globals, single exported symbol `ClsMain`.

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-dispack.so`
- `cls/build/win64/cls-dispack.dll`
- `cls/build/linux-arm64/cls-dispack.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `b=` | `64k`–`64m` *(or bare `1`–`64` MiB)* | `8m` | Streaming block size |
| `mode=` | `auto`, `32`, `64` *(or bare `auto`/`x32`/`x64`)* | `auto` | Auto PE/ELF + heuristic detection, or force raw x86/x86-64 disassembly on whole blocks |

## Usage Examples

```bash
# Automatic PE32/PE64/ELF32/ELF64 + heuristic x86/x64 filtering + LZMA
arc a -cfg- -mdispack+lzma:16m binaries.arc ./bin

# Pair with fast Zstd or 4x4 multi-threading
arc a -cfg- -mt4 -m4x4:b8m:dispack+zstd:9 binaries.arc ./bin

# Force raw 64-bit x86-64 filtering on a headerless code dump
arc a -cfg- -mdispack:mode=64+lzma dump.arc code.bin

# Extract cleanly (cls-dispack beside unarc / unarc.dll / arc.sfx)
unarc x -cfg- binaries.arc -dp./out
```

See [arc.ini](arc.ini) for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS documentation.

