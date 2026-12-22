# cls-hatanaka — FreeArc-c CLS v0.11 plugin for Compact RINEX (RNXCMP)

Native **64-bit C99** CLS plugin for FreeArc-c (ABI **CLS v0.11**,
`CLS_API_VERSION = 11`) named **`hatanaka`**. It wraps the official **RNXCMP**
`rnx2crx` / `crx2rnx` engines (Yuki Hatanaka, GSI Japan, **ver.4.1.0**), ported
to reentrant, in-memory libraries with no `stdio` or `exit()`, inside a
hardened self-verifying `CRX1` v1 container.

- `CLS_ID` = `hatanaka`, `CLS_VERSION` = `4.1.0-cls1`
- `CLS_THREAD_SAFE` = `1` (zero mutable global state)
- `CLS_STREAM_MODE` = `11` (`STREAMING | WHOLE_FILE | DETERMINISTIC`); `-2`
  (`NOT_IMPLEMENTED`) tolerated on older hosts, all other negative errors
  propagated
- `CLS_PROBE`: reads up to 256 bytes via `CLS_PARTIAL_READ` accumulating short
  reads (falls back to `CLS_FULL_READ` on `-2`, propagates other negative
  errors), returning `95` for a RINEX Observation header (`'O'` at column 20,
  `RINEX VERSION / TYPE` at columns 60..79, version 2/3/4), `0` otherwise
- `CLS_EXPAND_DATA` = `1`

## Files

| File | Role |
|---|---|
| `cls-hatanaka.c` | CLS plugin: options, `CRX1` container, slicing-by-8 CRC-32 (`../cls_crc32.h`), CRLF handling, probe, `ClsMain` |
| `rnx_ctx.h` | Shared declarations, `RnxMemIn`/`RnxMemOut`, per-engine `RnxIo` context, and bounded `static inline` I/O helpers |
| `rnx2crx_lib.c` | Reentrant in-memory port of `rnx2crx.c` 4.1.0 |
| `crx2rnx_lib.c` | Reentrant in-memory port of `crx2rnx.c` 4.1.0 |
| `hatanaka.map` | ELF linker version script (exports only `ClsMain`) |
| `arc.ini` | Optional `[Compression methods]` aliases (never redefines bare `hatanaka`) |
| `LICENSE` | Exact copy of RNXCMP `docs/LICENSE.txt` + wrapper note |
| `NOTICE` | GSI attribution, Hatanaka 2008 citation, pinned upstream commit |

## Build

Built via the repository [`cls/Makefile`](../Makefile):

```sh
make -C cls all-platforms   # Linux x86_64, Windows x64, Linux ARM64
```

Outputs:
- `cls/build/linux/cls-hatanaka.so`
- `cls/build/win64/cls-hatanaka.dll`
- `cls/build/linux-arm64/cls-hatanaka.so`

Flags: `-std=c99 -O3 -DNDEBUG -fvisibility=hidden -Wall -Wextra -Werror
-Wundef -Wshadow -Wconversion -Wno-sign-conversion -fno-strict-aliasing
-fno-asynchronous-unwind-tables -fno-unwind-tables -fno-ident`. Linux/ARM64 link
with `-Wl,-z,noexecstack -Wl,-z,relro,-z,now -Wl,--build-id=none -s`; Win64
links with `-static-libgcc -s`.

## Deployment & Usage

Place `cls-hatanaka.so` (or `cls-hatanaka.dll`) beside `arc` / `unarc` /
`libunarc.so` (or `arc.exe` / `unarc.exe` / `unarc.dll`), or in the directory
of the `arc.ini` passed with `-cfg=`.

```sh
arc a -cfg- -mhatanaka+lzma archive.arc obs.rnx
arc a -cfg- -mhatanaka:ep=50+lzma archive.arc obs.rnx
arc a -cfg=arc.ini -mhatanakalzma archive.arc obs.rnx
unarc x -cfg- -y -dout archive.arc
unarc p -cfg- archive.arc obs.rnx > obs_copy.rnx
```

Aliases provided by `arc.ini` (bare `hatanaka` is **never** redefined):

```ini
[Compression methods]
hatanakalzma  = hatanaka+lzma
hatanakazstd  = hatanaka+zstd      ; requires cls-zstd
hatanakareset = hatanaka:ep=100+lzma
```

## Options

Strict `key=value` pairs separated by `:`. Any unknown key, out-of-range value,
or malformed syntax returns `CLS_ERROR_INVALID_COMPRESSOR` (`-7`).

| Option | Default | Range / values | Purpose |
|---|---|---|---|
| `b=` | `16m` | `64k..256m`, with `b <= maxout` (`k`/`m`/`g`, `kb`/`mb`/`gb`, or bytes) | Chunk size (`CLS_BLOCK`) |
| `maxout=` | `256m` | `1m..512m`, with `maxout >= b` | Per-record decoded output cap (anti-bomb) |
| `skip=` | `0` | `0\|1` | `rnx2crx` `-s` option (skip strange epochs) |
| `ep=` | `0` | `0` or `10..1000000` | Epoch reset interval `-e` (`0` = RNXCMP default) |
| `crlf=` | `1` | `0\|1` | Normalize/restore pure `\r\n` line endings |
| `verify=` | `1` | `0\|1` | Encode-time round-trip check + decode-time `raw_crc32` check |

Constraint: `b <= maxout` (any `b > maxout` is rejected with `-7`).
`REC_CRX` decoding and CRLF expansion are both strictly bounded to the declared
`raw_len`, and the resulting output length must match `raw_len`.

`CLS_PREPARE_METHOD` canonicalizes the parameter string via `CLS_SET_PARAMSTR`:
`b=16m:maxout=256m:skip=0:ep=0:crlf=1:verify=1` (tolerating `-2`), and reports
`CLS_BLOCK = min(b, INT_MAX)`, `CLS_MEMORY = min(b*4 + 16 MiB, INT_MAX)`,
`CLS_DECOMPRESSION_MEMORY = min(b*3 + 16 MiB, INT_MAX)`, and
`CLS_EXPAND_DATA = 1`.

## `CRX1` v1 Container

- **Stream header (12 B)**: `"CRX1"`, `version=1`, `flags=0`, `reserved=0`
  (u16 LE), `hdr_crc32` (u32 LE over bytes `[0..7]`).
- **Record header (20 B)**: `kind` (u8), `reserved[3]=0`, `raw_len`,
  `pay_len`, `raw_crc32`, `pay_crc32` (u32 LE).
  - `REC_RAW = 0x00`: `raw_len == pay_len`, `raw_crc32 == pay_crc32`.
  - `REC_CRX = 0x01`: 1-byte `flags` (bit 0 = `FLAG_CRLF`, other bits
    forbidden) followed by the Compact RINEX stream. On decode, `pay_crc32` is
    verified **before** calling `crx2rnx`, `raw_len <= maxout` is enforced, and
    exact length + `raw_crc32` are checked when `verify=1`.
  - `REC_END = 0xFF`: all fields must be `0`; any trailing byte after `REC_END`
    returns `CLS_ERROR_BAD_COMPRESSED_DATA` (`-8`).
- **Bounded reads**: payloads are read in `256 KiB` slices (`IO_QUANTUM`) with
  progressive allocation capped at `pay_len`.
- **Exact error propagation**: any negative return from `CLS_PARTIAL_READ`,
  `CLS_FULL_READ`, or `CLS_FULL_WRITE` (including `-9`
  `CLS_ERROR_NO_MORE_DATA_REQUIRED`) is returned verbatim.
- **Empty input**: 32 bytes (`CRX1` + `REC_END`), restores 0 bytes.

### `REC_RAW` Fallback & Bit-Exact Guarantee

For each chunk of `b` bytes:

1. Any chunk containing a `\0` byte is stored directly as `REC_RAW`.
2. If `crlf=1` and the chunk uses pure CRLF line endings, `\r\n` is normalized
   to `\n` for `rnx2crx` and `FLAG_CRLF` is set for restoration on decode.
3. `rnx2crx` runs in memory (fixed CRINEX date `01-Jan-00 00:00`, output capped
   at raw size).
4. If `verify=1`, the CRX stream is decoded back in memory via `crx2rnx` (with
   CRLF restored if `FLAG_CRLF`) and compared byte-for-byte against the raw
   chunk.
5. Automatic fallback to `REC_RAW` (no error) if `rnx2crx` fails, verification
   differs by any byte, or the CRX stream is not strictly smaller than raw.

Each chunk is encoded independently: only the chunk carrying the RINEX header
can be CRX-compressed; subsequent chunks without a header fall back to
`REC_RAW` (still bit-exact).

## Measured Ratios

Synthetic deterministic FreeArc archives (one file per archive):

| Fixture | Raw (B) | `-m9` (B) | `-mhatanaka+lzma` (B) | `-mhatanaka:ep=50+lzma` (B) | Gain vs `-m9` |
|---|---:|---:|---:|---:|---:|
| `rinex301.rnx` (RINEX 3.01 LF) | 355 033 | 48 584 | **41 436** | 42 613 | **−15 %** |
| `rinex211_crlf.rnx` (RINEX 2.11 CRLF) | 315 837 | 45 124 | **34 941** | 35 983 | **−23 %** |
| `rinex304_slips.rnx` (RINEX 3.04 slips) | 76 341 | 11 960 | **9 753** | 10 016 | **−18 %** |

Without LZMA (`-mhatanaka` alone), the CRX1 container is 139 221 B for
`rinex301.rnx` and 120 851 B for `rinex211_crlf.rnx`.

## Binary Hygiene

| Target | Size | Exports | NEEDED / imports | GNU_STACK |
|---|---:|---|---|---|
| Linux x86_64 | 63 144 B | `ClsMain` only | `libc.so.6` | `RW` |
| Linux ARM64 | 67 240 B | `ClsMain` only | `libc.so.6` | `RW` |
| Windows x64 | 61 440 B | `ClsMain` only | `KERNEL32.dll`, `msvcrt.dll` | n/a |

## Tests

Verified by [`tests/test_cls.sh`](../../tests/test_cls.sh) across Linux x86_64,
Wine Win64 (including `unarc.dll` and cross-extraction), QEMU ARM64, and
hardening checks (`cls_probe`).

## Known Limitations

- **Large files & chunking**: only the first chunk containing a RINEX header
  can be CRX-encoded; later chunks fall back to `REC_RAW`. For large RINEX files,
  raise `b=` (up to `256m`) so the header chunk covers the file.
- **Memory on decode**: decoding allocates up to `maxout` (default `256m`, max
  `512m`) per record; note `CLS_DECOMPRESSION_MEMORY` reports `b*3 + 16 MiB`.
- `verify=0` disables the encode-time round-trip check: a CRLF file with
  `crlf=0:verify=0` produces LF line endings (not bit-exact). Keep the default
  `verify=1` for bit-exactness.
- `crlf=1` normalizes **pure** CRLF chunks only; mixed line endings fall back
  to `REC_RAW`.
- `hatanakazstd` requires `cls-zstd` to be present.
- The embedded CRX date line is fixed to `01-Jan-00 00:00` for determinism.

## License & Attribution

`rnx2crx_lib.c` and `crx2rnx_lib.c` are **modified versions** of the official
GSI sources `rnx2crx.c` / `crx2rnx.c` (RNXCMP ver.4.1.0, upstream commit
`1a206997dd049fc14c0a3b105aa2f2e765257249`). See `LICENSE` and `NOTICE`.

Copyright (c) 2007 Geospatial Information Authority of Japan. All rights reserved.

Hatanaka, Y. (2008), *A Compression Format and Tools for GNSS Observation
Data*, Bulletin of the Geospatial Information Authority of Japan, 55, 21-30.
https://www.gsi.go.jp/ENGLISH/Bulletin55.html
