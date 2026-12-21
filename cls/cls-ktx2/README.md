# cls-ktx2

Native 64-bit CLS precompressor for **KTX2** (Khronos / glTF).

Each mip supercompressed with Zstandard (scheme 2) or ZLIB (scheme 3) is inflated so the next compressor sees the UASTC, ASTC, or pixel bytes. On decompression the original file is rebuilt bit-exactly.

- Zstd frames are re-encoded with `ZSTD_compressCCtx`, the same call libktx uses. All levels 1..22 are tried, with the `KTXwriterScParams` hint first.
- ZLIB frames are re-encoded with zlib `compress2`, then with miniz 2.2.0 `mz_compress2`, which is what libktx uses.
- If neither re-encode matches, the original compressed mip bytes are stored verbatim.
- BasisLZ and uncompressed KTX2 files are copied through. Basis Universal is not transcoded.

A KTX2 that starts near the end of a read block is kept until the whole file is available, including files larger than `b`.

## Options

`-mktx2:b=128m:zstd=1:zlib=1:verify=1`

| Option | Default | Description |
| :--- | :--- | :--- |
| `b` | `128m` | Read block size (`64k`..`512m`) |
| `zstd` | `1` | Unfold scheme 2 |
| `zlib` | `1` | Unfold scheme 3 |
| `verify` | `1` | Check the roundtrip before emitting a file |

## Usage

```bash
arc a -cfg- -mktx2+lzma textures.arc textures/
unarc x -cfg- -y -dpout/ textures.arc
```

## Notes

- Container `KT2P` v1, dual CRC-32, `CLS_THREAD_SAFE = 1`, `CLS_STREAM_MODE = 11` (`STREAMING | WHOLE_FILE | DETERMINISTIC`).
- `CLS_PROBE` returns `100` for Zstd/ZLIB KTX2 (supported by `--auto-cls`) and `0` for BasisLZ/uncompressed KTX2.
- Header, DFD, KVD, SGD, and padding are preserved.
- Reuses vendored zstd 1.5.7 and zlib. miniz 2.2.0 is vendored in `miniz/` (MIT).
