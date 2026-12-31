# cls-unpackmp2 (64-bit CLS v0.10 — Windows x64 & Linux)

Native streaming **MPEG-1 / MPEG-2 / MPEG-2.5 Layer II (`.mp2`) precompressor** (`.um2` format, BSD-3-Clause) for **FreeArc-c** (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), ported to portable C99 by [**`seb3773`**](https://github.com/seb3773) (reconstructed from the original Windows binary) and cross-verified byte-for-byte against [**Shegorat's `cls-unpackmp2`**](https://github.com/Shegorat/cls-unpackmp2).

Scans solid asset streams for valid MPEG Audio Layer II frames (including joint stereo, dual channel, CRC/private flags, and filler bytes), unpacks frame headers, allocation bytes, `scfsi`, scalefactors, and bit-width-grouped subband samples into `.um2` blocks so downstream LZMA/Zstd/PPMd compressors achieve dramatic ratio improvements, and passes non-MP2 bytes through untouched (`100% bit-exact` roundtrip).

- **Windows x64**: `cls-unpackmp2.dll` (zero external runtime DLLs beyond `KERNEL32`/`msvcrt`; wire-compatible with legacy `cls-unpackmp2-x64.dll` archives)
- **Linux x86_64 / ARM64**: `cls-unpackmp2.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (zero mutable global state; bounded-memory streaming I/O; safe with `4x4:unpackmp2`)

> **Integrity / framing limitation:** The legacy `.um2` wire format has no container header, record length table, EOF marker, or checksum. The filter itself cannot detect truncation, trailing bytes, or bit flips (all return `rc=0`); rely on the FreeArc archive-level file CRC-32 and verify with `unarc t`. Because literals are unframed, any input containing the literal 6-byte sequence `um2\x02` followed by a 16-bit LE count in `1..fpb` cannot be represented without breaking Shegorat wire compatibility and fails compression with `-1` (use `cls-mp12` for a modern framed MP1/MP2 filter).

> **Credits:** Original `.um2` filter format, algorithm design, and Windows binary by [**Shegorat**](https://github.com/Shegorat) ([`Shegorat/cls-unpackmp2`](https://github.com/Shegorat/cls-unpackmp2), BSD-3-Clause).

---

## Measured Compression Impact

On concatenated real MPEG-1 / MPEG-2 Layer II audio streams (`121,108 B` across `16`–`44.1 kHz` mono/stereo):
- `arc -m9` directly on raw MP2: `106,759 B` (`88.2%`)
- `unpackmp2 + lzma`: **`69,292 B` (`57.2%`, -35.1% smaller than `arc -m9`)**
- `unpackmp2 + -m9`: **`68,891 B` (`56.9%`)**

*Note: Like all precompressors, `unpackmp2` is a preprocessing transform that expands/normalizes Layer II bitstreams before entropy compression; always chain it with a backend compressor such as `+lzma`, `+zstd`, or `+lzma2` (just like `reflate+lzma`).*

---

## Build

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-unpackmp2.so`
- `cls/build/win64/cls-unpackmp2.dll`
- `cls/build/linux-arm64/cls-unpackmp2.so`

---

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `fpb=` | `1`–`65535` *(legacy range: `4096`–`65535`; also `f=`, `-fN`, or bare `N`)* | `4096` | Maximum frames per `.um2` block |

---

## Usage Examples

Place `cls-unpackmp2.so` (Linux) or `cls-unpackmp2.dll` (Windows x64) next to `arc` / `unarc` / `unarc.dll` (or in your `arc.ini` directory):

```bash
# 1. Preprocess MP2 audio streams before LZMA (default fpb=4096)
arc a -munpackmp2+lzma audio.arc mp2_files/

# 2. Larger grouping window (fpb=8192) matching legacy Shegorat usage
arc a -munpackmp2:fpb=8192+lzma2:l=10 audio.arc game_audio/

# 3. Multi-core 4x4 pipeline
arc a -mt4 -m4x4:b8m:unpackmp2:fpb=4096+lzma audio.arc assets/

# 4. Extract & verify (100% bit-exact MP2 restoration)
unarc t audio.arc
unarc x audio.arc -dpout/
```

See [arc.ini](arc.ini) for `[Compression methods]` aliases and [../../CLS_64BITS.md](../../CLS_64BITS.md) for deployment details.

