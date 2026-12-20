# cls-precomp2 — FreeArc-c CLS plugin for `precomp2`

`cls-precomp2` is a 64-bit FreeArc-c CLS v0.10 plugin (`ClsMain` export only)
that wraps **darkskygit/precomp2 0.3.4** behind a versioned, self-checking
`PC21` stream container.

| Item | Value |
|---|---|
| CLS codec ID | `precomp2` |
| CLS codec version | `0.3.4-cls1` |
| Upstream repository | `https://github.com/darkskygit/precomp2.git` |
| Pinned commit | `ba299bc96892e26a22d01d10f462f75d014cc796` |
| Upstream crate | `precomp2 0.3.4` (Apache-2.0, edition 2024, `#![forbid(unsafe_code)]`) |
| Plugin dependency lock | `Cargo.lock` (strictly reproducible) |
| Thread safe | `true` (validated by a 4-thread concurrent test) |

The upstream `PCF2` format is pre-1.0. The plugin therefore pins the exact
commit, ships `Cargo.lock`, and wraps every PCF2 block in the `PC21` container
below with independent CRC-32 checks.

## Build (optional Rust target)

`cls-precomp2` is the first production Rust CLS plugin in FreeArc-c. Because it
requires Cargo and fetches pinned `darkskygit/precomp2` (`ba299bc96892e26a22d01d10f462f75d014cc796`),
it is kept **outside** `make -C cls all-platforms` so offline C/C++ builds are unaffected.

```bash
make -C cls precomp2          # builds available targets into cls/build/{linux,win64,linux-arm64}/
make -C cls precomp2-linux    # cls/build/linux/cls-precomp2.so
make -C cls precomp2-win64    # cls/build/win64/cls-precomp2.dll
make -C cls precomp2-arm64    # cls/build/linux-arm64/cls-precomp2.so
make -C cls/cls-precomp2 test # cargo test --locked (pass PRECOMP2_FIXTURES_DIR=... for fixture tests)
```

Cargo build artifacts live under `cls/build/obj_precomp2_cargo/`.

Note: record payloads are read in bounded `256 KiB` quanta (`read_exact_vec`) so
a forged or truncated header claiming up to `maxout` bytes fails immediately
without pre-allocating the full declared length. On Windows, Rust `std` imports
standard Windows 8+/10+ API set DLLs (`api-ms-win-core-synch-l1-2-0.dll`,
`bcryptprimitives.dll`, `KERNEL32.dll`, `msvcrt.dll`, `ntdll.dll`) with zero
MinGW runtime DLL dependencies (`libwinpthread-1.dll`, `libgcc_s_seh-1.dll`,
`libstdc++-6.dll`).

### Installation

FreeArc-c looks for CLS plugins next to the `arc`/`unarc` binary, then in
`/usr/local/lib/freearc` and `/usr/lib/freearc` (Linux) or next to
`arc.exe`/`unarc.exe` (Windows).

```bash
# Linux x86_64 / ARM64: name the plugin cls-precomp2.so in the search directory
cp cls-precomp2.so /path/to/arc-dir/
# Windows: copy cls-precomp2.dll next to arc.exe/unarc.exe
```

For ARM64 Linux, copy `cls-precomp2-arm64.so` as `cls-precomp2.so` into the
ARM64 `arc`/`unarc` directory. No `arc.ini` entry is needed for `-mprecomp2`.

**Important:** `arc`/`unarc` do not search the current working directory. Copy
the plugin into the binary directory (or `/usr/lib/freearc`) or copy the
binaries next to the plugin.

## Usage

```bash
arc a out.arc data.pdf -mprecomp2+lzma -cfg-
arc a out.arc data.pdf -mprecomp2:b=64k:depth=3:pngwebp=1+lzma -cfg-
unarc x out.arc -cfg-
unarc p out.arc data.pdf -cfg- > data.out
```

Options are appended to the method name after `:`, separated by `:`, and are
case-insensitive for keys. Unknown keys, bad syntax and out-of-range values are
rejected with `CLS_ERROR_INVALID_COMPRESSOR` (`-7`).

| Option | Default | Range | Effect |
|---|---|---|---|
| `b=<size>` | `16m` | `64k..=256m` | Input block size (effective block is clamped to `maxout`) |
| `depth=<n>` | `4` | `1..=8` | `EncodeConfig::max_depth`; stored in the `PC21` header for decoding |
| `ratio=<f>` | `16.0` | `1.0..=256.0` | `EncodeConfig::max_expand_ratio` (`NaN`/`inf` rejected) |
| `maxout=<size>` | `256m` | `1m..=1g` | Encode and decode `max_total_output` (zip-bomb bound) |
| `pngwebp=0\|1` | `1` | `0`/`1` (`false`/`true`) | PNG → WebP lossless carrier |
| `maxwebp=<pixels>` | `16777216` | `0..=268435456` | Max pixels eligible for WebP (`0` disables carrier) |
| `pdfpred=0\|1` | `1` | `0`/`1` | PDF predictors (TIFF 2 / PNG 10–15) |
| `pdfdct=0\|1` | `1` | `0`/`1` | PDF JPEG/DCT streams |
| `pdfascii=0\|1` | `1` | `0`/`1` | PDF ASCIIHex / ASCII85 streams |
| `pdfimg=0\|1` | `1` | `0`/`1` | PDF images/masks via WebP lossless |
| `pdffilters=<n>` | `16` | `1..=32` | Maximum PDF filter-chain length |
| `verify=0\|1` | `1` | `0`/`1` | Round-trip verify each encoded block; fallback `kRecRaw` on failure |

Size suffixes: `k`/`kb`, `m`/`mb`, `g`/`gb` (powers of 1024) or a raw byte count.

`CLS_PREPARE_METHOD` validates all options, declares `expand_data = true`,
reports block size and memory estimates (`compression = maxout + 2 * eff_block`,
`decompression = maxout + min(maxout, 256 MiB)`), and canonicalizes the option
string through `CLS_SET_PARAMSTR`. No heavy allocation happens there.

At decompression the `max_depth` stored in the `PC21` header (1..=8) is used so
that `unarc x` works without repeating `:depth=...`; `maxout` from the CLI (or
stored method string) still bounds the output strictly and `recover` is always
`false`.

## `PC21` stream format (v1, little-endian)

Stream header (12 bytes):

| Offset | Size | Field | Value |
|---:|---:|---|---|
| 0 | 4 | `magic` | `b"PC21"` |
| 4 | 1 | `version` | `1` |
| 5 | 1 | `flags` | `0` (any other value is rejected) |
| 6 | 2 | `max_depth` | `u16` LE, `1..=8` |
| 8 | 4 | `hdr_crc` | CRC-32 IEEE of bytes `[0..8]` |

Record header (20 bytes) followed by `pay_len` payload bytes:

| Offset | Size | Field | Value |
|---:|---:|---|---|
| 0 | 1 | `kind` | `0x00` `kRecRaw`, `0x01` `kRecPc2`, `0xFF` `kRecEnd` |
| 1 | 3 | `reserved` | `[0, 0, 0]` (rejected otherwise) |
| 4 | 4 | `raw_len` | `u32` LE, `0` for `kRecEnd`, else `1..=256 MiB` and `<= maxout` |
| 8 | 4 | `pay_len` | `u32` LE, `0` for `kRecEnd`, `== raw_len` for raw, `<= maxout` for PCF2 |
| 12 | 4 | `raw_crc` | CRC-32 IEEE of the raw chunk (`0` for `kRecEnd`) |
| 16 | 4 | `pay_crc` | CRC-32 IEEE of the stored payload (`0` for `kRecEnd`) |

An empty input produces 12 + 20 = 32 bytes and decodes back to 0 bytes.

### Hardening invariants

- `pay_len <= maxout` is checked **before** allocating the payload buffer.
- On `kRecPc2`, `pay_crc` is verified **before** calling `precomp2::decode_bytes`;
  after decoding, `decoded.len() == raw_len` and `crc32(decoded) == raw_crc` are
  checked as well.
- On `kRecRaw`, `raw_len == pay_len`, `raw_crc == pay_crc`, and the payload CRC
  is verified.
- `kRecEnd` must have zero lengths and CRCs; one trailing byte after `kRecEnd`
  is rejected.
- Truncated headers/records/payloads and missing `kRecEnd` return
  `CLS_ERROR_BAD_COMPRESSED_DATA` (`-8`).
- All upstream `precomp2::Error` values map to `-8`; malformed input never
  panics (any Rust panic is caught at the C boundary by the SDK and returns
  `-1`).
- `max_pay_limit` is `maxout`, **not** `raw_len`: PCF2 blocks may legitimately
  expand compressed streams before the outer `+lzma`/`+srep+lzma`.
- If `verify=1`, each block is decoded immediately and compared bit-exact; any
  encode/decode error or mismatch silently falls back to `kRecRaw`. If the
  encoded PCF2 is a single literal `Lit` segment identical to the chunk, the
  plugin emits `kRecRaw` to avoid useless decode work.
- `CLS_FULL_WRITE` errors are propagated verbatim, including
  `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`) during selective extraction from a
  solid archive.
- Reads tolerate arbitrary short/trickle reads (tested with 17-byte and 5-byte
  chunks) and never assume one read fills a header or payload.

## Thread safety

`precomp2` is `#![forbid(unsafe_code)]` and holds no mutable global state; the
only C code is `libwebp-sys`, whose lossless encoder/decoder is reentrant per
call. The plugin keeps all state on the stack/heap per `ClsMain` invocation.
A concurrent unit test runs 4 threads simultaneously encoding and decoding PDF,
PNG-with-WebP and Base64/bzip2 payloads through the PC21 container, and
`THREAD_SAFE` is reported as `true`.

## Measured sizes and ratios

Measured with `bin/linux/arc ... -cfg-` (archive file size in bytes). FreeArc-c's
`-m9` expands to `rep:... + exe + delta + lzma:...:max`; `-mprecomp2+lzma` runs
the CLS plugin with default options followed by plain LZMA.

| Input | Original | `-m9` | `-mprecomp2:pngwebp=0+lzma` | `-mprecomp2:pngwebp=1+lzma` |
|---|---:|---:|---:|---:|
| Synthetic 512×512 RGBA PNG, `alpha == 0` region | 180,895 | 74,418 | 49,712 | **6,225** |

`pngwebp=1` is strictly smaller than `pngwebp=0` and `-m9` (asserted by
`verify.sh`).

| Input | Original | `-m9` (rep+exe+delta+lzma) | `-mprecomp2+lzma` | `-mprecomp2:pdfpred=0+lzma` |
|---|---:|---:|---:|---:|
| `qpdf/image-streams.pdf` | 2,970,696 | 2,016 | 3,463 | 3,464 |

`precomp2` transforms the fixture to a 1,430,380-byte PCF2 block (its
uncompressed PDF image streams are mostly zeros). After LZMA this becomes
3,463 bytes, while FreeArc-c's `-m9` chain (`rep:2040m+exe+delta+lzma:254m:max`
in `arc.ini`, scaled to the input size, observed as
`rep:2931kb+exe+delta+lzma:2931kb:normal:bt4:128`) exploits the long zero runs
on the raw PDF and reaches about 2,016 bytes. The `-mprecomp2+lzma` variant is
therefore larger than `-m9` on this specific zero-heavy fixture with this
FreeArc-c build; on the PNG fixture above the WebP carrier easily wins.
`verify.sh` reports the three measurements and checks bit-exact round trips.
(Archive sizes can vary by a few bytes between runs because of stored
timestamps.)

## Testing

```bash
make test     # cargo test --locked (17 adversarial/unit tests)
make verify   # full binary-hygiene + arc/unarc + cross-platform suite
./verify.sh   # exit 0 on success
```

`verify.sh` checks binary exports/imports/GNU_STACK, runs `cargo test --locked`,
round-trips every fixture and synthetic data type (empty, gzip, zip,
Base64+bzip2 MIME, random, mixed fake headers, synthetic RGBA PNG), measures
ratios, tests all CLI options, `-mt4 -m4x4:b256k:precomp2`, a `-s100m` solid
archive with single-file extraction (`-9` path), `unarc p` pipe cleanliness,
invalid-option rejection, Linux ↔ Win64 (Wine) and x86_64 ↔ ARM64 (QEMU)
cross-compatibility, and verifies the main repository stays clean.

Notes:
- `bin/win64/unarc.dll` exports `FreeArcExtract`, `unarc_run`,
  `unarc_version`, etc.; it is a GUI/library API without a documented CLI
  signature, so it is not invoked by `verify.sh` (the PE exports are checked).
- The plugin crate uses `edition = "2021"` so the verbatim SDK
  `src/freearc_cls.rs` macro (`#[no_mangle]`) compiles unchanged; the pinned
  `precomp2` dependency itself uses edition 2024.

## Credits and license

- Upstream library: [darkskygit/precomp2](https://github.com/darkskygit/precomp2),
  commit `ba299bc96892e26a22d01d10f462f75d014cc796`, Apache-2.0,
  Copyright DarkSky.
- Test PDFs from qpdf (Apache-2.0) as recorded in
  `tests/fixtures/qpdf/provenance.txt`.
- CLS v0.10 API: FreeArc / FreeArc-c by Bulat Ziganshin and seb3773.
- Plugin code and container format: Apache-2.0 (see `LICENSE`).
