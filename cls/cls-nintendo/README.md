# cls-nintendo

Pure C11, zero-dependency FreeArc-c CLS v0.11 precompressor plugin for
Nintendo LZ-compressed assets.

It unfolds detected Nintendo streams into their raw payload plus a compact,
bit-exact reconstruction recipe (`NTD1` stream container).  The raw payload is
emitted contiguously so that outer compressors (LZMA, SREP, etc.) can compress
it at full strength.  On extraction the original compressed bytes are rebuilt
byte-for-byte, including non-canonical match choices, padding, gaps, reserved
header bytes and non-zero unused flag bits.

## Files

| File | Purpose |
|---|---|
| `cls-nintendo.c` | CLS v0.11 adapter, option parser, NTD1 framing, encoder/decoder |
| `nintendo_codec.c` / `nintendo_codec.h` | Streaming block parser, predictor/delta recipe coder, bit-exact rebuilder |
| `Makefile` | Four target builds plus `test` and `clean` |
| `arc.ini` | Optional method aliases (does not redefine bare `nintendo`) |
| `LICENSE` | MIT |
| `REPORT.md` | Verification results, ratios, binary sizes, exported symbols |

## Formats

### Phase 1 (mandatory, enabled by default)

| Format | Detection | Notes |
|---|---|---|
| Yaz0 (`Yaz0`) | 4-byte magic in stream | 8 reserved header bytes preserved verbatim |
| Yay0 (`Yay0`) | 4-byte magic in stream | 3-stream layout, header offsets, gaps and padding preserved verbatim |
| MIO0 (`MIO0`) | 4-byte magic in stream | Same 3-stream layout as Yay0 |

All three formats are detected at any byte offset in single files and mixed
solid streams.  Bytes outside valid blocks pass through as `REC_RAW`.

### Phase 2 (optional bonus, explicit only)

| Format | Option | Notes |
|---|---|---|
| Nintendo LZ10 (`0x10`) | `fmt=lz10` | GBA/NDS/3DS LZ10; never auto-detected |
| Nintendo LZ11 (`0x11`) | `fmt=lz11` | 4-byte and extended 8-byte headers, all backref forms including long matches up to 65808 bytes; never auto-detected |

SNES formats (`fmt=snes_*`) are not implemented: they are rejected as invalid
options with `CLS_ERROR_INVALID_COMPRESSOR`.

## Options

```text
-mnintendo[:yaz0=0|1][:yay0=0|1][:mio0=0|1]
          [:fmt=auto|yaz0|yay0|mio0|lz10|lz11]
          [:b=1m..64m][:max=1m..256m][:verify=0|1]
```

Defaults: `yaz0=1:yay0=1:mio0=1:fmt=auto:b=16m:max=64m:verify=1`.

- `b=` is the encoder segment buffer target (1 MiB .. 64 MiB).
- `max=` is the maximum accepted `raw_size` for a candidate block on encode
  and the maximum accepted `raw_len` per block on decode (1 MiB .. 256 MiB).
  Forged or larger headers are rejected as candidates on encode and pass
  through as raw bytes; on decode they return `CLS_ERROR_BAD_COMPRESSED_DATA`.
- `verify=1` rebuilds each accepted candidate and requires a byte-identical
  match before emitting a block record; on mismatch the byte falls back to raw.
- Unknown keys, bare flags, empty keys/values, out-of-range sizes, bad
  booleans and unsupported formats return `CLS_ERROR_INVALID_COMPRESSOR`.
- `CLS_PREPARE_METHOD` writes a **minimal canonical** parameter string via
  `CLS_SET_PARAMSTR`: only non-default options, in the order
  `yaz0`, `yay0`, `mio0`, `fmt`, `b`, `max`, `verify`, separated by `:`.
  With defaults, the canonical string is empty (`""`).

Examples:

```sh
# unfold Yaz0/Yay0/MIO0, then compress the unfolded payload
arc --cls-dir=/path/to/cls a -mnintendo+lzma archive.arc game.szs

# explicit LZ11 (bonus, not auto-detected)
arc --cls-dir=/path/to/cls a -mnintendo:fmt=lz11+lzma archive.arc rom.gba

# disable MIO0 and disable encode-time verification
arc --cls-dir=/path/to/cls a -mnintendo:mio0=0:verify=0 archive.arc file.bin

# extract (plugin needed for decode)
arc --cls-dir=/path/to/cls x -y -dout archive.arc
```

`arc.ini` defines optional aliases (`nintendo_best`, `nintendo_yaz0`,
`nintendo_yay0`, `nintendo_mio0`, `nintendo_lz10`, `nintendo_lz11`,
`nintendo_only`) and leaves bare `nintendo` untouched.

## Stream container `NTD1`

- Header (8 bytes): `"NTD1"`, version `1`, flags `0`, reserved `0x0000`.
- Records until `REC_END` (kind `0`); any byte after `REC_END` is rejected.
  - `REC_RAW` (1): `u32 len`, `u32 crc`, raw bytes (chunks up to 1 MiB).
  - `REC_BLOCK` (2): `u8 fmt`, `u32 orig_len`, `raw_len`, `recipe_len`,
    three CRC-32 values, then contiguous `raw` bytes and `recipe` bytes.
  - `REC_BUNDLE` (3): grouped raw payloads emitted back-to-back followed by
    grouped recipes, with aggregate limits and per-entry CRCs.
- The decoder verifies the stream header, record bounds, CRCs, recipe format,
  rebuilt length and trailing bytes; any corruption, truncation, forged length
  or trailing garbage returns `CLS_ERROR_BAD_COMPRESSED_DATA`.

### Recipe design

The recipe stores the original header (minus magic/type byte), unused tail
flag bits, Yay0/MIO0 inter-table gap bytes, and a delta bit stream against a
deterministic predictor over `raw`.  The predictor finds the earliest
occurrence of a matching 3-byte prefix in the 4096-byte window and extends it
up to the maximum match length (273; 18 for LZ10); it does not search later
candidates for a longer match.  Delta prefix codes encode "same as
predictor", literal, same-distance/new-length, same-length/new-distance, and
full distance+length.  Non-canonical streams therefore still rebuild exactly.

Blocks are emitted only when the candidate is valid, `recipe_len < orig_len`,
and (with `verify=1`) the rebuild matches the original bytes and length.

## Safety limits

- Encode: `max=` bounds candidate `raw_size`; candidates above it are passed
  through raw without allocation.
- Decode enforces `raw_len <= max_raw` (configured, hard ceiling 256 MiB),
  `recipe_len < orig_len` subject to the format compressed-size bounds,
  bundle count up to 65536, and bundle raw/recipe totals up to `b`.
- `CLS_PREPARE_METHOD` reports conservative worst-case memory estimates,
  where `max_compressed(r)` is the Yay0/MIO0 compressed-size bound
  `16 + r + ceil(r/8) + 2*(floor(r/3)+1) + 4096 + 16` bytes from
  `nt_orig_size_bounds`: encode =
  `2*max_compressed(max_raw) + 4*max_raw + 2*b + 8 MiB`; decode =
  `max(max_raw + 2*max_compressed(max_raw) + 4 MiB,
  2*b + max_compressed(max_raw) + 8 MiB)`, saturated to `INT_MAX`.
- All allocations go through the CLS `CLS_MALLOC` / `CLS_FREE` callbacks;
  there is no global mutable state and no temporary-file or process I/O.
- I/O uses bounded `CLS_PARTIAL_READ` (64 KiB scratch) with fallback to
  `CLS_FULL_READ` on `CLS_ERROR_NOT_IMPLEMENTED`; `CLS_ERROR_NO_MORE_DATA_REQUIRED`
  is propagated verbatim; failed/short writes return `CLS_ERROR_WRITE`; OOM
  returns `CLS_ERROR_NOT_ENOUGH_MEMORY`; corrupt input returns
  `CLS_ERROR_BAD_COMPRESSED_DATA`.

FreeArc-c error code names follow the provided `include/cls.h` constants
(`INVALID_COMPRESSOR=-7`, `NOT_ENOUGH_MEMORY=-3`, `WRITE=-5`, `BAD_DATA=-8`,
`NO_MORE_DATA_REQUIRED=-9`).

## Build

```sh
make all       # all four targets
make linux     # build/linux/cls-nintendo.so       (gcc)
make win64     # build/win64/cls-nintendo.dll      (x86_64-w64-mingw32-gcc)
make arm64     # build/linux-arm64/cls-nintendo.so (aarch64-linux-gnu-gcc)
make riscv64   # build/linux-riscv64/cls-nintendo.so (riscv64-linux-gnu-gcc)
make clean
make test      # runs ../tests/test_cls_abi.py if present, else ../tests/verify_nintendo.py
```

All targets compile with `-std=c11 -O3 -Wall -Wextra -Werror
-Wno-unused-parameter`.  Linux targets export only `ClsMain` through the
provided version script and use `-fvisibility=hidden`, section GC, non-exec
stack, RELRO and stripping.  The Win64 target uses `__declspec(dllexport)` and
does **not** use `-fdata-sections`.

## Ratio benchmarks

Linux x86_64, provided FreeArc-c 1.5.2, default single-file archive:
`-mlzma` versus `-mnintendo+lzma`.  “Archive” is the final `.arc` file size;
“Packed” is the block payload shown by `arc lt`.

| Sample | Input | LZMA archive | Nintendo+LZMA archive | LZMA packed | Nintendo+LZMA packed |
|---|---:|---:|---:|---:|---:|
| `canon.yaz0.szs` | 1189 | 654 | 656 | 416 | 411 |
| `noncanon_subopt.yaz0.szs` | 3236 | 938 | 850 | 692 | 596 |
| `sample.yay0` | 1190 | 604 | 660 | 370 | 418 |
| `sample.mio0` | 1190 | 604 | 662 | 369 | 419 |
| `mixed_solid.bin` | 5685 | 1145 | 1035 | 908 | 789 |

Notes:

- The packed payload improves on canonical/non-canonical Yaz0 and mixed solid
  samples, and is slightly worse on the small Yay0/MIO0 samples: each 1190-byte
  input unfolds to a 65536-byte raw payload plus a 23-byte recipe, and LZMA
  does not compress that expanded form below the original 370/369-byte packed
  stream.
- Archive size includes FreeArc-c headers and method string overhead; the
  minimal canonical parameter string avoids adding a long default parameter
  string to method names.
- With `cls-zstd` present (`-mzstd:l=19` vs `-mnintendo+zstd:l=19`, archive bytes):
  - `canon.yaz0.szs` (1189 B): `710` → **`650` B** (−8.5%)
  - `noncanon_subopt.yaz0.szs` (3236 B): `1204` → **`905` B** (−24.8%)
  - `sample.yay0` (1190 B): `1342` → **`955` B** (−28.8%)
  - `sample.mio0` (1190 B): `1370` → **`987` B** (−28.0%)
  - `mixed_solid.bin` (5685 B): `1453` → **`1146` B** (−21.1%)

## Tests

`tests/verify_nintendo.py` is a ctypes host harness covering the CLS ABI,
canonicalization, all sample round trips, edge blocks, gaps, forged bundle
headers, gating, partial/full I/O fallbacks, `-9` propagation, short writes,
OOM at every allocation site for mixed and LZ10 compress/decompress and a
two-block bundle compress/decompress, allocator balance,
corruption/truncation/bit-flip/trailing-garbage rejection across
Yaz0/Yay0/MIO0/LZ10/LZ11, and optional LZ10/LZ11 encodings including LZ11
extended headers, long backrefs and non-zero tail bits.

```sh
python3 ../tests/verify_nintendo.py build/linux/cls-nintendo.so
```

## Limitations

- SNES formats are not implemented (Phase 2 is optional); `fmt=snes_*` is
  rejected as an invalid option.
- LZ10/LZ11 are supported only when explicitly selected; `auto` never detects
  them.
- The codec unfolds valid Nintendo blocks; it is not a general compressor.
  Incompressible or invalid candidates pass through unchanged as raw bytes.
- Decode limits: `raw_len <= min(max, 256 MiB)`, `recipe_len < orig_len`
  within format compressed-size bounds, bundle count up to 65536, bundle
  raw/recipe totals up to `b` (option range 1..64 MiB).  Larger or forged
  records are rejected as `CLS_ERROR_BAD_COMPRESSED_DATA` without allocating
  oversized buffers.
