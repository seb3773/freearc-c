# cls-sqx

64-bit FreeArc CLS v0.11 streaming plugin wrapping [seb3773/Squeez-c](https://github.com/seb3773/Squeez-c) (MIT, pure ANSI C99, zero external dependencies), a faithful reimplementation of **SQX (Squeez) v1.1 and v2.0**.

## Usage

```sh
arc a -msqx archive.arc files...
arc a -msqx:m=6:order=8:mem=64 archive.arc text_files...
arc a -msqx:m=7:d=8m archive.arc files...
arc a -msqx:fmt=11:m=4:d=4m archive.arc files...
unarc x archive.arc
```

## Options

| Option | Default | Range / Values | Description |
|--------|---------|----------------|-------------|
| `m` / `method` | `4` | `1..7` | `1..4`: LZH (LZ77 + canonical Huffman), `5`: Audio 2.0 (16-bit PCM WAV, v2.0 only), `6`: PPMd var. I (v2.0 only), `7`: Ultra (LZ77 + range coder + Fenwick models, v2.0 only) |
| `fmt` | `20` | `11`, `20` | Bitstream version (`11` = SQX 1.1, max 4 MiB dict, methods `1..4` only; `20` = SQX 2.0) |
| `d` / `dict` | `4m` | `32k..64m` | Dictionary window size (rounded up to power of 2; max `4m` for `fmt=11`) |
| `order` | `6` | `2..16` | PPMd model order (used with `m=6`) |
| `mem` | `32` | `1..256` | PPMd arena size in MiB (used with `m=6`) |
| `b` / `blk` | `16m` | `64k..64m` | Chunk size for bounded-memory streaming |
| `verify` | `1` | `0`, `1` | Verify decoded `raw_crc` (`1` = on). `comp_crc` and `STORED` chunk CRCs are always verified. |

## Wire format (`SQX1`)

- 12-byte header: `"SQX1"`, version `1`, 3 reserved zero bytes, `blk_size` (u32 LE).
- Repeated chunks: `raw_len` (u32 LE, `0` = EOF sentinel), `flags` (u8: bit 0 `STORED`, bits 1..3 `method`, bit 4 `fmt20`), `raw_crc` (u32 LE).
  - If `STORED`: `raw_len` raw bytes follow directly (automatic fallback when codec fails, e.g. non-WAV input for `m=5`, or expands the chunk).
  - Otherwise: 12-byte metadata (`comp_len`, `dict_size`/`ppm_mem_mb`, `ppm_order`, 3 zero bytes), `comp_len` bytes of raw SQX codec stream, and 4-byte IEEE CRC-32 (`comp_crc`) over metadata + payload.
- Trailing bytes after the EOF sentinel are rejected with `CLS_ERROR_BAD_COMPRESSED_DATA (-8)`.

## Notes

- Opt-in (`-msqx`); `CLS_PROBE` returns `CLS_ERROR_NOT_IMPLEMENTED (-2)`.
- `CLS_THREAD_SAFE` is `0` because the upstream codec uses lazy-initialized static tables and trace flags.
- Includes runtime-dispatched AVX2/AVX-512 match-length acceleration on x86_64.
- License: MIT (see `LICENSE` and `../third_party/sqx/UPSTREAM.md`).

