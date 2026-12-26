# cls-paia — Free Pascal CLS v0.11 plugin for PAIA

`cls-paia` is a **CLS v0.11** plugin for FreeArc-c written in **Free Pascal**
that wraps **YadeWira/PAIA** (MIT License) for **bit-exact** recompression of
the following image and animation formats:

- **GIF** (GIF87a/GIF89a, static and animated, bit-exact LZW rebuild)
- **WebP** (`VP8L` lossless + lossless alpha, `VP8` lossy keyframes)
- **FLI / FLC** (8/15/16/24-bit)
- **ANI** (1–32-bit cursors/icons)
- **IFF ANIM** (Amiga deltas 3, 5, 7, 8, 74/`J`, 100, 101, 108)
- **FLIF** (range coder replay)

Runs on **Linux x86_64**, **Windows x64**, and **Linux ARM64**. Never writes to
`stdout`/`stderr`, never calls `Halt` or `ExitProcess`, and keeps all Pascal
exceptions inside `ClsMain`.

## Files

| File | Role |
|---|---|
| `cls_paia.lpr` | CLS entry point (`library cls_paia`, `ClsMain`) |
| `paia_opts.pas` | `-mpaia` option parser, defaults, canonical param string |
| `paia_probe.pas` | Shared format detector + `CLS_PROBE` |
| `paia_io.pas` | CLS callback read/write helpers (256 KiB slices, `CLS_FULL_READ` fallback on `-2`) |
| `paia_pai1.pas` | `PAI1` v1 container + PAIA orchestration (compress/decompress) |
| `paia_crc32.pas` | IEEE CRC-32 (constant 256-entry table, thread-safe) |
| `paiaheap.pas` | Win64 process-heap unit (must be first in `uses` on Windows) |
| `Makefile` | `all` / `linux` / `win64` / `arm64` / `clean` |
| `arc.ini` | Optional FreeArc-c aliases (`paia`, `paial`, `paiaz`) |
| `LICENSE` | MIT license |
| `NOTICE` | Upstream notice + pinned commit |

Upstream pinned: `https://github.com/YadeWira/PAIA.git` commit
`151dc87ee6d7edda6f56838ce25788f0c4497774` (internal PAIA `STREAM_VERSION = 9`,
backward-compatible `v8` read via `paia8codec.pas`).

## Build

From repository root (`make -C cls paia`), or inside `cls/cls-paia/`:

```sh
make all          # linux + win64 + arm64
make linux        # ../build/linux/cls-paia.so
make win64        # ../build/win64/cls-paia.dll
make arm64        # ../build/linux-arm64/cls-paia.so
make clean        # remove build objects
```

All three targets compile with **`-dPAIA_FAST`** and link the C pixel models
(`paiapix.c` and `paia8pix.c`, compiled with `-O3 -fwrapv -ffp-contract=off
-fno-stack-protector -fno-builtin`, `-fPIC` on Linux/ARM64; no `libgcc` or
`libstdc++`). Removing `-dPAIA_FAST` from `COMMON_FPC_FLAGS` re-enables `$R+`/`$Q+`
runtime checks.

Notable flags: `-O3 -n` (ignores `/etc/fpc.cfg`), `-Cg` (PIC),
`-k-z -knoexecstack -k-z -krelro -k-z -know` on Linux/ARM64 (Full RELRO + NX
stack), `strip --strip-unneeded`. On Windows, `paiaheap` is listed first in
`uses` to avoid the FPC 3.2.2 DLL heap lock; on Unix, `cthreads` is first and
`IsMultiThread := True` is set at library init. Post-strip, `cls/common/pe_harden.py`
sets Win64 `DllCharacteristics = 0x0160` (`HIGH_ENTROPY_VA | DYNAMIC_BASE | NX_COMPAT`)
because FPC 3.2.2 ignores those `-k` flags.

## CLS v0.11 Integration

- `CLS_ID` = `paia.freearc-c`
- `CLS_VERSION` = `0.2.0-cls1`
- `CLS_THREAD_SAFE` = `1` (read-only PAIA tables; safe under `-mt4 -m4x4`)
- `CLS_STREAM_MODE` = `CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE |
  CLS_MODE_DETERMINISTIC` = **11** (`-2` tolerated on older v0.10 hosts)
- `CLS_PREPARE_METHOD` validates options strictly and reports:
  - `CLS_BLOCK` = `b` (default `16m`),
  - `CLS_MEMORY` = `min(b * 4 + 64 MiB, INT_MAX)`,
  - `CLS_DECOMPRESSION_MEMORY` = `min(b * 3 + 64 MiB, INT_MAX)`,
  - `CLS_EXPAND_DATA = 1`,
  - `CLS_SET_PARAMSTR` with canonical
    `b=<n>:maxout=<n>:gif=<0|1>:webp=<0|1>:fli=<0|1>:ani=<0|1>:anim=<0|1>:flif=<0|1>:verify=<0|1>`.
- `CLS_PROBE` reads up to 4096 bytes via `CLS_PARTIAL_READ` (with `CLS_FULL_READ`
  fallback on `-2`) and returns:

| Signature | Score |
|---|---:|
| `GIF87a`/`GIF89a` at offset 0 or 128 (MacBinary header) | 95 |
| `RIFF` + size + `WEBP` | 95 |
| `FLIF` at offset 0 | 95 |
| `RIFF` + size + `ACON` (ANI) | 95 |
| `FORM` + size + `ANIM` (IFF ANIM) | 95 |
| FLIC: offset 4 in `{$AF11,$AF12,$AF44,$AF30,$AF31}` (LE) and size >= 128 | 90 |
| Otherwise | 0 |

- Exact error propagation: any negative callback code (including `-9`
  `CLS_ERROR_NO_MORE_DATA_REQUIRED`) is returned verbatim.

## Options (`-mpaia:...`)

Strict case-insensitive `:key=value` parser. Unknown keys, empty segments,
out-of-range values, or unknown suffixes return `CLS_ERROR_INVALID_COMPRESSOR`
(`-7`).

| Option | Default | Range | Effect |
|---|---|---|---|
| `b=<size>` | `16m` | `64k..256m` | Read chunk size (`k`/`m` binary suffixes or bytes) |
| `maxout=<size>` | `256m` | `1m..1g` | Anti-bomb encode/decode cap |
| `gif=0\|1` | `1` | `0`/`1` | GIF prefilter |
| `webp=0\|1` | `1` | `0`/`1` | WebP (`VP8L`/`VP8`) prefilter |
| `fli=0\|1` | `1` | `0`/`1` | FLI/FLC prefilter |
| `ani=0\|1` | `1` | `0`/`1` | ANI prefilter |
| `anim=0\|1` | `1` | `0`/`1` | IFF ANIM prefilter |
| `flif=0\|1` | `1` | `0`/`1` | FLIF prefilter |
| `verify=0\|1` | `1` | `0`/`1` | Bit-exact round-trip check before emitting (fallback `kRecRaw` on mismatch) |

Effective chunk size during compression is `min(b, maxout)`.

## `PAI1` v1 Stream Format

All fields little-endian; IEEE CRC-32 (`0xEDB88320`).

- **Stream header (12 B)**: `'PAI1'`, `version=1`, `flags=0`, `reserved=0`
  (u16 LE), `hdr_crc` (u32 LE over `[0..7]`).
- **Records (20 B header + `pay_len` bytes)**: `kind` (u8: `0x00`=`kRecRaw`,
  `0x01`=`kRecPaia`, `0xFF`=`kRecEnd`), `reserved[3]=0`, `raw_len`, `pay_len`,
  `raw_crc`, `pay_crc`.
  - `kRecRaw`: `raw_len == pay_len`, `raw_crc == pay_crc`.
  - `kRecPaia`: PAIA payload; `pay_crc` verified **before** `paiacodec.Decompress`,
    then exact length and `raw_crc` verified before output.
  - `kRecEnd`: `raw_len = low32(total_raw)`, `pay_len = high32(total_raw)`,
    `raw_crc = stream_crc`, `pay_crc = 0`; trailing bytes after END return `-8`.
- **Empty stream (0 B)**: 32 bytes (`PAI1` + `kRecEnd`).
- **Incremental reads**: payloads are read in 256 KiB slices rather than
  allocated upfront from untrusted `pay_len`.

## Measured Ratios

Single-file FreeArc archives (bytes including archive header):

| Fixture | Raw | `-m9` | `-mpaia+lzma` | PAIA / Raw |
|---|---:|---:|---:|---:|
| `gif/interlaced.gif` | 10021 | 10094 | **6748** | 67.3 % |
| `webp/plasma_lossless.webp` | 7646 | 8013 | **6934** | 90.7 % |
| `webp/plasma_lossy_q50.webp` | 1094 | 1405 | 1438 | 131.4 % |
| `fli/dta16.flc` | 25388 | 2401 | **1340** | 5.3 % |
| `ani/cursor32.ani` | 25896 | 1155 | **975** | 3.8 % |
| `anim/deltaJ_cols.anim` | 23248 | 939 | **901** | 3.9 % |
| `flif/photo.flif` | 5208 | 5553 | **5092** | 97.8 % |

## Usage

Place `cls-paia.so` (Linux/ARM64) or `cls-paia.dll` (Windows) beside
`arc`/`unarc`/`unarc.dll`:

```sh
arc a -cfg- -mpaia+lzma archive.arc folder/
arc a -cfg- -mpaia:b=64m:verify=1+lzma archive.arc files/
arc a -cfg- -mt4 -m4x4:b256k:paia archive.arc folder/
unarc x -cfg- -y -dp out archive.arc
unarc p -cfg- -y archive.arc ./image.gif > image.gif
```

Optional aliases in `arc.ini`: `paia_lzma = paia+lzma`,
`paial = paia+lzma:max`, `paiaz = paia+zstd:19:ldm` (no bare `paia` alias).

## Binary Hygiene & Verification

- Linux x86_64: `cls/build/linux/cls-paia.so` (**614 064 B**), `ClsMain` only,
  Full RELRO + `BIND_NOW`, `GNU_STACK = RW`, `NEEDED = libc.so.6`.
- Linux ARM64: `cls/build/linux-arm64/cls-paia.so` (**661 920 B**), `ClsMain`
  only, Full RELRO + `BIND_NOW`, `GNU_STACK = RW`, `NEEDED = libc.so.6`.
- Windows x64: `cls/build/win64/cls-paia.dll` (**565 248 B**), `ClsMain` only,
  imports `kernel32.dll`, `oleaut32.dll`, `user32.dll`.
- Verified by [`tests/test_cls.sh`](../../tests/test_cls.sh) across Linux,
  Wine Win64, QEMU ARM64, and `cls_probe` hardening tests.

## License

MIT — see `LICENSE` and `NOTICE` (including third-party notices for
BLAKE3/FLIF/VP8/VP8L/zpaq-std).
