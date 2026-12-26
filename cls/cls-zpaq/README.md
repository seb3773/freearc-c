# cls-zpaq (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **ZPAQ** (**libzpaq v7.12**, public domain by Matt Mahoney) CLS plugin for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

- **Windows x64**: `cls-zpaq.dll` (imports only system DLLs `ADVAPI32.dll`, `KERNEL32.dll`, `msvcrt.dll`; x86_64 ZPAQL JIT enabled, zero MinGW runtime DLLs)
- **Linux x86_64**: `cls-zpaq.so` (ZPAQL JIT enabled)
- **Linux ARM64**: `cls-zpaq.so` (portable interpreter via `-DNOJIT`)
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (supports parallel `4x4:zpaq` chunking)
- **Strict format stability**: standard ZPAQ Level-2 streaming blocks

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-zpaq.so`
- `cls/build/win64/cls-zpaq.dll`
- `cls/build/linux-arm64/cls-zpaq.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `l=` / `<n>` | `0`–`5` | `3` | Compression level (`l=4`, `l4`, or bare `4`). `1` fast LZ77, `3` BWT+CM, `4`–`5` high-ratio CM/PAQ |
| `b=` | `0`–`8` or `<N>k`/`<N>m` | `16m` (`4`) | Max block size (`0`=1 MiB .. `8`=256 MiB, or explicit e.g. `b=4m`, `b=64m`) |
| `sha1` / `nosha1` | flag | `sha1` | Toggle per-block SHA-1 integrity verification inside the ZPAQ stream |
| `x=` / `m=` | ZPAQ method | *(from `l=`/`b=`)* | Advanced raw ZPAQL method string (e.g. `x=x4.3ci1`) |

## Usage Examples

Place `cls-zpaq.so` (Linux) or `cls-zpaq.dll` (Windows x64) next to `arc` / `unarc` / `unarc.dll` (or in your `arc.ini` directory):

```bash
# Default level 3 streaming ZPAQ (no arc.ini needed)
arc a -mzpaq archive.arc folder/

# High ratio context-mixing on text/source/mixed archives
arc a -msrep+zpaq:4 archive.arc folder/

# Multi-threaded 4x4 chunking across CPU cores
arc a -mt4 -m4x4:b8m:zpaq:3 archive.arc folder/

# Group routing via named method alias in arc.ini (zpaq_mix = $text=zpaq:4 / $code=zpaq:4 / lzma)
arc a -mzpaq_mix -cfg=cls/cls-zpaq/arc.ini archive.arc folder/

# Or direct CLI group routing without modifying arc.ini:
arc a -m '$text=zpaq:4/$code=zpaq:4/lzma' archive.arc folder/

# Extract (cls-zpaq beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

