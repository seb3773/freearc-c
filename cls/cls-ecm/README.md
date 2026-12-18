# cls-ecm — Native 64-bit Error Code Modeler (ECM) Filter for FreeArc-c (CLS v0.10)

Pure C99 port of Neill Corlett's **Error Code Modeler (ECM)** CD-ROM sector
precompressor as a native 64-bit streaming CLS v0.10 plugin (`ClsMain`),
with zero external dependencies and constant O(1) memory (~800 KiB).

- **Plugin ID**: `ecm.cdimage`
- **Version**: `1.0.0`
- **License**: GPL-3.0-or-later (`cls/cls-ecm/LICENSE`), derived from `ecm.c`
  Copyright (C) 2002-2011 Neill Corlett
- **Targets**: Linux x86_64 (`cls-ecm.so`), Windows x64 (`cls-ecm.dll`),
  Linux ARM64 (`cls-ecm.so`)
- **Thread safety**: `CLS_THREAD_SAFE = 1` (zero mutable global state)

## 1. What `cls-ecm` does

Raw CD-ROM disc images (`.bin`, `.img`, `.cdi`, `.nrg`) with 2352-byte or
2336-byte sectors embed deterministic sync headers, zero padding, EDC, and
Reed-Solomon ECC P/Q parity codes that defeat general-purpose compressors.

`cls-ecm` scans the stream linearly and strips only sectors whose EDC and ECC
verify 100% cleanly:

- **Mode 1 (`2352` bytes/sector)**: strips 12 B sync, 1 B mode, 4 B EDC, 8 B
  reserved zeros, and 276 B ECC P/Q (`2352` -> `2051` bytes kept, `-12.8%`).
- **Mode 2 XA Form 1 (`2336` bytes/sector)**: strips 4 B redundant subheader,
  4 B EDC, and 276 B ECC P/Q (`2336` -> `2052` bytes kept, `-12.2%`), plus
  the 16-byte Mode 2 sync header heuristic.
- **Mode 2 XA Form 2 (`2336` bytes/sector)**: strips 4 B redundant subheader
  and 4 B EDC (`2336` -> `2328` bytes kept).
- **Literal runs (`Type 0`)**: non-sector data (CDDA audio tracks, headers,
  mixed data) is passed through verbatim.

Every byte of the input stream is protected by ECM's standard 32-bit EDC
checksum stored at EOF, and all sectors are reconstructed bit-exactly on
`CLS_DECOMPRESS`.

## 2. Build and installation

```bash
make -C cls -j$(nproc) all-platforms
```

Copy the compiled plugin binary next to `arc` / `unarc` / `unarc.dll`:

| Platform | Plugin binary | Host binaries |
|---|---|---|
| Linux x86_64 | `cls/build/linux/cls-ecm.so` | `arc`, `unarc`, `libunarc.so` |
| Windows x64 | `cls/build/win64/cls-ecm.dll` | `arc.exe`, `unarc.exe`, `unarc.dll` |
| Linux ARM64 | `cls/build/linux-arm64/cls-ecm.so` | `arc`, `unarc` |

## 3. Usage

Chain `ecm` before an outer entropy/LZ compressor (`lzma`, `zstd`, `lzma2`):

```bash
arc a -cfg- -mecm+lzma ps1_game.arc game.bin
arc a -cfg- -mecm+zstd:l=19 disc.arc disc.img
```

Ready-to-merge preset aliases (`ecmlzma`, `ecmzstd`) are provided in
`cls/cls-ecm/arc.ini`.

## 4. Known scope and limitations

- Designed specifically for raw CD-ROM images (`2352` or `2336` bytes/sector).
  Standard cooked `.iso` images (`2048` bytes/sector, DVD/Blu-ray) have no
  ECC/EDC blocks and are stored as literal runs with 13 bytes of ECM overhead.
- Sectors with intentionally corrupt/bad ECC/EDC (for example, certain copy
  protection schemes) fail `detect_sector` and fall back safely to verbatim
  literal storage so reconstruction remains 100% bit-exact.
- Takes no custom parameters; any unknown parameter is rejected with
  `CLS_ERROR_INVALID_COMPRESSOR`.

