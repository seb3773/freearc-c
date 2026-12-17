# cls-kanzi (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **Kanzi** (**kanzi-cpp v2.6.0**, Apache License 2.0 by Frederic Langlet) CLS plugin for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

- **Windows x64**: `cls-kanzi.dll` (zero external runtime DLLs)
- **Linux x86_64 & ARM64**: `cls-kanzi.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (single-threaded per stream via `-DCONCURRENCY_DISABLED`, parallelizable by FreeArc chunking e.g. `-m4x4`)
- **Self-describing `"KANZ"` v7 stream**: extraction works automatically without repeating compression flags (`l=`, `t=`, `e=`, `b=`)
- **Not legacy-compatible**: uses kanzi-cpp v2.6.0 `"KANZ"` format (incompatible with old 32-bit Windows `cls-kanzi` builds based on Kanzi 1.x)

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-kanzi.so`
- `cls/build/win64/cls-kanzi.dll`
- `cls/build/linux-arm64/cls-kanzi.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `l=` / `<n>` | `0`–`9` | `6` | Preset level (`0` store, `1`–`4` LZX/ROLZ fast, `5` BWT+ANS0, `6` BWT+FPAQ, `7` BWT+CM, `8` EXE+TPAQ ~240 MiB RAM, `9` EXE+TPAQX ~820 MiB RAM) |
| `b=` | `1k`–`512m` | `16m` | Block size (aligned down to multiple of 16 bytes, min `1024`) |
| `t=` | transform chain | *(preset)* | Explicit Kanzi transform chain (`+` or `,`/`.` on FreeArc CLI, e.g. `t=EXE,TEXT,UTF,BWT,SRT,ZRLT`, `t=NONE`) |
| `e=` | entropy codec | *(preset)* | Explicit Kanzi entropy codec (`NONE`, `HUFFMAN`, `ANS0`, `ANS1`, `RANGE`, `FPAQ`, `CM`, `TPAQ`, `TPAQX`) |
| `check=` / `checksum=` | `0`, `32`, `64` | `32` | Per-block XXHash verification (`nocheck`, `xxhash32`, `xxhash64`) |
| `skip` / `noskip` | flag | `noskip` | Auto-skip blocks detected as precompressed or incompressible |

> [!IMPORTANT]
> **Symmetric high-RAM caveat on levels 8 and 9**: `TPAQ` (`l=8`) requires **~230–265 MiB** and `TPAQX` (`l=9`) requires **~810–850 MiB** (and **> 1 GiB** if `b > 16m`) **per active thread for both compression AND decompression**. Always account for RAM when combining `kanzi:8` / `kanzi:9` with `-m4x4`.

## Usage Examples

Place `cls-kanzi.so` (Linux) or `cls-kanzi.dll` (Windows x64) beside `arc` / `unarc` / `unarc.dll` (or in your `arc.ini` directory):

```bash
# Default level 6 (BWT + SRT + FPAQ, fast decompression, ~31-87 MiB RAM)
arc a -mkanzi archive.arc folder/

# High-ratio TPAQ level 8 (beats zpaq:4 on text, XML, and x86/ARM64 executables)
arc a -msrep+kanzi:8 archive.arc folder/

# Custom transform + entropy pipeline (use ',' or '.' so FreeArc does not split on '+')
arc a -mkanzi:t=EXE,BWT,SRT,ZRLT:e=CM:b=32m archive.arc folder/

# Extract (cls-kanzi beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.
