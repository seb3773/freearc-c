# cls-pcap

`cls-pcap` is a pure C99, dependency-free CLS v0.10 precompressor for Classic
PCAP and PCAPNG capture files. It is a reversible, bit-exact transform meant to
run before a final entropy coder such as LZMA, Zstd, LZMA2 or BSC:

```
arc a -mpcap+lzma archive.arc capture.pcap
arc a -mpcap+zstd:15 archive.arc capture.pcapng
arc a -mpcap+lzma2 archive.arc capture.pcap
```

The plugin never compresses data by itself. It reorganizes packet metadata and
payloads into columns and groups so that the following compressor sees more
regular input. Every input byte is restored exactly, including malformed
blocks, unknown blocks, padding bytes, TLV options and trailing garbage.

## Deliverables

| File | Description |
|---|---|
| `cls-pcap.c` | Single-file C99 implementation (CLS v0.10 ABI) |
| `arc.ini` | Optional FreeArc-c `[Compression methods]` presets |

## Build

Built automatically by the top-level plugin suite (see [`../../CLS_64BITS.md`](../../CLS_64BITS.md)):

```
make -C cls all-platforms
```

Outputs:

- `cls/build/linux/cls-pcap.so`
- `cls/build/win64/cls-pcap.dll`
- `cls/build/linux-arm64/cls-pcap.so`

Compiler flags: `-std=c99 -O3 -fno-strict-aliasing -Wall -Wextra -Werror
-Wno-unused-parameter`. No external library is used. The Linux and ARM64
objects export only `ClsMain` and have a non-executable `GNU_STACK` (`RW`).
The Win64 DLL imports only `KERNEL32.dll` and `msvcrt.dll`.

## CLS v0.10 interface

- `CLS_ID`: `pcap.stream`
- `CLS_VERSION`: `1.0.0`
- `CLS_THREAD_SAFE`: `1` (no mutable global state)
- `CLS_EXPAND_DATA`: `1`
- `CLS_PREPARE_METHOD` validates the parameter string and reports memory,
  decompression memory and block size. Unknown or out-of-range parameters
  return `CLS_ERROR_INVALID_COMPRESSOR`.
- Compression and decompression use `CLS_PARTIAL_READ` and `CLS_FULL_WRITE`
  in loops. All negative callback return codes, including
  `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`), are propagated unchanged.

### Parameters

Parameters are separated by `:`, `,`, space or tab. A leading `-` on a token
is accepted and ignored. Names are case-insensitive.

| Parameter | Range | Default | Meaning |
|---|---|---|---|
| `b=<size>` | `256k` .. `128m` | `16m` | Scan/window and transformed record size budget |
| `min=<n>` | `64` .. `1m` | `256` | Minimum bytes of a candidate capture before it is transformed |
| `split` | - | default | Separate packet headers and payloads, group by length |
| `plain` | - | off | Metadata columns plus sequential raw packet payloads |
| `transpose` | - | on | Allow adaptive byte-plane transposition of regular groups |
| `notranspose` | - | off | Disable group transposition |
| `pcap` / `nopcap` | - | `pcap` | Enable/disable Classic PCAP detection |
| `pcapng` / `nopcapng` | - | `pcapng` | Enable/disable PCAPNG detection |

Sizes accept decimal bytes, `k`/`kb` (1024) and `m`/`mb` (1024*1024). For
`b=`, a bare number up to 128 is interpreted as MiB (for example `b=16` means
16 MiB). Invalid values such as `b=64k`, `b=129m`, `min=16`, `min=2m` or
unknown tokens are rejected.

### arc.ini presets

`arc.ini` defines `pcapfast`, `pcapz`, `pcaplzma`, `pcaplzma2` and `pcapbsc`.
Copy it beside `arc`/`unarc`/`unarc.dll` and the plugin, or pass
`-cfg=path/to/arc.ini`. Direct chains such as `-mpcap+lzma` work without it.

## Supported formats and bit-exact preservation

### Classic PCAP

- Little-endian and big-endian headers, microsecond and nanosecond magics:
  `0xa1b2c3d4`, `0xd4c3b2a1`, `0xa1b23c4d`, `0x4d3cb2a1`.
- Strict detection: version must be 2.4, `snaplen` must be in
  `1..16 MiB`, and at least `min` bytes of consecutive packets must parse with
  `incl_len <= snaplen` and `incl_len <= 1 MiB`. Otherwise the bytes stay
  literal.
- Preserved exactly: global header (all 24 bytes), per-packet timestamps
  (64-bit, including backwards jumps), `incl_len`, `orig_len` (even when
  `orig_len != incl_len`), packet bytes and original endianness.
- Timestamps are stored as an exact 64-bit initial value followed by zigzag
  delta-of-delta varints. The transform is bijective over the full 64-bit
  timestamp space.

### PCAPNG

- Little-endian and big-endian sections, including multiple chained SHB
  sections with different endianness in one file.
- Strict SHB validation: block type `0x0A0D0D0A`, total length `>= 28`,
  multiple of 4, matching start/end lengths, byte-order magic `0x1A2B3C4D`,
  major version 1, minor version 0. Following blocks must have valid lengths
  (multiple of 4, `>= 12`, matching start/end lengths).
- Supported packet blocks: Enhanced Packet Block (type 6) and Simple Packet
  Block (type 3), including SPB blocks whose `original_length` is larger than
  the captured bytes in the block (truncated SPB). A truncated SPB keeps its
  original length in metadata and all tail bytes as captured data, so it is
  still columnarized and restored bit-exactly. Section Header Blocks,
  Interface Description Blocks, unknown block types, malformed blocks and
  trailing bytes are emitted verbatim as literal records.
- Preserved exactly: SHB/IDB bytes, EPB `interface_id`, 64-bit timestamps,
  captured/original lengths, packet payload bytes, EPB options TLV bytes,
  all 32-bit padding bytes (even when non-zero), SPB original length and
  padding (normal and truncated SPB), block order, section endianness and
  trailing garbage.

### Stream scanning

- The input is a solid byte stream. Non-capture bytes, false magics, multiple
  concatenated captures and mixed binary data are scanned safely. Candidate
  captures that fail strict validation are emitted as literal bytes.
- Captures larger than `b=` are split into consecutive transformed records
  without losing bytes or exceeding the memory budget. A transformed record
  also splits after 262144 packets, so the decoder can enforce a hard bound
  on `num_pkts` without limiting the size of input captures.
- `b=` is the target scan/window and record budget. The actual internal scan
  buffer is `max(b, min + 1 MiB + 4 KiB, 1 MiB + 256 KiB)`, capped at 128 MiB,
  so one maximum-size 1 MiB packet and `min=` validation still fit when
  `b=256k`. `CLS_BLOCK` reports `b`, `CLS_MEMORY` reports twice the effective
  buffer, and `CLS_DECOMPRESSION_MEMORY` reports `4*b + 8 MiB`.
- A zero-byte input produces a valid 9-byte container (header + `REC_EOF`)
  and decompresses back to zero bytes.

## Transform design (Phase 1 findings)

Measurements on the 11 real captures led to this design:

1. **Metadata columns**: one canonical column order (`timestamps`, `iface`,
   `optlen`, `caplen`/`incl_len`, `orig diff`, `hlen`) is defined and
   processed once for both Classic PCAP and PCAPNG, encoder and decoder.
   Each format skips columns it does not use: PCAP skips `iface`/`optlen`
   and skips `hlen` in plain mode; PCAPNG skips `hlen`. Timestamps use exact
   64-bit delta-of-delta zigzag varints, lengths use varints, and `orig_len`
   is a zigzag difference from `incl_len` (zero in the common equal-length
   case).
2. **Header/payload split**: each packet is split at a computed header length
   (Ethernet, VLAN, IPv4/IPv6, TCP/UDP, Linux SLL, raw IP, SocketCAN 8-byte
   header, generic 14-byte fallback). Headers and payloads are stored
   separately.
3. **Grouping by length**: headers are grouped by header length and payloads
   by payload length. Lengths are already known from metadata, so no order
   table is needed. Groups are sorted by length key and concatenated.
4. **Adaptive transposition**: a group is transposed into byte planes only
   when it has at least 128 entries, a key length of 1..24 bytes, and the
   transposed run count is less than one quarter of the raw run count. This
   helps very regular industrial traffic and stays neutral elsewhere.

Rejected after measurement: in-place delta on IP ID / TCP sequence / ACK
fields (it hurts LZMA), full packet transposition for all lengths (it hurts
most captures), and length grouping without header/payload separation (mixed
results). The prototype scripts (in temporary `/tmp`, not shipped) measured
these variants with LZMA; archive sizes are in bytes and include prototype
framing, so they are not directly interchangeable with the final PCPP table
below:

| Capture | plain | length grouping only | full transpose | transpose + byte delta | parsed header split + raw payload | parsed header transpose | final `pcap+lzma` |
|---|---:|---:|---:|---:|---:|---:|---:|
| `Modbus_polling_6RTU.pcap` | 751205 | 726119 | 824642 | 807857 | 697115 | 939850 | 677560 |
| `ModbusTCP.pcap` | 247941 | 228300 | 298784 | 316251 | 235159 | 339969 | 215415 |
| `mb2.pcap` | 258779 | 233633 | 384535 | 433646 | 248547 | 383234 | 220119 |
| `characterization_modbus_6RTU.pcap` | 146918 | 141167 | 112505 | 108351 | 137743 | 151421 | 130304 |
| `dns-mdns.pcap` | 10552 | 10363 | 14179 | 14556 | 10812 | 12118 | 9982 |

The table shows why full-packet transposition was rejected: it helps the
very regular `characterization_modbus_6RTU.pcap`, but inflates
`Modbus_polling_6RTU.pcap`, `mb2.pcap`, `ModbusTCP.pcap` and `dns-mdns.pcap`
by 7-68% versus plain or grouping only. Length grouping without header/payload
separation is mixed (better on some, worse on others). The retained adaptive
transposition applies only to small regular groups and keeps the transform
safe on mixed captures. PCAPNG EPB/SPB batches are transformed per section;
SHB/IDB and unknown blocks stay literal.

## Output container (`PCPP` v1)

- 8-byte header: `P C P P`, version `1`, three reserved zero bytes.
- Records:
  - `REC_LITERAL` (`0x00`): tag, little-endian 32-bit length (max 4 MiB),
    raw bytes.
  - `REC_PCAP` (`0x01`): tag, IEEE CRC-32, raw reconstructed length, flags
    (has header, big-endian, plain mode), optional 24-byte PCAP header,
    metadata columns, grouped header/payload data.
  - `REC_PCAPNG` (`0x02`): tag, IEEE CRC-32, raw reconstructed length, flags
    (big-endian, plain mode), packet count, kind bytes (`0` = EPB, `1` = SPB,
    `2` = truncated SPB), metadata columns, padding/option bytes, grouped
    payload data. Orig-diff metadata is stored for EPB and truncated SPB; a
    normal SPB has `orig == cap`.
  - `REC_EOF` (`0xFF`): end marker.
- Each transformed record stores the IEEE CRC-32 of the exact raw bytes it
  reconstructs. The decoder verifies the CRC before writing the record.
  `REC_LITERAL` spans are not checksummed by the plugin and rely on the FreeArc
  archive-level file CRC-32. `CLS_STREAM_MODE = 9` (`STREAMING|DETERMINISTIC`).
- The decoder rejects with `CLS_ERROR_BAD_COMPRESSED_DATA`: bad magic or
  version, unknown tags, truncated input, any trailing byte after `REC_EOF`,
  CRC mismatch (metadata, column, payload or CRC bit flips), invalid flags,
  invalid kind byte, inconsistent lengths, `hlen > incl_len`, out-of-range
  counts and forged sizes/overflows. Hard limits are enforced before large
  allocations: `raw_len <= effective record budget` (the same
  `max(b, min + 1 MiB + 4 KiB, 1 MiB + 256 KiB)` limit as the scan buffer,
  capped at 128 MiB, read from the method parameters during decompression,
  with the defaults applied when the host returns no parameters),
  `num_pkts <= 262144` and `num_pkts <= raw_len / 16`, literal length
  `<= 4 MiB`, option length `<= raw_len`, packet capture length `<= 1 MiB`.
  Decoder columns use one bounds-checked allocation per record, and kind
  bytes are read and validated before the larger PCAPNG column allocation.
  These bounds keep decoded working memory below the advertised
  `CLS_DECOMPRESSION_MEMORY` budget for every accepted record.

## Benchmarks on the real captures

Measured on Linux x86_64 with the delivered `build/linux/cls-pcap.so` and the
repository host binaries (`build/linux/arc`, built-in LZMA, plus
`cls-lzma2.so`, `cls-zstd.so`, `cls-bsc.so`). Each value is the exact archive
size in bytes produced by `arc a -cfg- -q -m<method> out.arc <file>` for one
file. Smaller is better.

| Capture | Raw | `-mlzma` | `-m9` | `-mzstd:15` | `-mbsc:m=6:e=2` | `pcap+lzma` | `pcap+zstd:15` | `pcap+lzma2` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `Modbus_polling_6RTU.pcap` | 4374471 | 827394 | 802537 | 1195976 | 1005252 | 677560 | 1046525 | 661000 |
| `mb2.pcap` | 1965376 | 260109 | 250530 | 328475 | 321219 | 220119 | 289327 | 213182 |
| `ModbusTCP.pcap` | 1478608 | 253354 | 250105 | 359254 | 316813 | 215415 | 309886 | 212290 |
| `characterization_modbus_6RTU.pcap` | 958347 | 170863 | 168642 | 271753 | 218565 | 130304 | 217769 | 128340 |
| `challenge01_ooo_stream.pcapng` | 1648580 | 1520486 | 1520078 | 1507903 | 1513808 | 1517133 | 1504229 | 1517288 |
| `dns-mdns.pcap` | 72858 | 10851 | 10430 | 11833 | 12818 | 9982 | 10646 | 9893 |
| `ethercat_coverage.pcap` | 46534 | 6586 | 7189 | 7674 | 8004 | 5335 | 6162 | 5288 |
| `canopen_coverage.pcapng` | 6416 | 1278 | 1270 | 1375 | 1606 | 872 | 970 | 872 |
| `dhcp-nanosecond.pcap` | 1400 | 488 | 520 | 512 | 633 | 510 | 524 | 502 |
| `dhcp-nanosecond.pcapng` | 1640 | 606 | 637 | 641 | 799 | 611 | 646 | 604 |
| `dhcp_big_endian.pcapng` | 1596 | 571 | 604 | 599 | 733 | 585 | 617 | 578 |

### Interpretation and limits

- **Strong wins on regular industrial captures**: `pcap+lzma` is 18.1%
  smaller than `-mlzma` and 15.6% smaller than `-m9` on
  `Modbus_polling_6RTU.pcap`; 15.0% / 13.9% on `ModbusTCP.pcap`; 23.7% /
  22.7% on `characterization_modbus_6RTU.pcap`; 15.4% / 12.1% on `mb2.pcap`;
  31.8% / 31.3% on `canopen_coverage.pcapng`; 19.0% / 25.8% on
  `ethercat_coverage.pcap`; and 8.0% / 4.3% on `dns-mdns.pcap`.
  `pcap+lzma2` is usually a little smaller again (for example 661000 vs
  677560 on `Modbus_polling_6RTU.pcap`).
- **Mixed/encrypted-like TCP stream**: `challenge01_ooo_stream.pcapng` is a
  large out-of-order TCP stream with high-entropy payloads. The transform is
  nearly neutral there: 1517133 vs 1520486 bytes with LZMA (-0.22%), and
  `pcap+zstd:15` is 1504229 vs 1507903 (-0.24%). There is no regression, but
  the gain is small because payload bytes are already close to random.
- **Tiny captures**: the three DHCP captures are only 1.4-1.6 KiB. The
  container framing costs a few bytes, so `pcap+lzma` is 0.8-4.5% larger
  than plain `-mlzma` (for example 510 vs 488 bytes), while still smaller
  than `-m9` on all three. Raising `min=` above the capture size stores the
  whole capture as a literal record and avoids the transform overhead.
- **Zstd and BSC**: `pcap+zstd:15` wins on the regular captures but loses to
  `pcap+lzma` on most of them; LZMA/LZMA2 remain the best final coders for
  this corpus. BSC is consistently weaker on these captures.
- **Scope limits**: only Classic PCAP 2.4 and PCAPNG 1.0 SHB/IDB/EPB/SPB
  packets are columnarized. Other PCAPNG blocks (NRB, ISB, DSB, custom) and
  all non-capture bytes are preserved verbatim as literals, so they gain
  nothing from the transform. PCAPNG EPB options are preserved byte-for-byte
  but are not parsed into columns. Truncated SPB blocks are supported as
  captured tail bytes plus preserved original length. Encrypted, compressed
  or already-random payloads cannot be improved by a reversible
  preprocessor.
- **Record bounds**: `b=` controls the byte budget, not an unbounded memory
  allocation. The effective scan buffer has a 1.25 MiB floor (to fit one
  maximum-size packet and `min=` validation) and a 128 MiB cap; a transformed
  record never exceeds 262144 packets or its effective record budget
  (`max(b, min + 1 MiB + 4 KiB, 1 MiB + 256 KiB)`, capped at 128 MiB). The
  encoder and decoder use the same budget rule.

## Verification

Verified via `bash tests/test_cls.sh` across Linux x86_64 (all 11 real
captures from `ITI/ICS-Security-Tools`, `antoine-lemay/Modbus_dataset`, and
`wireshark/wireshark` plus big-endian, SocketCAN, multi-section LE+BE PCAPNG,
truncated SPB, mixed noise, chunked >`b=256k`, `plain`/`notranspose`, `4x4`
MT, solid `-s100m`), Wine Win64 (`arc.exe`, `unarc.exe`, `unarc.dll`, cross
Linux<->Win64), QEMU ARM64 (cross x86_64<->ARM64), and `cls_probe` hardening
probes (17-byte trickle reads, trailing byte, truncation, CRC/payload/metadata
bit flips, forged record overflows, invalid options). Archives created with
non-default `b=` or `min=` values must be decompressed by a host that returns
the stored method parameters through `CLS_GET_PARAMSTR` (the FreeArc-c host
does); absent parameters use the documented defaults.
