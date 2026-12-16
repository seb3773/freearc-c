# 64-Bit CLS Plugins (`cls/`) — Windows x64 & Linux

Native **Compression Library Standard (CLS v0.10)** source plugins and external compressor presets designed for **FreeArc-c** (`arc`, `unarc`, `arc.sfx`, `libunarc.so`, `unarc.dll`, `arc.exe`, `unarc.exe`, `arc.sfx.exe`).

See [**`CLS_64BITS.md`**](../CLS_64BITS.md) for the full 64-bit CLS architecture explanation, Linux/Windows compilation guide, and custom plugin tutorial.

## Layout

| Folder | Kind | Targets | Description |
|---|---|---|---|
| [`cls-zstd/`](cls-zstd/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming Zstandard v1.5.7 (`l=`, `ws=`, `hs=`, `cs=`, `strategy=`, `ldm`, `t=`) + `arc.ini` aliases |
| [`cls-lz4/`](cls-lz4/) | Native CLS v0.10 (`ClsMain`) | Win64 `.dll`, Linux `.so` (`x86_64`, `arm64`) | Streaming LZ4 v1.11.1 (`lz4frame`, `m=default\|hc`, `l=`, `b=`) + `arc.ini` aliases |
| [`presets/lolz/`](presets/lolz/) | `arc.ini` preset (`header = 0`) | Win64 CLI (+ future Linux CLI) | Drop-in `[External compressor:lolz]` config for `lolz_x64.exe` / `cls-lolz_x64.exe` |
| [`third_party/`](third_party/) | Vendored BSD C sources | — | Official LZ4 v1.11.1 (`BSD-2-Clause`) & Zstandard v1.5.7 (`BSD-3-Clause`) for offline self-contained builds |

## Quick Build

```bash
# Build native .so (Linux x86_64), .dll (Win64), and .so (Linux ARM64 if cross-compiler present)
make -C cls all-platforms
```

Outputs are written to `cls/build/linux/`, `cls/build/win64/`, and `cls/build/linux-arm64/`. Copy the desired `cls-*.so` or `cls-*.dll` beside `arc` / `unarc` / `unarc.dll` (or into your `arc.ini` directory) and use e.g. `arc a -mzstd:l=15 archive.arc folder/`.

