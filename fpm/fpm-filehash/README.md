# fpm-filehash

FreeArc Plugin Module (FPM) that generates and verifies **per-file** checksum lists in a **single disk read pass** across standard formats compatible with `b3sum`, `sha256sum`, `md5sum`, `xxhsum`, **RSFV**, **QuickSFV**, **RapidCRC**, **NewCrc**, `zhashgen`, and Total Commander:

- **BLAKE3** (`.files.b3`, 256-bit)
- **SHA-256** (`.files.sha256`, 256-bit)
- **MD5** (`.files.md5`, 128-bit)
- **SFV / CRC-32** (`.files.sfv`, 32-bit uppercase hex with `;` header)
- **XXH3-64** (`.files.xxh3`, 64-bit canonical big-endian hex)
- **XXH3-128** (`.files.xxh128`, 128-bit canonical big-endian hex)

Complements [`fpm-hash`](../fpm-hash/) (which hashes `.arc` / multi-volume files in-flight). Reuses shared header-only [`fpm/common/b3.h`](../common/b3.h), [`sha256.h`](../common/sha256.h), [`md5.h`](../common/md5.h), [`crc32.h`](../common/crc32.h), and vendored [`xxhash.h`](../../cls/third_party/xtool/xxhash/xxhash.h) (zero external dependencies). Safe on `arc m` / `M` and respects `-n` / `FPM_STATUS_SKIPPED`.

## Usage

```bash
# Write backup.arc.files.b3 while archiving (default)
arc a --fpm=filehash backup.arc ./data

# Classic repack trio (BLAKE3 + MD5 + SFV) with Windows CRLF & backslashes
arc a --fpm=filehash:alg=repack,eol=crlf,sep=\,mode=bsd game.arc ./game

# Combine any algorithms in a single read pass (or use alg=all / alg=both)
arc a --checksum-stem --fpm=filehash:alg=blake3+sfv+md5+xxh64 backup.arc ./data

# Verify extracted files against generated sidecars
arc x --fpm=filehash:alg=repack backup.arc -dp./out

# Verify extracted files against an existing external .sfv / .md5 / .b3 / .xxh3 list
arc x --fpm=filehash:check=release/checksums.sfv backup.arc -dp./out
```

## Options

Options follow `--fpm=filehash:` separated by `,` or `;`:

| Option | Default | Description |
|---|---|---|
| `alg=<list>` | `blake3` | `blake3`/`b3`, `sha256`/`sha`, `md5`, `sfv`/`crc32`/`crc`, `xxh64`/`xxh3-64`/`xxh3`, `xxh128`/`xxh3-128`, combinable with `+` or `\|`. Presets: `both` (`blake3+sha256`), `repack` (`blake3+md5+sfv`), `all` (all 6). |
| `out=<path>` | `<archive>.files.<ext>` | Explicit output path (single algorithm, write mode). |
| `check=<path>` (`verify=`) | — | Verify an existing checksum list on extract; auto-detects algorithm from extension (or pass a single `alg=` for non-standard extensions). |
| `eol=lf\|crlf` | `lf` | Line endings for generated checksum lists (`crlf` for legacy Windows tools). |
| `sep=/\|\\` | `/` | Path separator for generated checksum lists (`\` for legacy Windows SFV/MD5 tools). |
| `mode=gnu\|bsd` | `gnu` | `<hex>  <path>` (`gnu`) or `<hex> *<path>` (`bsd` binary marker); ignored for `.sfv`. |
| `stem=1\|0` | follow `--checksum-stem` | Override whether trailing `.arc` is stripped from default sidecar name. |
| `on_mismatch=error\|warn\|abort` | `error` | Action when an extracted file fails verification. |
| `optional=1\|0` | `0` | Missing sidecar on extract logs info instead of warning. |
| `strict=1\|0` | `0` | Treat extracted files missing from the sidecar as mismatches. |

## Build

```bash
make -C fpm filehash
make -C fpm all win64
```

Outputs: `fpm/build/linux/fpm-filehash.so` and `fpm/build/win64/fpm-filehash.dll`.
