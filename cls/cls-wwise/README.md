# cls-wwise

Native 64-bit CLS precompressor for Audiokinetic Wwise and FMOD FSB5 audio.

PCM is recompressed with WavPack. Wwise Vorbis (`fmt` tag `0xFFFF`) is converted in memory with ww2ogg 0.24 and the aoTuV 6.03 codebooks, then recompressed with balrogg. Wwise Opus (`0x3040` standard Ogg Opus and `0x3041` `OPUS_WEM` raw packets with `seek` table, mono/stereo/multichannel) is wrapped into deterministic Ogg Opus and recompressed with balrogg (`BLR_FMT_OPUS`). The original file is rebuilt bit-exactly, including the modified-packet rewrite used by many game WEMs.

A container that starts near the end of a read block is kept until its declared size is available.

## What is transformed

| Container | Payload | Result |
| :--- | :--- | :--- |
| Loose `.wem` | PCM (`fmt` 1 or 3) | WavPack |
| Loose `.wem` | Wwise Vorbis, standard or modified packets | balrogg on the rebuilt Ogg, kept only when the result is smaller |
| Loose `.wem` | Wwise Opus (`0x3040` Ogg Opus, `0x3041` `OPUS_WEM` raw packets + `seek` table, mono/stereo/multichannel) | balrogg (`BLR_FMT_OPUS`), kept only when strictly smaller (`−5.2%` to `−5.9%` vs `lzma:16m` on realistic audio) |
| `.bnk` (`BKHD` + `DIDX`/`DATA`) | Embedded WEMs, same rules | Same |
| `.fsb` (`FSB5`, codec 2) | PCM16 | WavPack |
| Anything else, including `0x3039` Switch Opus / ADPCM and streams that do not shrink | Copied through | A few dozen bytes of framing |

Plain WAV and AIFF are not claimed by `--auto-cls`. `cls-wavpack` keeps them.

## Options

`-mwwise:b=32m:pcm=1:vorbis=1:opus=1:verify=1`

| Option | Default | Description |
| :--- | :--- | :--- |
| `b` | `32m` | Read block size (`64k`..`128m`) |
| `pcm` | `1` | Recompress PCM with WavPack |
| `vorbis` | `1` | Recompress Wwise Vorbis |
| `opus` | `1` | Recompress Wwise Opus (`0x3040` / `0x3041`) |
| `verify` | `1` | Rebuild and compare before emitting a file |

## Usage

```bash
arc a -cfg- -mwwise+lzma bank.arc sounds/
unarc x -cfg- -y -dpout/ bank.arc
```

## Notes

- Container `WWAV` v1, dual CRC-32, `CLS_STREAM_MODE = 11` (`STREAMING | WHOLE_FILE | DETERMINISTIC`).
- Default memory: `160` / `448` MiB (compress / decompress; Win64 DLL statically links `libstdc++`/`libgcc` per the zero-runtime-DLL policy).
- `CLS_THREAD_SAFE = 0`. balrogg keeps process-global tables; calls are serialized.
- `CLS_PROBE` returns `100` for `BKHD`, `AKPK`, FSB5 PCM16, and RIFF/RIFX WAVE whose `fmt` tag is `0xFFFF`, `0x3040`, or `0x3041`. It returns `0` for ordinary WAV.
- Vorbis codebooks from ww2ogg (BSD, Adam Gashlin / Xiph) are embedded in the plugin: aoTuV 6.03 is tried first, with automatic fallback to classic `packed_codebooks.bin` for older Wwise titles. Decode never uses codebooks (`WWAV` v1 unchanged).
- balrogg is GPL-3.0. Linking it makes this plugin GPL-3.0 as well. WavPack is BSD.
