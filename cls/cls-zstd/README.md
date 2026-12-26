# cls-zstd (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **Zstandard** (**v1.5.7**, BSD-3-Clause License, multi-threaded streaming API) CLS plugin for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

- **Windows x64**: `cls-zstd.dll` (self-contained, zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-zstd.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (legacy v0.10, `CLS_PROBE = -2`; default `t=0` inherits `-mt`)

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-zstd.so`
- `cls/build/win64/cls-zstd.dll`
- `cls/build/linux-arm64/cls-zstd.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `l=` | `1`–`22` | `3` | Compression level (`l=19`, `l19`, or bare `19`) |
| `ws=` | `10`–`30` | *(auto)* | Window log (`2^ws` bytes, e.g. `ws=27` = 128 MiB) |
| `hs=` | `6`–`30` | *(auto)* | Hash log |
| `cs=` | `6`–`29` | *(auto)* | Chain log |
| `strategy=` | `fast`, `dfast`, `greedy`, `lazy`, `lazy2`, `btlazy2`, `btopt`, `btultra`, `btultra2` | *(auto)* | Match-finding strategy |
| `ldm` | `ldm`, `ldm=1`, `ldm=0` | *(auto)* | Enable/disable long distance matching |
| `t=` / `threads=` | `0`–`256` | *(from `-mt`)* | Explicit Zstd worker threads (defaults to FreeArc thread budget) |

## Usage Examples

Place `cls-zstd.so` (Linux) or `cls-zstd.dll` (Windows x64) next to `arc` / `unarc` / `unarc.dll` (or in your `arc.ini` directory):

```bash
# Default level 3 streaming Zstd (no arc.ini needed)
arc a -mzstd archive.arc folder/

# High ratio Zstd level 19 with long-distance matching
arc a -mzstd:l=19:ldm archive.arc folder/

# Combined pipelines (built-in SREP/REP + Zstd)
arc a -msrep+zstd:l=15 archive.arc folder/
arc a -mrep:512m+zstd:l=19 archive.arc folder/

# Extract (cls-zstd beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

