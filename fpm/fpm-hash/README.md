# fpm-hash

FreeArc Plugin Module (FPM) that writes fast **BLAKE3** (`.b3`) and/or **XXH3-128** (`.xxh128`) sidecar checksum files **in-flight** while `arc` writes the archive — using the streaming write-tap hook (`FPM_CAP_ARC_TAP` / `FPM_ARC_BYTES`) with **zero second disk read**.

- **BLAKE3**: compact standalone spec-compliant implementation (256-bit digest, no external dependency).
- **XXH3-128**: reuses vendored header-only [`cls/third_party/xtool/xxhash/xxhash.h`](../../cls/third_party/xtool/xxhash/xxhash.h) (`XXH_INLINE_ALL`, canonical big-endian hex output matching `xxh128sum`).
- **Multi-volume aware**: emits one `<hex>  <basename>.NNN` line per volume.
- **Safe on error**: no sidecar file is written if archive creation fails (`exit_code != 0`).

## Usage

```bash
# Default: BLAKE3 sidecar (<archive>.b3)
arc a --fpm=hash backup.arc ./data

# XXH3-128 sidecar (<archive>.xxh128)
arc a --fpm=hash:alg=xxh128 backup.arc ./data

# Both sidecars in a single streaming pass
arc a --fpm=hash:alg=both backup.arc ./data

# Match --checksum-stem naming (<stem>.b3 / <stem>.xxh128)
arc a --checksum-stem --fpm=hash:alg=both backup.arc ./data

# Explicit output path (single algorithm)
arc a --fpm=hash:alg=xxh128,out=/tmp/backup.xxh128 backup.arc ./data
```

## Options

Options follow `--fpm=hash:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `alg=blake3\|xxh128\|both` | `blake3` | Algorithm(s) to compute (`b3`, `xxh3`, `xxh3-128` aliases accepted). |
| `out=<path>` | `<archive>.<ext>` | Explicit sidecar file path (when computing a single algorithm). |
| `stem=1\|0` | follow `--checksum-stem` | Override whether trailing `.arc` is stripped from default sidecar name. |

## Build

```bash
make -C fpm all win64
```

Outputs: `fpm/build/linux/fpm-hash.so` and `fpm/build/win64/fpm-hash.dll`.

