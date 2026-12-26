# cls-uharc (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **UHARC 0.6b** ([`seb3773/uharc`](https://github.com/seb3773/uharc), pure C99 reimplementation, MIT License — based on original UHARC concepts by Uwe Herklotz and `roytam1`'s `unuharc_recon`) CLS plugin for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

Uses a bounded-memory chunked framing format (`UHAC`) with per-chunk CRC-32 verification and automatic uncompressed fallback (`UHAC_FLAG_STORED`), supporting **ALZ** (`m1`/`m2`/`m3`), **PPM-II** (`mx`), **LZP** (`mz`), **RLE** (`mr`), and **LZ78** (`mw`), plus UHARC's x86/PE/ELF (`exe+`) and BMP/WAV/VOC multimedia (`mm+`) pre-filters.

- **Windows x64**: `cls-uharc.dll` (self-contained, pure C99, zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-uharc.so`
- **No temporary files, no 32-bit `UHARC.EXE` wrapper**
- **Serialization**: Reports `CLS_THREAD_SAFE = 0` so `C_CLS.cpp` safely serializes concurrent worker calls around UHARC's internal codec state (~4.5 MiB of one-time static tables retained for process lifetime).

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-uharc.so`
- `cls/build/win64/cls-uharc.dll`
- `cls/build/linux-arm64/cls-uharc.so`

## Parameters

`uharc[:m=<mode>][:b=<chunk>][:md=<dict>][:exe+|-][:mm+|-]`

| Parameter | Default | Description |
|---|---|---|
| `m=` / `<mode>` | `m3` | `m1`/`fast` (ALZ Fast), `m2`/`normal` (ALZ Normal), `m3`/`best` (ALZ Best), `mx`/`ppm` (PPM-II), `mz`/`lzp` (LZP), `mr`/`rle`, `mw`/`lz78` |
| `b=` | `4m` | Chunk buffer size in `[64k, 32m]` (suffixless `1..32` = MiB) |
| `md=` / `d=` | `4096` (or auto up to `b=` if larger) | Dictionary cap in KiB `[1..32768]` (or `4m`, `16m`, `32m`) |
| `exe+` / `exe-` | `exe+` | Enable/disable UHARC x86/PE/ELF executable filter per chunk |
| `mm+` / `mm-` (`nomm`) | `mm+` | Enable/disable UHARC BMP/WAV/VOC multimedia delta filter per chunk |

*(Aliases: `alz1`/`1` = `m1`, `alz2`/`2` = `m2`, `alz`/`alz3`/`3` = `m3`, `max` = `mx`, `exe`/`exe=1`/`exe1` = `exe+`, `noexe`/`exe=0`/`exe0` = `exe-`, `mm`/`mm=1`/`mm1` = `mm+`, `mm=0`/`mm0` = `mm-`, `filter`/`filter+` = both on, `nofilter`/`filter-` = both off.)*

## Usage

```bash
# Default ALZ Best (4 MiB chunks/dict)
arc a -muharc out.arc payload/

# Deep ALZ Best (16 MiB chunks & dictionary) or PPM-II
arc a -muharc:m=m3:b=16m:md=16m out.arc payload/
arc a -muharc:m=mx:b=8m out.arc text_or_mixed/

# Combine with FreeArc rep / srep
arc a -msrep+uharc:m=m3:b=16m:md=16m out.arc payload/

# Extract / verify
unarc t out.arc
unarc x -dpout/ out.arc
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

