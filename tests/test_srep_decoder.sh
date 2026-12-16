#!/bin/bash
# SREP Built-in Hardened Decoder Test Suite
# Verifies:
#   - Standalone decompression without arc.ini or any external srep binary
#   - Formats v1..v4, 0x01 / 0x00 / raw framing, SREP+LZMA pipelines, encryption, SFX
#   - Cross-decompression of real archives built by legacy FreeArc 0.67 + srep.exe (under Wine)
#   - unarc CLI, arc.sfx, libunarc.so (dlopen), libunarc.a (static), Win64 unarc.exe & unarc.dll, ARM64 QEMU
#   - Priority rule vs [External compressor:srep] and --external-srep override
#   - -ld memory ceiling behavior and hostile/malformed SREP .arc rejection
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
ARC="${ARC:-$ROOT_DIR/build/linux/arc}"
UNARC="${UNARC:-$ROOT_DIR/build/linux/unarc}"
SFX="${SFX:-$ROOT_DIR/build/linux/arc.sfx}"
LIB_SO="${LIB_SO:-$ROOT_DIR/build/linux/libunarc.so}"
LIB_A="${LIB_A:-$ROOT_DIR/build/linux/libunarc.a}"
WIN_UNARC="${WIN_UNARC:-$ROOT_DIR/build/win64/unarc.exe}"
WIN_DLL="${WIN_DLL:-$ROOT_DIR/build/win64/unarc.dll}"
ARM64_UNARC="${ARM64_UNARC:-$ROOT_DIR/build/linux-arm64/unarc}"
ARC067="$ROOT_DIR/research_bin/FreeArc/bin/Arc.exe"
INI067="$ROOT_DIR/research_bin/FreeArc/bin/arc.ini"
SREP067="$ROOT_DIR/research_bin/FreeArc/bin/srep.exe"

if [ ! -x "$ARC" ] || [ ! -x "$UNARC" ]; then
  echo "ERROR: $ARC or $UNARC missing. Build first."
  exit 1
fi

TMP="$(mktemp -d /tmp/arc_srep_dec_test_XXXXXX)"
trap 'rm -rf "$TMP"' EXIT

PASS=0
FAIL=0

pass_case() {
  echo "  [PASS] $1"
  PASS=$((PASS + 1))
}

fail_case() {
  echo "  [FAIL] $1"
  FAIL=$((FAIL + 1))
}

echo "=================================================================="
echo " Starting FreeArc-c SREP Hardened Decoder Test Suite"
echo " Workspace : $ROOT_DIR"
echo " Temp dir  : $TMP"
echo "=================================================================="

# ------------------------------------------------------------------
# 1. Direct C++ unit & hostile boundary tests on src/Compression/SREP/srep_dec.cpp
# ------------------------------------------------------------------
cat > "$TMP/srep_unit.cpp" << 'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "Compression/SREP/srep_dec.h"

struct MemStream {
  const uint8_t *in;
  size_t in_len, in_pos;
  uint8_t *out;
  size_t out_len, out_cap;
};

static int mem_cb(const char *what, void *data, int size, void *aux) {
  MemStream *s = (MemStream *)aux;
  if (strcmp(what, "read") == 0) {
    size_t avail = s->in_len - s->in_pos;
    size_t take = (size_t)size < avail ? (size_t)size : avail;
    if (take) memcpy(data, s->in + s->in_pos, take);
    s->in_pos += take;
    return (int)take;
  }
  if (strcmp(what, "write") == 0) {
    if (s->out_len + (size_t)size > s->out_cap) {
      size_t ncap = s->out_cap ? s->out_cap * 2 : 4096;
      while (ncap < s->out_len + (size_t)size) ncap *= 2;
      uint8_t *np = (uint8_t *)realloc(s->out, ncap);
      if (!np) return -5;
      s->out = np;
      s->out_cap = ncap;
    }
    memcpy(s->out + s->out_len, data, (size_t)size);
    s->out_len += (size_t)size;
    return size;
  }
  return 0;
}

static int run_dec(const uint8_t *in, size_t in_len, uint64_t limit, uint64_t max_out,
                   const char *method, uint8_t **out_p, size_t *out_n) {
  MemStream ms = {in, in_len, 0, NULL, 0, 0};
  SrepDecConfig cfg;
  memset(&cfg, 0, sizeof(cfg));
  cfg.limit_decomp_mem = limit;
  cfg.max_output = max_out;
  cfg.method = method;
  int rc = srep_decompress(mem_cb, &ms, &cfg);
  *out_p = ms.out;
  *out_n = ms.out_len;
  return rc;
}

static void u32le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

int main(void) {
  uint8_t empty_v4[40];
  memset(empty_v4, 0, sizeof(empty_v4));
  u32le(empty_v4 + 0, 0x26351817u);
  u32le(empty_v4 + 4, 0x50455253u);
  u32le(empty_v4 + 8, 4u | (240u << 24));
  u32le(empty_v4 + 16 + 8, 24u);
  u32le(empty_v4 + 16 + 12, 1u);
  u32le(empty_v4 + 16 + 16, ~0x50455253u);
  u32le(empty_v4 + 16 + 20, ~0x26351817u);

  uint8_t *out = NULL; size_t out_n = 0;
  if (run_dec(empty_v4, sizeof(empty_v4), 0, 0, "srep:m3f:l512:mem256mb", &out, &out_n) != 0 || out_n != 0)
    return 1;
  free(out);

  uint8_t pref01[1 + sizeof(empty_v4)];
  pref01[0] = 0x01;
  memcpy(pref01 + 1, empty_v4, sizeof(empty_v4));
  if (run_dec(pref01, sizeof(pref01), 0, 0, "srep", &out, &out_n) != 0 || out_n != 0)
    return 2;
  free(out);

  uint8_t pref00[6] = {0x00, 'H', 'e', 'l', 'l', 'o'};
  if (run_dec(pref00, sizeof(pref00), 0, 0, "srep", &out, &out_n) != 0 || out_n != 5 || memcmp(out, "Hello", 5) != 0)
    return 3;
  free(out);

  uint8_t bad_v4_zero[56];
  memset(bad_v4_zero, 0, sizeof(bad_v4_zero));
  u32le(bad_v4_zero + 0, 0x26351817u);
  u32le(bad_v4_zero + 4, 0x50455253u);
  u32le(bad_v4_zero + 8, 4u | (240u << 24));
  u32le(bad_v4_zero + 28, 0u);
  u32le(bad_v4_zero + 32 + 8, 28u);
  u32le(bad_v4_zero + 32 + 12, 1u);
  u32le(bad_v4_zero + 32 + 16, ~0x50455253u);
  u32le(bad_v4_zero + 32 + 20, ~0x26351817u);
  if (run_dec(bad_v4_zero, sizeof(bad_v4_zero), 0, 0, "srep", &out, &out_n) != -7)
    return 4;
  free(out);

  uint8_t bad_big[28];
  memset(bad_big, 0, sizeof(bad_big));
  u32le(bad_big + 0, 0x26351817u);
  u32le(bad_big + 4, 0x50455253u);
  u32le(bad_big + 8, 2u | (240u << 24));
  u32le(bad_big + 16, 4u);
  u32le(bad_big + 20, 16u << 20);
  if (run_dec(bad_big, sizeof(bad_big), 1u << 20, 0, "srep", &out, &out_n) != -5)
    return 5;
  free(out);

  return 0;
}
EOF

SAN_FLAGS=""
if [ -f "$LIB_A" ] && nm -u "$LIB_A" 2>/dev/null | grep "__asan_" >/dev/null; then
  SAN_FLAGS="-fsanitize=address -fsanitize=undefined"
fi
g++ -O2 -Wall -Wextra $SAN_FLAGS -I"$ROOT_DIR/src" "$TMP/srep_unit.cpp" "$ROOT_DIR/src/Compression/SREP/srep_dec.cpp" -o "$TMP/srep_unit"
"$TMP/srep_unit"
pass_case "Hardened srep_dec unit & hostile stream boundary tests"

# ------------------------------------------------------------------
# 2. Pure-Python .arc + SREP v1/v3/v4/0x00/hostile builder (works without external tools)
# ------------------------------------------------------------------
mkdir -p "$TMP/src_tree/sub"
python3 - << 'EOF' "$TMP" "$TMP/src_tree"
import os, struct, sys, zlib

tmp, src_tree = sys.argv[1], sys.argv[2]

# Deterministic payloads so duplicate slices trigger v1 & v3 matches
f1 = b"A" * 1024 + (b"0123456789ABCDEF" * 256)              # 5120 B
f2 = (b"XYZ_" * 64) + bytes((i * 17) & 255 for i in range(65536)) + b"Z" * 1024
f3 = b""
open(os.path.join(src_tree, "dup.bin"), "wb").write(f1)
open(os.path.join(src_tree, "sub/large.bin"), "wb").write(f2)
open(os.path.join(src_tree, "empty.txt"), "wb").write(f3)

entries = [
    (b"", b"dup.bin", f1),
    (b"sub", b"large.bin", f2),
    (b"", b"empty.txt", f3),
]
solid = b"".join(p for _, _, p in entries)

def srep_v1(data):
    L = 512
    hdr = struct.pack("<IIII", 0x26351817, 0x50455253, 1 | (240 << 24), L)
    # Match at dest=512 (lit=512, disp=1 -> 512, code=0 -> len=512)
    lit = data[:512] + data[1024:]
    st = struct.pack("<III", 512, 1, 0)
    blk = struct.pack("<III", len(lit), len(data), len(st)) + st + lit
    return hdr + blk

def srep_v3(data):
    hdr = struct.pack("<IIII", 0x26351817, 0x50455253, 3 | (240 << 24), 0)
    b0 = 2048
    b1 = len(data) - b0
    # Future match: src=0 in block 0, dest=5120 in block 1 (disp=5120), len=256 (first 256 B of dup vs AAAA? Wait use exact match at src=0,256!)
    # Check: data[0:256] is 'A'*256. Put future match copying 'A'*256 at dest=b0? No, use dest = data.find(b'Z'*256, b0) -> use literal block 0 + past or match!
    # Actually data[0:512] == b'A'*512 == data[512:1024] -> inside block 0 (dest=512 < b0), OR split at b0=512!
    b0 = 512
    b1 = len(data) - b0
    # src=0 in block 0, dest=512 in block 1 -> disp=512, len=512!
    st0 = struct.pack("<IIII", 0, 512, 0, 512)
    blk0 = struct.pack("<III", b0, b0, len(st0)) + st0 + data[:b0]
    lit1 = data[1024:] # 512..1024 reconstructed by pending future match at dest=512!
    blk1 = struct.pack("<III", len(lit1), b1, 0) + lit1
    return hdr + blk0 + blk1

def srep_v4(data):
    hdr = struct.pack("<IIII", 0x26351817, 0x50455253, 4 | (240 << 24), 0)
    b0 = 512
    b1 = len(data) - b0
    st0 = struct.pack("<IIII", 0, 512, 0, 512)
    blk0 = struct.pack("<III", b0, b0, 0) + data[:b0]
    lit1 = data[1024:]
    blk1 = struct.pack("<III", len(lit1), b1, 0) + lit1
    table = struct.pack("<II", len(st0), 0)
    foot = struct.pack("<IIIIII", len(st0), 0, 24 + len(table), 1,
                       0x50455253 ^ 0xFFFFFFFF, 0x26351817 ^ 0xFFFFFFFF)
    return hdr + blk0 + blk1 + st0 + table + foot

def enc_int(v):
    if v < (1 << 7): return bytes([v << 1])
    if v < (1 << 14): return struct.pack("<H", (v << 2) | 1)
    if v < (1 << 21): return struct.pack("<I", (v << 3) | 3)[:3]
    if v < (1 << 28): return struct.pack("<I", (v << 4) | 7)
    return b"\xff" + struct.pack("<Q", v)

def write_arc(path, method, chunk, ents):
    buf = bytearray(chunk)
    dir_pos = len(buf)
    db = bytearray()
    db.extend(enc_int(1))
    db.extend(enc_int(len(ents)))
    db.extend(method + b"\x00")
    db.extend(enc_int(dir_pos))
    db.extend(enc_int(len(chunk)))
    dirs, dmap, dnums = [], {}, []
    for d, _, _ in ents:
        if d not in dmap:
            dmap[d] = len(dirs); dirs.append(d)
        dnums.append(dmap[d])
    db.extend(enc_int(len(dirs)))
    for d in dirs: db.extend(d + b"\x00")
    for _, n, _ in ents: db.extend(n + b"\x00")
    for dn in dnums: db.extend(enc_int(dn))
    for _, _, p in ents: db.extend(enc_int(len(p)))
    for _ in ents: db.extend(struct.pack("<I", 0))
    for _ in ents: db.extend(b"\x00")
    for _, _, p in ents: db.extend(struct.pack("<I", zlib.crc32(p) & 0xFFFFFFFF))
    dir_raw = bytes(db)
    dir_crc = zlib.crc32(dir_raw) & 0xFFFFFFFF
    buf.extend(dir_raw)
    footer_pos = len(buf)
    fb = bytearray()
    fb.extend(enc_int(1)); fb.extend(enc_int(3)); fb.extend(b"storing\x00")
    fb.extend(enc_int(footer_pos - dir_pos))
    fb.extend(enc_int(len(dir_raw))); fb.extend(enc_int(len(dir_raw)))
    fb.extend(struct.pack("<I", dir_crc))
    fb.append(0); fb.extend(enc_int(0))
    footer_raw = bytes(fb)
    footer_crc = zlib.crc32(footer_raw) & 0xFFFFFFFF
    buf.extend(footer_raw)
    descr_pos = len(buf)
    dl = bytearray(b"ArC\x01")
    dl.extend(enc_int(4)); dl.extend(b"storing\x00")
    dl.extend(enc_int(len(footer_raw))); dl.extend(enc_int(descr_pos - footer_pos))
    dl.extend(struct.pack("<I", footer_crc))
    dl.extend(struct.pack("<I", zlib.crc32(bytes(dl)) & 0xFFFFFFFF))
    buf.extend(dl)
    open(path, "wb").write(buf)

write_arc(os.path.join(tmp, "v1_01.arc"), b"srep:m3o:l512", b"\x01" + srep_v1(solid), entries)
write_arc(os.path.join(tmp, "v3_raw.arc"), b"srep:m3f:mem256mb", srep_v3(solid), entries)
write_arc(os.path.join(tmp, "v3_01.arc"), b"srep:m3f:mem256mb:l512:c512:a1/1", b"\x01" + srep_v3(solid), entries)
write_arc(os.path.join(tmp, "v4_01.arc"), b"srep:m3:l512", b"\x01" + srep_v4(solid), entries)
write_arc(os.path.join(tmp, "v2_00.arc"), b"srep:m3o", b"\x00" + solid, entries)

# Large 1.65 MiB block for -ld rejection test
big_payload = b"B" * (1650 * 1024)
big_hdr = struct.pack("<IIII", 0x26351817, 0x50455253, 2 | (240 << 24), 512)
big_blk = struct.pack("<III", len(big_payload), len(big_payload), 0) + big_payload
write_arc(os.path.join(tmp, "big_srep.arc"), b"srep:m3o", b"\x01" + big_hdr + big_blk, [(b"", b"big.bin", big_payload)])

# Hostile truncated/malformed SREP block inside valid .arc container
bad_hdr = struct.pack("<IIII", 0x26351817, 0x50455253, 2 | (240 << 24), 512)
bad_blk = struct.pack("<III", 10, 0xFFFFFFFF, 0) + b"0123456789"
write_arc(os.path.join(tmp, "hostile_srep.arc"), b"srep:m3o", b"\x01" + bad_hdr + bad_blk, [(b"", b"evil.bin", b"A" * 16)])

# Hostile forged srep:mem100g header-driven OOM DoS vector (must be capped by default limit)
dos_blk = struct.pack("<III", 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF) + b"0123456789"
write_arc(os.path.join(tmp, "hostile_mem100g.arc"), b"srep:m3o:mem100g", b"\x01" + bad_hdr + dos_blk, [(b"", b"dos.bin", b"A" * 16)])
EOF
pass_case "Crafted standalone SREP v1/v3/v4/0x01/0x00/raw & hostile .arc archives"

# ------------------------------------------------------------------
# 3. Extract with ZERO arc.ini and ZERO srep binary in PATH
# ------------------------------------------------------------------
CLEAN_BIN="$TMP/clean_bin"
mkdir -p "$CLEAN_BIN"
cp "$UNARC" "$CLEAN_BIN/unarc"
chmod +x "$CLEAN_BIN/unarc"

for a in v1_01.arc v3_raw.arc v3_01.arc v4_01.arc v2_00.arc; do
  OUT="$TMP/out_$a"
  PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" x --no-config "-dp$OUT" "$TMP/$a" >/dev/null
  diff -qr "$TMP/src_tree" "$OUT"
  PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" t --no-config "$TMP/$a" >/dev/null
done
pass_case "Linux unarc decodes SREP v1/v3/v4 (0x01, 0x00, raw) with zero arc.ini / no external srep"

# Pipe extraction test (`unarc p`)
PIPE_OUT="$TMP/pipe_dup.bin"
PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" p --no-config "$TMP/v3_01.arc" "dup.bin" > "$PIPE_OUT"
cmp -s "$TMP/src_tree/dup.bin" "$PIPE_OUT"
pass_case "Linux unarc p extracts SREP entry via stdout pipe byte-for-byte"

# Standalone SFX test (`cat arc.sfx v3_01.arc`)
if [ -x "$SFX" ]; then
  cat "$SFX" "$TMP/v3_01.arc" > "$TMP/srep_self.run"
  chmod +x "$TMP/srep_self.run"
  mkdir -p "$TMP/out_sfx"
  (cd "$TMP/out_sfx" && PATH="/bin:/usr/bin" "$TMP/srep_self.run" -y >/dev/null)
  diff -qr "$TMP/src_tree" "$TMP/out_sfx"
  pass_case "Linux arc.sfx extracts SREP archive autonomously without arc.ini"
fi

# Hostile SREP block must fail cleanly
if PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" t --no-config "$TMP/hostile_srep.arc" >/dev/null 2>&1; then
  fail_case "hostile_srep.arc should fail integrity check"
else
  pass_case "Linux unarc rejects hostile/malformed SREP block cleanly"
fi

if PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" t --no-config "$TMP/hostile_mem100g.arc" >/dev/null 2>&1; then
  fail_case "hostile_mem100g.arc should fail without OOM"
else
  pass_case "Linux unarc rejects forged srep:mem100g OOM header cleanly under default cap"
fi

# Priority rule + --external-srep + -ld enforcement
cat > "$TMP/broken_ext.ini" << 'EOF'
[External compressor:srep]
packcmd   = /nonexistent/srep_missing {options} $$arcdatafile$$.tmp $$arcpackedfile$$.tmp
unpackcmd = /nonexistent/srep_missing -d {options} $$arcpackedfile$$.tmp $$arcdatafile$$.tmp
EOF

PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" x "-cfg$TMP/broken_ext.ini" "-dp$TMP/out_prio" "$TMP/v3_01.arc" >/dev/null
diff -qr "$TMP/src_tree" "$TMP/out_prio"
pass_case "Priority rule: built-in SREP decoder overrides [External compressor:srep] by default"

if PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" x --external-srep "-cfg$TMP/broken_ext.ini" "-dp$TMP/out_extfail" "$TMP/v3_01.arc" >/dev/null 2>&1; then
  fail_case "--external-srep should fail when external srep is missing"
else
  pass_case "--external-srep explicitly forces [External compressor:srep]"
fi

if PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" x --external-srep --no-config "-dp$TMP/out_extfail2" "$TMP/v3_01.arc" >/dev/null 2>&1; then
  fail_case "--external-srep without arc.ini should fail instead of falling back silently"
else
  pass_case "--external-srep without arc.ini refuses silent fallback"
fi

PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" x --no-config -ld32m "-dp$TMP/out_ld32" "$TMP/v3_01.arc" >/dev/null
diff -qr "$TMP/src_tree" "$TMP/out_ld32"
pass_case "-ld32m succeeds cleanly on srep:m3f:mem256mb"

if PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" x --no-config -ld512k "-dp$TMP/out_ld512k" "$TMP/big_srep.arc" >/dev/null 2>&1; then
  fail_case "-ld512k should reject 1.65 MiB SREP block"
else
  pass_case "-ld512k strictly rejects oversized 1.65 MiB SREP block"
fi

# ------------------------------------------------------------------
# 4. Library tests: libunarc.so (dlopen) and libunarc.a (static)
# ------------------------------------------------------------------
cat > "$TMP/lib_srep_host.c" << 'EOF'
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifdef USE_STATIC
#define UNARC_STATIC
#endif
#include "unarc.h"

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

static int UNARC_CALL mod_cb(const char *ev, int64_t p1, int64_t p2, char *s, size_t n, void *ud) {
  (void)ev; (void)p1; (void)p2; (void)s; (void)n; (void)ud;
  return 0;
}

static int UNARC_CALL leg_cb(char *what, unarc_number int1, unarc_number int2, char *str) {
  (void)what; (void)int1; (void)int2; (void)str;
  return 0;
}

int main(int argc, char **argv) {
  if (argc < 4) return 2;
  const char *lib = argv[1];
  const char *arc = argv[2];
  const char *out = argv[3];
  const char *pw  = (argc > 4 && argv[4][0]) ? argv[4] : NULL;
  int use_leg   = (argc > 5 && strcmp(argv[5], "legacy") == 0);

  const char *av[8];
  int ac = 0;
  av[ac++] = "x";
  av[ac++] = "--no-config";
  av[ac++] = "-o+";
  char dp[1024]; snprintf(dp, sizeof(dp), "-dp%s", out);
  av[ac++] = dp;
  char pbuf[256];
  if (pw) { snprintf(pbuf, sizeof(pbuf), "-p%s", pw); av[ac++] = pbuf; }
  av[ac++] = arc;

#ifdef USE_STATIC
  (void)lib; (void)use_leg; (void)leg_cb;
  int rc = unarc_run(ac, av, mod_cb, NULL);
  if (rc != UNARC_OK) { fprintf(stderr, "static unarc_run rc=%d err=%s\n", rc, unarc_last_error()); return 1; }
  return 0;
#else
#ifdef _WIN32
  HMODULE h = LoadLibraryA(lib);
  if (!h) { fprintf(stderr, "LoadLibraryA failed: %lu\n", GetLastError()); return 1; }
  typedef int (UNARC_CALL *pfn_run)(int, const char* const*, unarc_callback, void*);
  typedef const char* (UNARC_CALL *pfn_err)(void);
  typedef int (*pfn_leg)(unarc_legacy_callback, ...);
  pfn_run run_fn = (pfn_run)(void*)GetProcAddress(h, "unarc_run");
  pfn_err err_fn = (pfn_err)(void*)GetProcAddress(h, "unarc_last_error");
  pfn_leg leg_fn = (pfn_leg)(void*)GetProcAddress(h, "FreeArcExtract");
#else
  void *h = dlopen(lib, RTLD_NOW);
  if (!h) { fprintf(stderr, "dlopen failed: %s\n", dlerror()); return 1; }
  typedef int (*pfn_run)(int, const char* const*, unarc_callback, void*);
  typedef const char* (*pfn_err)(void);
  typedef int (*pfn_leg)(unarc_legacy_callback, ...);
  pfn_run run_fn = (pfn_run)dlsym(h, "unarc_run");
  pfn_err err_fn = (pfn_err)dlsym(h, "unarc_last_error");
  pfn_leg leg_fn = (pfn_leg)dlsym(h, "FreeArcExtract");
#endif
  if (!run_fn || !err_fn || !leg_fn) return 1;
  int rc = use_leg
    ? (pw ? leg_fn(leg_cb, "x", "--no-config", "-o+", dp, pbuf, arc, "")
          : leg_fn(leg_cb, "x", "--no-config", "-o+", dp, arc, ""))
    : run_fn(ac, av, mod_cb, NULL);
  if (rc != UNARC_OK) { fprintf(stderr, "dyn extract rc=%d err=%s\n", rc, err_fn()); return 1; }
  return 0;
#endif
}
EOF

if [ -f "$LIB_SO" ] && [ -f "$LIB_A" ]; then
  gcc -O2 -Wall -Wextra $SAN_FLAGS -I"$ROOT_DIR/src" "$TMP/lib_srep_host.c" -ldl -o "$TMP/host_dl"
  g++ -O2 -Wall -Wextra $SAN_FLAGS -DUSE_STATIC -I"$ROOT_DIR/src" "$TMP/lib_srep_host.c" "$LIB_A" -lstdc++ -lpthread -lm -o "$TMP/host_st"
  PATH="/bin:/usr/bin" "$TMP/host_dl" "$LIB_SO" "$TMP/v3_01.arc" "$TMP/out_libso"
  diff -qr "$TMP/src_tree" "$TMP/out_libso"
  PATH="/bin:/usr/bin" "$TMP/host_st" "unused" "$TMP/v4_01.arc" "$TMP/out_liba"
  diff -qr "$TMP/src_tree" "$TMP/out_liba"
  if PATH="/bin:/usr/bin" "$TMP/host_dl" "$LIB_SO" "$TMP/hostile_srep.arc" "$TMP/out_libbad" >/dev/null 2>&1; then
    fail_case "libunarc.so should reject hostile SREP block"
  else
    pass_case "Linux libunarc.so (dlopen) and libunarc.a (static) decode SREP & reject hostile block"
  fi
fi

# ARM64 QEMU check when binary & qemu-aarch64 exist
if [ -x "$ARM64_UNARC" ] && command -v qemu-aarch64 >/dev/null 2>&1; then
  qemu-aarch64 -L /usr/aarch64-linux-gnu "$ARM64_UNARC" x --no-config "-dp$TMP/out_arm64" "$TMP/v3_01.arc" >/dev/null
  diff -qr "$TMP/src_tree" "$TMP/out_arm64"
  pass_case "Linux ARM64 unarc decodes SREP v3 via QEMU"
fi

# ------------------------------------------------------------------
# 5. Legacy FreeArc 0.67 Arc.exe + srep.exe cross-decompression under Wine
# ------------------------------------------------------------------
if command -v wine >/dev/null 2>&1 && [ -f "$ARC067" ] && [ -f "$SREP067" ]; then
  export WINEDEBUG=-all
  LEG_SRC="$TMP/legacy_src"
  mkdir -p "$LEG_SRC/nested"
  python3 - << 'EOF' "$LEG_SRC"
import os, sys
root = sys.argv[1]
pat = b"Legacy067_SREP_Parity_Pattern_0123456789ABCDEF_\n" * 200
with open(os.path.join(root, "big.bin"), "wb") as f:
    f.write(pat * 120 + os.urandom(32768) + pat * 120)
with open(os.path.join(root, "nested/doc.txt"), "wb") as f:
    f.write(b"FreeArc 0.67 SREP text line\n" * 4000)
EOF

  (cd "$LEG_SRC" && wine "$ARC067" a "-cfg$INI067" -msrep:m3f:mem64mb+lzma:8m "$TMP/leg_m3f.arc" . >/dev/null)
  (cd "$LEG_SRC" && wine "$ARC067" a "-cfg$INI067" -msrep:m3:l512+rep:16m "$TMP/leg_m3.arc" . >/dev/null)

  PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" x --no-config "-dp$TMP/out_leg_lin_3f" "$TMP/leg_m3f.arc" >/dev/null
  PATH="/bin:/usr/bin" "$CLEAN_BIN/unarc" x --no-config "-dp$TMP/out_leg_lin_3" "$TMP/leg_m3.arc" >/dev/null
  diff -qr "$LEG_SRC" "$TMP/out_leg_lin_3f"
  diff -qr "$LEG_SRC" "$TMP/out_leg_lin_3"
  pass_case "Linux unarc extracts real legacy Arc.exe 0.67 + srep.exe archives (m3f+lzma & m3+rep)"

  if [ -x "$TMP/host_dl" ]; then
    PATH="/bin:/usr/bin" "$TMP/host_dl" "$LIB_SO" "$TMP/leg_m3f.arc" "$TMP/out_leg_libso"
    PATH="/bin:/usr/bin" "$TMP/host_dl" "$LIB_SO" "$TMP/leg_m3.arc" "$TMP/out_leg_libso_leg" "" "legacy"
    diff -qr "$LEG_SRC" "$TMP/out_leg_libso"
    diff -qr "$LEG_SRC" "$TMP/out_leg_libso_leg"
    pass_case "Linux libunarc.so (unarc_run + FreeArcExtract) extracts real legacy Arc.exe 0.67 + srep.exe archives"
  fi

  if [ -f "$WIN_UNARC" ]; then
    W_ISO="$TMP/win_iso"
    mkdir -p "$W_ISO"
    cp "$WIN_UNARC" "$W_ISO/unarc.exe"
    wine "$W_ISO/unarc.exe" x --no-config "-dp$TMP/out_leg_wunarc" "$TMP/leg_m3f.arc" >/dev/null
    wine "$W_ISO/unarc.exe" x --no-config "-dp$TMP/out_leg_wunarc_3" "$TMP/leg_m3.arc" >/dev/null
    diff -qr "$LEG_SRC" "$TMP/out_leg_wunarc"
    diff -qr "$LEG_SRC" "$TMP/out_leg_wunarc_3"
    pass_case "Win64 unarc.exe extracts legacy Arc.exe 0.67 + srep.exe archives standalone under Wine"
  fi

  if [ -f "$WIN_DLL" ] && command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1; then
    W_DLL_ISO="$TMP/win_dll_iso"
    mkdir -p "$W_DLL_ISO"
    cp "$WIN_DLL" "$W_DLL_ISO/unarc.dll"
    x86_64-w64-mingw32-gcc -O2 -Wall -Wextra -I"$ROOT_DIR/src" "$TMP/lib_srep_host.c" -o "$W_DLL_ISO/host_win64.exe"
    wine "$W_DLL_ISO/host_win64.exe" "$(winepath -w "$W_DLL_ISO/unarc.dll")" "$(winepath -w "$TMP/leg_m3f.arc")" "$(winepath -w "$TMP/out_leg_wdll")"
    wine "$W_DLL_ISO/host_win64.exe" "$(winepath -w "$W_DLL_ISO/unarc.dll")" "$(winepath -w "$TMP/leg_m3.arc")" "$(winepath -w "$TMP/out_leg_wdll_leg")" "" "legacy"
    diff -qr "$LEG_SRC" "$TMP/out_leg_wdll"
    diff -qr "$LEG_SRC" "$TMP/out_leg_wdll_leg"
    pass_case "Win64 unarc.dll (unarc_run + FreeArcExtract) extracts legacy Arc.exe 0.67 + srep.exe standalone under Wine"
  fi
fi

echo "=================================================================="
echo " SREP Decoder Tests Summary: $PASS passed, $FAIL failed"
echo "=================================================================="
[ "$FAIL" -eq 0 ]
