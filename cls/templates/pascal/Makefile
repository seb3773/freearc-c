# Build the reference Free Pascal CLS v0.10 plugin template (cls-xor)
#
# Targets:
#   make          - Build build/cls-xor.so on Linux x86_64
#   make win64    - Cross-build build/cls-xor.dll (requires FPC x86_64-win64 RTL)
#   make arm64    - Cross-build build/cls-xor-arm64.so (requires FPC aarch64-linux RTL)
#   make clean    - Remove build artifacts

FPC       ?= fpc
CLS_DIR   ?= ../../../src/Compression/_CLS
FPC_FLAGS ?= -Mobjfpc -Sh -O3 -CX -XX -Xs -Fu$(CLS_DIR)

.PHONY: all linux win64 arm64 clean

all: linux

build:
	mkdir -p build

linux: | build
	$(FPC) $(FPC_FLAGS) -Cg -FEbuild -FUbuild -k-z -knoexecstack -ocls-xor.so cls-xor.lpr
	@rm -f build/*.o build/*.ppu build/*.or build/*.res

win64: | build
	$(FPC) -Twin64 -Px86_64 $(FPC_FLAGS) -FEbuild -FUbuild -ocls-xor.dll cls-xor.lpr
	@rm -f build/*.o build/*.ppu build/*.or build/*.res

arm64: | build
	$(FPC) -Tlinux -Paarch64 $(FPC_FLAGS) -Cg -FEbuild -FUbuild -k-z -knoexecstack -ocls-xor-arm64.so cls-xor.lpr
	@rm -f build/*.o build/*.ppu build/*.or build/*.res

clean:
	rm -rf build
