# cls-ppa — FreeArc-c CLS v0.11 plugin for PPA 0.9.0

Native 64-bit Free Pascal plugin `cls-ppa` wrapping **YadeWira/PPA 0.9.0**
(MIT, pinned commit `0d5412a292a5da4fee723880feb845b3bdd27d89`) for
bit-exact recompression of the PNG family:

- PNG (all colour types, 1–16 bits, palettes, alpha, Adam7, all filters,
  exact deflate rebuild),
- APNG (all frames),
- MNG (embedded PNG and JNG),
- JNG (JPEG through the bundled PJA codec `vendor/pja`),
- Apple CgBI PNG,
- atypical files (bad CRC, truncated data, trailing bytes after `IEND`).

Targets: Linux x86_64 (`build/linux/cls-ppa.so`), Windows x64
(`build/win64/cls-ppa.dll`), Linux ARM64 (`build/linux-arm64/cls-ppa.so`).

## Options (`-mppa:...`)

Keys are case-insensitive, separated by `:`, `key=value`. Unknown keys,
empty segments (`::`), trailing `:`, unknown suffixes and out-of-range
values are rejected with `CLS_ERROR_INVALID_COMPRESSOR` (`-7`).

| Option | Default | Range | Effect |
|---|---:|---:|---|
| `l=<1..5>` | `3` | `1..5` | PPA level: 1 fastest, 3 default, 5 max |
| `b=<size>` | `16m` | `64k..256m` | Input block (chunk) size; `k`/`m` are 1024-based |
| `maxout=<size>` | `256m` | `1m..1g` | Anti-bomb cap for encode chunks and decode output |
| `png=0\|1` | `1` | `0/1` | Enable PNG / APNG / CgBI |
| `mng=0\|1` | `1` | `0/1` | Enable MNG |
| `jng=0\|1` | `1` | `0/1` | Enable JNG |
| `verify=0\|1` | `1` | `0/1` | Internal round-trip check before emitting a PPA record |

Canonical form returned by `CLS_PREPARE_METHOD`:
`l=3:b=16m:maxout=256m:png=1:mng=1:jng=1:verify=1`.

### Levels

| Level | Meaning |
|---|---|
| `l=1` | fastest; static/fast model only, never the slow model |
| `l=2` | fast; smaller sample, fast model more often |
| `l=3` | default; slow model only when it gains enough (drawings) |
| `l=4` | high; slow model at a 5% gain threshold |
| `l=5` | max; slow model on all images, zopfli unlimited |

Any PPA reader decodes a stream produced at any level: each image records
its own model in the PPA stream.

## Direct use and `arc.ini`

Put `cls-ppa.so` (Linux/ARM64) or `cls-ppa.dll` (Windows) beside `arc`,
`unarc` and `unarc.dll`. No `arc.ini` entry is required:

```sh
arc a -cfg- -mppa+lzma archive.arc files/
arc a -cfg- -mppa:l=3:b=16m:png=1:mng=1:jng=1:verify=1+lzma archive.arc files/
arc a -cfg- -mppa archive.arc files/
```

The optional `arc.ini` shipped here adds aliases: `ppalzma = ppa+lzma`,
`ppafast = ppa:l=1+lzma`, `ppahigh = ppa:l=4+lzma`, `ppamax =
ppa:l=5+lzma`. It is loaded automatically when placed beside `arc` (omit
`-cfg-`), or with `-cfg arc.ini`. It deliberately does **not** define an
alias named `ppa`: FreeArc-c would shadow the CLS plugin method with that
alias and expand it recursively, which degrades `-mppa+lzma` and breaks
aliases such as `ppamax`. Use `-mppa` / `-mppa+lzma` directly for the
unwrapped method.

## PPA1 v1 container

Streams are independent of the host and deterministic. Every chunk is either
stored raw (`kRecRaw`) or passed through `ppacodec.Compress` (`kRecPpa`) when
it starts with an enabled PNG/MNG/JNG signature. A PPA attempt is kept only
when `ppacodec.Compress` succeeds and the result is strictly smaller than the
raw chunk; otherwise the chunk is stored as `kRecRaw`. `verify=1` asks
`ppacodec.Compress` to decompress and compare its own stream before it is
accepted.

### Stream header (12 bytes)

| Offset | Size | Field | Value |
|---:|---:|---|---|
| 0 | 4 | magic | `PPA1` |
| 4 | 1 | version | `1` |
| 5 | 1 | flags | `0` (rejected otherwise) |
| 6 | 2 | reserved | `0` (rejected otherwise) |
| 8 | 4 | hdr_crc | CRC-32 IEEE of bytes `[0..7]` |

### Records (20-byte header + payload)

| Offset | Size | Field | Notes |
|---:|---:|---|---|
| 0 | 1 | kind | `0x00` raw, `0x01` PPA, `0xFF` end |
| 1 | 3 | reserved | `[0,0,0]`, rejected otherwise |
| 4 | 4 | raw_len | u32 LE; low 32 bits of total raw on `kRecEnd` |
| 8 | 4 | pay_len | u32 LE; high 32 bits of total raw on `kRecEnd` |
| 12 | 4 | raw_crc | CRC-32 IEEE of raw block; cumulative stream CRC on `kRecEnd` |
| 16 | 4 | pay_crc | CRC-32 IEEE of stored payload; `0` on `kRecEnd` |

Format invariants:

- Empty input produces 12-byte header + 20-byte `kRecEnd` = 32 bytes.
- Payloads are read in 256 KiB slices; a forged large length fails without a
  large upfront allocation.
- On decode, `pay_crc` is checked **before** calling `ppacodec.Decompress`;
  then the decoded length must equal `raw_len` and `raw_crc` must match.
- Trailing bytes after `kRecEnd`, premature EOF, non-zero reserved fields and
  unknown record kinds are rejected with `CLS_ERROR_BAD_COMPRESSED_DATA` (`-8`).
- Anti-bomb limits: `chunk_limit = min(b, maxout)`, `raw_len <= maxout`,
  `raw_len <= 256 MiB`, `pay_len <= maxout`, and `maxOut = raw_len` is passed
  to `ppacodec.Decompress`.
- All negative CLS write callback codes, including
  `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`), are propagated verbatim on header,
  record header, payload and `kRecEnd` writes.

## CLS v0.11 integration

- Exports only `ClsMain` (`cdecl`) on all three platforms.
- `CLS_ID = "ppa.freearc-c"`, `CLS_VERSION = "0.9.0-cls1"`,
  `CLS_THREAD_SAFE = 1` (validated by a concurrent 4-thread compress/decompress
  test with bit-exact deterministic output).
- `CLS_STREAM_MODE = CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE |
  CLS_MODE_DETERMINISTIC` (11). A `-2` from an old CLS v0.10 host is ignored;
  other callback errors are propagated.
- `CLS_PROBE`: reads up to 64 bytes through `CLS_PARTIAL_READ` (falls back to
  `CLS_FULL_READ` on `-2`). PNG/APNG/CgBI (`89 50 4E 47 0D 0A 1A 0A`), MNG
  (`8A 4D 4E 47 0D 0A 1A 0A`) and JNG (`8B 4A 4E 47 0D 0A 1A 0A`) score `95`;
  anything else scores `0`. Read errors are propagated.
- `CLS_PREPARE_METHOD`: validates options (`-7` on error), calls `CLS_BLOCK`,
  `CLS_MEMORY`, `CLS_DECOMPRESSION_MEMORY` (clamped to `High(LongInt)`),
  `CLS_EXPAND_DATA = 1`, and canonicalizes the parameters through
  `CLS_SET_PARAMSTR` (`-2` tolerated, other errors propagated).
- Exceptions are confined inside `ClsMain`: `EOutOfMemory` returns `-3`, other
  exceptions `-1`. There is no stdout/stderr output and no `Halt`/`ExitProcess`.

### Environment neutralization

`ppacodec` and several PPA units read test/override environment variables at
library load (`PPA_TEST_MODEL`, `PPA_TEST_BAND_BYTES`,
`PPA_TEST_BANDS_REVERSE`, `PPA_TEST_PAR_BYTES`, `PPA_TEST_KEEP_STREAM`,
`PPA_NOC`, `PPA_NOSSE41`). At `CLS_INIT` the plugin puts all of them back to
production defaults: `ResetTestSettings`, `TestModel := -1`,
`KeepGivenModel := False`, `TestKeepStream := False`, `StagesOn := False`,
`SetCodePath(cpC)`, `UseMinizC := True`, and `ppam_set_simd(1)`. The test
suite runs the adversarial harness with hostile values of all these variables
and checks that the compressed-stream fingerprint is identical.

## Build

```sh
make            # all: linux, win64, arm64
make linux      # build/linux/cls-ppa.so
make win64      # build/win64/cls-ppa.dll
make arm64      # build/linux-arm64/cls-ppa.so
make verify     # ./verify.sh
make clean
```

The C layer is built directly with `upstream_ppa/pas/build_c.sh` (generic C
loops, libdeflate, zopfli, zlib-ng with its symbol prefix, PJA), with `-fPIC`
for Linux x86_64 and ARM64 and without `-fPIC` for Win64. `build_c.sh` adds
`-mcmodel=small` to zlib-ng on Win64 to avoid FPC linker internal error
`200603061`. FPC flags are `-O3 -dPPA_FAST -dPJA_FAST -n`, include
`upstream_ppa/pas` and `vendor/pja/pas`, and use `-Cg -k-z -knoexecstack` on
Linux targets.

ARM64 portability note: the preinstalled aarch64 cross RTL provides 23 units
but lacks `Classes` (needed by `ppathreads`/`ppajoin`/`pjacodec`). The Makefile
compiles `Classes` (plus `cthreads`) for aarch64 from the installed FPC 3.2.2
sources (`/usr/share/fpcsrc/3.2.2`) into a local extra unit directory if the
base RTL lacks `classes.ppu`; upstream PPA sources are not modified.

## Performance and ratios

Measured with the bundled FreeArc-c (`-cfg-`, single-file archive, bytes
including archive overhead; synthetic fixtures generated deterministically by
`verify.sh`):

| Fixture | Raw | `-m9` | `ppa:l=1+lzma` | `ppa:l=3+lzma` | `ppa:l=5+lzma` |
|---|---:|---:|---:|---:|---:|
| `png/rgb8.png` | 6553 | 6891 | 6925 | 6926 | 6926 |
| `png/rgba8.png` | 5869 | 6193 | 5777 | 5778 | 5714 |
| `png/apng3.png` | 19607 | 20021 | 20063 | 20064 | 20064 |
| `png/photo_apng.png` (3 frames) | 140813 | 141709 | 71506 | 71507 | 64864 |
| `png/anim.mng` | 17684 | 18038 | 17532 | 17533 | 17533 |
| `png/color.jng` | 1263 | 1425 | 1393 | 1393 | 1393 |
| `jng/alpha8.jng` | 1776 | 1828 | 1864 | 1865 | 1865 |
| `png/photo_256.png` | 176998 | 178104 | 98182 | 80717 | 80717 |

Archive sizes can move by ±1 byte between runs because FreeArc-c stores the
source file timestamp in its archive header and the outer LZMA layer compresses
that header differently; the PPA1 streams themselves are deterministic (fixed
harness fingerprint `2c30f50f`).

Tiny files whose PPA codec stream is not smaller than the input (for example
`rgb8.png` 6553 B → PPA stream 6952 B, `apng3.png` 19607 B → 20700 B,
`alpha8.jng` 1776 B → 2471 B) fall back to `kRecRaw` as required; the PPA1
container adds a fixed 32–52 bytes and the following LZMA layer cannot always
beat `-m9` on such small files. Larger images gain substantially: the
synthetic 3-frame APNG drops from 141709 B (`-m9`) to 71507 B at `l=3` and
64864 B at `l=5`; the synthetic 256×256 PNG drops from 178104 B to 80717 B.
`./verify.sh` asserts `-mppa:l=3+lzma < -m9` on the representative PNG
(`rgba8` and synthetic photo), APNG (synthetic 3-frame), MNG (`anim.mng`) and
JNG (`color.jng`) cases.

## Credits and licenses

- PPA 0.9.0 © 2026 Yade Bravo (YadeWira), MIT — see `LICENSE` and `NOTICE`.
- Bundled third-party code (PJA, libdeflate, zlib-ng, zopfli, BLAKE3) and
  their licenses: see `NOTICE`.
- CLS v0.11 SDK header/binding: `cls.pas` copied verbatim from
  `src/Compression/_CLS/cls.pas`; `cls.h` is the canonical C header.
- Pinned upstream commit:
  `0d5412a292a5da4fee723880feb845b3bdd27d89`
  (`https://github.com/YadeWira/PPA.git`).
