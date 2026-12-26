#!/usr/bin/env python3
"""Ensure PE32+ Win64 DLLs built by FPC 3.2.2 advertise ASLR/DEP flags.

FPC 3.2.2's internal Win64 linker ignores -k--dynamicbase, -k--nxcompat,
and -k--high-entropy-va while still emitting a valid .reloc section.
Verify PE32+ magic (0x20b) and presence of a non-empty .reloc section, then
OR DllCharacteristics with 0x0160 (HIGH_ENTROPY_VA|DYNAMIC_BASE|NX_COMPAT).
"""
import struct
import sys

HIGH_ENTROPY_VA = 0x0020
DYNAMIC_BASE = 0x0040
NX_COMPAT = 0x0100
REQUIRED_FLAGS = HIGH_ENTROPY_VA | DYNAMIC_BASE | NX_COMPAT


def harden_pe(path: str) -> None:
    with open(path, "r+b") as f:
        data = bytearray(f.read())
        if len(data) < 0x40 or data[0:2] != b"MZ":
            raise ValueError(f"{path}: not an MZ/PE image")
        pe_off = struct.unpack_from("<I", data, 0x3C)[0]
        if pe_off + 24 + 96 > len(data) or data[pe_off:pe_off + 4] != b"PE\x00\x00":
            raise ValueError(f"{path}: invalid PE signature")
        num_sections, = struct.unpack_from("<H", data, pe_off + 6)
        opt_size, = struct.unpack_from("<H", data, pe_off + 20)
        opt_off = pe_off + 24
        magic, = struct.unpack_from("<H", data, opt_off)
        if magic != 0x20B:
            raise ValueError(f"{path}: expected PE32+ (0x20b), got {magic:#x}")
        sec_off = opt_off + opt_size
        has_reloc = False
        for i in range(num_sections):
            off = sec_off + i * 40
            if off + 40 > len(data):
                break
            name = data[off:off + 8].rstrip(b"\x00")
            vsize, = struct.unpack_from("<I", data, off + 8)
            rsize, = struct.unpack_from("<I", data, off + 16)
            if name == b".reloc" and vsize > 0 and rsize > 0:
                has_reloc = True
                break
        if not has_reloc:
            raise ValueError(f"{path}: missing non-empty .reloc section; refusing DYNAMIC_BASE")
        dll_char_off = opt_off + 70
        old_flags, = struct.unpack_from("<H", data, dll_char_off)
        new_flags = old_flags | REQUIRED_FLAGS
        if new_flags != old_flags:
            struct.pack_into("<H", data, dll_char_off, new_flags)
            # Clear PE CheckSum so loaders/scanners do not see a stale checksum.
            struct.pack_into("<I", data, opt_off + 64, 0)
            f.seek(0)
            f.write(data)
            f.truncate()
        print(f"pe_harden: {path}: DllCharacteristics {old_flags:#06x} -> {new_flags:#06x}")


if __name__ == "__main__":
    if len(sys.argv) < 2:
        sys.exit("usage: pe_harden.py <pe32plus.dll> [...]")
    for p in sys.argv[1:]:
        harden_pe(p)

