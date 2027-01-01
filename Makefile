# FreeArc Modern C/C++ Root Makefile
# Targets: all, win64, arm64, both, all-platforms, debug, clean, test, test-win64, test-arm64, test-all, install, uninstall, deb, help

PREFIX ?= /usr/local
DESTDIR ?=

.PHONY: all win64 arm64 riscv64 both all-platforms cls cls-rust cls-pascal cls-all handbook handbook-check debug clean test test-fast test-ci test-release test-win64 test-arm64 test-riscv64 test-sfx test-security test-checksum test-srep test-cls test-asan test-all lib dll lib-win64 lib-arm64 lib-riscv64 lib-all test-lib test-lib-win64 test-lib-arm64 test-lib-riscv64 win-bench-kit linux-bench-kit install uninstall deb help

all:
	$(MAKE) -C src all

win64:
	$(MAKE) -C src win64

arm64:
	$(MAKE) -C src arm64

riscv64:
	$(MAKE) -C src riscv64

lib:
	$(MAKE) -C src lib

dll:
	$(MAKE) -C src dll

lib-win64:
	$(MAKE) -C src lib-win64

lib-arm64:
	$(MAKE) -C src lib-arm64

lib-riscv64:
	$(MAKE) -C src lib-riscv64

lib-all:
	$(MAKE) -C src lib-all

both:
	$(MAKE) -C src both

handbook:
	python3 docs/minify_handbook.py docs/freearc-c-handbook.html docs/freearc-c-handbook.lz0.html
	python3 docs/minify_handbook.py docs/freearc-c-handbook.fr.html docs/freearc-c-handbook.fr.lz0.html
	python3 docs/minify_handbook.py docs/freearc-c-handbook.ru.html docs/freearc-c-handbook.ru.lz0.html

handbook-check:
	python3 docs/minify_handbook.py --check docs/freearc-c-handbook.html docs/freearc-c-handbook.lz0.html
	python3 docs/minify_handbook.py --check docs/freearc-c-handbook.fr.html docs/freearc-c-handbook.fr.lz0.html
	python3 docs/minify_handbook.py --check docs/freearc-c-handbook.ru.html docs/freearc-c-handbook.ru.lz0.html

all-platforms:
	$(MAKE) -C src all-platforms

cls:
	$(MAKE) -C cls all-platforms

cls-rust:
	$(MAKE) -C cls rust

cls-pascal:
	$(MAKE) -C cls pascal

cls-all: cls cls-rust cls-pascal

debug:
	$(MAKE) -C src debug

clean:
	$(MAKE) -C src clean
	$(MAKE) -C cls clean
	rm -rf build/ bin/
	rm -f *.deb
	rm -rf tests_out/ /tmp/arc_test_*

test: all
	@chmod +x tests/run_tests.sh
	./tests/run_tests.sh

test-win64: win64
	@chmod +x tests/run_tests_win64.sh
	./tests/run_tests_win64.sh

test-arm64: arm64
	@chmod +x tests/run_tests_arm64.sh
	./tests/run_tests_arm64.sh

test-riscv64: riscv64
	@chmod +x tests/run_tests_riscv64.sh
	./tests/run_tests_riscv64.sh

test-lib: lib
	@chmod +x tests/run_tests_lib.sh
	./tests/run_tests_lib.sh linux

test-lib-win64: lib-win64
	@chmod +x tests/run_tests_lib.sh
	./tests/run_tests_lib.sh win64

test-srep: all lib win64 lib-win64
	@chmod +x tests/test_srep_decoder.sh tests/test_srep_encoder.sh
	./tests/test_srep_decoder.sh
	./tests/test_srep_encoder.sh

test-cls: all lib cls
	@chmod +x tests/test_cls.sh
	./tests/test_cls.sh

test-checksum: all lib
	@chmod +x tests/test_checksum.sh
	./tests/test_checksum.sh

test-sfx: all win64 arm64
	@chmod +x tests/test_sfx.sh
	./tests/test_sfx.sh

test-lib-arm64: lib-arm64
	@chmod +x tests/run_tests_lib.sh
	./tests/run_tests_lib.sh arm64

test-lib-riscv64: lib-riscv64
	@chmod +x tests/run_tests_lib.sh
	./tests/run_tests_lib.sh riscv64

test-security: all lib
	@chmod +x tests/test_security.sh
	./tests/test_security.sh

test-fast: all lib
	@chmod +x tests/test_core_regressions.sh tests/test_legacy_compat.sh tests/test_bitexact.sh tests/test_security.sh tests/test_fuzz_release.py
	./tests/test_core_regressions.sh
	./tests/test_legacy_compat.sh
	./tests/test_bitexact.sh --verify
	./tests/test_security.sh
	python3 ./tests/test_fuzz_release.py --mode fast

test-ci: test-fast test-lib test-srep test-checksum test-sfx handbook-check
	@chmod +x tests/run_tests.sh
	SKIP_CLS=1 ./tests/run_tests.sh
	python3 ./tests/test_fpm_abi.py
	python3 ./tests/test_cls_abi.py

test-release: all lib win64 lib-win64 arm64 lib-arm64 riscv64 lib-riscv64 test-ci test-cls
	@chmod +x tests/test_matrix_release.sh tests/test_fuzz_release.py tests/test_parity_067.sh
	./tests/test_matrix_release.sh
	python3 ./tests/test_fuzz_release.py --mode release
	./tests/run_tests_win64.sh
	./tests/run_tests_arm64.sh
	./tests/run_tests_riscv64.sh
	./tests/run_tests_lib.sh win64
	./tests/run_tests_lib.sh arm64
	./tests/run_tests_lib.sh riscv64
	$(MAKE) test-asan

test-asan:
	$(MAKE) -C src clean
	$(MAKE) -C src -j$$(nproc) ASAN=1 all lib
	@rc=0; \
	ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=1 ./tests/test_security.sh || rc=$$?; \
	if [ $$rc -eq 0 ]; then ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=1 ./tests/test_core_regressions.sh || rc=$$?; fi; \
	if [ $$rc -eq 0 ]; then ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=1 ./tests/test_legacy_compat.sh || rc=$$?; fi; \
	if [ $$rc -eq 0 ]; then ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=1 python3 ./tests/test_fuzz_release.py --mode fast || rc=$$?; fi; \
	if [ $$rc -eq 0 ]; then ASAN_OPTIONS=detect_leaks=0:allocator_may_return_null=1 SKIP_CLS=1 ./tests/run_tests.sh || rc=$$?; fi; \
	$(MAKE) -C src clean; \
	$(MAKE) -C src -j$$(nproc) all lib; \
	exit $$rc

test-all: test test-win64 test-arm64

deb: all
	@chmod +x build_deb.sh
	./build_deb.sh

win-bench-kit: win64 lib-win64
	@chmod +x bench/make_win_bench_kit.sh
	./bench/make_win_bench_kit.sh

linux-bench-kit: all lib
	@chmod +x bench/make_linux_bench_kit.sh
	./bench/make_linux_bench_kit.sh

install: all
	$(MAKE) -C src install PREFIX=$(PREFIX) DESTDIR=$(DESTDIR)

uninstall:
	$(MAKE) -C src uninstall PREFIX=$(PREFIX) DESTDIR=$(DESTDIR)

help:
	@echo "FreeArc Native build targets:"
	@echo "  make             - Build Linux x86_64 production binaries (./build/linux/arc, unarc, arc.sfx)"
	@echo "  make win64       - Build Windows 64-bit production binaries (./build/win64/arc.exe, unarc.exe, arc.sfx.exe)"
	@echo "  make arm64       - Build Linux ARM64 production binaries (./build/linux-arm64/arc, unarc, arc.sfx)"
	@echo "  make riscv64     - Build Linux RISC-V 64 binaries (./build/linux-riscv64/arc, unarc, arc.sfx)"
	@echo "  make cls         - Build 64-bit C/C++ CLS v0.10/v0.11 plugins (Linux, Win64, ARM64)"
	@echo "  make cls-rust    - Build optional Rust CLS plugins (precomp2, pco, orz, ...)"
	@echo "  make cls-pascal  - Build optional Free Pascal CLS plugins (paia, ppa, ...)"
	@echo "  make cls-all     - Build all CLS plugins (C/C++, Rust, Free Pascal)"
	@echo "  make handbook    - Regenerate LZ0 self-extracting EN/RU docs/freearc-c-handbook*.lz0.html"
	@echo "  make handbook-check - Verify LZ0 self-extracting EN/RU docs/freearc-c-handbook*.lz0.html are up to date"
	@echo "  make lib         - Build Linux x86_64 decoder libraries (libunarc.so, libunarc.a, unarc.h)"
	@echo "  make dll         - Build Windows 64-bit decoder DLL (unarc.dll, libunarc.dll.a, unarc.h)"
	@echo "  make lib-arm64   - Build Linux ARM64 decoder libraries (libunarc.so, libunarc.a, unarc.h)"
	@echo "  make lib-riscv64 - Build Linux RISC-V 64 decoder libraries (libunarc.so, libunarc.a, unarc.h)"
	@echo "  make lib-all     - Build decoder libraries for Linux x86_64, Win64, ARM64 (and RISC-V if installed)"
	@echo "  make both        - Build both Linux x86_64 and Windows 64-bit binaries"
	@echo "  make all-platforms - Build all targets (Linux x86_64, Windows Win64, Linux ARM64)"
	@echo "  make debug       - Build Linux debug binaries with symbols enabled"
	@echo "  make test        - Run Linux automated test suite"
	@echo "  make test-fast   - Run fast per-fix safety net (~20-30s)"
	@echo "  make test-ci     - Run full CI verification suite (incl. legacy, bitexact, SFX, FPM/CLS ABI)"
	@echo "  make test-release - Run exhaustive pre-release suite (4-arch, matrix, stress, fuzz, smoke-bench, ASan)"
	@echo "  make test-cls    - Run 64-bit CLS v0.10 plugin integration test suite"
	@echo "  make test-srep   - Run built-in SREP encoder/decoder test suites"
	@echo "  make test-checksum - Run MD5/SHA-256 archive sidecar test suite"
	@echo "  make test-sfx      - Run modern SFX stubs test suite (std, mini, gui, inst)"
	@echo "  make test-security - Run hostile archive & security regression suite"
	@echo "  make test-asan   - Run security & core test suite under ASan+UBSan, then restore release binaries"
	@echo "  make test-win64  - Run Windows 64-bit automated test suite (bit-for-bit exact & cross-platform via Wine)"
	@echo "  make test-arm64  - Run Linux ARM64 automated test suite (QEMU user-mode execution & cross-platform)"
	@echo "  make test-riscv64 - Run Linux RISC-V 64 automated test suite (QEMU)"
	@echo "  make test-lib    - Test Linux x86_64 libunarc.so and libunarc.a"
	@echo "  make test-lib-win64 - Test Windows 64-bit unarc.dll via Wine"
	@echo "  make test-lib-arm64 - Test Linux ARM64 libunarc.so/.a via QEMU"
	@echo "  make test-lib-riscv64 - Test Linux RISC-V 64 libunarc.so/.a via QEMU"
	@echo "  make test-all    - Run all CLI test suites (Linux, Win64, ARM64)"
	@echo "  make win-bench-kit   - Build portable Windows 10 GB bench kit (./bench_portable/)"
	@echo "  make linux-bench-kit - Build portable Linux bench kit (./bench_portable_linux/)"
	@echo "  make deb         - Build and package standalone Debian .deb package"
	@echo "  make install     - Install Linux binaries to PREFIX (default: /usr/local)"
	@echo "  make clean       - Clean build artifacts"
