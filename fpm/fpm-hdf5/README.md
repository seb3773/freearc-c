# fpm-hdf5

Zero-dependency **FreeArc Plugin Module (FPM)** for cataloging **HDF5**, **NetCDF-4**, **MATLAB v7.3 `.mat`**, and **NetCDF Classic (`CDF-1`, `CDF-2`, `CDF-5`)** metadata into a `.h5cat.jsonl` sidecar.

No `libhdf5` or `libnetcdf` is required on Linux or Windows. The plugin reads only metadata structures via bounded 64-bit `fseeko`/`_fseeki64` seeks, **never loads dataset chunks or pixel/array payloads**, and **never follows external links or virtual dataset targets on disk**.

## Coverage

- **HDF5 superblocks** `v0`, `v1`, `v2`, `v3` (4-byte and 8-byte offsets/lengths) and **userblock scanning** (`0`, `512 * 2^k` up to 1 MiB, detecting **MATLAB v7.3** `.mat` files).
- **Object headers** `v1` and `v2` (`OHDR`), continuation chunks (`0x0010` / `OCHK`), and committed **shared object header messages** (`0x000F` / flag `0x02`).
- **Both group storage models**:
  - Old-style (HDF5 ≤ 1.6): `Symbol Table` (`0x0011`) → B-tree v1 type 0 (`TREE`) + `SNOD` + Local Heap (`HEAP`, including soft links).
  - Modern (HDF5 1.8+ / NetCDF-4): inline `Link` (`0x0006`: hard/soft/external) **and** dense links via Fractal Heap (`FRHP`/`FHDB`/`FHIB`) + B-tree v2 type 5 (`BTHD`/`BTIN`/`BTLF`).
- **Dataspace** (`0x0001`) v1/v2 (`scalar`, `simple`, `null`, `unlimited` dimensions).
- **Datatype** (`0x0003`): signed/unsigned ints (with endianness), floats (`float16`, `bfloat16`, `float32`, `float64`), fixed/vlen strings (ASCII/UTF-8), `time`, `bitfield`, `opaque`, `reference`, `enum`, `array`, `vlen`, and `compound` (v1/v2/v3, bounded depth).
- **Data Layout** (`0x0008`) v1–v4: `compact`, `contiguous`, `chunked` (chunk dims + v4 indexing type: `single`, `implicit`, `fixed_array`, `extensible_array`, `btree_v2`), and `virtual` (VDS).
- **Filter Pipeline** (`0x000B`) v1/v2: `deflate`, `shuffle`, `fletcher32`, `szip`, `nbit`, `scaleoffset`, `bzip2` (307), `lzf` (32000), `blosc` (32001), `lz4` (32004), `bitshuffle` (32008), `zfp` (32013), `zstd` (32015), `vbz` (32020), `blosc2` (32026) with `cd_values`.
- **Attributes** (`0x000C` compact and `0x0015` dense via `FRHP`/`FHDB`/`FHIB` + B-tree v2 type 8, plus bounded Global Heap `GCOL` lookup for `vlen` strings). Always checks NetCDF-4 markers (`_NCProperties`, `CLASS=DIMENSION_SCALE`, `_Netcdf4Dimid`, `DIMENSION_LIST`) even when `attrs=0`.
- **NetCDF Classic**: `CDF\x01` (classic), `CDF\x02` (64-bit offset), `CDF\x05` (64-bit data) — `numrecs`, dimensions, global attributes, and variables (`shape`, `unlimited`, `dtype`, `uncompressed_bytes`, `attrs`).

## Usage

```bash
arc a -m5 --fpm=hdf5 data.arc ./datasets
arc a -m5 --fpm=hdf5:depth=4,attrs=0,dry_run=1 data.arc ./datasets
unarc l --fpm=hdf5:out=listing.h5cat.jsonl data.arc
```

## Options

| Option | Default | Description |
|---|---|---|
| `out=<path>\|none\|-` | `<archive>.h5cat.jsonl` | Explicit output path, or `none`/`-` to disable writing. |
| `stem=1\|0` | host `--checksum-stem` | Use archive stem instead of full archive filename for default sidecar. |
| `depth=<1..64>` | `8` | Maximum HDF5 group recursion depth. |
| `attrs=1\|0` | `1` | Emit short scalar/string attributes (strings capped to 128 B). |
| `max_objs=<1..65536>` | `4096` | Maximum objects emitted per file. |
| `max_attrs=<0..256>` | `32` | Maximum attributes emitted per object. |
| `dry_run=0\|1` | `0` | Catalog during `PRE_ADD` and stop cleanly (`rc=0`) without writing an archive. |
| `soft=1\|0` | `1` | Treat unreadable/corrupt input files as warnings (`FPM_ERROR_SOFT`). |

## Output Format (`.h5cat.jsonl`)

Three JSONL record types (atomic `.tmp` rename, valid UTF-8 escaping):
- `{"record":"file","path":...,"size":...,"format":"hdf5|netcdf4|mat73|netcdf-classic","superblock_ver":...,"datasets":...,"uncompressed_datasets":...,"compressed_datasets":...,"status":"ok|partial|invalid|no_source",...}`
- `{"record":"object","path":...,"object":"/group/ds","kind":"group|dataset|soft_link|ext_link|hard_link|datatype","shape":[...],"dtype":...,"layout":...,"chunks":[...],"filters":[...],"attrs":{...}}`
- `{"record":"summary","files":...,"hdf5_files":...,"netcdf4_files":...,"mat73_files":...,"cdf_files":...,"datasets":...,"uncompressed_datasets":...,"compressed_datasets":...,"non_h5_skipped":...,"io_errors":...,"list_mode":false,"filters":{...}}`

The `uncompressed_datasets` count helps spot scientific arrays that may benefit from codecs such as `cls-bitshuffle` or `cls-pco`.

## Known Limits

- Filtered (compressed) Fractal Heap direct blocks (`FHDB`) and huge (>64 KiB) heap objects are skipped with `status:"partial"`.
- Shared Object Header Message (SOHM) table indirections inside the superblock extension are flagged as `partial`; committed OHDR shared messages are resolved.
- External links (`ext_link`) and virtual datasets (`virtual`) are recorded without opening target files on disk.
- Split / family multi-file drivers are not followed.
- On `unarc l`, `disk_path` is unavailable: entries are matched by extension and emitted with `status:"no_source"`.

