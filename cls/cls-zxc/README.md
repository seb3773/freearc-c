# cls-zxc — FreeArc-c CLS v0.11 Plugin (zxc v1.1.0 "Helium")

`cls-zxc` is a native 64-bit pure-C17 CLS plugin wrapping the
[`hellobertrand/zxc`](https://github.com/hellobertrand/zxc) v1.1.0 library
(`cee460d1b9d1d80bc590ea98826aeaca9e393b14`, BSD-3-Clause; vendored rapidhash
MIT) in a hardened **ZXC1 v1** container with dual IEEE 802.3 CRC-32
(slicing-by-8 via shared `cls/cls_crc32.h`).

- **General-purpose asymmetric compressor** (fast decompression): `CLS_PROBE` returns `-2` (`CLS_ERROR_NOT_IMPLEMENTED`).
- **`CLS_STREAM_MODE`**: `13` (`CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC`).
- **`CLS_THREAD_SAFE`**: `1` (no mutable global state; runtime SIMD dispatch uses acquire/release atomics).
- **Runtime SIMD dispatch**: on x86_64 (Linux & Win64), compiles baseline SSE2 (`_default`), `_avx2`, and `_avx512` variants and selects the best supported ISA once via CPUID/XGETBV. On Linux ARM64, compiles baseline NEON (`_default`).

## Files

- `cls_zxc.c` — `ClsMain` entry point and single-TU aggregation
- `zxc1_format.h` — container constants, shared slicing-by-8 CRC-32 wrappers, LE u32 I/O
- `zxc1_opts.c` — strict option parser, canonical parameter formatting, `CLS_PREPARE_METHOD` reporting
- `zxc1_container.c` — ZXC1 v1 streaming encoder and hardened decoder (`pay_crc32` checked before calling `zxc_decompress_block_safe`)
- `zxc.map` — ELF version script (exports only `ClsMain`)
- `arc.ini` — optional method aliases (`zxcfast`, `zxcdef`, `zxcmax`, `zxc_srep`)
- `LICENSE`, `NOTICE` — BSD-3-Clause + MIT notices (no GPL dependencies)

Vendored upstream sources (library only: `include/` + `src/lib/` + `src/lib/vendors/rapidhash.h`) live in `cls/third_party/zxc/`.

## Build

From `cls/`:

```sh
make linux      # cls/build/linux/cls-zxc.so (SSE2 + runtime AVX2/AVX-512)
make win64      # cls/build/win64/cls-zxc.dll (SSE2 + runtime AVX2/AVX-512)
make arm64      # cls/build/linux-arm64/cls-zxc.so (NEON)
```

All Linux/ARM64 builds link with `-Wl,--version-script=cls-zxc/zxc.map -Wl,-z,noexecstack -Wl,-z,relro,-z,now` (Full RELRO + BIND_NOW + NX stack + `ClsMain`-only export). Win64 builds use `-static-libgcc -Wl,--gc-sections -Wl,--exclude-libs,ALL -Wl,--exclude-all-symbols -s` (`KERNEL32.dll` + `msvcrt.dll` only, ASLR/DEP `0x0160`).

## Usage

Place `cls-zxc.so` (or `cls-zxc.dll`) beside `arc`/`arc.exe`. Merging `arc.ini` is optional (`-mzxc` works directly without it):

```sh
arc a -mzxc archive.arc file
arc a -mzxc:l=5:b=64k:chk=1 archive.arc file
unarc x -y archive.arc
```

### Options (`-mzxc[:opt=val:...]`)

| Option | Values | Default | Description |
|---|---|---|---|
| `l` | `1..7` | `3` | Compression level (`1` = fastest, `7` = maximum) |
| `b` | `64k..64m` | `4m` | ZXC1 record size (`k`/`m` suffix or exact byte count) |
| `chk` | `0` or `1` | `0` | Enable zxc internal per-block rapidhash checksum in addition to container CRC-32 |

First-token shorthand: `1`..`7` or `l1`..`l7` equals `l=N` (e.g. `-mzxc:5`, `-mzxc:l7:b=64k`). All invalid keys, duplicates, empty tokens, signs, leading zeros, trailing suffixes, or out-of-range values are rejected with `-7`.

Each record of `b` bytes is encoded as concatenated zxc blocks of at most 2 MiB (`ZXC_BLOCK_SIZE_MAX`), falling back to `REC_RAW` whenever compression does not reduce size.

### Optional `arc.ini` aliases

Do **not** redefine bare `zxc` (it would cause a self-alias loop when merged into `arc.ini`).

```ini
[Compression methods]
zxcfast  = zxc:l=1
zxcdef   = zxc:l=3
zxcmax   = zxc:l=7
zxc_srep = srep+zxc:l=7
```

## Container Format (`ZXC1` v1)

- **Stream header (12 bytes)**: `"ZXC1"`, version `1`, flags `0`, reserved `{0, 0}`, IEEE CRC-32 LE over bytes `0..7`.
- **Records (20-byte header + payload)**: `kind` (`0x00` `REC_RAW`, `0x01` `REC_ZXC`, `0xFF` `REC_END`), reserved `{0, 0, 0}`, `raw_len`, `pay_len`, `raw_crc32`, `pay_crc32` (LE `uint32_t`).
  - On `REC_ZXC`: `pay_len` is bounded before allocation, `pay_crc32` is verified before invoking `zxc_decompress_block_safe`, and `raw_crc32` is verified after decoding.
  - On `REC_RAW`: requires `pay_len == raw_len`, `pay_crc32 == raw_crc32`, and `raw_len <= 64m`.
  - On `REC_END`: `raw_len`/`pay_len` store low/high 32 bits of total uncompressed length, `raw_crc32` is the cumulative stream CRC-32, `pay_crc32 == 0`, followed by a 1-byte `CLS_PARTIAL_READ` trailing-data check (`> 0` returns `-8`, `< 0` propagated verbatim).
- Empty stream = 32 bytes (header + END). Any truncation, length mismatch, or trailing byte returns `-8`.

## Reference Ratios (archive bytes, FreeArc-c)

| Fixture | Raw | `-m9` | `zxc:l=1` | `zxc:l=3` | `zxc:l=5` | `zxc:l=7` |
|---|---:|---:|---:|---:|---:|---:|
| `text.txt` | 1,228,857 | 181,253 | 640,066 | 405,023 | 377,161 | 284,457 |
| `json.json` | 766,769 | 60,642 | 192,641 | 157,392 | 130,219 | 90,057 |
| `mixed.bin` | 550,000 | 166,505 | 395,309 | 306,702 | 294,949 | 258,427 |
| `random.bin` | 262,144 | 266,072 | 262,433 | 262,433 | 262,433 | 262,432 |

## License

Wrapper `cls-zxc`: BSD-3-Clause. Upstream `zxc` v1.1.0: BSD-3-Clause (Bertrand Lebonnois and contributors). Vendored `rapidhash`: MIT (Nicolas De Carli). See `LICENSE` and `NOTICE`. No GPL code is linked.

