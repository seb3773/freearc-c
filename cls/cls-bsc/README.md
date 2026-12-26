# cls-bsc (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **libbsc** (**v3.3.12**, Apache-2.0 License) block-sorting CLS plugin for **FreeArc-c** (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

- **Windows x64**: `cls-bsc.dll` (imports `ADVAPI32.dll`, `KERNEL32.dll`, `msvcrt.dll`; SSE2..AVX-512 runtime CPUID dispatch)
- **Linux x86_64 / ARM64**: `cls-bsc.so` (links system `libstdc++.so.6`, `libgcc_s.so.1`, `libc.so.6`; SSE2..AVX-512 on x86_64, NEON on ARM64)
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (one-time `bsc_init` guarded by a mutex/atomic flag, zero mutable globals on block paths; scales natively across `-m4x4` / `-mtN`)

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-bsc.so`
- `cls/build/win64/cls-bsc.dll`
- `cls/build/linux-arm64/cls-bsc.so`

## When to Use `cls-bsc` (Strengths & Tradeoffs)

- **Massive gains on structured data / logs / XML / CSV / JSON / telemetry**: enabling **Sort Transform (`m=3..8`, e.g. `m=6`)** paired with **adaptive QLFC (`e=2`)** gives `cls-bsc` an advantage that neither built-in `arc -m9` nor `cls-bcm`/`cls-bzip3` has — in local tests on a 14 MB JSON log corpus, `bsc:b=25m:e=2:m=6` was **6x smaller** and **21x faster to encode** than `arc -m9` (`83 KB`, `0.59%` in `0.36 s` vs `508 KB` in `7.52 s`).
- **Historical FreeArc parity & faster BWT**: in standard BWT mode (`m=0`), `cls-bsc` reconstructs the classic 64-bit cross-platform `cls-bsc` filter while outperforming `cls-bcm` and `cls-bzip3` in speed with equal or better ratio.
- **Where built-in `arc -m9` still wins**: on heterogeneous general-purpose archives or mixed source-code/binary tarballs, built-in `arc -m9` (`REP + LZMA + PPMd`) retains a clear lead in both compression ratio (`~40%` vs `~46%` on our 22 MB mixed tarball test) and decoding speed (~6x–10x faster decompression).

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `b=` | `64k`–`128m` *(or bare `1`–`128` MiB)* | `25m` | Block size |
| `m=` | `0` (`bwt`), `3`–`8` (`st3`–`st8`) | `0` (BWT) | Block sorting algorithm (BWT or Sort Transform order *n*) |
| `e=` | `0` (fast), `1` (static), `2` (adaptive) | `1` (static) | QLFC entropy coder (`e=2` yields best ratio) |
| `cf` / `cp` / `ca` | flag | `cf` | Sorting context direction (following, preceding, autodetect) |
| `l` / `nolzp` | flag (`lzp=1/0`) | enabled | Enable or disable LZP preprocessing |
| `H=` / `M=` | `10..28` / `4..255` | `15` / `72` | LZP dictionary bits (`H=`) and minimum match length (`M=`) |
| `r` / `reorder` | flag | off | Structured record-size autodetection & reordering |
| `s` / `seg` | flag | off | Entropy-based adaptive block segmentation |
| `p` / `nopreproc` | flag | off | Disable all preprocessing (`nolzp`, `noreorder`, `noseg`, `cf`) |

*(Tokens are `:`-separated; leading `-` and `=` are optional on short flags such as `b25m`, `m6`, `e2`. Default `CLS_MEMORY` / `CLS_DECOMPRESSION_MEMORY`: `156` / `156` MiB.)*

## Usage Examples

Place `cls-bsc.so` (Linux) or `cls-bsc.dll` (Windows x64) next to `arc` / `unarc` / `unarc.dll` (or in your `arc.ini` directory):

```bash
# Default BWT + LZP + Static QLFC (no arc.ini needed)
arc a -mbsc archive.arc folder/

# Structured logs / JSON / CSV / XML (Sort Transform ST6 + Adaptive QLFC)
arc a -mbsc:b=25m:m=6:e=2 logs.arc logs.json

# Maximum BWT with adaptive QLFC and preprocessing detectors
arc a -mbsc:b=64m:e=2:r:s:ca archive.arc dataset/

# Extract cleanly (cls-bsc beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

