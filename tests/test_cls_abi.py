#!/usr/bin/env python3
"""Standalone CLS ABI, hardening, error-propagation, probe, and mutation test suite.

Covers all built CLS plugins in cls/build/linux/ (and static checks on
cls/build/win64/ and cls/build/linux-arm64/ when present).

Environment variables:
  CLS_ROOT      Repo root override (defaults to parent of tests/).
  RUN_VALGRIND  Set to 1 to run optional Valgrind leak checks on glza/lizard/lzham.
"""

import ctypes
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib

# CLS v0.11 opcodes and callback IDs (src/Compression/_CLS/cls.h)
CLS_INIT = 1
CLS_DONE = 2
CLS_COMPRESS = 3
CLS_DECOMPRESS = 4
CLS_PREPARE_METHOD = 5
CLS_FLUSH = 6
CLS_PROBE = 7

CLS_MALLOC = 1
CLS_FREE = 2
CLS_GET_PARAMSTR = 3
CLS_SET_PARAMSTR = 4
CLS_THREADS = 5
CLS_MEMORY = 6
CLS_DECOMPRESSION_MEMORY = 7
CLS_DECOMPRESSOR_VERSION = 8
CLS_BLOCK = 9
CLS_EXPAND_DATA = 10
CLS_ID = 101
CLS_VERSION = 102
CLS_THREAD_SAFE = 103
CLS_STREAM_MODE = 104
CLS_DESC = 105
CLS_HELP = 106

CLS_FULL_READ = 4096
CLS_PARTIAL_READ = 5120
CLS_FULL_WRITE = 6144
CLS_PARTIAL_WRITE = 7168

CLS_OK = 0
CLS_ERROR_NOT_IMPLEMENTED = -2
CLS_ERROR_WRITE = -5
CLS_ERROR_INVALID_COMPRESSOR = -7
CLS_ERROR_NO_MORE_DATA_REQUIRED = -9

# Exact kAutoClsOrder from src/arc.cpp
AUTO_CLS_ORDER = (
    "cso", "minecraftw", "hatanaka", "pco", "ecm", "pcap",
    "dds", "ktx2", "mesh", "wwise", "wavpack", "brunsli",
    "ppa", "paia", "raw16", "packpnm", "precomp2", "nest",
)

# Plugins that legitimately accept unframed/raw-pass-through data without
# header checksums (documented in REPORT_CLS.md P1-02 / P3-02).
NO_TRAIL_REJECT = {"unpackmp2"}
NO_TRUNC_REJECT = {"unpackmp2"}
# Byte-flip in unchecksummed payload or pass-through segments is caught by
# FreeArc's outer per-file CRC-32 rather than inside the CLS transform.
# (Raw Brotli streams likewise carry no internal CRC-32.)
PAYLOAD_FLIP_UNPROTECTED = {
    "base64", "bitshuffle", "brotli", "dds", "ecm", "hatanaka", "ktx2", "mesh",
    "minecraftw", "nest", "packpnm", "paia", "pcap", "pco", "ppa",
    "precomp", "precomp2", "raw16", "reflate", "unpackmp2", "wavpack",
    "webp", "wwise", "xtool",
}
# Plugins that are format-specific preprocessors whose pass-through framing
# preserves arbitrary input (so a 4 KiB text payload may be stored with raw
# framing and decoded back verbatim; we still verify non-crash).
MAX_OUT_BYTES = 16 * 1024 * 1024

CB_TYPE = ctypes.CFUNCTYPE(
    ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int
)

LIBC = ctypes.CDLL(None)
LIBC.malloc.argtypes = [ctypes.c_size_t]
LIBC.malloc.restype = ctypes.c_void_p
LIBC.free.argtypes = [ctypes.c_void_p]
LIBC.free.restype = None


def env_c():
    e = os.environ.copy()
    e["LC_ALL"] = "C"
    return e


def pe_check_dll(path):
    """Validate PE32+ signature, exports == ['ClsMain'], and DllCharacteristics."""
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
            if "[Ordinal/Name Pointer] Table" in line:
                in_table = True
                continue
            if in_table:
                s = line.strip()
                if not s:
                    break
                parts = s.split()
                if parts and parts[0].startswith("["):
                    exports.append(parts[-1])
        if exports != ["ClsMain"]:
            raise AssertionError(f"{path}: unexpected Win64 exports {exports[:8]}")


def elf_check_so(path):
    """Validate single ClsMain export, RW GNU_STACK, no RPATH/RUNPATH."""
    out = subprocess.check_output(
        ["nm", "-D", "--defined-only", path], env=env_c(), text=True
    )
    syms = [l.split()[-1] for l in out.strip().splitlines() if l.strip()]
    if syms != ["ClsMain"]:
        raise AssertionError(f"{path}: exported extra symbols: {syms[:8]}")
    if os.path.basename(path) == "cls-ktx2.so":
        imp = subprocess.check_output(["nm", "-D", path], env=env_c(), text=True)
        if "assert" in imp:
            raise AssertionError(f"{path}: still imports assert!")
    ph = subprocess.check_output(["readelf", "-lW", path], env=env_c(), text=True)
    for line in ph.splitlines():
        if "GNU_STACK" in line:
            if "RWE" in line or "E" in line.split()[-2:]:
                raise AssertionError(f"{path}: executable GNU_STACK: {line.strip()}")
    dyn = subprocess.check_output(["readelf", "-dW", path], env=env_c(), text=True)
    for line in dyn.splitlines():
        if "(RPATH)" in line or "(RUNPATH)" in line:
            raise AssertionError(f"{path}: forbidden RPATH/RUNPATH: {line.strip()}")


class PluginHandle:
    def __init__(self, path):
        self.path = path
        self.lib = ctypes.CDLL(path)
        self.fn = self.lib.ClsMain
        self.fn.argtypes = [ctypes.c_int, CB_TYPE, ctypes.c_void_p]
        self.fn.restype = ctypes.c_int

    def call(
        self,
        op,
        data=b"",
        params=b"",
        override=None,
        fail_read_at=None,
        fail_read_code=CLS_ERROR_NO_MORE_DATA_REQUIRED,
        fail_write_at=None,
        fail_write_code=CLS_ERROR_WRITE,
        partial_max=None,
        partial_not_impl=False,
        max_out=MAX_OUT_BYTES,
    ):
        pos = [0]
        out = bytearray()
        info = {}
        reads = [0]
        writes = [0]
        injected = {"read": False, "write": False}
        live_allocs = set()

        def cb(_inst, oper, ptr, n):
            if override and oper in override:
                v = override[oper]
                return v(ptr, n) if callable(v) else v
            if oper == CLS_MALLOC:
                if n < 0:
                    return -3
                p = LIBC.malloc(max(1, n))
                if not p:
                    return -3
                ctypes.c_void_p.from_address(ptr).value = p
                live_allocs.add(p)
                return CLS_OK
            if oper == CLS_FREE:
                if ptr:
                    if ptr in live_allocs:
                        live_allocs.remove(ptr)
                    LIBC.free(ptr)
                return CLS_OK
            if oper == CLS_GET_PARAMSTR:
                b = (params + b"\x00")[: max(0, n)]
                if b:
                    ctypes.memmove(ptr, b, len(b))
                return CLS_OK
            if oper == CLS_SET_PARAMSTR:
                if ptr:
                    info[oper] = ctypes.string_at(ptr)
                return CLS_OK
            if oper in (CLS_ID, CLS_VERSION, CLS_DESC, CLS_HELP):
                if ptr:
                    info[oper] = ctypes.string_at(ptr)
                return CLS_OK
            if oper in (
                CLS_THREADS,
                CLS_MEMORY,
                CLS_DECOMPRESSION_MEMORY,
                CLS_DECOMPRESSOR_VERSION,
                CLS_BLOCK,
                CLS_EXPAND_DATA,
                CLS_THREAD_SAFE,
                CLS_STREAM_MODE,
            ):
                info[oper] = n
                return CLS_OK
            if oper in (CLS_PARTIAL_READ, CLS_FULL_READ):
                if oper == CLS_PARTIAL_READ and partial_not_impl:
                    return CLS_ERROR_NOT_IMPLEMENTED
                if fail_read_at is not None and reads[0] == fail_read_at:
                    reads[0] += 1
                    injected["read"] = True
                    return fail_read_code
                reads[0] += 1
                rem = len(data) - pos[0]
                take = min(rem, max(0, n))
                if oper == CLS_PARTIAL_READ and partial_max is not None:
                    take = min(take, partial_max)
                if take > 0:
                    ctypes.memmove(ptr, data[pos[0]:pos[0] + take], take)
                    pos[0] += take
                return take
            if oper in (CLS_PARTIAL_WRITE, CLS_FULL_WRITE):
                if fail_write_at is not None and writes[0] == fail_write_at:
                    writes[0] += 1
                    injected["write"] = True
                    return fail_write_code
                writes[0] += 1
                if n > 0:
                    if len(out) + n > max_out:
                        return CLS_ERROR_WRITE
                    out.extend(ctypes.string_at(ptr, n))
                return n
            return CLS_ERROR_NOT_IMPLEMENTED

        rc = self.fn(op, CB_TYPE(cb), None)
        return rc, bytes(out), info, injected, len(live_allocs), reads[0], writes[0]


# ------------------------------------------------------------------
# Synthetic positive probe payloads for all 18 kAutoClsOrder plugins
# ------------------------------------------------------------------
def make_probe_fixtures():
    fixtures = {}
    # 1. cso (CISO v1, 2048-byte block, shift 0)
    fixtures["cso"] = b"CISO" + struct.pack("<IQIBBxx", 24, 20480, 2048, 1, 0)
    # 2. minecraftw (MCA 8 KiB header with 2 valid non-overlapping chunks starting at sector 2)
    mca = bytearray(8192)
    struct.pack_into(">I", mca, 0, (2 << 8) | 1)
    struct.pack_into(">I", mca, 4, (3 << 8) | 1)
    fixtures["minecraftw"] = bytes(mca)
    # 3. hatanaka (RINEX 3.04 header line)
    line1 = (
        "     3.04           OBSERVATION DATA    M (MIXED)           "
        "RINEX VERSION / TYPE\n"
    ).encode("ascii")
    fixtures["hatanaka"] = line1 + b" " * 60 + b"END OF HEADER       \n"
    # 4. pco (.npy v1.0 header)
    hdr = b"{'descr': '<f4', 'fortran_order': False, 'shape': (1000,), }"
    pad = (16 - ((10 + len(hdr) + 1) % 16)) % 16
    hdr_padded = hdr + b" " * pad + b"\n"
    fixtures["pco"] = b"\x93NUMPY\x01\x00" + struct.pack("<H", len(hdr_padded)) + hdr_padded
    # 5. ecm (CD sync12 + 3 bytes + mode 1)
    fixtures["ecm"] = b"\x00" + b"\xff" * 10 + b"\x00\x00\x02\x00\x01" + b"\x00" * 16
    # 6. pcap (classic LE PCAP global header)
    fixtures["pcap"] = struct.pack("<IHHiIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1)
    # 7. dds (128-byte DXT1 DDS header)
    dds = bytearray(128)
    dds[0:4] = b"DDS "
    struct.pack_into("<IIIIIII", dds, 4, 124, 0x1007, 64, 64, 0, 0, 1)
    struct.pack_into("<II4s", dds, 76, 32, 0x4, b"DXT1")
    struct.pack_into("<I", dds, 108, 0x1000)
    fixtures["dds"] = bytes(dds)
    # 8. ktx2 (48-byte KTX2 header with ZSTD supercompression = 2)
    ktx = bytearray(48)
    ktx[0:12] = b"\xABKTX 20\xBB\r\n\x1A\n"
    struct.pack_into("<I", ktx, 44, 2)
    fixtures["ktx2"] = bytes(ktx)
    # 9. mesh (minimal valid GLB v2 header + JSON chunk)
    glb_json = b'{"asset":{"version":"2.0"}} '
    fixtures["mesh"] = (
        b"glTF" + struct.pack("<II", 2, 12 + 8 + len(glb_json))
        + struct.pack("<I", len(glb_json)) + b"JSON" + glb_json
    )
    # 10. wwise (BKHD bank header)
    fixtures["wwise"] = b"BKHD" + struct.pack("<II", 16, 134) + b"\x00" * 16
    # 11. wavpack (RIFF WAVE header)
    fixtures["wavpack"] = b"RIFF" + struct.pack("<I", 1024) + b"WAVEfmt " + b"\x00" * 16
    # 12. brunsli (JPEG SOI + APP0)
    fixtures["brunsli"] = b"\xFF\xD8\xFF\xE0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00"
    # 13. ppa (PNG signature)
    fixtures["ppa"] = b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR" + b"\x00" * 16
    # 14. paia (GIF89a header)
    fixtures["paia"] = b"GIF89a" + struct.pack("<HHBBB", 16, 16, 0x80, 0, 0)
    # 15. raw16 (binary PGM P5 16-bit header)
    fixtures["raw16"] = b"P5\n16 16\n65535\n" + b"\x00" * 512
    # 16. packpnm (BMP header: 54 + 64 bytes, DIB=40)
    bmp = bytearray(54)
    bmp[0:2] = b"BM"
    struct.pack_into("<IHHI", bmp, 2, 118, 0, 0, 54)
    struct.pack_into("<I", bmp, 14, 40)
    fixtures["packpnm"] = bytes(bmp)
    # 17. precomp2 (PDF header)
    fixtures["precomp2"] = b"%PDF-1.7\n%\xe2\xe3\xcf\xd3\n"
    # 18. nest (PNG signature)
    fixtures["nest"] = b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR" + b"\x00" * 16
    return fixtures


def sample_payloads():
    text = (
        b"FreeArc-c CLS ABI & hardening test payload! 0123456789abcdef\n" * 64
    )
    return text


def pick_indices(length, count=17):
    if length <= 0:
        return []
    if length <= count:
        return list(range(length))
    return sorted({int(i * (length - 1) / (count - 1)) for i in range(count)})


def run_glza_ext_regression(cls_lin):
    """Guard Lot B use_parallel_subst fix (glza:x and glza:x:r=16 SIGSEGV)."""
    h = PluginHandle(os.path.join(cls_lin, "cls-glza.so"))
    base = b"FreeArc GLZA extreme regression block " + bytes(range(65, 91)) + b"\n"
    rng = random.Random(12345)
    words = (b"alpha ", b"beta ", b"gamma ", b"delta ")
    payload = b"".join(
        base + f"{i:06d} ".encode() + rng.choice(words) for i in range(13500)
    )[:1_000_000]  # 1,000,000 bytes (SIGSEGV -11 before Lot B fix)
    for params in (b"x", b"x:r=16"):
        rc, comp, _, _, live, _, _ = h.call(CLS_COMPRESS, payload, params)
        assert rc == 0 and len(comp) > 0, f"glza {params}: compress rc={rc}"
        assert live == 0, f"glza {params}: leaked {live} CLS_MALLOC blocks"
        rc, dec, _, _, live, _, _ = h.call(CLS_DECOMPRESS, comp, params)
        assert rc == 0 and dec == payload, f"glza {params}: roundtrip mismatch rc={rc}"
        assert live == 0, f"glza {params}: decompress leaked {live} CLS_MALLOC blocks"


def run_valgrind_optional(cls_lin):
    if not shutil.which("valgrind"):
        print("SKIP: valgrind not installed")
        return
    print("Running optional Valgrind leak checks on glza/lizard/lzham...")
    src = r"""
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cls.h"
typedef struct { const uint8_t *in; size_t ilen, ipos; uint8_t *out; size_t olen, ocap; const char *prm; } St;
static int __cdecl cb(void *inst, int op, void *ptr, int n) {
  St *s = (St*)inst;
  if (op == CLS_GET_PARAMSTR) { if (n > 0) { snprintf((char*)ptr, n, "%s", s->prm); } return 0; }
  if (op == CLS_MALLOC) { *(void**)ptr = malloc((size_t)(n > 0 ? n : 1)); return *(void**)ptr ? 0 : -3; }
  if (op == CLS_FREE) { free(ptr); return 0; }
  if (op == CLS_FULL_READ || op == CLS_PARTIAL_READ) {
    size_t rem = s->ilen - s->ipos, k = (size_t)n < rem ? (size_t)n : rem;
    if (k) { memcpy(ptr, s->in + s->ipos, k); s->ipos += k; }
    return (int)k;
  }
  if (op == CLS_FULL_WRITE || op == CLS_PARTIAL_WRITE) {
    if (s->olen + (size_t)n > s->ocap) {
      size_t nc = (s->olen + (size_t)n) * 2 + 4096;
      uint8_t *p = realloc(s->out, nc); if (!p) return -5; s->out = p; s->ocap = nc;
    }
    if (n > 0) { memcpy(s->out + s->olen, ptr, (size_t)n); s->olen += (size_t)n; }
    return n;
  }
  return 0;
}
int main(int argc, char **argv) {
  void *dl = dlopen(argv[1], RTLD_NOW); if (!dl) return 2;
  CLS_MAIN *fn = (CLS_MAIN*)dlsym(dl, "ClsMain"); if (!fn) return 3;
  const char *prm = argc > 2 ? argv[2] : "";
  size_t len = 131072;
  uint8_t *raw = malloc(len);
  for (size_t i = 0; i < len; i++) raw[i] = (uint8_t)("FreeArcValgrind!"[i & 15] ^ (i >> 9));
  St c = { raw, len, 0, NULL, 0, 0, prm };
  if (fn(CLS_INIT, cb, &c) != 0) return 4;
  if (fn(CLS_COMPRESS, cb, &c) != 0) return 5;
  St d = { c.out, c.olen, 0, NULL, 0, 0, prm };
  if (fn(CLS_DECOMPRESS, cb, &d) != 0) return 6;
  int ok = (d.olen == len && memcmp(d.out, raw, len) == 0);
  fn(CLS_DONE, cb, &c);
  free(raw); free(c.out); free(d.out);
  /* Intentionally skip dlclose so Valgrind symbolizes plugin frames if any leak. */
  return ok ? 0 : 7;
}
"""
    with tempfile.TemporaryDirectory() as td:
        cpath = os.path.join(td, "vg_drv.c")
        exe = os.path.join(td, "vg_drv")
        with open(cpath, "w") as f:
            f.write(src)
        root = os.path.dirname(os.path.dirname(os.path.dirname(cls_lin)))
        subprocess.check_call(
            ["gcc", "-O2", f"-I{root}/src/Compression/_CLS", cpath, "-ldl", "-o", exe]
        )
        for name, prm in (("glza", "x:r=16"), ("lizard", ""), ("lzham", "")):
            so = os.path.join(cls_lin, f"cls-{name}.so")
            subprocess.check_call([
                "valgrind", "--fair-sched=yes", "--leak-check=full",
                "--show-leak-kinds=definite", "--errors-for-leak-kinds=definite",
                "--error-exitcode=1", "-q", exe, so, prm,
            ])
            print(f"  PASS Valgrind: cls-{name}.so ({prm or 'default'})")


def main():
    t0 = time.monotonic()
    root = os.environ.get(
        "CLS_ROOT", os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    )
    cls_lin = os.path.join(root, "cls", "build", "linux")
    cls_win = os.path.join(root, "cls", "build", "win64")
    cls_arm = os.path.join(root, "cls", "build", "linux-arm64")

    sos = sorted(
        f for f in os.listdir(cls_lin) if f.startswith("cls-") and f.endswith(".so")
    )
    assert len(sos) >= 45, f"Expected >=45 Linux CLS plugins, found {len(sos)}"
    names = [f[4:-3] for f in sos]
    print(f"[test_cls_abi] Checking {len(names)} plugins under {root}")

    # 1. Static binary hardening & export checks + freearc_cls.rs parity
    for fn in sos:
        elf_check_so(os.path.join(cls_lin, fn))
    arm_count = 0
    if os.path.isdir(cls_arm):
        arm_sos = sorted(
            f for f in os.listdir(cls_arm) if f.startswith("cls-") and f.endswith(".so")
        )
        assert len(arm_sos) >= 45, f"Expected >=45 ARM64 plugins, found {len(arm_sos)}"
        for fn in arm_sos:
            elf_check_so(os.path.join(cls_arm, fn))
        arm_count = len(arm_sos)
    win_count = 0
    if os.path.isdir(cls_win):
        win_dlls = sorted(
            f for f in os.listdir(cls_win) if f.startswith("cls-") and f.endswith(".dll")
        )
        assert len(win_dlls) >= 45, f"Expected >=45 Win64 DLLs, found {len(win_dlls)}"
        for fn in win_dlls:
            pe_check_dll(os.path.join(cls_win, fn))
        win_count = len(win_dlls)

    canon_rs = os.path.join(root, "src", "Compression", "_CLS", "freearc_cls.rs")
    with open(canon_rs, "rb") as f:
        canon_bytes = f.read()
    for rust_plug in ("orz", "paqi", "pco", "precomp2"):
        copy_rs = os.path.join(root, "cls", f"cls-{rust_plug}", "src", "freearc_cls.rs")
        with open(copy_rs, "rb") as f:
            assert f.read() == canon_bytes, f"freearc_cls.rs drifted in {copy_rs}"
    print(
        f"  [1/6] Hardening & exports OK (linux={len(sos)}, arm64={arm_count}, "
        f"win64 PE 0x0160={win_count}, freearc_cls.rs=4/4 identical)"
    )

    # 2. ABI lifecycle, determinism, empty/text roundtrip, and alloc balance
    text = sample_payloads()
    rng = random.Random(42)
    rand_buf = rng.randbytes(4096)
    handles = {}
    valid_comp = {}
    for name in names:
        h = PluginHandle(os.path.join(cls_lin, f"cls-{name}.so"))
        handles[name] = h
        rc, _, info, _, live, _, _ = h.call(CLS_INIT)
        assert rc == CLS_OK, f"{name}: CLS_INIT returned {rc}"
        assert live == 0, f"{name}: CLS_INIT leaked {live} allocs"
        assert info.get(CLS_ID), f"{name}: empty CLS_ID"
        assert info.get(CLS_VERSION), f"{name}: empty CLS_VERSION"
        assert info.get(CLS_DESC), f"{name}: empty CLS_DESC"
        assert info.get(CLS_HELP), f"{name}: empty CLS_HELP"

        rc, _, _, _, _, _, _ = h.call(
            CLS_INIT,
            override={CLS_THREAD_SAFE: -2, CLS_STREAM_MODE: -2, CLS_DESC: -2, CLS_HELP: -2},
        )
        assert rc == CLS_OK, f"{name}: CLS_INIT failed when TS/SM/DESC/HELP return -2 ({rc})"

        rc, _, info, _, live, _, _ = h.call(CLS_PREPARE_METHOD)
        assert rc == CLS_OK, f"{name}: default CLS_PREPARE_METHOD returned {rc}"
        assert live == 0, f"{name}: PREPARE_METHOD leaked {live} allocs"
        if CLS_MEMORY in info:
            assert info[CLS_MEMORY] < 2147483647, (
                f"{name}: CLS_MEMORY overflowed ({info[CLS_MEMORY]})"
            )

        rc, _, _, _, _, _, _ = h.call(999)
        assert rc == CLS_ERROR_NOT_IMPLEMENTED, f"{name}: unknown opcode returned {rc}"
        assert h.call(CLS_FLUSH)[0] == CLS_OK, f"{name}: CLS_FLUSH failed"

        # Empty round-trip
        rc, ec, _, _, live, _, _ = h.call(CLS_COMPRESS, b"")
        assert rc == CLS_OK, f"{name}: empty compress failed ({rc})"
        assert live == 0, f"{name}: empty compress leaked {live}"
        rc, ed, _, _, live, _, _ = h.call(CLS_DECOMPRESS, ec)
        assert rc == CLS_OK and ed == b"", f"{name}: empty roundtrip failed ({rc})"
        assert live == 0, f"{name}: empty decompress leaked {live}"

        # Deterministic 4 KiB text round-trip
        rc1, c1, _, _, live, _, _ = h.call(CLS_COMPRESS, text)
        assert rc1 == CLS_OK, f"{name}: text compress #1 failed ({rc1})"
        assert live == 0, f"{name}: text compress #1 leaked {live}"
        rc2, c2, _, _, live, _, _ = h.call(CLS_COMPRESS, text)
        assert rc2 == CLS_OK and c1 == c2, f"{name}: non-deterministic compress!"
        assert live == 0, f"{name}: text compress #2 leaked {live}"
        rc, d1, _, _, live, _, _ = h.call(CLS_DECOMPRESS, c1)
        assert rc == CLS_OK and d1 == text, f"{name}: text roundtrip failed ({rc})"
        assert live == 0, f"{name}: text decompress leaked {live}"
        valid_comp[name] = c1
    print(f"  [2/6] ABI lifecycle, determinism & alloc balance OK ({len(names)}/{len(names)})")

    # 3. Exact -9 read error propagation & write error failure propagation
    # Use a larger stream for mid-read checks (call index 2) when needed.
    big_text = text * 32  # 128 KiB so streaming codecs perform multiple reads
    read_checks = 0
    write_checks = 0
    write_err_notes = []
    for name in names:
        h = handles[name]
        rc, big_c, _, _, _, _, _ = h.call(CLS_COMPRESS, big_text)
        assert rc == CLS_OK, f"{name}: 128 KiB compress failed ({rc})"
        for op, buf in ((CLS_COMPRESS, big_text), (CLS_DECOMPRESS, big_c)):
            for idx in (0, 2):
                rc, _, _, inj, live, _, _ = h.call(
                    op, buf, fail_read_at=idx,
                    fail_read_code=CLS_ERROR_NO_MORE_DATA_REQUIRED,
                )
                assert live == 0, f"{name}: op={op} -9@{idx} leaked {live}"
                if inj["read"]:
                    assert rc == CLS_ERROR_NO_MORE_DATA_REQUIRED, (
                        f"{name}: op={op} read@{idx} swallowed -9 (got {rc})"
                    )
                    read_checks += 1
            for idx in (0,):
                rc, _, _, inj, live, _, _ = h.call(
                    op, buf, fail_write_at=idx, fail_write_code=CLS_ERROR_WRITE
                )
                assert live == 0, f"{name}: op={op} write_err@{idx} leaked {live}"
                if inj["write"]:
                    assert rc < 0, (
                        f"{name}: op={op} write@{idx} ignored write failure (got {rc})"
                    )
                    if rc != CLS_ERROR_WRITE:
                        write_err_notes.append(f"{name}:op{op}->{rc}")
                    write_checks += 1
    note_str = f", non-verbatim write codes={write_err_notes}" if write_err_notes else ""
    print(
        f"  [3/6] Error propagation OK ({read_checks} exact -9 read checks, "
        f"{write_checks} write-fail checks{note_str})"
    )

    # 4. Probe matrix (all 18 auto-cls + 33 non-probe)
    fixtures = make_probe_fixtures()
    assert set(fixtures.keys()) == set(AUTO_CLS_ORDER)
    auto_set = set(AUTO_CLS_ORDER)
    for name in names:
        h = handles[name]
        if name not in auto_set:
            rc, _, _, _, live, _, _ = h.call(CLS_PROBE, text)
            assert rc == CLS_ERROR_NOT_IMPLEMENTED, (
                f"{name}: non-auto-cls plugin returned {rc} on CLS_PROBE"
            )
            assert live == 0
            continue
        for label, buf in (("empty", b""), ("text", text), ("rand", rand_buf)):
            rc, _, _, _, live, _, _ = h.call(CLS_PROBE, buf)
            assert rc == 0, f"{name}: probe({label}) expected 0, got {rc}"
            assert live == 0
        pos_buf = fixtures[name]
        rc, _, _, _, live, _, _ = h.call(CLS_PROBE, pos_buf)
        assert rc >= 80, f"{name}: probe(positive) expected >=80, got {rc}"
        assert live == 0
        # Read-fail -9 propagation on CLS_PROBE
        rc, _, _, inj, live, _, _ = h.call(
            CLS_PROBE, pos_buf, fail_read_at=0,
            fail_read_code=CLS_ERROR_NO_MORE_DATA_REQUIRED,
        )
        assert inj["read"] and rc == CLS_ERROR_NO_MORE_DATA_REQUIRED, (
            f"{name}: probe(-9@0) expected -9, got {rc} (inj={inj['read']})"
        )
        assert live == 0
        # Partial-read -> -2 fallback (explicit P2-02 guard for pco & friends)
        rc, _, _, _, live, _, _ = h.call(CLS_PROBE, pos_buf, partial_not_impl=True)
        assert rc >= 80, f"{name}: probe(partial_read=-2) expected >=80, got {rc}"
        assert live == 0
    # Short-read tolerance on pco specifically (when optional Rust plugin built)
    if "pco" in handles:
        rc = handles["pco"].call(CLS_PROBE, fixtures["pco"], partial_max=7)[0]
        assert rc >= 80, f"pco: probe(partial_max=7) expected >=80, got {rc}"
    print(f"  [4/6] Probe matrix OK ({sum(1 for n in names if n in auto_set)} auto-cls pos/neg/-9/fallback, {sum(1 for n in names if n not in auto_set)} return -2)")

    # 5. Malformed input, truncation, bit-flip, trailing garbage, strict opts & anti-OOM
    strict_bad_opts = [
        ("lz4", b"b=0"),
        ("lz4", b"b=123"),
        ("lz4", b"b=2m"),
        ("lz4", b"b=5m"),
        ("lz4", b"b=64kgarbage"),
        ("decalpha", b"zzz=1"),
        ("xtool", b"oodle"),
    ]
    for name, bad in strict_bad_opts:
        rc = handles[name].call(CLS_PREPARE_METHOD, b"", bad)[0]
        assert rc == CLS_ERROR_INVALID_COMPRESSOR, (
            f"{name}: bad option {bad!r} returned {rc}, expected -7"
        )

    trunc_total = 0
    trail_total = 0
    flip_total = 0
    flip_silent = []
    for name in names:
        h = handles[name]
        c = valid_comp[name]
        # Truncations (up to 17 distinct offsets in 0..len-1)
        if name not in NO_TRUNC_REJECT and len(c) > 0:
            for L in pick_indices(len(c), 17):
                rc, _, _, _, live, _, _ = h.call(CLS_DECOMPRESS, c[:L])
                assert rc < 0, f"{name}: accepted truncation at {L}/{len(c)} (rc={rc})"
                assert live == 0, f"{name}: truncation leaked {live}"
                trunc_total += 1
        # Trailing garbage
        if name not in NO_TRAIL_REJECT:
            for tail in (b"\x42", b"\x00" * 16):
                rc, _, _, _, live, _, _ = h.call(CLS_DECOMPRESS, c + tail)
                assert rc < 0, f"{name}: accepted trailing {len(tail)}B (rc={rc})"
                assert live == 0, f"{name}: trailing check leaked {live}"
                trail_total += 1
        # Single-byte flips (up to 17 positions)
        if len(c) > 0:
            silent_here = False
            for pos in pick_indices(len(c), 17):
                mut = bytearray(c)
                mut[pos] ^= 0x55
                rc, dec, _, _, live, _, _ = h.call(CLS_DECOMPRESS, bytes(mut))
                assert live == 0, f"{name}: flip@{pos} leaked {live}"
                if rc == 0 and dec != text:
                    silent_here = True
                    if name not in PAYLOAD_FLIP_UNPROTECTED:
                        raise AssertionError(
                            f"{name}: unexpected silent corruption on flip@{pos}/{len(c)}"
                        )
                flip_total += 1
            if silent_here:
                flip_silent.append(name)

    # Anti-OOM forged 0xFFFFFFFF raw-length header checks on key framed containers
    forged_cases = [
        ("base64", b"B641" + struct.pack("<II", 0xFFFFFFFF, 4) + b"abcd"),
        ("bitshuffle", b"BSH1" + struct.pack("<BIII", 1, 0xFFFFFFFF, 4, 0) + b"abcd"),
        ("orz", b"ORZ1\x01\x00\x00\x00" + struct.pack("<I", zlib.crc32(b"ORZ1\x01\x00\x00\x00") & 0xFFFFFFFF)
                + struct.pack("<B3sIIII", 1, b"\x00\x00\x00", 0xFFFFFFFF, 4, 0, zlib.crc32(b"abcd") & 0xFFFFFFFF)
                + b"abcd"),
    ]
    for name, payload in forged_cases:
        if name not in handles:
            continue
        rc, _, _, _, live, _, _ = handles[name].call(CLS_DECOMPRESS, payload)
        assert rc < 0, f"{name}: forged 0xFFFFFFFF header returned {rc}"
        assert live == 0, f"{name}: forged header leaked {live}"

    # Final CLS_DONE check on all 51
    for name in names:
        assert handles[name].call(CLS_DONE)[0] == CLS_OK, f"{name}: CLS_DONE failed"

    print(
        f"  [5/6] Malformed matrix OK ({trunc_total} trunc, {trail_total} trail, "
        f"{flip_total} flips, {len(strict_bad_opts)} strict opts, "
        f"{len(forged_cases)} anti-OOM; outer-CRC-guarded flip-silent={len(flip_silent)})"
    )

    # 6. Lot B glza:x 1 MiB + Lot CLS-1/2 regression gates + optional Valgrind
    run_glza_ext_regression(cls_lin)

    # P1-10: NULL callback in CLS_INIT must return < 0 (no SIGSEGV) in subprocess
    null_cb_code = (
        "import ctypes, sys\n"
        "lib = ctypes.CDLL(sys.argv[1])\n"
        "CB = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_void_p, ctypes.c_int, ctypes.c_void_p, ctypes.c_int)\n"
        "lib.ClsMain.argtypes = [ctypes.c_int, CB, ctypes.c_void_p]\n"
        "lib.ClsMain.restype = ctypes.c_int\n"
        "sys.exit(0 if lib.ClsMain(1, CB(0), None) < 0 else 2)\n"
    )
    for name in names:
        r_nc = subprocess.run([sys.executable, "-c", null_cb_code, os.path.join(cls_lin, f"cls-{name}.so")])
        assert r_nc.returncode == 0, f"{name}: CLS_INIT(NULL, NULL) crashed or returned >= 0 (rc={r_nc.returncode})"

    # P1-03/P1-04 + CLS-P1-13: PARTIAL_READ=-2 fallback round-trip
    pr_sample = b"The quick brown fox jumps over the lazy dog. " * 200
    for name in ("decalpha", "tovyct", "wlz4", "misa77", "dispack", "zxc", "orz", "paqi", "pco"):
        if name not in handles:
            continue
        h = handles[name]
        rc_c, comp, _, _, _, _, _ = h.call(CLS_COMPRESS, pr_sample, partial_not_impl=True)
        assert rc_c == CLS_OK, f"{name}: compress with PARTIAL_READ=-2 failed ({rc_c})"
        rc_d, dec, _, _, _, _, _ = h.call(CLS_DECOMPRESS, comp, partial_not_impl=True)
        assert rc_d == CLS_OK and dec == pr_sample, f"{name}: decompress with PARTIAL_READ=-2 failed ({rc_d})"

    # P1-05: Rust orz/paqi/pco truncated input must return -8 (BadCompressedData), not -4
    for name in ("orz", "paqi", "pco"):
        if name not in handles:
            continue
        h = handles[name]
        rc_c, comp, _, _, _, _, _ = h.call(CLS_COMPRESS, pr_sample)
        assert rc_c == CLS_OK and len(comp) > 10
        for cut in (3, len(comp) // 2, len(comp) - 1):
            rc_d, _, _, _, _, _, _ = h.call(CLS_DECOMPRESS, comp[:cut])
            assert rc_d == -8, f"{name}: trunc({cut}) returned {rc_d}, expected -8"

    # P1-09: verify=0 must still reject tampered RAW payload with -8
    raw_incomp = os.urandom(4096)
    for name in ("balz", "minecraftw", "mcm", "lz6", "hatanaka", "tovyct", "orz", "paqi", "pco", "rz", "sqx"):
        if name not in handles:
            continue
        h = handles[name]
        rc_c, comp, _, _, _, _, _ = h.call(CLS_COMPRESS, raw_incomp, params=b"verify=0")
        assert rc_c == CLS_OK and len(comp) > 4096, f"{name}: verify=0 raw compress rc={rc_c}"
        mut = bytearray(comp)
        mut[len(mut) // 2] ^= 0xFF
        rc_d, _, _, _, _, _, _ = h.call(CLS_DECOMPRESS, bytes(mut), params=b"verify=0")
        assert rc_d == -8, f"{name}: verify=0 tampered raw returned {rc_d}, expected -8"

    # P1-06: cls-pcap literal coalescing (< 0.1% expansion on random & newline text)
    if "pcap" in handles:
        hp = handles["pcap"]
        for label, sample in (("rand256k", os.urandom(256 * 1024)), ("nl64k", b"hello\n" * 11000)):
            rc_c, comp, _, _, _, _, _ = hp.call(CLS_COMPRESS, sample)
            assert rc_c == CLS_OK
            assert len(comp) <= len(sample) + len(sample) // 1000 + 64, (
                f"pcap: {label} expanded too much ({len(sample)} -> {len(comp)})"
            )
            rc_d, dec, _, _, _, _, _ = hp.call(CLS_DECOMPRESS, comp)
            assert rc_d == CLS_OK and dec == sample

    # P2-04: cls-lz6 rejects b>maxout at PREPARE
    if "lz6" in handles:
        rc_lz6, _, _, _, _, _, _ = handles["lz6"].call(CLS_PREPARE_METHOD, params=b"b=64m:maxout=1m")
        assert rc_lz6 == CLS_ERROR_INVALID_COMPRESSOR, f"lz6: b>maxout returned {rc_lz6}, expected -7"

    # P2-13: balrogg EXPAND_DATA=1 and bsc DMEM < CMEM
    if "balrogg" in handles:
        rc_b, _, b_info, _, _, _, _ = handles["balrogg"].call(CLS_PREPARE_METHOD)
        assert rc_b == CLS_OK and b_info.get(CLS_EXPAND_DATA) == 1, f"balrogg EXPAND_DATA={b_info.get(CLS_EXPAND_DATA)}"
    if "bsc" in handles:
        rc_s, _, s_info, _, _, _, _ = handles["bsc"].call(CLS_PREPARE_METHOD)
        assert rc_s == CLS_OK and 0 < s_info.get(CLS_DECOMPRESSION_MEMORY, 0) < s_info.get(CLS_MEMORY, 0), f"bsc mem info={s_info}"

    # Lot CLS-A regression gates
    if "lzo" in handles:
        hl = handles["lzo"]
        for lbl, sample in (("comp_mb", b"A" * 150000), ("raw_mb", os.urandom(200000))):
            rc_c, comp, _, _, _, _, _ = hl.call(CLS_COMPRESS, sample, params=b"b=64k")
            assert rc_c == CLS_OK, f"lzo {lbl} compress rc={rc_c}"
            rc_d, dec, _, _, _, _, _ = hl.call(CLS_DECOMPRESS, comp, params=b"b=64k")
            assert rc_d == CLS_OK and dec == sample, f"lzo {lbl} decompress rc={rc_d}"
    if "uharc" in handles:
        hu = handles["uharc"]
        for lbl, sample, params in (
            ("text_mw", b"The quick brown fox jumps over the lazy dog.\n" * 60, b"m=mw"),
            ("uni_md1", b"Z" * 16384, b"m=lz78:md=1"),
            ("rand_md4", os.urandom(32768), b"m=mw:md=4"),
            ("big_md32", (b"UHARC LZ78 0.6 codec roundtrip test line 0123456789!\n" * 6000), b"m=mw:md=32"),
        ):
            rc_c, comp, _, _, _, _, _ = hu.call(CLS_COMPRESS, sample, params=params)
            assert rc_c == CLS_OK, f"uharc {lbl} compress rc={rc_c}"
            rc_d, dec, _, _, _, _, _ = hu.call(CLS_DECOMPRESS, comp, params=params)
            assert rc_d == CLS_OK and dec == sample, f"uharc {lbl} decompress rc={rc_d}"
    if "minecraftw" in handles:
        rc_m, _, _, _, _, _, _ = handles["minecraftw"].call(CLS_PREPARE_METHOD, params=b"b=4m:maxout=1m")
        assert rc_m == CLS_ERROR_INVALID_COMPRESSOR, f"minecraftw b>maxout returned {rc_m}, expected -7"
    if "bsc" in handles:
        for bad in (b"m=7", b"m=8", b"st7", b"st8"):
            rc_b, _, _, _, _, _, _ = handles["bsc"].call(CLS_PREPARE_METHOD, params=bad)
            assert rc_b == CLS_ERROR_INVALID_COMPRESSOR, f"bsc {bad!r} returned {rc_b}, expected -7"
    if "zpaq" in handles:
        hz = handles["zpaq"]
        for bad in (b"x=x1.13", b"x=x4.13"):
            rc_z, _, _, _, _, _, _ = hz.call(CLS_PREPARE_METHOD, params=bad)
            assert rc_z == CLS_ERROR_INVALID_COMPRESSOR, f"zpaq {bad!r} returned {rc_z}, expected -7"
        z_sample = b"hello zpaq custom method test 0123456789\n" * 40
        for okp in (b"x=1.13", b"x=x4.3ci1"):
            rc_c, comp, _, _, _, _, _ = hz.call(CLS_COMPRESS, z_sample, params=okp)
            assert rc_c == CLS_OK, f"zpaq {okp!r} compress rc={rc_c}"
            rc_d, dec, _, _, _, _, _ = hz.call(CLS_DECOMPRESS, comp, params=okp)
            assert rc_d == CLS_OK and dec == z_sample, f"zpaq {okp!r} decompress rc={rc_d}"
    if "balz" in handles:
        rc_bz, _, _, _, _, _, _ = handles["balz"].call(CLS_PREPARE_METHOD, params=b"b=4m:maxout=1m")
        assert rc_bz == CLS_ERROR_INVALID_COMPRESSOR, f"balz b>maxout returned {rc_bz}, expected -7"
    if "lz4" in handles:
        rc_l4, _, l4_info, _, _, _, _ = handles["lz4"].call(CLS_PREPARE_METHOD)
        assert rc_l4 == CLS_OK and l4_info.get(CLS_BLOCK) == 4 * 1024 * 1024, f"lz4 CLS_BLOCK={l4_info.get(CLS_BLOCK)}"

    if os.environ.get("RUN_VALGRIND") == "1":
        run_valgrind_optional(cls_lin)
    elapsed = time.monotonic() - t0
    print(f"  [6/6] glza:x 1 MiB + CLS-1/2 regression gates OK (total {elapsed:.2f}s)")
    print(f"[test_cls_abi] ALL PASS ({len(names)} plugins)")


if __name__ == "__main__":
    main()
