# Build the reference Rust CLS v0.10 plugin template (cls-xor)
#
# Targets:
#   make          - Build build/cls-xor.so on Linux x86_64
#   make win64    - Cross-build build/cls-xor.dll (requires x86_64-pc-windows-gnu + MinGW)
#   make arm64    - Cross-build build/cls-xor-arm64.so (requires aarch64-unknown-linux-gnu + cross gcc)
#   make test     - Run unit tests
#   make clean    - Remove build artifacts

CARGO      ?= cargo
TARGET_DIR ?= target
WIN64_TRG  ?= x86_64-pc-windows-gnu
ARM64_TRG  ?= aarch64-unknown-linux-gnu

.PHONY: all linux win64 arm64 test clean

all: linux

build:
	mkdir -p build

linux: | build
	$(CARGO) build --release
	cp -f $(TARGET_DIR)/release/libcls_xor.so build/cls-xor.so

win64: | build
	CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER=x86_64-w64-mingw32-gcc \
		$(CARGO) build --release --target $(WIN64_TRG)
	cp -f $(TARGET_DIR)/$(WIN64_TRG)/release/cls_xor.dll build/cls-xor.dll

arm64: | build
	CARGO_TARGET_AARCH64_UNKNOWN_LINUX_GNU_LINKER=aarch64-linux-gnu-gcc \
		$(CARGO) build --release --target $(ARM64_TRG)
	cp -f $(TARGET_DIR)/$(ARM64_TRG)/release/libcls_xor.so build/cls-xor-arm64.so

test:
	$(CARGO) test

clean:
	rm -rf build $(TARGET_DIR)

