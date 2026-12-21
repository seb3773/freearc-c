# cls-orz — FreeArc-c CLS v0.11 Plugin for `richox/orz` (ROLZ)

64-bit native **stable Rust** CLS v0.11 plugin (`ClsMain` export only) wrapping
[`richox/orz`](https://github.com/richox/orz) `v1.6.1` (`29414c6`, MIT OR Apache-2.0)
— an optimized **ROLZ + MTF/SymRank + static Huffman** general-purpose compressor.

> The unstable nightly `portable_simd` / `likely_unlikely` intrinsics in upstream
> `orz` are replaced with 100% endian-safe stable Rust equivalents (see `NOTICE`),
> so `cls-orz` builds cleanly on stable Rust across Linux x86_64, Win64, and ARM64.

## Options

| Option | Default | Description |
|---|---|---|
| `l=` / `level=` | `2` | Compression level (`0` = fast `(5,3,2)`, `1` = balanced `(15,9,6)`, `2` = max `(45,27,18)`) |
| `b=` / `block=` | `32m` | Chunk size (`64k..256m`) |
| `maxout=` | `256m` | Maximum decoded chunk size (`1m..512m`) |
| `verify=` | `1` | Verify `raw_crc32` on decode (`0\|1`) |

## Build (optional Rust target)

```bash
make cls-rust          # builds all Rust CLS plugins (precomp2, pco, orz)
make -C cls orz        # builds cls-orz on available platforms
make -C cls/cls-orz test
```

## License

Dual-licensed under **MIT OR Apache-2.0** (matching upstream `richox/orz`).

