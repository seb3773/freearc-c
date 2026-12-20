# cls-nest

Native 64-bit **CLS v0.10** plugin for **FreeArc-c**. It recursively
precompresses nested containers with bit-exact reconstruction and separates
each chunk into `data`, `meta` and `coded` streams.

Supported transforms (all bit-exact, verified before emission when
`verify=1`):

- **ZIP** local-file entries: method 8 (Deflate via `preflate`) and method 0
  (stored, recursed into). Covers `.zip`, `.docx`, `.xlsx`, `.pptx`, `.jar`,
  `.apk`, `.epub`. Entries with data descriptors (`bit 3`), encryption,
  ZIP64 or ambiguous lengths fall back cleanly.
- **GZIP** (RFC 1952): optional header fields (`FEXTRA`, `FNAME`, `FCOMMENT`,
  `FHCRC`), concatenated members, raw Deflate body via `preflate`, recursion
  into the inflated payload (exposes TAR/ZIP/JPEG inside `.tar.gz`).
- **TAR**: POSIX ustar / GNU header scan (valid checksum, 512-byte blocks) at
  any stream position, so embedded files inside `.tar`, `.tar.gz` and
  `.tar.zst` are transformed individually.
- **PNG**: concatenates consecutive `IDAT` payloads, strips 2-byte zlib
  header + 4-byte Adler-32, inflates raw Deflate via `preflate`, and rebuilds
  exact `IDAT` chunk framing and CRCs on decode.
- **Zstandard frames**: `0xFD2FB528` frames are decompressed and recursed
  into. The original frame is re-encoded with deterministic `ZSTD_compress2`
  by probing compression levels (3, 1, 6, 9, 12, 15, 19, ...) and header
  flags (checksum, content size). Only an exact byte-for-byte match is
  unfolded; otherwise the original frame stays verbatim in `coded`.
- **JPEG leaf**: baseline/progressive JPEG is encoded with Brunsli (without
  Brotli, or with Brotli when `brotli=1`), byte-exactly verified, and stored
  in `coded`.
- **Optional bare zlib heuristic**: not enabled by default (see limits).

## Files

| File | Purpose |
| :--- | :--- |
| `cls-nest.cpp` | CLS v0.10 ABI, options, NST1 container, streaming I/O |
| `nest_common.hpp` | limits, endian helpers, CRC-32/Adler-32, options parser, recipe tags |
| `nest_deflate.hpp` | bounded Deflate scanner (used before `preflate_decode`) |
| `nest_brunsli.hpp` | JPEG bounds scan and Brunsli wrappers |
| `nest_encode.hpp` | recursive encoder and container transforms |
| `nest_decode.hpp` | recipe evaluator and strict decode validation |
| `nest.map` | ELF export version script (exports only `ClsMain`) |
| `arc.ini` | optional aliases: `nest = nest+srep+lzma:max`, `nestz = nest+zstd:19:ldm` |

## Build

Built directly by the repository `cls/Makefile`, reusing the already-vendored
`preflate` (with the stored-block alignment fix applied in
`cls/third_party/xtool/preflate/preflate_block_decoder.cpp`), `brunsli`,
`brotli`, and `zstd` objects:

```sh
make -C cls all-platforms   # linux + win64 + arm64
make -C cls linux win64 arm64
```

## Usage

Direct use without `arc.ini`:

```sh
arc a -cfg- -mnest+lzma archive.arc files/
arc a -cfg- -mnest:b=64k:depth=3:maxexp=1m+lzma archive.arc files/
arc a -cfg- -mnest:zip=0:gz=0:jpeg=0+lzma archive.arc files/
arc a -cfg- -mnest:flat=1+lzma archive_flat.arc files/     # A/B debug
unarc x -cfg- -o+ -dp outdir archive.arc
```

Put `cls-nest.so` / `cls-nest.dll` next to `arc`/`unarc`/`unarc.dll`.
`arc.ini` adds `nest` (`nest+srep+lzma:max`) and `nestz`
(`nest+zstd:19:ldm`) aliases when loaded with `-cfg=arc.ini` (or merged into
the global `arc.ini`).

### Options (`-mnest:<opt>:<opt>...`)

| Option | Default | Values | Description |
| :--- | :--- | :--- | :--- |
| `b` | `64m` | `64k` .. `256m` | Streaming chunk size |
| `depth` | `4` | `1` .. `8` | Maximum container recursion depth |
| `maxexp` | `256m` | `1m` .. `512m` | Anti-bomb expansion budget per chunk |
| `zip` | `1` | `0`/`1` | ZIP local-entry unfolding |
| `gz` | `1` | `0`/`1` | GZIP unfolding |
| `tar` | `1` | `0`/`1` | TAR entry scanning |
| `png` | `1` | `0`/`1` | PNG `IDAT` unfolding |
| `zstd` | `1` | `0`/`1` | Zstd frame unfolding (exact re-encode only) |
| `jpeg` | `1` | `0`/`1` | JPEG to Brunsli leaf transform |
| `verify` | `1` | `0`/`1` | Verify exact round-trip per container; fall back raw on mismatch |
| `flat` | `0` | `0`/`1` | Debug: put all streams into `data` (no 3-stream grouping) |
| `brotli` | `0` | `0`/`1` | Brotli-compress the Brunsli bitstream inside `coded` |

Sizes use `k` and `m` suffixes (case-insensitive, powers of 1024), or a
bare byte count. Option parsing is strict: unknown keys, empty segments,
leading/double/trailing `:` separators and unknown suffixes return
`CLS_ERROR_INVALID_COMPRESSOR`.

## Architecture

Each input chunk is scanned for candidate container/leaf signatures. When a
transform succeeds, its reconstruction is serialized as a prefix recipe and
its bytes are emitted into the three streams:

1. **`data`**: raw/uncompressed payloads, inflated Deflate/Zstd plaintexts,
   stored entry contents, raw literal byte ranges.
2. **`meta`**: container headers, TAR headers, PNG chunk framing, zlib
   headers/Adler-32, `preflate` correction diffs, and the recipe bytes.
3. **`coded`**: Brunsli-recompressed JPEG leaves and Zstd frames that did not
   reproduce byte-for-byte.

With `flat=0` the chunk payload is
`data_stream | meta_stream | coded_stream | recipe`; refs carry stream ids
0/1/2. With `flat=1` every stream is remapped to `data` (sid 0) in encoder
emission order, `meta_len = coded_len = 0`, and all refs use sid 0. This lets
downstream compressors (`+srep+lzma`, `+zstd`, `+zpaq`) see homogeneous data.

### NST1 container

Stream header (12 bytes):

```
"NST1" | version=1 (1) | flags=0 (1) | reserved=0 (2) | header_crc32 (4 LE)
```

Record header (20 bytes):

```
kind (1) | flags=0 (1) | reserved=0 (2) |
raw_len (4 LE) | pay_len (4 LE) | raw_crc (4 LE) | pay_crc (4 LE)
```

- `kind = 0x00`: RAW literal `raw_len` bytes, `pay_len = raw_len`,
  payload is the raw bytes.
- `kind = 0x01`: NEST chunk; payload is
  `data_len(4) | meta_len(4) | coded_len(4) | recipe_len(4) | streams | recipe`.
- `kind = 0xFF`: END; `raw_len` = low 32 bits of total raw size, `pay_len` =
  high 32 bits, `raw_crc` = full-stream CRC-32, `pay_crc = 0`, no payload.

The header CRC-32 covers bytes 0..7. `pay_crc` is checked before any recipe
parsing or decoder call. All record lengths are validated with 64-bit
arithmetic.

### Recipe serialization

Prefix-encoded tags:

| Tag | Node | Encoding |
| :--- | :--- | :--- |
| `0x00` | `REF` | `sid (1)`, `offset (u32 LE)`, `length (u32 LE)` |
| `0x01` | `CONCAT` | `n (u32 LE)`, then `n` child nodes |
| `0x02` | `DEFLATE` | `plain_child`, `diff_child` |
| `0x03` | `PNG_IDAT` | `n (u32 LE)`, `n` sizes (`u32 LE` each), `hdr (2)`, `adler (4)`, `deflate_child` |
| `0x04` | `BRUNSLI` | `flags (1: bit0 = brotli used)`, `coded_child` |
| `0x05` | `ZSTD_FRAME` | `flags (1: bit0 = checksum, bit1 = content-size flag)`, `level (1)`, `plain_child` |
| `0x06` | `EMPTY` | no payload |

The recipe must be consumed exactly (no trailing bytes, no unknown tags, no
out-of-bounds refs or lengths, no cycles, no overflow).

Two nodes carry one extra flag byte compared with the shorthand signatures
in the task description: `BRUNSLI` stores a `flags` byte to record whether
Brotli was applied (`brotli=1`), and `ZSTD_FRAME` stores header `flags`
(checksum, content-size flag) before `level` so the decoder can reproduce
the exact frame header. Everything else follows the specified encoding.

### Safety invariants

- `CLS_THREAD_SAFE = 1` (no global mutable state; per-call contexts).
- `CLS_EXPAND_DATA = 1` in `CLS_PREPARE_METHOD`.
- No stdout/stderr output; no `exit()`/`abort()`; all C++ exceptions caught
  (`std::bad_alloc` -> `CLS_ERROR_NOT_ENOUGH_MEMORY`, others ->
  `CLS_ERROR_GENERAL`); callback read/write error codes propagated.
- Anti-bomb budget: encode and decode expansion per chunk is bounded by
  `min(maxexp, max(64 MiB, 32 * raw_len))`, capped at `512 MiB`.
- Recipe limits: max depth 128 nodes nesting, max 4,000,000 recipe nodes,
  max 1,000,000 CONCAT children. Chunk cap 256 MiB, payload cap 512 MiB,
  recipe cap 128 MiB.
- Before every Deflate decode, a bounded scanner computes the exact output
  size and rejects streams that exceed the remaining expansion budget.
- ZIP/GZIP/PNG/TAR/Zstd/JPEG transforms that fail parsing, decoding, or
  exact re-encoding fall back to literal bytes; `verify=0` skips only the
  re-encode verification step, never the structural validation.

## Verification

```sh
./verify.sh
```

`verify.sh` builds all three targets and the ASan harness, then checks:

1. Binary sizes, ELF `GNU_STACK RW`, only `ClsMain` exported; Win64 imports
   only `KERNEL32.dll` + `msvcrt.dll`, only `ClsMain` exported.
2. Deterministic generated corpus: JPEG-in-ZIP-in-`.tar.gz`, multi-IDAT
   PNG-in-ZIP, Zstd frame wrapping a tar with text +
   JPEG (`zstd -q -3`), mixed tar/bin with random data, empty file, bogus and
   truncated headers, fake `PK\x03\x04` / `FF D8` magics,
   concatenated GZIP, custom GZIP header fields, stored-Deflate GZIP, stored
   ZIP entries. Full byte-for-byte comparison after compress + extract.
3. Option toggles: `zip=0`, `gz=0`, `jpeg=0`, `depth=1`, `verify=0`, `flat=1`.
   Each archive must extract byte-exactly, and every toggle except
   `verify=0` must visibly change the encoded stream.
4. Ratio measurements: `raw`, `-m9`, `-mnest+lzma` (`flat=0`), and
   `-mnest:flat=1+lzma` on seven files; asserts `nest < m9` on
   `bundle.tar.gz`, `pngs.zip`, `zstd_inner.tar.zst` and
   `stored.zip` (so JPEG-in-ZIP-in-tar.gz, PNG-in-ZIP, Zstd
   recursion and stored-entry recursion are proven to engage), and verifies
   a `flat=1` archive extracts byte-exactly.
5. FreeArc-c integration: direct `-cfg- -mnest+lzma`, invalid option
   rejection (`nest:bogus`, `b=1k`, `depth=0`, `depth=9`, `zip=2`),
   multithreaded `-mt4 -m4x4:b256k:nest`, solid `-s100m -mnest+lzma` plus
   single-file subset extraction.
6. Cross-platform: Win64 `arc.exe` / `unarc.exe` under Wine; `unarc.dll`
   (`unarc_run`) under Wine via a small C host; Linux <-> Win64
   cross-extract; ARM64 `arc` / `unarc` under `qemu-aarch64`; x86_64 <->
   ARM64 cross-extract.
7. Adversarial ASan + UBSan + LSan harness (`test_nest.cpp`): 17-byte trickle
   `PARTIAL_READ`/`FULL_READ`, header CRC corruption, trailing byte after
   END, truncated records/streams, payload bitflips (rejected by `pay_crc`
   before decoding), forged `data_len`/`meta_len`/`coded_len`/`recipe_len`
   overflows, huge `pay_len`, crafted unknown/trailing recipe tags, invalid
   PNG/ZSTD/BRUNSLI nodes, deeply nested CONCAT (100 levels accepted, 5000
   levels rejected safely without stack overflow), zip/gzip bombs over
   `maxexp=1m` falling back to a RAW record with exact round-trip, 0-byte
   input, `brotli=1` Brunsli round-trip, strict option parsing (empty
   segments, trailing `:`, undocumented keys/suffixes), and callback abort
   code `-9` propagation on read and write.
8. Main repository `git status --porcelain` is empty before and unchanged
   after the run.

Note on UBSan and third-party code: the vendored brunsli encoder contains
pre-existing benign shift/alignment undefined behavior (`HuffExtend` negative
left shift, unaligned `uint16_t` store). The ASan build keeps ASan on all
code and full UBSan on plugin code and the harness, with only
`-fno-sanitize=shift,alignment` on the brunsli units.

### Sample ratio table (from `verify.sh`)

Measured on the generated corpus with the system FreeArc-c binary
(`arc a -cfg- -m...`, archive bytes, fresh archive per test):

| File | raw | `-m9` | `nest+lzma` flat=0 | `nest:flat=1+lzma` |
| :--- | ---: | ---: | ---: | ---: |
| `bundle.tar.gz` | 641,870 | 407,742 | 279,070 | 292,705 |
| `pngs.zip` | 296,975 | 281,268 | 225,926 | 226,100 |
| `zstd_inner.tar.zst` | 60,564 | 59,927 | 44,563 | 44,562 |
| `stored.zip` | 242,025 | 235,768 | 189,331 | 189,366 |
| `mixed.tar` | 1,546,240 | 449,913 | 275,926 | 267,133 |
| `mixed.bin` | 368,063 | 344,128 | 270,995 | 271,109 |
| `photo.jpg` | 60,477 | 59,696 | 44,253 | 44,257 |

(`-mprecomp+lzma` is not available in the test FreeArc-c binary, so no
column is shown. Values depend on the generated corpus and system tool
versions; `verify.sh` prints the current numbers on every run.)

## Limitations

- **Deflate**: only streams that preflate can reproduce byte-for-byte are
  unfolded; otherwise bytes stay literal. The stored-block alignment bug
  (`(-_input.bitPos()) & 7`) is fixed directly in
  `cls/third_party/xtool/preflate/preflate_block_decoder.cpp`.
- **ZIP**: data-descriptor entries, encrypted entries, ZIP64, multi-disk
  archives, and non-Deflate compression methods other than stored fall back
  to raw scanning. Central directory bytes are kept in `meta` verbatim.
- **Zstd**: frames with dictionaries, skippable frames, or output that does
  not exactly match the vendored zstd re-encoder stay in `coded` (still
  stored in the separated `coded` stream, but not recursed into). Frames
  produced by a different zstd version can fall into this case even when the
  compression level is in the probe list.
- **JPEG**: only contiguous complete JPEG streams are detected; chunks split
  across a chunk boundary are left literal. Non-baseline/progressive edge
  cases that Brunsli rejects stay literal.
- **PNG**: only consecutive `IDAT` runs are unfolded; other chunk types are
  kept verbatim in `meta`. APNG/animation semantics are unaffected because
  all chunks are reproduced byte-for-byte.
- **TAR**: heuristic 512-byte header scan; corrupt checksums or non-ustar/GNU
  formats are left literal.
- **Bare zlib**: no stand-alone zlib transform; zlib streams are only
  unfolded inside PNG containers. `flat=1` is a debug option and
  can be slightly larger or smaller depending on the corpus.
- **`verify=0`**: skips only the final byte-exact re-encode verification;
  structure and checksums are still validated and malformed transforms still
  fall back.
