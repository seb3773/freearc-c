# cls-balrogg — Native 64-bit Lossless Audio Recompressor (`Ogg Vorbis` / `Opus` / `MP3` / `MOD` / `IT`) for FreeArc-c (CLS v0.10)

Native **FreeArc CLS v0.10** port of Kamila Szewczyk's [`iczelia/balrogg`](https://github.com/iczelia/balrogg) (**GPL-3.0**, pure C99 with SSE2/AVX2/PCLMUL/CRC-32C runtime dispatch). Designed primarily as a lossless **`$ogg` / Ogg Vorbis** compressor/recompressor (as well as **Ogg Opus**, **MP3**, and **MOD / IT / S3M / XM** tracker modules), running completely in-memory with zero temporary files.

---

## Key Features

- **In-process, zero temp files**: all codec I/O runs through a tracked heap allocator and an 8-slot in-memory VFS (`blr_inproc.c`), with OS-mutex serialization (`CLS_THREAD_SAFE = 0`) so multi-threaded FreeArc (`-m4x4:balrogg`, `-mt4`) runs safely.
- **Significant lossless savings**: typically **8–15% smaller** `.ogg` (Vorbis / Opus) files and **15–24% smaller** `.mp3` files than already-compressed audio, with bit-exact restoration verified by CRC-32C + IEEE CRC-32.
- **Solid-archive friendly (`BLG1`)**:
  - Scans `OggS` page headers (`BOS` .. `EOS`) to split and pack multiple concatenated `.ogg` / `.opus` streams inside solid `-s` blocks.
  - Falls back cleanly to CRC-verified `RAW` storage for unsupported audio variants, empty/noise data, or streams that do not shrink.
  - Reconstructs original files bit-for-bit on extraction (`unarc` requires zero compression flags).
- **Important format compatibility note (upstream `balrogg` v0.x)**: upstream `balrogg` notes that archive bitstream compatibility is still pre-2.0 (`Releases are not backwards or forwards compatible until v2.0 is reached`). Use matching `cls-balrogg` builds for archival and extraction if mixing versions across releases.

---

## Parameters

`arc a -mbalrogg[:options] archive.arc files...`

| Parameter | Values | Default | Description |
|---|---|---|---|
| `l=<1..20>` / `level=<1..20>` / `<1..20>` | `1`..`20` | `8` | Effort level (higher levels trade speed for slightly smaller output) |
| `b=<size>` / `block=<size>` | `1m`..`256m` (`k`/`m`/`g`) | `32m` | Sliding scan window size for solid/stream detection |
| `vorbis` / `vorbis=0\|1` | `0`, `1` | `1` | Enable Ogg Vorbis recompression (bare `vorbis` selects Vorbis-only) |
| `opus` / `opus=0\|1` | `0`, `1` | `1` | Enable Ogg Opus recompression |
| `ogg` | flag | — | Restrict to Ogg containers (`vorbis` + `opus`) |
| `mp3` / `mp3=0\|1` | `0`, `1` | `1` | Enable MP3 recompression |
| `mod` / `mod=0\|1` | `0`, `1` | `1` | Enable ProTracker `.mod` recompression |
| `it` / `tracker` / `it=0\|1` | `0`, `1` | `1` | Enable `.it`, `.s3m`, and `.xm` module recompression |
| `only=<fmt>` | `vorbis`\|`opus`\|`ogg`\|`mp3`\|`mod`\|`it`\|`all` | `all` | Restrict to a single codec family |

---

## Usage Examples

```bash
# Lossless Ogg Vorbis & audio compression (default effort l=8)
arc a -mbalrogg soundtrack.arc music/

# Restrict to Ogg Vorbis only at higher effort
arc a -mbalrogg:l=12:vorbis ogg_only.arc ogg_files/

# Solid archive with mixed non-audio files (non-audio safely stored RAW inside BLG1)
arc a -s100m -mbalrogg game_audio.arc assets/

# Standard extraction (no compression options needed)
unarc x -y -dpout/ soundtrack.arc
```

> [!TIP]
> `balrogg` outputs are already deeply entropy-coded (`CM` / range coder). Chaining `+lzma` or `+zstd` behind `-mbalrogg` yields little additional gain on compressed audio itself, so `cls-balrogg` works best standalone (`-mbalrogg`) for `$ogg` / `$mp3` groups or when paired with outer compression only for `RAW` fallback metadata.

---

## License

- Both the CLS wrapper (`cls-balrogg/`) and the vendored [`iczelia/balrogg`](https://github.com/iczelia/balrogg) library (`cls/third_party/balrogg/`) are licensed under the **GNU General Public License v3.0 (GPL-3.0)**.
- The bundled `src/opus/parse/` parser subset derives from Xiph `libopus` (3-clause BSD).

