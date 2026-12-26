# cls-mp12

Native FreeArc CLS v0.10 plugin that recompresses **MPEG-1 and MPEG-2 Audio Layer I (`.mp1`) and Layer II (`.mp2`)** losslessly. The frame parser and the context-mixed binary arithmetic coder are a pure C99 port of the Layer I/II engine in [PMPA](https://github.com/YadeWira/PMPA) (MIT, Copyright 2026 Yade Bravo / YadeWira): `pmpampeg.pas`, `pmpal12.pas`, `pmpamodel.pas`, `pmpaarith.pas`, and the Layer I/II path of `pmpacodec.pas` / `pmpal3c.c`.

Layer III (MP3), ID3, APE, Lyrics3, and any other bytes are stored as raw literals. A block that contains no Layer I/II run, that does not shrink, or that fails an encode-time round trip is stored raw as well, so a bad parse never corrupts the original.

`-mmp12` is a compressor by itself. It does not need a following `+lzma`. It is safe in chains such as `mp12+lzma` and `4x4:mp12`.

## What it is not

This plugin does not contain a Layer III model, `vendor/pja`, Free Pascal, or x86 assembly. `cls-unpackmp2` is a different filter: it unpacks Layer II into a form that a general compressor then shrinks. `cls-mp12` models Layer I and Layer II samples directly (allocation, scfsi, scale factors, centred samples, CRC, ancillary bits) and emits arithmetic-coded bytes.

On the upstream synthetic corpus shipped with the PMPA snapshot (`tests/mp1`, `tests/mp2`), archive sizes from `arc -mmp12` are smaller than `arc -m9` on every file, and smaller than `arc -munpackmp2+lzma` on every Layer II file. Totals from that measurement:

| set | raw | `mp12` | `unpackmp2+lzma` | `-m9` |
|---|---:|---:|---:|---:|
| 6 × MP1 | 111,740 | 87,085 | — | 93,270 |
| 9 × MP2 | 197,467 | 124,346 | 153,238 | 191,043 |

Those figures are whole-archive sizes (container included), not payload percentages.

## Container

Each call of the codec reads the input to EOF and writes one or more records plus an end marker.

Data record: `MP12`, version `1`, flags (`0x01` raw or `0x02` model), raw length, payload length, payload, IEEE CRC-32 of the raw bytes.

End marker: `MP12`, version `1`, flags `0x80`, total raw size (`uint64`), IEEE CRC-32 of the whole raw stream.

Model payloads are the arithmetic coder's bytes. The decoder checks the record, the per-block CRC, that every model byte is consumed, the total size, and the stream CRC. Truncation, a bad version, a bad flag, a length past 64 MiB, a CRC mismatch, or a byte after the end marker is rejected.

Encode with `verify=1` (the default) decodes each modelled block before accepting it and falls back to raw if the bytes differ.

## Options

| Option | Default | Range | Meaning |
|---|---|---|---|
| `b=` / `block=` | `4m` | `64k` … `64m` | Scan / encode block size (`k`/`kb`, `m`/`mb`, or bytes) |
| `minrun=` | `3` | `1` … `16` | Consecutive same-stream Layer I/II frames required to open a run. A shorter run that ends the buffer, or that ends on an ID3v2 tag, is still accepted. |
| `verify=` | `1` | `0` or `1` | Encode-time decode and compare. `0` skips that check; a block that does not shrink is still stored raw. |
| `raw=` | `0` | `0` or `1` | `1` stores every block raw (still framed and CRC'd). |
| `passthru` / `passthrough` | — | — | Same as `raw=1`. |

Unknown options, `b=0`, `b=999g`, and values outside the ranges above are rejected (`CLS_ERROR_INVALID_COMPRESSOR`).

Examples:

```bash
arc a -mmp12 audio.arc track.mp2
arc a -mmp12:b=1m:minrun=3 audio.arc track.mp1
arc a -s100m -mmp12 mixed.arc files/
arc a -mt4 -m4x4:b1m:mp12 audio.arc files/
```

## Threading and memory

`CLS_THREAD_SAFE = 1`. Counters, mixer weights, the arithmetic interval, and the last frame live in a heap object for that call. The squash, stretch, reciprocal, and hash tables are compile-time constants. Hashes use `uint32_t` wrap, and the plugin is built with `-fwrapv`, so x86_64, Win64, and ARM64 produce streams that decode on each other.

A modelled block keeps one counter table of 2^20 entries (about 4 MiB) plus the block buffers. `CLS_MEMORY` / `CLS_DECOMPRESSION_MEMORY` report that. `CLS_EXPAND_DATA` is 1 because raw framing adds a few dozen bytes when the input does not shrink.

## Build

From the repository root:

```bash
make -C cls all-platforms
```

Outputs:

- `cls/build/linux/cls-mp12.so`
- `cls/build/win64/cls-mp12.dll` (imports only `KERNEL32.dll` and `msvcrt.dll`)
- `cls/build/linux-arm64/cls-mp12.so`

Linux builds export only `ClsMain` and mark `GNU_STACK` as `RW`. Put the library next to `arc` / `unarc` / `unarc.dll` (or embed it in SFX archives via `--embed-cls`). `arc.ini` in this directory only adds optional short aliases; `-mmp12` does not need it.

## License

MIT, the same terms as PMPA. Copyright 2026 Yade Bravo (YadeWira) for the codec this plugin ports; the CLS wrapper is distributed under those same terms. See [`LICENSE`](LICENSE).
