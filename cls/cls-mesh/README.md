# cls-mesh

Native 64-bit CLS v0.11 lossless mesh precompressor for **glTF / GLB** and explicit **raw vertex/index buffers**, built on **meshoptimizer** (MIT). It either unfolds `EXT_meshopt_compression` / `KHR_meshopt_compression` views back to raw bytes, or encodes uncompressed views with meshoptimizer so the next compressor (`lzma`, `zstd`, `srep`) sees compact mesh data. Extraction always returns the original bytes exactly.

## Source layout

| File | Responsibility |
| :--- | :--- |
| `cls-mesh.cpp` | CLS entry point (`ClsMain`), streaming I/O, probe, MSH1 record framing, format header comment |
| `mesh_common.h` | Format constants, byte helpers, CRC-32, limits, memory clamps, shared GLB/JSON prefix classifiers |
| `mesh_options.h/.cpp` | `MeshOpts`, parameter parsing, raw-layout predicates |
| `mesh_json.h/.cpp` | Strict JSON DOM parser, integer accessors, base64 |
| `mesh_codec.h/.cpp` | meshoptimizer v1.3 codec and filter wrappers |
| `mesh_container.h/.cpp` | One `ViewRec` record type, payload serialization, validation, restoration |
| `mesh_gltf_parse.h/.cpp` | GLB container and glTF buffers/views/accessors parsing, per-view role analysis |
| `mesh_guard.h/.cpp` | Whole-file size policy, thresholds, `TransformStats`, deterministic LZMA1 trial (LZMA SDK adapter isolated from meshoptimizer codec) |
| `mesh_transform.h/.cpp` | Selective unfold, raw encode, raw layout, payload assembly |
| `meshoptimizer/` | Vendored meshoptimizer v1.3 (`meshoptimizer.h`, `vertexcodec.cpp`, `indexcodec.cpp`, `vertexfilter.cpp`, `LICENSE.md`) |
| repo `src/Compression/LZMA2/sdk25/lzma_fastenc.c` | Public-domain LZMA SDK 25.01 wrapper used only for the unfold size trial (compiled as a C object by the build; not vendored into `cls-mesh/`) |
| `mesh.map` | Linker version script exporting only `ClsMain` |
| `arc.ini` | Optional method aliases |

## Upstream pin

- **meshoptimizer v1.3**, tag `v1.3`, commit `9e1f07b159d3cb777f1c67ed31fc11fd117986f4`, MIT license.
- Local patch: added thread-safe `meshopt_encodeIndexBufferVersion` and `meshopt_encodeIndexSequenceVersion` (bitstream unchanged) so the plugin never touches global encoder state. Vertex encoding already accepts an explicit version (`meshopt_encodeVertexBufferLevel`).
- **LZMA SDK 25.01** (public domain, already in the repository at `src/Compression/LZMA2/sdk25/`) is linked through its existing `lzma_fastenc.c` unity wrapper for the deterministic single-threaded size trial. No copy is added to `cls-mesh/`.
- `gltfpack` is not vendored and never invoked by the plugin; it was only used externally to make some test assets.

## What it does

- **GLB** (`glTF` magic, version 2, declared length inside the stream) and **glTF JSON** with `"asset"` and `"buffers"` whose buffers are embedded base64 data URIs. External `.bin` glTF files are copied raw (the archive handles the `.bin` separately, optionally via the raw-layout options).
- **Already meshopt-compressed views** (`EXT_meshopt_compression` / `KHR_meshopt_compression`): decodes `ATTRIBUTES` (`meshopt_decodeVertexBuffer` + filters `OCTAHEDRAL`, `QUATERNION`, `EXPONENTIAL`), `TRIANGLES` (`meshopt_decodeIndexBuffer`) and `INDICES` (`meshopt_decodeIndexSequence`). A view is unfolded only when re-encoding the raw bytes with the same recorded codec version, level/filter parameters reproduces the original compressed bytes exactly; otherwise the original compressed bytes are kept verbatim. `COLOR` filter is skipped for KHR (unsupported) and treated as malformed for EXT.
  - **Density guard**: views whose decoded size exceeds 2.5x the compressed view size stay compressed (amended §4 requirement). Low-ratio views still unfold; dense views (for example `meshopt_filters.glb` and `DamagedHelmet_cc.glb`'s dense index view) stay compressed.
  - **FLOAT32 guard (unfiltered attributes)**: unfiltered attribute views referenced by a `FLOAT` (`componentType` 5126) accessor stay compressed for the same reason. Filtered `EXPONENTIAL` views remain eligible when their density is low.
  - Both guards are deterministic from the glTF metadata and view sizes. Low-ratio EXT attribute and filter parameter recovery are covered by `meshopt_ext_quant.glb` (unfold) and by `coretest`'s direct transform test on `meshopt_filters_small.glb` (kind 1 records with recovered OCT/QUAT/EXP parameters and exact roundtrip), independent of the whole-file size guard. In the archive-size corpus `meshopt_filters_small.glb` falls back to a raw copy because the payload fails the whole-file LZMA trial.
- **Uncompressed views**: indices (`SCALAR` accessor, `UNSIGNED_SHORT`/`UNSIGNED_INT`, view used as indices; `TRIANGLES` when the primitive mode is `TRIANGLES` or absent and the count is a multiple of 3, else `INDICES`) and vertex attributes (referenced by vertex accessors, stride known, multiple of 4, `<= 256`, view length equals `count * stride`). Encoding is kept only when it is smaller and `decode(encode(x)) == x` byte-for-byte. When triangle encoding reorders triangles, the order-preserving `INDICES` sequence mode is tried as a fallback and stored only if it is smaller and decodes byte-exactly. Ambiguous views are skipped, views are never merged, and the JSON is left untouched (base64 text is re-encoded and must match the original text exactly).
- **Float32 attribute gate**: uncompressed glTF attribute views with any `FLOAT` (`componentType` 5126) accessor are kept raw (amended §4 requirement). Quantized integer attributes (`KHR_mesh_quantization`) and index views are encoded, and explicit raw layout (`vtx=`/`idx=`) still encodes any data. On the measured corpus this leaves `FLOAT32`-only files raw or on the raw-copy fallback while quantized samples encode and win.
- **Whole-file size guard (all transform paths)**: before emitting a `MESH` record, the payload's fixed metadata (28-byte header, 16 bytes per span, 48 bytes per view record, 32 bytes per base64 container plus its span/view tables) must be `<= 512` bytes (`payload_meta_info()` in `mesh_container.cpp` is the single metadata-size owner, using `kPayloadHdrSize`, `kSpanRecSize`, `kViewRecSize`, `kB64HdrSize`).
  - Encode-only glTF/GLB transforms (no unfolded view) must also save at least 128 raw bytes versus the original file (`pay_len + 128 <= orig_len`). Explicit raw layout applies the trial without that glTF/GLB raw-saving rule.
  - Every candidate — encode-only glTF/GLB, unfolded views and explicit raw layout (`vtx=`/`idx=`) — is checked with a deterministic single-threaded LZMA1 size trial (8 MiB dictionary, `lc=3 lp=0 pb=2`, normal parse, `fb=32`, bt4, `mc=32`, `numThreads=1`, matching default `-mlzma`) over the original file and the candidate payload. The trial streams input and counts output bytes without allocating an output buffer. The candidate is accepted only when `pay_trial <= orig_trial + 64`, leaving margin for the 52-byte MSH1 frame inside the +128 B archive cap.
  - Otherwise the payload is cleared and the whole file is emitted as a raw `MSH1` copy. This abandons metadata-heavy multi-view files (80/120 primitives with tiny index views), expansion-heavy valid 6-view KHR fixtures, `Box.glb` and `meshopt_filters_small.glb`, while keeping wins such as `DamagedHelmet_cc.glb` (-17,241 B), `meshopt_ext_quant.glb` (+93 B) and guarded raw-layout transforms within the cap.
  - `mesh_guard.cpp` owns the policy and trial; `emit_guarded_payload()` in `cls-mesh.cpp` is the single guard+emit boundary for GLB, JSON and explicit raw layout; `emit_gltf_if_accepted()` only parses/transforms glTF/GLB before calling it. No transform path bypasses the guard.
  - The LZMA trial's transient encoder memory is covered by a dedicated 128 MiB reserve in the reported compression memory formula (no trial output buffer; the write callback only counts bytes).
- **Explicit raw layout**: when `vtx=` or `idx=` plus `count=` and `mode=` are given and `count * stride` equals the stream size exactly, the whole stream is treated as one raw buffer view. No stride is ever guessed. The transform passes the same whole-file guard (fixed metadata cap and deterministic LZMA1 trial) before emission.
- **Streaming and memory**: plain non-candidate streams are copied block by block without buffering the whole input; reads are bounded by the remaining space in the current block, so their buffer stays `<= b`. A GLB candidate buffers at most its declared file length (`<= 512 MiB`), a JSON candidate at most 512 MiB + 1 byte (the extra byte detects an oversized stream), and an explicit raw layout at most `count*stride + 1` bytes before it can decide. A candidate that falls back to raw copy drains in `b=` chunks.
- Anything else (non-mesh data, malformed or oversized input) is copied raw inside the container. Every transformed file is decoded and compared to the original before emission (`verify=1`). Transform buffers are released before the verification decode to lower the peak.

## Options

`-mmesh:b=128m:gltf=1:glb=1:unfold=1:encode=1:verify=1:vtx=:idx=:count=:mode=`

| Option | Default | Description |
| :--- | :--- | :--- |
| `b=` | `128m` | Read block size, `64k`..`512m` |
| `gltf=0\|1` | `1` | Process `.gltf` JSON |
| `glb=0\|1` | `1` | Process `.glb` |
| `unfold=0\|1` | `1` | Unfold `EXT_meshopt_compression` / `KHR_meshopt_compression` views (subject to the density, FLOAT32 and whole-file LZMA-trial guards) |
| `encode=0\|1` | `1` | Encode uncompressed glTF/GLB buffer views and explicit raw layout |
| `verify=0\|1` | `1` | Decode and compare the rebuilt file before emitting it |
| `vtx=` | unset | Raw vertex stride, multiple of 4, `4`..`256` |
| `idx=2\|4` | unset | Raw index size |
| `count=` | unset | Raw buffer element count |
| `mode=attr\|tri\|idx` | unset | Raw buffer mode |

An unknown or invalid parameter makes `CLS_PREPARE_METHOD` and `CLS_COMPRESS` return `CLS_ERROR_INVALID_COMPRESSOR` (`-7`). Raw layout is active only when (`vtx` or `idx`) + `count` + `mode` are all present and `count * stride == stream size`; otherwise a non-glTF/GLB stream is copied raw.

## CLS contract

- Exported symbol: `ClsMain` only.
- `CLS_ID` = `mesh.freearc-c`, `CLS_VERSION` = `1.0.0`, `CLS_THREAD_SAFE` = 1 (no mutable global state), `CLS_STREAM_MODE` = `CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC` (11).
- `CLS_PREPARE_METHOD`: reads `CLS_GET_PARAMSTR`, publishes `CLS_BLOCK = b`, `CLS_MEMORY`, `CLS_DECOMPRESSION_MEMORY`, `CLS_EXPAND_DATA = 1`.
  - `CLS_MEMORY = clamp_i32(b + 3*FILE_LIMIT + PAYLOAD_LIMIT + 64 MiB + 128 MiB trial reserve)`
  - `CLS_DECOMPRESSION_MEMORY = clamp_i32(PAYLOAD_LIMIT + 3*FILE_LIMIT + 64 MiB)`
  - Both saturate to `INT_MAX` (`2147483647`) with `FILE_LIMIT = PAYLOAD_LIMIT = 512 MiB`, because the worst-case limits exceed the CLS 32-bit memory field. The terms cover the buffered candidate, bounded JSON DOM (depth 64, <= 1,000,000 nodes, strings bounded by the input limit), transform payload, verification copy, per-view restoration scratch and the single-threaded 8 MiB-dictionary LZMA trial encoder tables (no trial output buffer).
- `CLS_PROBE`: `100` for GLB (`glTF`), for glTF JSON that describes `"buffers"` when `"asset"`/`"buffers"` appear in the supplied prefix (the plugin scans up to 64 KiB; `arc --auto-cls` supplies a 64 KiB prefix, and a direct caller that supplies less only exposes that prefix), and for a matching explicit raw layout. An explicit raw layout larger than the supplied prefix (for example > 64 KiB with `arc --auto-cls`) returns `0` because the total size cannot be confirmed from the prefix; a caller that supplies the complete stream gets `100`. Returns `0` otherwise (never `CLS_ERROR_NOT_IMPLEMENTED`). GLB/JSON prefix recognition is shared by probe, compression classification and `parse_glb` (`glb_prefix_ok`, `json_starts_object`). A padded glTF JSON with keys after 3 KB is covered by an `arc --auto-cls` integration test; `test_probe` covers the 63/64-byte JSON whitespace bound and the raw-layout prefix limit.

## Stream format (`MSH1` v1)

Stream header, 12 bytes:

```
"MSH1" (4) | version=1 (1) | flags=0 (1) | reserved=0 (2) | CRC-32 IEEE of first 8 bytes (4 LE)
```

Then 20-byte record headers until `END`:

```
kind (1): 0x00 = RAW literal chunk, 0x01 = MESH transformed file, 0xFF = END
flags (1) = 0, reserved (2) = 0
raw_len (4 LE): restored bytes of this record
pay_len (4 LE): payload bytes after the header
raw_crc (4 LE): IEEE CRC-32 of restored bytes
pay_crc (4 LE): IEEE CRC-32 of payload bytes (checked before decoding)
payload[pay_len]
```

- `END`: `raw_len` = low 32 bits of total restored size, `pay_len` = high 32 bits of total restored size, `raw_crc` = CRC-32 of the whole restored stream, `pay_crc` = 0.
- `RAW` record: `pay_len == raw_len`, `raw_crc == pay_crc`, `raw_len <= 512 MiB`. Any stream has at least 52 bytes of framing (12 + 20 + 20), plus 20 bytes per extra read block.
- Decompression rejects truncated streams, bad payload CRC (before decode), bad restored CRC, inconsistent sizes and unknown kinds/modes with `CLS_ERROR_BAD_COMPRESSED_DATA` (`-8`).

`MESH` payload (`file_type` 0 = glTF JSON, 1 = GLB, 2 = explicit raw buffer; all integers LE):

```
u8  file_type
u8  reserved[3] = 0
u64 orig_file_len
u32 nfile_spans          spans of the original file copied verbatim
u32 nfile_views          transformed views addressed in the file (GLB BIN or raw buffer)
u32 nb64                 base64 containers (glTF JSON data URI buffers)
u32 reserved = 0
file spans:   (u64 off, u64 len) * nfile_spans
file views:   view record * nfile_views
base64 containers:
  u64 text_off, u64 text_len (== b64(bin_len)), u64 bin_len, u32 nspans, u32 nviews
  spans: (u64 off, u64 len) * nspans
  views: view record * nviews
data section: file span bytes, file view data blocks, then for each container its span bytes and view data blocks
```

View record (48 bytes):

```
u8  kind     1 = unfolded meshopt view: data = raw bytes, restore = re-encode with recorded parameters
             2 = encoded raw view:      data = meshopt stream, restore = decode (no filter)
u8  mode     0 ATTRIBUTES, 1 TRIANGLES, 2 INDICES
u8  filter   0 NONE, 1 OCTAHEDRAL, 2 QUATERNION, 3 EXPONENTIAL (kind 1 + ATTRIBUTES only)
u8  codec_ver  meshopt bitstream version (0 or 1)
u8  level      vertex encode level used (0..3; 0 for indices)
u8  fbits      filter bit count K used when re-encoding (kind 1)
u8  fmode      EXP filter mode used when re-encoding (kind 1)
u8  idx_size   2 or 4 for index modes, 0 for ATTRIBUTES
u64 off        region offset (file for file views, buffer for base64 views)
u64 orig_len   region length in the original file/buffer
u64 raw_len    uncompressed length (count*stride or count*idx_size)
u32 stride     byteStride (ATTRIBUTES) or idx_size (index modes)
u32 count      element count
u32 data_len   stored data length for this view
u32 reserved   = 0
```

File spans, file views and base64 text ranges cover `[0, orig_file_len)` exactly once; container spans and views cover `[0, bin_len)` exactly once. `decode_mesh_payload` requires the data section sum to match the payload length exactly.

## Limits

- File size limit 512 MiB; larger streams are copied raw.
- Uncompressed view limit 512 MiB; payload limit 512 MiB (a transform whose payload would exceed it is emitted raw); 1,000,000 records max; JSON nesting depth 64 and <= 1,000,000 JSON values.
- Any out-of-bounds view, malformed original structure, failed roundtrip verification or oversized input is copied raw as a whole (never reads out of bounds; index/attribute bounds checks use 64-bit division/overflow-safe arithmetic).
- Pinned encoder settings for raw views: vertex codec version 1, level 2; index codec version 1.
- `verify=0` skips the compression-time comparison but decompression still checks both CRC-32 values.

## Build

```bash
make -C cls all-platforms     # builds cls/build/{linux,win64,linux-arm64}/cls-mesh.{so,dll}
```

Outputs: `cls/build/linux/cls-mesh.so`, `cls/build/win64/cls-mesh.dll`, `cls/build/linux-arm64/cls-mesh.so`. The build also compiles `src/Compression/LZMA2/sdk25/lzma_fastenc.c` once per target as a C object and links `-pthread` on POSIX (SDK encoder internal locking); the Windows DLL uses the SDK's Win32 thread layer. Copy the plugin beside `arc`/`unarc` (or `unarc.dll`).

`arc.ini` aliases (optional; do not redefine bare `mesh` in a merged `arc.ini`):

```ini
[Compression methods]
mesh_max = mesh+srep+lzma:max
meshz    = mesh+zstd:19:ldm
```

## Usage

```bash
arc a -cfg- -mmesh+lzma archive.arc model.glb
arc a -cfg- -mmesh:b=64k:verify=0+lzma archive.arc big.glb
arc a -cfg- -mmesh:vtx=12:count=256:mode=attr+lzma archive.arc positions.raw
arc a -cfg- -mmesh+... --auto-cls -mlzma archive.arc folder_of_glbs/
unarc x -cfg- -y -dpout/ archive.arc
```

## Tests executed

Workspace tests in `_work/mesh_work/` (see its README for exact commands):

| Command | Result |
| :--- | :--- |
| `make` (plugin + `cls_roundtrip` + `coretest` + `lzma_fastenc.o`), `make mkmeshopt` | build OK |
| `./coretest` (direct module unit tests, no CLS host; includes guard boundaries/trial, explicit raw-layout stats and trial rejection, direct filter records and determinism/concurrent-call checks) | 69 passed, 0 failed |
| `python3 test_mesh.py` (contract, probe, padded `arc --auto-cls`, harness, partial=1/oversize/trailing-GLB/whitespace/raw-probe regressions, arc/unarc, multi-primitive/6-view unfold-overcap/raw-layout archive regressions, trial-rejection archive regressions for raw layout and encode-only GLB, deterministic-stream checks, size-policy gates, coretest) | 286 passed, 0 failed |
| `python3 test_malformed.py` (malformed originals, overflow regressions, guards, corrupt containers) | 169 passed, 0 failed |
| ASan + UBSan (`detect_leaks=1`, SDK object with `-fno-sanitize=alignment` for intentional LE unaligned loads) on `coretest`, all sample roundtrips (partial 0/17/1-byte reads, including real assets) and the 169-case malformed corpus | 0 failures, no sanitizer reports |
| `tests/test_cls.sh` section `13x3. cls-mesh` (standalone run) | 3 passed: Linux, Win64/Wine + unarc.dll, ARM64/QEMU + cross-compat |

Repo integration checks:

```bash
bash tests/test_cls.sh   # section 13x3 runs Linux, Wine, QEMU and cross-compat checks
```

Exports checked: `nm -D cls/build/linux/cls-mesh.so` and `aarch64-linux-gnu-nm -D cls/build/linux-arm64/cls-mesh.so` list only `ClsMain`; the Win64 DLL export table lists only `ClsMain`.

## Measurements

`arc a` archive sizes (`-mlzma` vs `-mmesh+lzma`, single archive per sample, bytes):

| Sample | Raw | `lzma` | `mesh+lzma` | Delta | Path | Roundtrip exact |
| :--- | ---: | ---: | ---: | ---: | :--- | :---: |
| `minimal.glb` (synthetic float grid) | 6332 | 2279 | 1678 | -601 | encode(1) | yes |
| `minimal.gltf` (base64) | 8272 | 2583 | 1715 | -868 | encode(1) | yes |
| `minimal_quantized.glb` (KHR quantized) | 28936 | 8009 | 4390 | -3619 | encode(4) | yes |
| `big_quantized.glb` (>64 KiB) | 256788 | 73352 | 25526 | -47826 | encode(4) | yes |
| `meshopt_ext.glb` (synthetic EXT float/index) | 3564 | 1643 | 1673 | +30 | brut (guards) | yes |
| `meshopt_khr.glb` (synthetic KHR float/index) | 3436 | 1627 | 1659 | +32 | brut (guards) | yes |
| `meshopt_filters.glb` (OCT/QUAT/EXP dense) | 4704 | 2687 | 2717 | +30 | brut (guards) | yes |
| `meshopt_ext_quant.glb` (EXT quantized attr) | 800 | 663 | 756 | +93 | unfold(1) | yes |
| `meshopt_filters_small.glb` (OCT/QUAT/EXP small) | 1384 | 783 | 812 | +29 | brut (whole-file LZMA trial) | yes |
| `Box.glb` (Khronos) | 1664 | 800 | 831 | +31 | brut (whole-file guard) | yes |
| `Box_cc.glb` (`gltfpack -cc`) | 1852 | 971 | 1041 | +70 | unfold(3) | yes |
| `Box_cz_khr.glb` (`gltfpack -cz`) | 1816 | 958 | 1042 | +84 | unfold(3) | yes |
| `DamagedHelmet.glb` (Khronos) | 3773916 | 3294996 | 3282287 | -12709 | encode(1) | yes |
| `Lantern.glb` (Khronos) | 9564264 | 9398005 | 9392745 | -5260 | encode(3) | yes |
| `ToyCar.glb` (Khronos) | 5422412 | 3821492 | 3820756 | -736 | brut | yes |
| `DamagedHelmet_cc.glb` (`gltfpack -cc`) | 3350192 | 3196225 | 3178984 | -17241 | unfold(2) | yes |
| `note.txt` (non-mesh) | 456 | 293 | 329 | +36 | brut | yes |
| `tiny.png` (non-mesh) | 671 | 916 | 951 | +35 | brut | yes |
| `tiny.ktx2` (non-mesh) | 206 | 357 | 392 | +35 | brut | yes |

## Acceptance status

The implementation passes the amended `_work/mesh_work/PROMPT.md` gates on the tested corpus: the §4 density/FLOAT32/re-encode guards, the §5 order-preserving `INDICES` fallback, the unconditional whole-file guard (metadata `<= 512 B`; encode-only glTF/GLB must save `>= 128 B`; every transform path — encode-only, unfold and explicit raw layout — passes the deterministic LZMA1 trial within `+64 B` of the original trial, else raw copy) and the §11 stop checks. Roundtrips are exact, ASan/UBSan are clean, and every tested real asset stays within 128 bytes of `lzma` (worst `Box_cz_khr.glb +84`; `Box.glb` is a raw copy at 800 → 831, `+31`). Across the full sample table the worst delta is `meshopt_ext_quant.glb +93`. This status is limited to the measured corpus and listed tests; it is not a proof for arbitrary assets or compressors beyond those gates.

Gates enforced by `test_mesh.py` and measured on the samples above:

- **Already-meshopt archives `<= lzma + 128 B`**: all 8 samples pass (`+30`, `+32`, `+30`, `+93`, `+29`, `+70`, `+84`, `-17241`). `meshopt_ext.glb`, `meshopt_khr.glb` and `meshopt_filters.glb` stay raw by the §4 view guards (`+30`/`+32`/`+30`); `meshopt_filters_small.glb` is a raw copy (`+29`) because its unfold payload fails the whole-file LZMA trial; `meshopt_ext_quant.glb`, `Box_cc.glb`, `Box_cz_khr.glb` and `DamagedHelmet_cc.glb` unfold and pass the same cap.
- **At least one uncompressed GLB wins through a transformed view**: all synthetic quantized samples win and two real Khronos meshes win via encoding (`DamagedHelmet.glb -12709`, `Lantern.glb -5260`), using the order-preserving `INDICES` fallback where triangle encoding would reorder indices. `Box.glb` and `ToyCar.glb` are raw copies inside the cap (`+31` and `-736`).
- **Real Khronos meshes `<= lzma + 128 B`**: `Box.glb +31` (raw copy by the whole-file guard), `DamagedHelmet.glb -12709` (encoded), `Lantern.glb -5260` (encoded), `ToyCar.glb -736` (raw copy). `Box_cc.glb +70`, `Box_cz_khr.glb +84` and `DamagedHelmet_cc.glb -17241` also pass.
- **Whole-file `> +128 B` fallback and unconditional guard**: generated valid multi-primitive GLBs (80 primitives × 24 indices, 120 × 24, 40 × 600) and a valid 6-view KHR GLB (metadata `<= 512 B`, duplicate low-ratio filter views whose unfold payload fails the LZMA trial) all take the raw copy path (`brut`). For each case the test asserts `mesh+lzma <= lzma + 128` and also checks the true raw baseline `mesh:unfold=0:encode=0+lzma <= lzma + 128`. An explicit raw layout case (`raw_pos.bin`, `vtx=8:count=1024:mode=attr`) runs through the same guard; the test measures `mesh:<raw params>+lzma` against `lzma` and the raw baseline `mesh:<raw params>:encode=0+lzma` (both `<= lzma + 128`) plus exact direct and `arc`/`unarc` roundtrips. `test_whole_file_guard` checks all of this, plus two archive-level trial-rejection regressions whose candidates pass transform and structural checks but fail the LZMA trial: an explicit raw layout (`raw_trial_reject.bin`, 3072 → 1584 encoded bytes) and an encode-only GLB (`encode_trial_reject.glb`). Both must take the raw copy path (`brut`), stay `<= lzma + 128` against `lzma` and the true raw baseline, and roundtrip exactly through `arc`/`unarc`. `coretest` checks the guard thresholds (127 B saving rejected, 128 B accepted, metadata 513 rejected, encode-only trial rejection for an LZMA-expanding payload, raw-layout trial rejection, identical compressible unfold accepted, incompressible unfold expansion rejected, empty payload rejected) and concurrent/deterministic transform + trial calls.
- **Non-mesh files `<= lzma + 128 B`**: `note.txt +36`, `tiny.png +35`, `tiny.ktx2 +35`, all raw copies.
- **Roundtrips**: every sample is bit-exact under direct harness (0/17-byte partial reads), `arc`/`unarc`, Wine, QEMU and cross-platform extraction; corrupted MSH1 streams are rejected with `-8`.
- **Sanitizers**: ASan/UBSan with leak detection report no errors.

### §4/§5/§11 requirement matrix

The guards, fallback and whole-file size guard have no dedicated option and always apply when their feature is enabled (`unfold=1` / `encode=1`); `unfold=0` and `encode=0` disable the corresponding transform path.

| Clause | Requirement (amended prompt) | Implemented behavior | Measured evidence | Gate status |
| :--- | :--- | :--- | :--- | :--- |
| §4, already-compressed views | Unfold an `EXT_meshopt_compression` / `KHR_meshopt_compression` view only when re-encoding reproduces the original bytes exactly, decoded size is `<= 2.5x` compressed size, and unfiltered `ATTRIBUTES` are not referenced by a FLOAT32 accessor. Otherwise keep the compressed bytes; if no view is selected, copy raw. | Implements all three conditions; low-ratio unfiltered integer views and filtered views unfold when re-encoding reproduces the original bytes, then pass the whole-file guard (metadata `<= 512 B`; LZMA trial overhead `<= 64 B`) or fall back to raw copy. | Guarded samples stay raw: `meshopt_ext.glb +30`, `meshopt_khr.glb +32`, `meshopt_filters.glb +30`. Trial-backed unfolds: `meshopt_ext_quant.glb +93`, `Box_cc.glb +70`, `Box_cz_khr.glb +84`, `DamagedHelmet_cc.glb -17241`. `meshopt_filters_small.glb` passes view checks but fails the whole-file trial, so it is raw (`+29`); direct filter records are covered by `coretest`. | All 8 already-meshopt samples `<= lzma + 128 B`: pass. |
| §5, triangle index order | If `TRIANGLES` does not restore the original index order, try the order-preserving `INDICES` mode (`meshopt_encodeIndexSequence`); keep it only when smaller than raw and byte-exact. Otherwise keep raw indices or the original compressed view. | Tries `INDICES` as the fallback; stores it only when it is smaller and decodes byte-exactly. | `box_idx` raw TRIANGLES regression stores `INDICES` mode and roundtrips partial 0/17; `DamagedHelmet.glb -12709` and `Lantern.glb -5260` win via encoding; `Box.glb` is a raw copy (+31) by the whole-file guard. | Fallback exercised on reordering indices; real encodes win; raw bytes kept when fallback does not shrink. |
| §4, uncompressed attribute views | Uncompressed attribute views referenced by a FLOAT32 (`componentType` 5126) accessor stay raw; quantized/integer attributes and index views are encoded when smaller and exact. Explicit raw layout (`vtx=`/`idx=`/`count=`/`mode=`) encodes any data, including FLOAT32. | Matches: FLOAT32 attribute views are skipped by the encoder gate; integer/quantized views encode. | Quantized views win on `minimal_quantized.glb -3619`, `big_quantized.glb -47826`; `Lantern.glb` encodes its quantized views and wins `-5260`; `ToyCar.glb` stays a raw copy (`-736`); `Box.glb` stays raw (`+31`). | All quantized/raw/whole-file gates pass. |
| §8/§11, whole-file `> +128 B` fallback | Beyond +128 bytes versus `lzma`, the file must stay a raw copy within the limit or the transformation must be abandoned. | Single owner `accept_transformed_payload()` in `mesh_guard.cpp`: metadata `<= 512` bytes; encode-only glTF/GLB must save `>= 128` raw bytes; every transform path (encode-only, unfold and explicit raw layout) passes a deterministic single-threaded LZMA1 trial with `pay_trial <= orig_trial + 64` (margin for the 52-byte MSH1 frame); otherwise raw copy. One `emit_guarded_payload()` boundary serves GLB, JSON and raw layout; no path bypasses it. | Multi-primitive GLBs 80/120/40×600, valid 6-view KHR unfold-overcap GLB, raw layout (`raw_pos.bin`) and trial-rejection GLB/raw fixtures (`encode_trial_reject.glb`, `raw_trial_reject.bin`): raw copy where rejected, `mesh+lzma <= lzma + 128`, raw baseline `<= lzma + 128`, direct and `arc`/`unarc` roundtrips exact. `Box.glb` raw copy (+31); `meshopt_filters_small.glb` raw copy (+29); `DamagedHelmet_cc.glb` unfolds with -17241. | Regression, raw-layout archive, trial-rejection archive, raw-baseline and core trial-threshold tests pass. |
| §11, readiness | Do not declare ready if a roundtrip fails, sanitizers report an error, or a real mesh grows by more than 128 bytes versus `lzma`; a +128 B cap and the 52-byte MSH1 frame are allowed. | All roundtrips exact, ASan/UBSan clean; every real-asset sample is within the cap on the tested corpus. | Real assets: `Box.glb +31` (raw copy), `Box_cc.glb +70`, `Box_cz_khr.glb +84`, `DamagedHelmet.glb -12709`, `Lantern.glb -5260`, `ToyCar.glb -736`, `DamagedHelmet_cc.glb -17241`. Worst real asset is `Box_cz_khr.glb +84`; synthetic worst is `meshopt_ext_quant.glb +93`; MSH1 framing is 52 bytes (12 header + 20 record + 20 END). | **Met on tested corpus.** |

## Not verified / known limits

- No real Windows Explorer/GUI roundtrip was run; Win64 was verified under Wine (`arc.exe`, `unarc.exe`, `unarc.dll` host) and via Linux<->Win64 cross-extraction.
- Other Khronos assets (Sponza, FlightHelmet, MetalRoughSpheres, etc.) were not downloaded/tested; only `Box`, `DamagedHelmet`, `Lantern`, `ToyCar` plus the `gltfpack -cc/-cz` derivatives were tested.
- Draco (`KHR_draco_mesh_compression`) is out of scope and copied raw.
- `.gltf` with external `.bin` buffers is copied raw unless the `.bin` itself is compressed with explicit raw-layout options.
- No `gltfpack`-produced KHR sample with filters beyond the synthetic `meshopt_filters.glb` (dense, guarded to raw copy) and `meshopt_filters_small.glb` (low-ratio OCT/QUAT/EXP views; view records and exact roundtrip tested directly in `coretest`, archive path is raw copy by the LZMA trial guard) was tested.
- The `arc` binaries were not re-run under ASan (ASan preload into `arc` rejects compression); the plugin itself is exercised under ASan through the direct CLS harness, `coretest` and the malformed corpus.
- The exact 512 MiB + 1-byte JSON oversize boundary is verified by code inspection only. The bounded-read paths for partial 1-byte reads, raw layout beyond `b=64k`, raw-layout oversize, and GLB trailing/truncated bytes are covered by `test_mesh.py`.
- The whole-file guard uses a deterministic single-threaded LZMA1 size trial calibrated to default `-mlzma` for every transform path; it is not a guarantee for other following compressors or arbitrary assets, and it adds CPU time (two trial encodes, no output buffer) for every transformed candidate. Encode-only glTF/GLB candidates also use the structural raw-saving rule, and fixed metadata must stay `<= 512 B`. The `<= lzma + 128 B` caps are verified by the test suite on the corpus and regression cases, not proven for every possible file.
