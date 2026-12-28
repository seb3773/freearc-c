# cls-flac (64-bit CLS v0.11 — Windows x64 & Linux)

Self-contained, pure-C99 **bit-exact FLAC → RIFF-WAV precompressor** (`FLC1` v1) for FreeArc-c (`arc`, `unarc`, `unarc.dll`, `libunarc.so`, `arc.sfx`, `arc.sfx.exe`).

Zero external dependencies (`libFLAC` is not required). Implements the RFC 9639 FLAC frame decoder and deterministic inverse re-encoder directly:
- **100% bit-exact guarantee:** Every unfolded frame is re-encoded in memory and compared byte-for-byte against the original FLAC frame during compression. Any unusual/non-canonical frame (negative LPC shift, reserved bits, non-zero padding bits, bad CRC) falls back verbatim as a literal span.
- **Metadata & MD5 preserved verbatim:** `ID3v2` prefixes, `fLaC` magic, `STREAMINFO` (including the original MD5 signature), `VORBIS_COMMENT`, `SEEKTABLE`, `CUESHEET`, `PICTURE`, `PADDING`, non-FLAC bytes, and trailing bytes are stored verbatim.
- **Seamless downstream chaining:** Decoded PCM samples are grouped into bounded (default `16 MiB`) standard `RIFF` `WAVE` chunks (`8`/`16`/`24`/`32`-bit LE, `1–8` channels), followed by a compact per-frame recipe (typically **0.1%–0.5%** of WAV size). Downstream codecs like built-in `tta` or `cls-wavpack` automatically detect and compress the contiguous WAV audio.
- **Hardened `FLC1` v1 framing:** Dual IEEE CRC-32 (`hdr_crc32`, `orig_crc32`, `trailer_crc32`), strict anti-OOM caps, trailing-garbage rejection, zero mutable globals (`CLS_THREAD_SAFE = 1`, `CLS_STREAM_MODE = 11`, `CLS_PROBE = -2`).

## Build

```bash
make -C cls all-platforms
```

Outputs:
- `cls/build/linux/cls-flac.so` (`55,112 B`)
- `cls/build/win64/cls-flac.dll` (`55,296 B`)
- `cls/build/linux-arm64/cls-flac.so` (`67,328 B`)

## Usage & Parameters

| Parameter | Range | Default | Description |
|---|---|---|---|
| `b=` | `64k`–`64m` | `16m` | Maximum PCM bytes per emitted `RIFF` `WAVE` group (supports `k`/`kb`/`m`/`mb` suffixes) |

```bash
# 16-bit FLAC (recommended: built-in tta needs no extra plugin, fastest & smallest)
arc a -mflac+tta archive.arc music/

# 24-bit FLAC or fast cross-format audio decode (requires cls-wavpack beside arc/unarc)
arc a -mflac+wavpack:hh:x4+lzma:16m archive.arc hi_res_audio/
arc a -mflac+wavpack:f+lzma:16m archive.arc game_audio/
```

## Measured Ratio & Speed (synthetic multi-harmonic music, `ffmpeg` FLAC)

| Input | Size | `lzma:16m` | `flac+tta` | `flac+wavpack:hh:x4+lzma:16m` |
|---|---:|---:|---:|---:|
| 16-bit 44.1 kHz stereo `-0` | `1,418,149 B` | `+0.49%` | **`−9.28%`** (`0.39 s / 0.19 s`) | `−8.56%` (`4.36 s / 0.46 s`) |
| 16-bit 44.1 kHz stereo `-5` | `1,295,274 B` | `+0.50%` | **`−0.83%`** (`0.50 s / 0.20 s`) | `+0.35%` (`2.29 s / 0.30 s`) |
| 16-bit 44.1 kHz stereo `-8` | `1,292,165 B` | `+0.51%` | **`−0.47%`** (`0.60 s / 0.30 s`) | `+0.70%` (`2.46 s / 0.21 s`) |
| 24-bit 96 kHz stereo `-5` | `1,696,891 B` | `+0.83%` | *(`tta` skips 24-bit)* | `+0.97%` (`2.26 s / 0.28 s`) |

Use `-mflac+tta` for 16-bit FLAC (especially fast-encoded `-0`..`-5` game/archive audio) and `-mflac+wavpack` when 24-bit FLAC streams are present.

