# Rust 64-Bit CLS v0.10 Plugin Template

This folder provides a ready-to-compile Rust (`cargo`) template targeting **FreeArc-c** using the canonical zero-dependency ABI module [`src/Compression/_CLS/freearc_cls.rs`](../../../src/Compression/_CLS/freearc_cls.rs).

## Quick Build

```bash
# Linux x86_64 (build/cls-xor.so)
make

# Windows x64 (build/cls-xor.dll) — requires x86_64-pc-windows-gnu target + MinGW-w64
make win64

# Linux ARM64 (build/cls-xor-arm64.so) — requires aarch64-unknown-linux-gnu target + cross gcc
make arm64

# Unit tests
make test
```

## Test with FreeArc-c

Drop `cls-xor.so` (or `cls-xor.dll`) beside `arc` and `unarc`, then run:

```bash
arc a -cfg- -mxor:0x55+lzma test.arc input/
arc a -cfg- -mt4 -m4x4:b128k:xor:k=0x3C parallel.arc input/
unarc x -cfg- -y -dpout/ test.arc
```

## Checklist for Writing Rust CLS Plugins for FreeArc-c

1. **Use `freearc_cls.rs` (never hardcode constants)**: `freearc_cls.rs` mirrors `cls.h` verbatim (opcodes, error codes, `CLS_API_VERSION = 10`, and `c_int` ABI).
2. **Use `&mut [u8]` for reads**: Passing an immutable `&[u8]` / `&Vec<u8>` to `CLS_PARTIAL_READ` / `CLS_FULL_READ` is instant undefined behavior in Rust. Always use `ClsHost::partial_read(&mut buf)` / `full_read(&mut buf)` or `host.stream()` (`std::io::Read` + `std::io::Write`).
3. **Never unwind across `ClsMain`**: Keep `panic = "unwind"` in `Cargo.toml` and export via `export_cls!(MyPlugin);`, which wraps every call in `catch_unwind` and maps panics to `CLS_ERROR_GENERAL` (`-1`).
4. **Never write to `stdout`**: `println!` corrupts pipe extraction (`-so` / `unarc p`).
5. **Propagate negative write codes**: `ClsStream::write` wraps `ClsError` inside `std::io::Error`, and `From<io::Error> for ClsError` recovers `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`) losslessly during solid subset extraction.
6. **Rename Cargo's output file**: Cargo emits `libcls_foo.so` / `cls_foo.dll`, while FreeArc-c loads strictly `cls-foo.so` / `cls-foo.dll` (hyphens, no `lib` prefix on Linux). The provided `Makefile` handles this automatically.
7. **Binary size note**: A Rust `cdylib` using `std` is typically ~250–450 KiB stripped (vs ~20–50 KiB for C/Pascal), which is negligible when wrapping complex codecs or `crates.io` libraries.

