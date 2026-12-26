# cls-dds

Pure C99 CLS v0.11 precompressor for DDS textures that use **BC1–BC7** (BC1, BC2, BC3, BC4, BC5, **BC6H** DXGI 94–96, and **BC7** DXGI 97–99). It is a filter, not a compressor: chain it with `lzma`, `zstd`, `lzma2`, or `lolz`.

The plugin scans a solid byte stream for `DDS ` containers, copies every header byte unchanged (legacy 128-byte header or 148-byte DX10 header, including reserved fields), and reorders the block payload so the next stage sees long runs of endpoints and indices. Mode **`auto`** (default) selects per surface between `delta`, `split`, `bytesplit`, and raw passthrough so archives never bloat. Uncompressed RGB, unknown FourCC values, truncated headers, non-DDS bytes, and trailing bytes are copied verbatim.

- Container: `DDSP` version 2 (decoder remains backwards-compatible with v1)
- CLS v0.11: `CLS_ID = "dds.bc1-bc7"`, `CLS_VERSION = "1.3.0"`, `CLS_PROBE` (score `95`), `CLS_STREAM_MODE = 13`
- Thread-safe: `CLS_THREAD_SAFE = 1` (no mutable globals; safe under `4x4:dds`)
- Bit-exact: each `REC_DDS` record stores an IEEE CRC-32 of the original block bytes
- Linux x86_64 and ARM64: `cls-dds.so` exports only `ClsMain`, `GNU_STACK` is `RW`
- Windows x64: `cls-dds.dll` imports only system DLLs (`KERNEL32.dll`, `msvcrt.dll`)

## Supported layouts

Legacy FourCC, when `ddspf.dwFlags` has `DDPF_FOURCC`:

| FourCC | Format | Block |
|---|---|---|
| `DXT1` | BC1 | 8 bytes |
| `DXT2`, `DXT3` | BC2 | 16 bytes |
| `DXT4`, `DXT5` | BC3 | 16 bytes |
| `ATI1`, `BC4U`, `BC4S` | BC4 | 8 bytes |
| `ATI2`, `BC5U`, `BC5S` | BC5 | 16 bytes |
| `DX10` | see below | 148-byte header |

DX10 `dxgiFormat`:

| Format value | Blocks |
|---|---|
| 70..72 | BC1 |
| 73..75 | BC2 |
| 76..78 | BC3 |
| 79..81 | BC4 |
| 82..84 | BC5 |
| 94..96 (BC6H), 97..99 (BC7) | transformed (disable with `nobc6h`/`nobc7` or `raw=`) |
| every other value | copied verbatim |

Geometry follows the file:

- Mip count is `dwMipMapCount` when `DDSD_MIPMAPCOUNT` is set and the count is in `1..32`, otherwise 1.
- Legacy cubemaps (`DDSCAPS2_CUBEMAP`) contribute one slice per face bit in `dwCaps2 & 0xFC00`.
- DX10 `arraySize` is the texture count. `miscFlag & 0x4` (cube) multiplies that count by 6. A 3D texture (`resourceDimension == 4`) uses `dwDepth`, halved at each mip, and `arraySize` must be 1.
- Each mip level uses `max(1, (size + 3) / 4)` blocks on X and Y, times the current depth.

Surfaces smaller than `min=` (default 256 payload bytes), larger than the scan window `b=` (default 16 MiB), or larger than 128 MiB of block data are copied verbatim.

## Transforms

`N` is the number of blocks. The transformed payload has the same length as the raw blocks.

| Mode | Option | Layout |
|---|---|---|
| 0 split | `nodelta` | Structured planes. BC1 stores `c0[N]`, `c1[N]`, `idx[N]` as little-endian fields. BC2 prefixes the 8-byte explicit alpha. BC3/BC4/BC5 split the 8-bit endpoints and the 6-byte index blobs the same way. |
| 1 delta | `delta` | Same planes, then a reversible delta. RGB565 colors are differenced per channel (5/6/5, wrapping). BC3/BC4/BC5 8-bit endpoints use a wrapping byte delta. Indices are not differenced. |
| 2 byte planes | `bytesplit` | One plane per byte offset inside the block: plane `b` holds byte `b` of every block. |
| 3 auto | `auto` (default) | Samples `delta`, `split`, `bytesplit`, and raw passthrough per surface to avoid bloat (slower than forcing `delta`). |

Mode 1 is the default because it was the smallest of the three on gradient and photo-like textures, and the inverse is a linear pass of wrapping adds. That cost is negligible next to LZMA or Zstd.

## Measured sizes

Single-file FreeArc archives, bytes on disk (the container overhead is the same for every method). Textures are synthetic but structured: smooth RGB565 endpoints, mip chains on the gradient set, random indices on the photo set, and incompressible blocks on the noise set.

Gradient set:

| File | Raw | `-mlzma` | `-m9` | `-mzstd:15` | `nodelta+lzma` | `delta+lzma` | `bytesplit+lzma` | `delta+zstd:15` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| BC1 1024 mip | 699192 | 27852 | 1856 | 39766 | 17079 | 2075 | 6917 | 2274 |
| BC2 512 mip | 349680 | 16273 | 7683 | 24954 | 10623 | 1199 | 4934 | 1185 |
| BC3 512 mip | 349680 | 17984 | 7925 | 28261 | 10983 | 1203 | 5158 | 1038 |
| BC4 512 mip | 174904 | 1385 | 1643 | 1622 | 1355 | 750 | 1370 | 678 |
| BC5 512 mip | 349680 | 7391 | 9107 | 22938 | 2282 | 1016 | 2299 | 924 |

Photo-like and noisy set:

| File | Raw | `-mlzma` | `-m9` | `-mzstd:15` | `nodelta+lzma` | `delta+lzma` | `bytesplit+lzma` | `delta+zstd:15` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| BC1 photo 1024 | 524416 | 344448 | 343971 | 503013 | 328352 | 292324 | 291328 | 294670 |
| BC3 photo 512 | 262272 | 109305 | 106587 | 162866 | 89760 | 77215 | 78196 | 78132 |
| BC1 detail 512 | 131200 | 76148 | 77196 | 100212 | 73776 | 67377 | 70797 | 70079 |
| BC1 noise 1024 | 524416 | 531748 | 531797 | 524670 | 531783 | 531787 | 531770 | 524710 |

Reading the table:

- On BC2/BC3/BC5 gradients, `delta+lzma` is about 85 to 93 percent smaller than `-mlzma` and about 84 to 89 percent smaller than `-m9`.
- On the BC1 photo, `delta+lzma` is 15.1 percent smaller than `-mlzma` and `-m9`. `bytesplit+lzma` is 1 KB smaller than delta on that one file.
- On BC3 photo, `delta+lzma` is 29.4 percent smaller than `-mlzma` and 27.6 percent smaller than `-m9`.
- On a very regular BC1 gradient, `-m9` (1856) still beats `delta+lzma` (2075). The built-in multimedia model likes that pattern. BC2 through BC5 do not show that reversal.
- Noise stays within a few dozen bytes of the backend alone. The filter does not inflate incompressible blocks.

## Parameters

| Option | Values | Default | Meaning |
|---|---|---|---|
| `auto` | flag | on | Mode 3, per-surface best-of (`delta`/`nodelta`/`bytesplit`/raw) |
| `delta` | flag | | Mode 1, endpoint delta (faster than `auto`) |
| `nodelta` | flag | | Mode 0, structured split |
| `bytesplit` | flag | | Mode 2, byte planes (`byte` is an alias) |
| `b=` | `256k`..`128m` | `16m` | Scan window. A bare `1`..`128` means mebibytes (`b=16` is 16 MiB). `k`/`m` and `kb`/`mb` are accepted. |
| `min=` | `64`..`1m` | `256` | Minimum block-payload size before a surface is transformed |
| `bc1`..`bc7` / `nobc1`..`nobc7` | flag | all on | Enable or skip a format (`bc6h`/`nobc6h` alias `bc6`/`nobc6`). A skipped format is copied verbatim. |
| `raw=` | `bc1` `bc2` `bc3` `bc4` `bc5` | off | Treat the whole stream as headerless blocks. A short tail shorter than one block is stored as a literal. |

Unknown options and out-of-range sizes return `CLS_ERROR_INVALID_COMPRESSOR`. The last of `delta`, `nodelta`, and `bytesplit` wins. `raw=bc1:nobc1` is rejected.

This `delta` option is the DDS endpoint filter. It is not FreeArc's built-in `-delta` byte filter.

## Usage

Place `cls-dds.so` or `cls-dds.dll` beside `arc` / `unarc` / `unarc.dll`. For Zstd, place `cls-zstd` beside them as well. No `arc.ini` entry is required.

```bash
arc a -mdds+lzma textures.arc textures/
arc a -mdds:nodelta+zstd:15 fast.arc textures/
arc a -mdds:bytesplit+lzma bytes.arc textures/
arc a -mt4 -m4x4:b1m:dds+lzma pack.arc textures/
arc a -s100m -mdds+lzma solid.arc textures/
arc a -mdds:raw=bc1+lzma blocks.arc blocks.bc1
unarc x textures.arc -dpout/
```

[`arc.ini`](arc.ini) in this directory adds `dds_lzma`, `dds_z`, `dds_z15`, `dds_delta`, `dds_plain`, `dds_bytes`, `dds_lzma2`, and `dds_lolz` (no bare `dds` alias).

## Build

Built automatically by the top-level plugin suite (see [`../../CLS_64BITS.md`](../../CLS_64BITS.md)):

```bash
make -C cls all-platforms
```

Outputs:

- `cls/build/linux/cls-dds.so`
- `cls/build/win64/cls-dds.dll`
- `cls/build/linux-arm64/cls-dds.so`

Self-contained pure C99 source (`cls-dds.c`) with zero third-party runtime dependencies. Verified via `bash tests/test_cls.sh` across Linux x86_64, Wine x64 (including `unarc.dll` and cross-extract), QEMU ARM64, and `cls_probe` hardening tests.

## Caveats

- Headers are not modeled. Only the block payload is reordered. A tiny DDS file can grow by a few dozen container bytes before the next stage; that is why `min=` exists.
- BC6H (DXGI 94..96) and BC7 (DXGI 97..99) are transformed reversible blocks in `DDSP` v2 (disable with `nobc6h`/`nobc7`). Uncompressed DDS and other unknown FourCC values are copied verbatim.
- A surface bigger than `b=` is copied verbatim even if it is a supported format. Raise `b=` (up to `128m`) to transform it.
- `raw=` does not look for headers. Do not point it at a `.dds` file unless you have stripped the header yourself.
- The CRC detects a flipped payload bit or a flipped checksum. It does not authenticate the literal header bytes; those are stored unchanged and checked by the archive checksum.
