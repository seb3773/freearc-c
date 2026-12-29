# fpm-hash

FreeArc Plugin Module (FPM) that writes volume-level checksum sidecar files **in-flight** while `arc` writes the archive — using the streaming write-tap hook (`FPM_CAP_ARC_TAP` / `FPM_ARC_BYTES`) with **zero second disk read**.

Supports 6 algorithms in a single streaming pass (zero external dependencies):

- **BLAKE3** (`.b3`, 256-bit — `b3sum` / RapidCRC)
- **SHA-256** (`.sha256`, 256-bit — `sha256sum` / RapidCRC)
- **MD5** (`.md5`, 128-bit — `md5sum` / **RSFV** / RapidCRC / `zhashgen`)
- **SFV / CRC-32** (`.sfv`, 32-bit uppercase hex with `;` header — **RSFV** / QuickSFV / RapidCRC / **NewCrc**)
- **XXH3-64** (`.xxh3`, 64-bit canonical big-endian hex — `xxhsum` / **NewCrc** / `zhashgen`)
- **XXH3-128** (`.xxh128`, 128-bit canonical big-endian hex — `xxh128sum`)

- **Multi-volume aware**: emits one line per `.NNN` volume (or archive basename for single-volume archives).
- **Safe on error**: no sidecar file is written if archive creation fails (`exit_code != 0`).
- **UTF-8 safe** on Windows (`_wfopen`).

## Usage

```bash
# Default: BLAKE3 sidecar (<archive>.b3)
arc a --fpm=hash backup.arc ./data

# Multi-volume repack trio (BLAKE3 + MD5 + SFV) in one streaming pass with CRLF
arc a -v2g --fpm=hash:alg=repack,eol=crlf game.arc ./game

# All 6 algorithms at once (or custom '+'/'|'-separated list)
arc a --fpm=hash:alg=all backup.arc ./data
arc a --fpm=hash:alg=blake3+sfv+xxh64 backup.arc ./data

# Legacy alias: alg=both -> BLAKE3 + XXH3-128
arc a --checksum-stem --fpm=hash:alg=both backup.arc ./data

# Explicit output path (single algorithm)
arc a --fpm=hash:alg=xxh128,out=/tmp/backup.xxh128 backup.arc ./data
```

## Options

Options follow `--fpm=hash:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `alg=<list>` | `blake3` | `blake3`/`b3`, `sha256`/`sha`, `md5`, `sfv`/`crc32`/`crc`, `xxh64`/`xxh3-64`, `xxh128`/`xxh3-128`/`xxh3` *(legacy alias for `xxh128`)*, combinable with `+` or `\|`. Presets: `both` (`blake3+xxh128`), `repack` (`blake3+md5+sfv`), `all` (all 6). |
| `out=<path>` | `<archive>.<ext>` | Explicit sidecar file path (when computing a single algorithm). |
| `eol=lf\|crlf` | `lf` | Line endings for generated sidecars. |
| `mode=gnu\|bsd` | `gnu` | `<hex>  <name>` (`gnu`) or `<hex> *<name>` (`bsd` binary marker); ignored for `.sfv`. |
| `stem=1\|0` | follow `--checksum-stem` | Override whether trailing `.arc` is stripped from default sidecar name. |

## Build

```bash
make -C fpm hash
make -C fpm all win64
```

Outputs: `fpm/build/linux/fpm-hash.so` and `fpm/build/win64/fpm-hash.dll`.
