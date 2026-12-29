# cls-zlib (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **zlib** streaming CLS plugin for **FreeArc-c** (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), built on **zlib-turbo v1.2.3** (based on **zlib v1.4**, zlib License, byte-identical output on levels `0..9`, compiled with `-DNO_TURBO_OPT`).

- **Windows x64**: `cls-zlib.dll` (zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-zlib.so` (zero external `.so` dependencies)
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (zero mutable global state; runs natively in parallel inside `-m4x4` / `-mtN`)

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-zlib.so`
- `cls/build/win64/cls-zlib.dll`
- `cls/build/linux-arm64/cls-zlib.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `l=` | `0`–`9` *(or bare `0`–`9` / `l9`)* | `6` | Compression level (`0` = store, `9` = maximum) |
| `m=` | `1`–`9` *(or `mem=` / `m9`)* | `8` | Memory level (1 = min RAM, 9 = max speed/ratio) |
| `w=` | `8`–`15` *(or `w15`)* | `15` | Deflate window bits (`2^w` bytes, `32 KiB` at `w=15`) |
| `s=` | `default`, `filtered`, `huffman`, `rle`, `fixed` | `default` | Optional zlib compression strategy (`strategy=...` alias) |

## Usage Examples

Place `cls-zlib.so` (Linux) or `cls-zlib.dll` (Windows x64) next to `arc` / `unarc` / `unarc.dll` (or in your `arc.ini` directory):

```bash
# Default zlib streaming (level 6, mem 8, window 15) — no arc.ini required
arc a -mzlib archive.arc folder/

# Classic maximum zlib preset (Windows / Linux)
arc a -s -r -mzlib:l=9:m=9:w=15 data.arc packeddata/

# Fast zlib + 4x4 multi-threaded or REP pipeline
arc a -mt4 -m4x4:zlib:l=6 archive.arc folder/
arc a -mrep:512m+zlib:l=9:m=9:w=15 archive.arc folder/

# Extract cleanly (cls-zlib beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

