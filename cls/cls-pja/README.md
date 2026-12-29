# cls-pja — FreeArc-c optional Free Pascal CLS v0.11 plugin for PJA v0.9.25

Native 64-bit Free Pascal plugin `cls-pja` wrapping **YadeWira/PJA v0.9.25**
(MIT, pinned commit `227c84a0ecab842ccdd228adbe5c89c7410394dd`) for
**bit-exact** recompression of:

- **JPEG** (baseline, extended, progressive, Huffman & arithmetic, 8-bit & 12-bit, lossless JPEG, MPO stereo pairs, Ultra HDR, embedded EXIF thumbnails),
- **JPEG-LS** (2–16 bits, lossless & near-lossless),
- **JPEG 2000 & HTJ2K** (`JP2`, `JPX`, `JPM`, `MJ2`, `JPH`, raw `.j2k`/`.j2c`/`.jhc` codestreams).

Complements `cls-brunsli`: `cls-brunsli` remains the fast default bundled
`$jpg` filter in `all-platforms`, while `cls-pja` (optional, built via
`make -C cls pja`) achieves stronger JPEG ratio and adds arithmetic, 12-bit,
lossless JPEG, MPO, JPEG-LS, and JPEG 2000 / HTJ2K support.

Targets: Linux x86_64 (`build/linux/cls-pja.so`), Windows x64
(`build/win64/cls-pja.dll`), Linux ARM64 (`build/linux-arm64/cls-pja.so`).

## Container & Safety

- Versioned **`PJA1` v1** stream container (12-byte header with CRC-32,
  20-byte record headers with dual IEEE CRC-32, 256 KiB slice reads,
  `REC_RAW` fallback on non-image or non-shrinking chunks, strict anti-bomb
  `maxout` cap, trailing-data rejection).
- Only `ClsMain` is exported; `CLS_THREAD_SAFE = 1`; all Pascal exceptions
  are confined inside `ClsMain`.
- `CLS_PROBE` returns `CLS_ERROR_NOT_IMPLEMENTED` (`-2`) so `cls-pja` stays
  outside `kAutoClsOrder` (`cls-brunsli` stays the default auto `$jpg` filter).

## Build

Requires Free Pascal 3.2.2 (plus Win64 / ARM64 cross-RTL under `~/.local/fpc`
for cross builds):

```bash
make -C cls pja          # Linux + Win64/ARM64 when cross-RTLs are installed
make -C cls pja-linux    # build/linux/cls-pja.so
make -C cls pja-win64    # build/win64/cls-pja.dll
make -C cls pja-arm64    # build/linux-arm64/cls-pja.so
```

## Options (`-mpja:...`)

Keys are case-insensitive, separated by `:`, `key=value`. Unknown keys,
empty segments (`::`), trailing `:`, unknown suffixes and out-of-range
values are rejected with `CLS_ERROR_INVALID_COMPRESSOR` (`-7`).

| Option | Default | Range | Effect |
|---|---:|---:|---|
| `v7=0\|1` | `1` | `0/1` | `1`: stream v7 improved JPEG coefficient model (`pjav7`); `0`: v5 |
| `fast=0\|1` | `0` | `0/1` | Fast JPEG coefficient model (applies when `v7=0`) |
| `t=<1..64>` | `1` | `1..64` | Internal worker threads for band / codestream coding |
| `b=<size>` | `16m` | `64k..256m` | Input chunk size (`k`/`m` are 1024-based) |
| `maxout=<size>` | `256m` | `1m..1g` | Anti-bomb cap for encode chunks and decode output |
| `jpg=0\|1` | `1` | `0/1` | Enable JPEG & JPEG-LS (`FF D8 FF`) |
| `j2k=0\|1` | `1` | `0/1` | Enable JPEG 2000 & HTJ2K (`JP2`/`JPX`/`JPM`/`MJ2`/raw) |
| `verify=0\|1` | `1` | `0/1` | Internal round-trip check before emitting a `PJA` record |

Canonical form returned by `CLS_PREPARE_METHOD`:
`v7=1:fast=0:t=1:b=16m:maxout=256m:jpg=1:j2k=1:verify=1`.

## Usage Examples

```bash
# Default archival JPEG / JPEG-LS / JPEG 2000 (no arc.ini needed)
arc a -cfg- -mpja archive.arc photos/

# Multi-threaded PJA + LZMA for large scans / JPEG 2000
arc a -cfg- -mpja:t=4:b=32m+lzma scans.arc scans/

# Fast v5 JPEG model
arc a -cfg- -mpja:v7=0:fast=1+lzma photos.arc photos/

# Extract (cls-pja beside unarc / unarc.dll / arc.sfx)
unarc x -cfg- -y archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]`
aliases.

