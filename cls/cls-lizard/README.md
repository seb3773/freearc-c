# cls-lizard (64-bit CLS v0.10 — Windows x64 & Linux)

Native in-process **Lizard** (**inikep/lizard v1.0**, BSD 2-Clause) CLS plugin for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`), using the official `LizardF` streaming frame format.

- **Windows x64**: `cls-lizard.dll` (self-contained, pure C, zero external runtime DLLs)
- **Linux x86_64 / ARM64**: `cls-lizard.so`
- **Thread-safe**: `CLS_THREAD_SAFE = 1` (compatible with `4x4:lizard`)

## Build

From workspace root:

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-lizard.so`
- `cls/build/win64/cls-lizard.dll`
- `cls/build/linux-arm64/cls-lizard.so`

## Parameters

| Parameter | Values | Default | Description |
|---|---|---|---|
| `l=` / `<n>` | `10`–`49` | `17` | Lizard level (`10–19` fast, `20–29` LizardV2, `30–39` LZ+Huffman, `40–49` max LZ+Huffman) |
| `b=` | `128k`, `256k`, `1m`, `4m`, `16m`, `64m`, `256m` (or `1`–`7`) | `4m` | Max frame block size |
| `indep` / `linked` | flag | `linked` | Independent vs linked compression blocks |
| `checksum` / `nochecksum` | flag | `checksum` | Toggle xxHash-32 frame content checksum |

## Usage Examples

```bash
# Default level 17 streaming Lizard (no arc.ini needed)
arc a -mlizard archive.arc folder/

# High ratio Lizard (LZ+Huffman) with 16 MiB blocks
arc a -mlizard:l=49:b=16m archive.arc folder/

# Fast pre-dedup + Lizard
arc a -msrep+lizard:27 archive.arc folder/

# Extract (cls-lizard beside unarc / unarc.dll / arc.sfx)
unarc x archive.arc -dpout/
```

See [arc.ini](arc.ini) in this directory for optional `[Compression methods]` aliases, and [../../CLS_64BITS.md](../../CLS_64BITS.md) for full CLS deployment & development details.

