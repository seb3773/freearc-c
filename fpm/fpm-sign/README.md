# fpm-sign

Zero-dependency FreeArc Plugin Module (FPM) for **Minisign-compatible Ed25519** archive signing and **pre-extraction verification** (`.minisig` sidecars, prehashed `"ED"` mode).

- **Capabilities**: `FPM_CAP_HOOK | FPM_CAP_ARC_TAP` (plus `FPM_CAP_PRE_ADD` only in `keygen` + `dry_run=1` mode).
- **Zero external dependencies**: header-only [`sha512.h`](../common/sha512.h) (FIPS 180-4), [`blake2b.h`](../common/blake2b.h) (RFC 7693), and [`ed25519.h`](../common/ed25519.h) (RFC 8032 strict canonical verification, public-domain TweetNaCl base).
- **Zero second disk read on sign**: hashes archive bytes in-flight via `FPM_ARC_BYTES` as volumes are written; writes `.minisig` only when `exit_code == 0`.
- **Fail-closed before extraction**: on `unarc` (`x`/`e`/`t`/`l`/`v`/`p`), verifies both the Ed25519 signature over `BLAKE2b-512(archive)` and the global signature over the `trusted comment` in `FPM_ARCHIVE_BEGIN`, **before any file is extracted**. Returns `FPM_ACTION_ABORT` on any mismatch, tampering, or corruption.
- **Minisign interoperability**: standard `"ED"` prehashed `.minisig` and `.pub` format (interoperable with `minisign -V`, `rsign verify`, `go-minisign`). Secret key files use the standard 158-byte unencrypted Minisign format (`kdf_alg="\0\0"`, `cksum="B2"`); scrypt-encrypted secret keys (`"Sc"`) are rejected in v1 with a clear message (use an unencrypted key or `minisign -W`).
- **Key hygiene**: generated `.key` files use mode `0600` on POSIX, atomic temp+`fsync`+rename writes, refuse to overwrite existing keys unless `force=1`, and zero key material via `secure_zero()`.

## Usage

```bash
# 1. Generate an unencrypted Minisign keypair (dry-run stops cleanly before creating any archive)
arc a --fpm=sign:keygen=./mykey dummy.arc .

# 2. Sign an archive in-flight during creation (writes release.arc.minisig)
arc a --fpm=sign:key=./mykey.key release.arc ./dist

# 3. Verify before extracting (using .pub file or inline public key)
unarc x --fpm=sign:pubfile=./mykey.pub release.arc -dp./out
unarc t --fpm=sign:pub=RW... release.arc

# 4. Multi-volume signing & verification (writes/verifies game.arc.001.minisig, .002.minisig, ...)
arc a -v2g --fpm=sign:key=./mykey.key,comment=v1.0 game.arc ./game
unarc x --fpm=sign:pubfile=./mykey.pub game.arc.001 -dp./out
```

## Options

| Option | Default | Description |
|---|---|---|
| `mode=auto\|sign\|verify\|keygen` | `auto` | Auto-selects `verify` on `l`/`v`/`t`/`x`/`e`/`p`, `sign` on `a`/`m`/`M`/`u`/`f`/`d`/`j`, or `keygen` when `keygen=` is set. |
| `key=<path>` | *(none)* | Unencrypted Minisign secret key file (`.key`) for signing. |
| `pub=<b64>` | *(none)* | Inline Minisign public key (`RW...`) for verification. |
| `pubfile=<path>` | *(none)* | Minisign public key file (`.pub`) for verification. |
| `sig=<path>` / `out=<path>` | `<archive>.minisig` | Explicit `.minisig` path (single-volume archives). |
| `keygen=<prefix>` | *(none)* | Generate `<prefix>.key` (`0600` POSIX) and `<prefix>.pub`. |
| `force=0\|1` | `0` | Allow overwriting existing keys in `keygen` mode. |
| `comment=<text>` | *(none)* | Optional suffix appended to `trusted comment:` (no CR/LF/NUL, max 512 chars). |
| `optional=0\|1` | `0` | In `verify` mode, warn if `.minisig` is missing (a corrupt/invalid signature always aborts). |
| `stem=1\|0` | *(`--checksum-stem`)* | Strip `.arc` from single-volume default `.minisig` name. |
| `eol=lf\|crlf` | `lf` | Line ending for written `.minisig`/`.key`/`.pub` files. |
| `dry_run=0\|1` | `1` (keygen) | In `keygen` mode, stop cleanly in `PRE_ADD` without writing any archive. |

## Build

```bash
make -C fpm sign win64
```

Outputs: `fpm/build/linux/fpm-sign.so` and `fpm/build/win64/fpm-sign.dll`.
