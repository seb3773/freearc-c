# Build native 64-bit CLS v0.10 plugins (cls-lz4 & cls-zstd) for Linux and Windows x64
#
# Targets:
#   make               - Build Linux x86_64 (.so) plugins into cls/build/linux/
#   make win64         - Build Windows x64 (.dll) plugins into cls/build/win64/
#   make arm64         - Build Linux ARM64 (.so) plugins into cls/build/linux-arm64/
#   make all-platforms - Build all available platforms (Linux, Win64, ARM64)
#   make clean         - Remove build outputs

CC_LIN   ?= gcc
CC_WIN64 ?= x86_64-w64-mingw32-gcc
CC_ARM64 ?= aarch64-linux-gnu-gcc

CLS_INC  = -I../src/Compression/_CLS
LZ4_INC  = -Ithird_party/lz4
ZSTD_INC = -Ithird_party/zstd

LZ4_SRCS = cls-lz4/cls-lz4.c \
           third_party/lz4/lz4.c \
           third_party/lz4/lz4hc.c \
           third_party/lz4/lz4frame.c \
           third_party/lz4/xxhash.c

ZSTD_SRCS = cls-zstd/cls-zstd.c third_party/zstd/zstd.c

LIN_CFLAGS   = -O3 -fPIC -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter -s
WIN64_CFLAGS = -O3 -Wall -Wextra -Wno-unused-parameter -s
ARM64_CFLAGS = -O3 -fPIC -fvisibility=hidden -Wall -Wextra -Wno-unused-parameter -s

LIB_FLAGS_O3_C = -O3 -w

.PHONY: all linux win64 arm64 all-platforms clean

all: linux

linux: build/linux/cls-lz4.so build/linux/cls-zstd.so
	@echo "=== Linux x86_64 CLS plugins updated in cls/build/linux/ ==="
	@ls -lh build/linux/

win64: build/win64/cls-lz4.dll build/win64/cls-zstd.dll
	@echo "=== Windows x64 CLS plugins updated in cls/build/win64/ ==="
	@ls -lh build/win64/

arm64: build/linux-arm64/cls-lz4.so build/linux-arm64/cls-zstd.so
	@echo "=== Linux ARM64 CLS plugins updated in cls/build/linux-arm64/ ==="
	@ls -lh build/linux-arm64/

all-platforms: linux
	@if command -v $(CC_WIN64) >/dev/null 2>&1; then $(MAKE) win64; else echo "Note: $(CC_WIN64) not found; skipping Win64 CLS plugins"; fi
	@if command -v $(CC_ARM64) >/dev/null 2>&1; then $(MAKE) arm64; else echo "Note: $(CC_ARM64) not found; skipping ARM64 CLS plugins"; fi

build/linux/cls-lz4.so: $(LZ4_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux/obj_lz4
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC $(LZ4_INC) third_party/lz4/lz4.c -o build/linux/obj_lz4/lz4.o
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC $(LZ4_INC) third_party/lz4/lz4hc.c -o build/linux/obj_lz4/lz4hc.o
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC $(LZ4_INC) third_party/lz4/lz4frame.c -o build/linux/obj_lz4/lz4frame.o
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC $(LZ4_INC) third_party/lz4/xxhash.c -o build/linux/obj_lz4/xxhash.o
	$(CC_LIN) -shared $(LIN_CFLAGS) $(CLS_INC) $(LZ4_INC) cls-lz4/cls-lz4.c \
	  build/linux/obj_lz4/*.o -Wl,--gc-sections -o $@

build/linux/cls-zstd.so: $(ZSTD_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux/obj_zstd
	$(CC_LIN) -c $(LIB_FLAGS_O3_C) -fPIC -DZSTD_MULTITHREAD $(ZSTD_INC) third_party/zstd/zstd.c -o build/linux/obj_zstd/zstd.o
	$(CC_LIN) -shared $(LIN_CFLAGS) -DZSTD_MULTITHREAD $(CLS_INC) $(ZSTD_INC) cls-zstd/cls-zstd.c \
	  build/linux/obj_zstd/zstd.o -lpthread -Wl,--gc-sections -o $@

build/win64/cls-lz4.dll: $(LZ4_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64/obj_lz4
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(LZ4_INC) third_party/lz4/lz4.c -o build/win64/obj_lz4/lz4.o
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(LZ4_INC) third_party/lz4/lz4hc.c -o build/win64/obj_lz4/lz4hc.o
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(LZ4_INC) third_party/lz4/lz4frame.c -o build/win64/obj_lz4/lz4frame.o
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) $(LZ4_INC) third_party/lz4/xxhash.c -o build/win64/obj_lz4/xxhash.o
	$(CC_WIN64) -shared $(WIN64_CFLAGS) $(CLS_INC) $(LZ4_INC) cls-lz4/cls-lz4.c \
	  build/win64/obj_lz4/*.o -static-libgcc -Wl,--gc-sections -o $@

build/win64/cls-zstd.dll: $(ZSTD_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/win64/obj_zstd
	$(CC_WIN64) -c $(LIB_FLAGS_O3_C) -DZSTD_MULTITHREAD $(ZSTD_INC) third_party/zstd/zstd.c -o build/win64/obj_zstd/zstd.o
	$(CC_WIN64) -shared $(WIN64_CFLAGS) -DZSTD_MULTITHREAD $(CLS_INC) $(ZSTD_INC) cls-zstd/cls-zstd.c \
	  build/win64/obj_zstd/zstd.o -static-libgcc -Wl,--gc-sections -o $@

build/linux-arm64/cls-lz4.so: $(LZ4_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64/obj_lz4
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC $(LZ4_INC) third_party/lz4/lz4.c -o build/linux-arm64/obj_lz4/lz4.o
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC $(LZ4_INC) third_party/lz4/lz4hc.c -o build/linux-arm64/obj_lz4/lz4hc.o
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC $(LZ4_INC) third_party/lz4/lz4frame.c -o build/linux-arm64/obj_lz4/lz4frame.o
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC $(LZ4_INC) third_party/lz4/xxhash.c -o build/linux-arm64/obj_lz4/xxhash.o
	$(CC_ARM64) -shared $(ARM64_CFLAGS) $(CLS_INC) $(LZ4_INC) cls-lz4/cls-lz4.c \
	  build/linux-arm64/obj_lz4/*.o -Wl,--gc-sections -o $@

build/linux-arm64/cls-zstd.so: $(ZSTD_SRCS) ../src/Compression/_CLS/cls.h
	@mkdir -p build/linux-arm64/obj_zstd
	$(CC_ARM64) -c $(LIB_FLAGS_O3_C) -fPIC -DZSTD_MULTITHREAD $(ZSTD_INC) third_party/zstd/zstd.c -o build/linux-arm64/obj_zstd/zstd.o
	$(CC_ARM64) -shared $(ARM64_CFLAGS) -DZSTD_MULTITHREAD $(CLS_INC) $(ZSTD_INC) cls-zstd/cls-zstd.c \
	  build/linux-arm64/obj_zstd/zstd.o -lpthread -Wl,--gc-sections -o $@

clean:
	rm -rf build

