#!/usr/bin/env python3
"""Standalone FPM ABI v1, hardening, and lifecycle test suite.

Covers all built FPM plugins in fpm/build/linux/ (runtime + static ELF checks)
and fpm/build/win64/ (static PE32+ / export / import checks when present).

Environment variables:
  FPM_ROOT      Repo root override (defaults to parent of tests/).
"""

import base64
import ctypes
import glob
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

# FPM ABI v1 opcodes and callback IDs (fpm/fpm.h)
FPM_INIT = 1
FPM_DONE = 2
FPM_ARCHIVE_BEGIN = 10
FPM_ENTRY = 11
FPM_ARCHIVE_END = 12
FPM_ARC_BYTES = 13

FPM_CB_GET_PARAMSTR = 1
FPM_CB_LOG = 2
FPM_CB_GET_ARCHIVE_PATH = 3
FPM_CB_GET_EXE_DIR = 4
FPM_CB_GET_VERSION = 5
FPM_CB_GET_EVENT_DATA = 6
FPM_CB_GET_SIDECAR_PATH = 7

FPM_CB_SET_CAPS = 101
FPM_CB_SET_ID = 102
FPM_CB_SET_VERSION = 103
FPM_CB_SET_DESC = 104
FPM_CB_SET_SOFT_FAIL = 105
FPM_CB_SET_HELP = 106

FPM_OK = 0
FPM_ACTION_ABORT = 2
FPM_ERROR_NOT_IMPLEMENTED = -2
FPM_ERROR_INVALID_PARAM = -3

FPM_CAP_HOOK = 1 << 0
FPM_CAP_VERIFY = 1 << 1
FPM_CAP_CONTAINER = 1 << 2
FPM_CAP_STORAGE = 1 << 3
FPM_CAP_KEY = 1 << 4
FPM_CAP_ARC_TAP = 1 << 5
FPM_CAP_PRE_ADD = 1 << 6
KNOWN_CAPS = (
    FPM_CAP_HOOK
    | FPM_CAP_VERIFY
    | FPM_CAP_CONTAINER
    | FPM_CAP_STORAGE
    | FPM_CAP_KEY
    | FPM_CAP_ARC_TAP
    | FPM_CAP_PRE_ADD
)

ALLOWED_ELF_NEEDED = {
    "libc.so.6",
    "libstdc++.so.6",
    "libm.so.6",
    "libgcc_s.so.1",
    "libpthread.so.0",
    "libdl.so.2",
}
ALLOWED_PE_IMPORTS = {
    "KERNEL32.dll",
    "msvcrt.dll",
}

CB_TYPE = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int64
)


class FpmArchiveInfo(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("flags", ctypes.c_uint32),
        ("cmd", ctypes.c_int32),
        ("volume_count", ctypes.c_uint32),
        ("entry_count", ctypes.c_uint64),
        ("archive_size", ctypes.c_uint64),
        ("archive_path", ctypes.c_char_p),
        ("method", ctypes.c_char_p),
    ]


class FpmArchiveSummary(ctypes.Structure):
    _pack_ = 1
    _fields_ = [
        ("struct_size", ctypes.c_uint32),
        ("cmd", ctypes.c_int32),
        ("exit_code", ctypes.c_int32),
        ("volume_count", ctypes.c_uint32),
        ("elapsed_ms", ctypes.c_uint64),
        ("entry_count", ctypes.c_uint64),
        ("file_count", ctypes.c_uint64),
        ("dir_count", ctypes.c_uint64),
        ("skipped_count", ctypes.c_uint64),
        ("error_count", ctypes.c_uint64),
        ("total_orig_bytes", ctypes.c_uint64),
        ("total_packed_bytes", ctypes.c_uint64),
        ("archive_path", ctypes.c_char_p),
        ("first_volume_path", ctypes.c_char_p),
    ]


def env_c():
    e = os.environ.copy()
    e["LC_ALL"] = "C"
    return e


def elf_check_so(path, nm_bin="nm", readelf_bin="readelf", expected_machine=None):
    """Validate single FpmMain export, stripped, Full RELRO, NX stack, no RPATH, allowed NEEDED."""
    out = subprocess.check_output(
        [nm_bin, "-D", "--defined-only", path], env=env_c(), text=True
    )
    syms = [l.split()[-1] for l in out.strip().splitlines() if l.strip()]
    if syms != ["FpmMain"]:
        raise AssertionError(f"{path}: exported extra symbols: {syms[:8]}")

    if expected_machine:
        eh = subprocess.check_output([readelf_bin, "-hW", path], env=env_c(), text=True)
        if expected_machine not in eh:
            raise AssertionError(f"{path}: expected Machine containing {expected_machine!r}")

    # Check stripped (no .symtab section)
    sh = subprocess.check_output([readelf_bin, "-SW", path], env=env_c(), text=True)
    if " .symtab " in sh:
        raise AssertionError(f"{path}: binary is not stripped (.symtab present)")

    # Check NX GNU_STACK and GNU_RELRO
    ph = subprocess.check_output([readelf_bin, "-lW", path], env=env_c(), text=True)
    has_relro = False
    for line in ph.splitlines():
        if "GNU_RELRO" in line:
            has_relro = True
        if "GNU_STACK" in line:
            if "RWE" in line or "E" in line.split()[-2:]:
                raise AssertionError(f"{path}: executable GNU_STACK: {line.strip()}")
    if not has_relro:
        raise AssertionError(f"{path}: missing GNU_RELRO")

    # Check BIND_NOW, no RPATH/RUNPATH, allowed NEEDED
    dyn = subprocess.check_output([readelf_bin, "-dW", path], env=env_c(), text=True)
    has_now = False
    needed = []
    for line in dyn.splitlines():
        if "(RPATH)" in line or "(RUNPATH)" in line:
            raise AssertionError(f"{path}: forbidden RPATH/RUNPATH: {line.strip()}")
        if "(BIND_NOW)" in line or "BIND_NOW" in line or "FLAGS_1" in line and "NOW" in line:
            has_now = True
        if "(NEEDED)" in line:
            # Shared library: [libc.so.6]
            lb = line.find("[")
            rb = line.find("]", lb + 1)
            if lb != -1 and rb != -1:
                needed.append(line[lb + 1:rb])
    if not has_now:
        raise AssertionError(f"{path}: missing BIND_NOW (Full RELRO)")
    extra_needed = [n for n in needed if n not in ALLOWED_ELF_NEEDED]
    if extra_needed:
        raise AssertionError(f"{path}: unexpected NEEDED libs: {extra_needed}")
    return needed


def pe_check_dll(path):
    """Validate PE32+, DllCharacteristics 0x0160, single FpmMain export, clean imports."""
    with open(path, "rb") as f:
        data = f.read()
    if data[:2] != b"MZ" or len(data) < 0x40:
        raise AssertionError(f"{path}: invalid DOS header")
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    if data[pe_off:pe_off + 4] != b"PE\x00\x00":
        raise AssertionError(f"{path}: missing PE signature")
    opt_off = pe_off + 24
    magic = struct.unpack_from("<H", data, opt_off)[0]
    if magic != 0x20B:
        raise AssertionError(f"{path}: expected PE32+ (0x20b), got {magic:#x}")
    dll_char = struct.unpack_from("<H", data, opt_off + 70)[0]
    want = 0x0160  # HIGH_ENTROPY_VA | DYNAMIC_BASE | NX_COMPAT
    if (dll_char & want) != want:
        raise AssertionError(
            f"{path}: DllCharacteristics={dll_char:#06x} missing {want:#06x}"
        )
    imports = []
    if shutil.which("x86_64-w64-mingw32-objdump"):
        out = subprocess.check_output(
            ["x86_64-w64-mingw32-objdump", "-p", path],
            env=env_c(),
            text=True,
            errors="replace",
        )
        exports = []
        in_table = False
        for line in out.splitlines():
            if line.strip().startswith("DLL Name:"):
                imports.append(line.split("DLL Name:", 1)[1].strip())
            if "[Ordinal/Name Pointer] Table" in line:
                in_table = True
                continue
            if in_table:
                s = line.strip()
                if not s:
                    in_table = False
                    continue
                parts = s.split()
                if parts and parts[0].startswith("["):
                    exports.append(parts[-1])
        if exports != ["FpmMain"]:
            raise AssertionError(f"{path}: unexpected Win64 exports {exports[:8]}")
        extra_imp = [d for d in imports if d not in ALLOWED_PE_IMPORTS]
        if extra_imp:
            raise AssertionError(f"{path}: unexpected Win64 DLL imports: {extra_imp}")
    return imports


class FpmHandle:
    def __init__(self, path):
        self.path = path
        self.lib = ctypes.CDLL(path)
        self.fn = self.lib.FpmMain
        self.fn.argtypes = [ctypes.c_int, CB_TYPE, ctypes.c_void_p]
        self.fn.restype = ctypes.c_int

    def make_cb(self, state, params=b"", arc_path=b"", event_ptr=0, event_size=0):
        def cb(_inst, op, ptr, n):
            if op == FPM_CB_GET_PARAMSTR:
                b = (params + b"\x00")[: max(0, n)]
                if b and ptr:
                    ctypes.memmove(ptr, b, len(b))
                return len(params)
            if op == FPM_CB_LOG:
                if ptr:
                    state["logs"].append((n, ctypes.string_at(ptr).decode("utf-8", "replace")))
                return FPM_OK
            if op == FPM_CB_GET_ARCHIVE_PATH:
                b = (arc_path + b"\x00")[: max(0, n)]
                if b and ptr:
                    ctypes.memmove(ptr, b, len(b))
                return len(arc_path)
            if op == FPM_CB_GET_EXE_DIR:
                d = b"/tmp"
                b = (d + b"\x00")[: max(0, n)]
                if b and ptr:
                    ctypes.memmove(ptr, b, len(b))
                return len(d)
            if op == FPM_CB_GET_VERSION:
                v = b"1.5.1"
                b = (v + b"\x00")[: max(0, n)]
                if b and ptr:
                    ctypes.memmove(ptr, b, len(b))
                return len(v)
            if op == FPM_CB_GET_EVENT_DATA:
                if not ptr or not event_ptr:
                    return FPM_ERROR_INVALID_PARAM
                ctypes.c_void_p.from_address(ptr).value = event_ptr
                return event_size
            if op == FPM_CB_GET_SIDECAR_PATH:
                if not ptr or n <= 0:
                    return FPM_ERROR_INVALID_PARAM
                suf = ctypes.string_at(ptr)
                full = arc_path + suf
                b = (full + b"\x00")[: max(0, n)]
                ctypes.memmove(ptr, b, len(b))
                return len(full)
            if op == FPM_CB_SET_CAPS:
                state["caps"] = int(n)
                return FPM_OK
            if op == FPM_CB_SET_ID:
                state["id"] = ctypes.string_at(ptr).decode("ascii", "replace") if ptr else ""
                return FPM_OK
            if op == FPM_CB_SET_VERSION:
                state["version"] = ctypes.string_at(ptr).decode("ascii", "replace") if ptr else ""
                return FPM_OK
            if op == FPM_CB_SET_DESC:
                state["desc"] = ctypes.string_at(ptr).decode("utf-8", "replace") if ptr else ""
                return FPM_OK
            if op == FPM_CB_SET_HELP:
                state["help"] = ctypes.string_at(ptr).decode("utf-8", "replace") if ptr else ""
                return FPM_OK
            if op == FPM_CB_SET_SOFT_FAIL:
                state["soft_fail"] = int(n)
                return FPM_OK
            return FPM_ERROR_NOT_IMPLEMENTED

        return CB_TYPE(cb)

    def call(self, op, inst, params=b"", arc_path=b"", event=None):
        st = {"logs": [], "caps": 0, "id": "", "version": "", "desc": "", "help": "", "soft_fail": 0}
        ev_ptr = ctypes.addressof(event) if event is not None else 0
        ev_sz = ctypes.sizeof(event) if event is not None else 0
        cb = self.make_cb(st, params=params, arc_path=arc_path, event_ptr=ev_ptr, event_size=ev_sz)
        rc = self.fn(op, cb, ctypes.c_void_p(inst))
        return rc, st


class SmallStruct(ctypes.Structure):
    _pack_ = 1
    _fields_ = [("struct_size", ctypes.c_uint32)]


def check_no_fpm_strings(path):
    """HOST-09: SFX and libunarc binaries must exclude FpmHost / --fpm strings."""
    with open(path, "rb") as f:
        data = f.read()
    hits = []
    for m in re.finditer(rb"[ -~]{4,}", data):
        s = m.group(0)
        if b"fpm" in s.lower():
            hits.append(s.decode("ascii", "replace"))
            if len(hits) >= 5:
                break
    if hits:
        raise AssertionError(f"{path}: leaked FPM strings: {hits}")


def dummy_minisig_pub():
    raw = b"Ed" + b"\x01\x02\x03\x04\x05\x06\x07\x08" + b"\x42" * 32
    return base64.b64encode(raw)


def main():
    t0 = time.monotonic()
    root = os.environ.get(
        "FPM_ROOT", os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    )
    fpm_lin = os.path.join(root, "fpm", "build", "linux")
    fpm_win = os.path.join(root, "fpm", "build", "win64")
    fpm_rv = os.path.join(root, "fpm", "build", "linux-riscv64")

    so_paths = sorted(glob.glob(os.path.join(fpm_lin, "fpm-*.so")))
    if not so_paths:
        print(f"ERROR: no fpm-*.so found in {fpm_lin}", file=sys.stderr)
        return 1
    names = [os.path.basename(p)[4:-3] for p in so_paths]
    print(f"[test_fpm_abi] Testing {len(names)} Linux FPM plugins in {fpm_lin}")

    # 1. Static ELF hardening checks (Linux x86_64 + RISC-V 64 + HOST-09)
    for p in so_paths:
        elf_check_so(p)
    rv_count = 0
    if os.path.isdir(fpm_rv):
        rv_paths = sorted(glob.glob(os.path.join(fpm_rv, "fpm-*.so")))
        rv_names = [os.path.basename(p)[4:-3] for p in rv_paths]
        if rv_names:
            assert rv_names == names, f"Linux/RISC-V parity mismatch: {names} vs {rv_names}"
            nm_rv = shutil.which("riscv64-linux-gnu-nm") or "nm"
            re_rv = shutil.which("riscv64-linux-gnu-readelf") or "readelf"
            for p in rv_paths:
                elf_check_so(p, nm_bin=nm_rv, readelf_bin=re_rv, expected_machine="RISC-V")
            rv_count = len(rv_paths)
    sfx_checked = []
    for rel in (
        os.path.join("build", "linux", "arc.sfx"),
        os.path.join("build", "linux", "arc-mini.sfx"),
        os.path.join("build", "linux", "libunarc.so"),
    ):
        ap = os.path.join(root, rel)
        if os.path.isfile(ap):
            check_no_fpm_strings(ap)
            sfx_checked.append(os.path.basename(rel))
    print(
        f"  [1/4] Linux ELF hardening OK ({len(so_paths)} x86_64 .so"
        + (f", {rv_count} riscv64 .so" if rv_count else "")
        + (f", HOST-09 clean {sfx_checked}" if sfx_checked else "")
        + ": FpmMain only, stripped, Full RELRO, NX stack, no RPATH, clean NEEDED)"
    )

    # 2. Static Win64 PE32+ checks & parity
    if os.path.isdir(fpm_win):
        dll_paths = sorted(glob.glob(os.path.join(fpm_win, "fpm-*.dll")))
        dll_names = [os.path.basename(p)[4:-4] for p in dll_paths]
        if dll_names != names:
            raise AssertionError(f"Linux/Win64 plugin mismatch: lin={names} win={dll_names}")
        for p in dll_paths:
            pe_check_dll(p)
        print(f"  [2/4] Win64 PE32+ hardening OK ({len(dll_paths)} .dll: 0x0160 ASLR+DEP, FpmMain only, KERNEL32+msvcrt only)")
    else:
        print("  [2/4] Win64 dir absent, skipped")

    # 3. Runtime ABI v1 checks (NULL cb, metadata, caps, unknown op, repeated & concurrent instances)
    dummy_pub = dummy_minisig_pub()
    init_params = {
        "sign": b"mode=verify,optional=1,pub=" + dummy_pub,
        "notify": b"desktop=0",
    }
    handles = {}
    for name, p in zip(names, so_paths):
        h = FpmHandle(p)
        handles[name] = h

        # NULL callback must fail cleanly
        rc_null = h.fn(FPM_INIT, CB_TYPE(0), ctypes.c_void_p(0x100))
        assert rc_null == FPM_ERROR_INVALID_PARAM, (
            f"{name}: FPM_INIT(NULL cb) returned {rc_null}, expected {FPM_ERROR_INVALID_PARAM}"
        )

        # Unknown opcode must return FPM_ERROR_NOT_IMPLEMENTED
        rc_unk, _ = h.call(999, 0x101)
        assert rc_unk == FPM_ERROR_NOT_IMPLEMENTED, (
            f"{name}: unknown op 999 returned {rc_unk}, expected {FPM_ERROR_NOT_IMPLEMENTED}"
        )

        # Repeated INIT/DONE cycles + concurrent dual instances
        params = init_params.get(name, b"")
        for cycle in range(3):
            inst = 0x1000 + cycle
            rc, st = h.call(FPM_INIT, inst, params=params)
            assert rc == FPM_OK, f"{name}: FPM_INIT cycle {cycle} failed ({rc}): {st['logs']}"
            assert st["id"] == name, f"{name}: registered ID {st['id']!r} != {name!r}"
            assert st["version"], f"{name}: empty version"
            assert st["desc"], f"{name}: empty desc"
            assert st["help"], f"{name}: empty help (FPM_CB_SET_HELP)"
            assert st["caps"] != 0 and (st["caps"] & ~KNOWN_CAPS) == 0, (
                f"{name}: invalid caps bitmask {st['caps']:#x}"
            )
            rc_done, _ = h.call(FPM_DONE, inst)
            assert rc_done == FPM_OK, f"{name}: FPM_DONE failed ({rc_done})"

        # Concurrent instances torn down in reverse order
        rc1, _ = h.call(FPM_INIT, 0x2001, params=params)
        rc2, _ = h.call(FPM_INIT, 0x2002, params=params)
        assert rc1 == FPM_OK and rc2 == FPM_OK
        assert h.call(FPM_DONE, 0x2002)[0] == FPM_OK
        assert h.call(FPM_DONE, 0x2001)[0] == FPM_OK

    # Overlong parameter string (>4096 B) must be rejected cleanly by every plugin
    overlong = b"out=" + b"a" * 4500
    for name in names:
        rc_ol, _ = handles[name].call(FPM_INIT, 0x3100, params=overlong)
        assert rc_ol == FPM_ERROR_INVALID_PARAM, (
            f"{name}: overlong paramstr returned {rc_ol}, expected {FPM_ERROR_INVALID_PARAM}"
        )

    # Negative option checks across all plugins
    bad_opts = {
        "1c": [b"bogus=1", b"hash=1", b"live=bogus", b"soft=banana"],
        "charset": [b"bogus=1", b"fail=bogus", b"soft=maybe"],
        "convert": [b"bogus=1", b"max_files=0", b"max_ratio=abc"],
        "dicom": [b"bogus=1", b"pii=banana", b"soft=banana"],
        "exif": [b"bogus=1", b"thumb=1", b"fail=bogus", b"gps=banana"],
        "fastq": [b"bogus=1", b"sample=abc", b"soft=no_bool"],
        "filehash": [b"bogus=1", b"eol=bogus", b"mode=bogus"],
        "fits": [b"bogus=1", b"dry_run=banana", b"soft=2"],
        "geo": [b"bogus=1", b"dry_run=2", b"soft=abc"],
        "hash": [b"bogus=1", b"mode=bogus", b"stem=2"],
        "hdf5": [b"bogus=1", b"max_nodes=0", b"soft=banana"],
        "ignore": [b"bogus=1", b"min_size=abc", b"preset=unknown"],
        "manifest": [b"bogus=1", b"fmt=xml", b"stem=2"],
        "metrics": [b"bogus=1", b"fmt=yaml", b"soft=2"],
        "notify": [b"desktop=0,bogus=1", b"desktop=0,on=bogus"],
        "pathcheck": [b"bogus=1", b"strict=banana", b"max_len=99999"],
        "probe": [b"bogus=1", b"dry_run=banana", b"sample_kb=0", b"exact=2"],
        "repack": [b"bogus=1", b"dry_run=2", b"soft=abc"],
        "rinex": [b"bogus=1", b"fmt=xml", b"body=2"],
        "selective": [b"bogus=1", b"minconf=nan", b"soft=2"],
        "sign": [
            b"mode=sign",
            b"mode=verify",
            b"mode=bogus",
            b"foo=bar",
            b"comment=line1\nline2",
            b"pub=not_valid_base64!",
        ],
        "xattr": [b"bogus=1", b"security=maybe", b"dry_run=2"],
    }
    for name in names:
        h = handles[name]
        for bad in bad_opts.get(name, []):
            rc, _ = h.call(FPM_INIT, 0x3001, params=bad)
            assert rc == FPM_ERROR_INVALID_PARAM, (
                f"{name}: bad params {bad!r} returned {rc}, expected {FPM_ERROR_INVALID_PARAM}"
            )

    # Undersized event structs must never crash or read OOB; plugins that require
    # event payloads must reject them with FPM_ERROR_INVALID_PARAM.
    small_ev = SmallStruct(struct_size=ctypes.sizeof(SmallStruct))
    require_small_begin = {"filehash", "manifest", "sign", "xattr"}
    require_small_end = {"hash", "metrics", "sign"}
    for name in names:
        h = handles[name]
        params = init_params.get(name, b"")
        if name == "notify":
            params = b"desktop=0,on=never"
        inst = 0x3200
        rc_i, _ = h.call(FPM_INIT, inst, params=params)
        assert rc_i == FPM_OK, f"{name}: init before small_ev failed ({rc_i})"
        rc_sb, _ = h.call(FPM_ARCHIVE_BEGIN, inst, params=params, event=small_ev)
        if name in require_small_begin:
            assert rc_sb == FPM_ERROR_INVALID_PARAM, (
                f"{name}: small FPM_ARCHIVE_BEGIN returned {rc_sb}, expected -3"
            )
        else:
            assert rc_sb in (FPM_OK, FPM_ERROR_INVALID_PARAM, FPM_ERROR_NOT_IMPLEMENTED), (
                f"{name}: small FPM_ARCHIVE_BEGIN returned unexpected {rc_sb}"
            )
        rc_ent, _ = h.call(FPM_ENTRY, inst, params=params, event=small_ev)
        assert rc_ent in (FPM_OK, FPM_ERROR_INVALID_PARAM, FPM_ERROR_NOT_IMPLEMENTED), (
            f"{name}: small FPM_ENTRY returned unexpected {rc_ent}"
        )
        rc_se, _ = h.call(FPM_ARCHIVE_END, inst, params=params, event=small_ev)
        if name in require_small_end:
            assert rc_se == FPM_ERROR_INVALID_PARAM, (
                f"{name}: small FPM_ARCHIVE_END returned {rc_se}, expected -3"
            )
        else:
            assert rc_se in (FPM_OK, FPM_ERROR_INVALID_PARAM, FPM_ERROR_NOT_IMPLEMENTED), (
                f"{name}: small FPM_ARCHIVE_END returned unexpected {rc_se}"
            )
        assert h.call(FPM_DONE, inst)[0] == FPM_OK

    print(f"  [3/4] Runtime ABI v1 contract OK ({len(names)} plugins: NULL cb, ID/ver/desc/caps, op 999=-2, 3x cycle, dual inst, overlong+neg opts, small struct)")

    # 4. Minimal archive lifecycle (BEGIN -> END ok & END err) in isolated temp dir
    with tempfile.TemporaryDirectory() as td:
        for name in names:
            h = handles[name]
            arc_p = os.path.join(td, f"{name}.arc").encode("utf-8")
            params = init_params.get(name, b"")
            if name == "notify":
                params = b"desktop=0,on=never"
            inst = 0x4000
            rc, _ = h.call(FPM_INIT, inst, params=params, arc_path=arc_p)
            assert rc == FPM_OK, f"{name}: lifecycle INIT failed ({rc})"
            info = FpmArchiveInfo()
            info.struct_size = ctypes.sizeof(info)
            info.flags = 0
            info.cmd = ord("t") if name == "sign" else ord("a")
            info.volume_count = 1
            info.entry_count = 0
            info.archive_size = 0
            info.archive_path = arc_p
            info.method = b"m0"
            rc_b, st_b = h.call(FPM_ARCHIVE_BEGIN, inst, params=params, arc_path=arc_p, event=info)
            assert rc_b >= 0 or rc_b == -5, f"{name}: ARCHIVE_BEGIN failed ({rc_b}): {st_b['logs']}"

            summ = FpmArchiveSummary()
            summ.struct_size = ctypes.sizeof(summ)
            summ.cmd = info.cmd
            summ.exit_code = 0
            summ.volume_count = 1
            summ.elapsed_ms = 1
            summ.archive_path = arc_p
            summ.first_volume_path = arc_p
            rc_e, st_e = h.call(FPM_ARCHIVE_END, inst, params=params, arc_path=arc_p, event=summ)
            assert rc_e >= 0 or rc_e == -5, f"{name}: ARCHIVE_END(0) failed ({rc_e}): {st_e['logs']}"

            # Also verify error-exit END does not crash
            summ.exit_code = 1
            summ.error_count = 1
            rc_ee, _ = h.call(FPM_ARCHIVE_END, inst, params=params, arc_path=arc_p, event=summ)
            assert rc_ee >= 0 or rc_ee == -5, f"{name}: ARCHIVE_END(1) failed ({rc_ee})"
            assert h.call(FPM_DONE, inst)[0] == FPM_OK

    elapsed = time.monotonic() - t0
    print(f"  [4/4] Lifecycle smoke OK ({len(names)} plugins, BEGIN/END ok+err, total {elapsed:.2f}s)")
    print(f"[test_fpm_abi] ALL PASS ({len(names)} plugins)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())

