# cls-lzma2 (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **LZMA2** streaming CLS plugin for **FreeArc-c** (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), built on **conor42/fast-lzma2** (`v1.2.1`, via [YadeWira/ultra-fast-lzma2](https://github.com/YadeWira/ultra-fast-lzma2), BSD-3-Clause License + Public Domain LZMA2).

- **Windows x64**: `cls-lzma2.dll` (zero external runtime DLLs; uses optimized x86-64 assembly decoder)
- **Linux x86_64 / ARM64**: `cls-lzma2.so` (zero external `.so` dependencies; optimized assembly decoders on both x86-64 and ARM64)
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (parallel radix match-finder over one continuous solid dictionary + full `XXH32` stream verification)

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-lzma2.so`
- `cls/build/win64/cls-lzma2.dll`
- `cls/build/linux-arm64/cls-lzma2.so`

## Why `cls-lzma2` Alongside Built-in `lzma` / `4x4:lzma`

- **Single solid dictionary across multiple threads**: FreeArc's `-m4x4:lzma` splits the stream into independent `b`-sized blocks to run across threads, whereas `fast-lzma2` parallelizes its radix match-finder over **one continuous dictionary** (up to `1 GiB`), giving better compression on large solid streams while encoding in parallel and decoding cleanly with the assembly kernels (`lzma_dec_x86_64.S` on x86-64, `lzma_dec_arm64.S` on ARM64).
- **Drop-in `srep+lzma2` pipeline**: pairs cleanly with built-in `srep`, `rep`, `exe`, `reflate`, and `xtool`.

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `l=` | `1`–`10` *(or bare `1`–`10` / `l10` / `max`)* | `6` | Compression preset level |
| `high` / `nohigh` | flag (`hi`, `h=1/0`) | off | Enable or disable high-compression preset table |
| `ultra` | flag | off | Shortcut for `l=10:high` |
| `d=` | `1m`–`1024m` *(or `dict=`, `20`–`30` log2)* | preset (`16m` at `l=6`) | Continuous LZMA2 dictionary size |
| `t=` | `0`–`200` *(or `threads=`)* | `0` (auto physical cores) | Worker thread count inside `fast-lzma2` (`t=1` inside `-m4x4`) |
| `ov=` | `0`–`14` | `2` | Radix match-finder block overlap (`ov / 16` of dict) |
| `strategy=` | `fast`, `opt`, `ultra` | preset | Override encoder strategy |

## Usage Examples

Place `cls-lzma2.so` (Linux) or `cls-lzma2.dll` (Windows x64) next to `arc` / `unarc` / `unarc.dll` (or in your `arc.ini` directory):

```bash
# Default fast-lzma2 level 6 across all physical cores (no arc.ini needed)
arc a -mlzma2 archive.arc folder/

# High-ratio 64 MiB continuous dictionary + level 10
arc a -mlzma2:l=10:d=64m archive.arc folder/

# SREP deduplication + LZMA2 ultra
arc a -msrep+lzma2:ultra:d=128m archive.arc folder/

# Extract cleanly (cls-lzma2 beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.
