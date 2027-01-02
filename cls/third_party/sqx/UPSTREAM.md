# Upstream: Squeez-c (SQX v1.1 / v2.0)

- Repository: https://github.com/seb3773/Squeez-c
- Pinned commit: `fe0f7a73768683e3184fa173c934dd597c8625fc`
- License: MIT (see `LICENSE`)
- Language: Pure ANSI C99, zero external dependencies (links `-lm` on Linux/ARM64/RISC-V 64 for `audio.c` math helpers)
- Vendored subset: `src/*.c` and `src/*.h` excluding `main.c` (`sqx`, `lz`, `huff`, `henc`, `enc`, `ir`, `rc`, `delta`, `audio`, `ppm8`, `ultra`, `create`, `bitio`, `bitw`).
- Local modifications: none (unmodified upstream codec sources).
- Excluded: `main.c` (CLI), `corpus/`, `packed_corpus/`, `tests/`, `build*.sh`, `Makefile`, `FORMAT.md`, `README.md`.
