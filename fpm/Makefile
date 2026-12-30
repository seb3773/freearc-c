CC ?= gcc
ZLIB_SOLO_FLAGS := -DNO_TURBO_OPT -include string.h -DHAVE_MEMCPY -DZ_U4=unsigned '-DZ_U8=unsigned long long'
CFLAGS_ZLIB ?= -O2 -fPIC -fvisibility=hidden -DZ_SOLO $(ZLIB_SOLO_FLAGS) -w
CXX ?= g++
CXXFLAGS ?= -O2 -fPIC -fno-exceptions -fno-rtti -fvisibility=hidden -Wall -Wextra
LDFLAGS_SO ?= -shared -Wl,--version-script=fpm-exports.map -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none -Wl,-z,relro,-z,now -s

CC_WIN64 ?= x86_64-w64-mingw32-gcc
WIN64_CFLAGS_ZLIB ?= -O2 -fvisibility=hidden -DZ_SOLO $(ZLIB_SOLO_FLAGS) -w
CXX_WIN64 ?= x86_64-w64-mingw32-g++
WIN64_CXXFLAGS ?= -O2 -fno-exceptions -fno-rtti -fvisibility=hidden -Wall -Wextra -DFREEARC_WIN
WIN64_LDFLAGS_DLL ?= -shared -static-libgcc -static-libstdc++ -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s

CC_RISCV64 ?= riscv64-linux-gnu-gcc
CXX_RISCV64 ?= riscv64-linux-gnu-g++
RISCV64_OUT_DIR := build/linux-riscv64

OUT_DIR := build/linux
WIN64_OUT_DIR := build/win64

ZLIB_DIR := ../cls/third_party/zlib
ZLIB_SRCS := adler32.c crc32.c inffast.c inflate.c inftrees.c zutil.c
ZLIB_OBJS := $(patsubst %.c,$(OUT_DIR)/zlib/%.o,$(ZLIB_SRCS))
ZLIB_WIN64_OBJS := $(patsubst %.c,$(WIN64_OUT_DIR)/zlib/%.o,$(ZLIB_SRCS))
ZLIB_RISCV64_OBJS := $(patsubst %.c,$(RISCV64_OUT_DIR)/zlib/%.o,$(ZLIB_SRCS))

FPM_PLUGINS := manifest xattr notify hash pathcheck probe filehash repack rinex metrics fits fastq geo selective exif dicom 1c charset hdf5 sign ignore convert

.PHONY: all win64 riscv64 clean $(FPM_PLUGINS)

all: manifest xattr notify hash pathcheck probe filehash repack rinex metrics fits fastq geo selective exif dicom 1c charset hdf5 sign ignore convert

manifest: $(OUT_DIR)/fpm-manifest.so

xattr: $(OUT_DIR)/fpm-xattr.so

notify: $(OUT_DIR)/fpm-notify.so

hash: $(OUT_DIR)/fpm-hash.so

pathcheck: $(OUT_DIR)/fpm-pathcheck.so

probe: $(OUT_DIR)/fpm-probe.so

filehash: $(OUT_DIR)/fpm-filehash.so

repack: $(OUT_DIR)/fpm-repack.so

rinex: $(OUT_DIR)/fpm-rinex.so

metrics: $(OUT_DIR)/fpm-metrics.so

fits: $(OUT_DIR)/fpm-fits.so

fastq: $(OUT_DIR)/fpm-fastq.so

geo: $(OUT_DIR)/fpm-geo.so

selective: $(OUT_DIR)/fpm-selective.so

exif: $(OUT_DIR)/fpm-exif.so

dicom: $(OUT_DIR)/fpm-dicom.so

1c: $(OUT_DIR)/fpm-1c.so

charset: $(OUT_DIR)/fpm-charset.so

hdf5: $(OUT_DIR)/fpm-hdf5.so

sign: $(OUT_DIR)/fpm-sign.so

ignore: $(OUT_DIR)/fpm-ignore.so

convert: $(OUT_DIR)/fpm-convert.so

win64: $(WIN64_OUT_DIR)/fpm-manifest.dll $(WIN64_OUT_DIR)/fpm-xattr.dll $(WIN64_OUT_DIR)/fpm-notify.dll $(WIN64_OUT_DIR)/fpm-hash.dll $(WIN64_OUT_DIR)/fpm-pathcheck.dll $(WIN64_OUT_DIR)/fpm-probe.dll $(WIN64_OUT_DIR)/fpm-filehash.dll $(WIN64_OUT_DIR)/fpm-repack.dll $(WIN64_OUT_DIR)/fpm-rinex.dll $(WIN64_OUT_DIR)/fpm-metrics.dll $(WIN64_OUT_DIR)/fpm-fits.dll $(WIN64_OUT_DIR)/fpm-fastq.dll $(WIN64_OUT_DIR)/fpm-geo.dll $(WIN64_OUT_DIR)/fpm-selective.dll $(WIN64_OUT_DIR)/fpm-exif.dll $(WIN64_OUT_DIR)/fpm-dicom.dll $(WIN64_OUT_DIR)/fpm-1c.dll $(WIN64_OUT_DIR)/fpm-charset.dll $(WIN64_OUT_DIR)/fpm-hdf5.dll $(WIN64_OUT_DIR)/fpm-sign.dll $(WIN64_OUT_DIR)/fpm-ignore.dll $(WIN64_OUT_DIR)/fpm-convert.dll

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(WIN64_OUT_DIR):
	mkdir -p $(WIN64_OUT_DIR)

$(OUT_DIR)/zlib:
	mkdir -p $(OUT_DIR)/zlib

$(WIN64_OUT_DIR)/zlib:
	mkdir -p $(WIN64_OUT_DIR)/zlib

$(OUT_DIR)/zlib/%.o: $(ZLIB_DIR)/%.c | $(OUT_DIR)/zlib
	$(CC) $(CFLAGS_ZLIB) -I$(ZLIB_DIR) -c $< -o $@

$(WIN64_OUT_DIR)/zlib/%.o: $(ZLIB_DIR)/%.c | $(WIN64_OUT_DIR)/zlib
	$(CC_WIN64) $(WIN64_CFLAGS_ZLIB) -I$(ZLIB_DIR) -c $< -o $@

$(OUT_DIR)/fpm-manifest.so: fpm-manifest/fpm-manifest.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-xattr.so: fpm-xattr/fpm-xattr.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-notify.so: fpm-notify/fpm-notify.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-hash.so: fpm-hash/fpm-hash.cpp common/b3.h common/sha256.h common/md5.h common/crc32.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-pathcheck.so: fpm-pathcheck/fpm-pathcheck.cpp common/utf8.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-probe.so: fpm-probe/fpm-probe.cpp common/b3.h common/cls_detect.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-filehash.so: fpm-filehash/fpm-filehash.cpp common/b3.h common/sha256.h common/md5.h common/crc32.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-repack.so: fpm-repack/fpm-repack.cpp common/lang_detect.h common/cls_detect.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-rinex.so: fpm-rinex/fpm-rinex.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-metrics.so: fpm-metrics/fpm-metrics.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-fits.so: fpm-fits/fpm-fits.cpp common/gzip_stream.h $(ZLIB_OBJS) fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -DZ_SOLO -I. $< $(ZLIB_OBJS) $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-fastq.so: fpm-fastq/fpm-fastq.cpp common/gzip_stream.h $(ZLIB_OBJS) fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -DZ_SOLO -I. $< $(ZLIB_OBJS) $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-geo.so: fpm-geo/fpm-geo.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-selective.so: fpm-selective/fpm-selective.cpp common/lang_detect.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-exif.so: fpm-exif/fpm-exif.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-dicom.so: fpm-dicom/fpm-dicom.cpp common/sha256.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-1c.so: fpm-1c/fpm-1c.cpp common/sha256.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-charset.so: fpm-charset/fpm-charset.cpp common/utf8.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-hdf5.so: fpm-hdf5/fpm-hdf5.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-sign.so: fpm-sign/fpm-sign.cpp common/sha512.h common/blake2b.h common/ed25519.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-ignore.so: fpm-ignore/fpm-ignore.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-convert.so: fpm-convert/fpm-convert.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(WIN64_OUT_DIR)/fpm-manifest.dll: fpm-manifest/fpm-manifest.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-xattr.dll: fpm-xattr/fpm-xattr.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-notify.dll: fpm-notify/fpm-notify.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-hash.dll: fpm-hash/fpm-hash.cpp common/b3.h common/sha256.h common/md5.h common/crc32.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-pathcheck.dll: fpm-pathcheck/fpm-pathcheck.cpp common/utf8.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-probe.dll: fpm-probe/fpm-probe.cpp common/b3.h common/cls_detect.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-filehash.dll: fpm-filehash/fpm-filehash.cpp common/b3.h common/sha256.h common/md5.h common/crc32.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-repack.dll: fpm-repack/fpm-repack.cpp common/lang_detect.h common/cls_detect.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-rinex.dll: fpm-rinex/fpm-rinex.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-metrics.dll: fpm-metrics/fpm-metrics.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-fits.dll: fpm-fits/fpm-fits.cpp common/gzip_stream.h $(ZLIB_WIN64_OBJS) fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -DZ_SOLO -I. $< $(ZLIB_WIN64_OBJS) $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-fastq.dll: fpm-fastq/fpm-fastq.cpp common/gzip_stream.h $(ZLIB_WIN64_OBJS) fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -DZ_SOLO -I. $< $(ZLIB_WIN64_OBJS) $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-geo.dll: fpm-geo/fpm-geo.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-selective.dll: fpm-selective/fpm-selective.cpp common/lang_detect.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-exif.dll: fpm-exif/fpm-exif.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-dicom.dll: fpm-dicom/fpm-dicom.cpp common/sha256.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-1c.dll: fpm-1c/fpm-1c.cpp common/sha256.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-charset.dll: fpm-charset/fpm-charset.cpp common/utf8.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-hdf5.dll: fpm-hdf5/fpm-hdf5.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-sign.dll: fpm-sign/fpm-sign.cpp common/sha512.h common/blake2b.h common/ed25519.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-ignore.dll: fpm-ignore/fpm-ignore.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-convert.dll: fpm-convert/fpm-convert.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

clean:
	rm -rf build

riscv64: $(patsubst %,$(RISCV64_OUT_DIR)/fpm-%.so,$(FPM_PLUGINS))

$(RISCV64_OUT_DIR):
	mkdir -p $(RISCV64_OUT_DIR)

$(RISCV64_OUT_DIR)/zlib:
	mkdir -p $(RISCV64_OUT_DIR)/zlib

$(RISCV64_OUT_DIR)/zlib/%.o: $(ZLIB_DIR)/%.c | $(RISCV64_OUT_DIR)/zlib
	$(CC_RISCV64) $(CFLAGS_ZLIB) -I$(ZLIB_DIR) -c $< -o $@

$(RISCV64_OUT_DIR)/fpm-fits.so: fpm-fits/fpm-fits.cpp common/gzip_stream.h $(ZLIB_RISCV64_OBJS) fpm.h fpm-exports.map | $(RISCV64_OUT_DIR)
	$(CXX_RISCV64) $(CXXFLAGS) -DZ_SOLO -I. $< $(ZLIB_RISCV64_OBJS) $(LDFLAGS_SO) -o $@

$(RISCV64_OUT_DIR)/fpm-fastq.so: fpm-fastq/fpm-fastq.cpp common/gzip_stream.h $(ZLIB_RISCV64_OBJS) fpm.h fpm-exports.map | $(RISCV64_OUT_DIR)
	$(CXX_RISCV64) $(CXXFLAGS) -DZ_SOLO -I. $< $(ZLIB_RISCV64_OBJS) $(LDFLAGS_SO) -o $@

.SECONDEXPANSION:
$(RISCV64_OUT_DIR)/fpm-%.so: fpm-$$*/fpm-$$*.cpp fpm.h fpm-exports.map | $(RISCV64_OUT_DIR)
	$(CXX_RISCV64) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

