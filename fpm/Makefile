CXX ?= g++
CXXFLAGS ?= -O2 -fPIC -fno-exceptions -fno-rtti -fvisibility=hidden -Wall -Wextra
LDFLAGS_SO ?= -shared -Wl,--version-script=fpm-exports.map -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none -Wl,-z,relro,-z,now -s

CXX_WIN64 ?= x86_64-w64-mingw32-g++
WIN64_CXXFLAGS ?= -O2 -fno-exceptions -fno-rtti -fvisibility=hidden -Wall -Wextra -DFREEARC_WIN
WIN64_LDFLAGS_DLL ?= -shared -static-libgcc -static-libstdc++ -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s

OUT_DIR := build/linux
WIN64_OUT_DIR := build/win64

.PHONY: all win64 clean manifest xattr notify hash pathcheck probe filehash repack rinex metrics

all: manifest xattr notify hash pathcheck probe filehash repack rinex metrics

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

win64: $(WIN64_OUT_DIR)/fpm-manifest.dll $(WIN64_OUT_DIR)/fpm-xattr.dll $(WIN64_OUT_DIR)/fpm-notify.dll $(WIN64_OUT_DIR)/fpm-hash.dll $(WIN64_OUT_DIR)/fpm-pathcheck.dll $(WIN64_OUT_DIR)/fpm-probe.dll $(WIN64_OUT_DIR)/fpm-filehash.dll $(WIN64_OUT_DIR)/fpm-repack.dll $(WIN64_OUT_DIR)/fpm-rinex.dll $(WIN64_OUT_DIR)/fpm-metrics.dll

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(WIN64_OUT_DIR):
	mkdir -p $(WIN64_OUT_DIR)

$(OUT_DIR)/fpm-manifest.so: fpm-manifest/fpm-manifest.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-xattr.so: fpm-xattr/fpm-xattr.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-notify.so: fpm-notify/fpm-notify.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-hash.so: fpm-hash/fpm-hash.cpp common/b3.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-pathcheck.so: fpm-pathcheck/fpm-pathcheck.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-probe.so: fpm-probe/fpm-probe.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-filehash.so: fpm-filehash/fpm-filehash.cpp common/b3.h common/sha256.h fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-repack.so: fpm-repack/fpm-repack.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-rinex.so: fpm-rinex/fpm-rinex.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(OUT_DIR)/fpm-metrics.so: fpm-metrics/fpm-metrics.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(WIN64_OUT_DIR)/fpm-manifest.dll: fpm-manifest/fpm-manifest.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-xattr.dll: fpm-xattr/fpm-xattr.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-notify.dll: fpm-notify/fpm-notify.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-hash.dll: fpm-hash/fpm-hash.cpp common/b3.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-pathcheck.dll: fpm-pathcheck/fpm-pathcheck.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-probe.dll: fpm-probe/fpm-probe.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-filehash.dll: fpm-filehash/fpm-filehash.cpp common/b3.h common/sha256.h fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-repack.dll: fpm-repack/fpm-repack.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-rinex.dll: fpm-rinex/fpm-rinex.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

$(WIN64_OUT_DIR)/fpm-metrics.dll: fpm-metrics/fpm-metrics.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

clean:
	rm -rf build

