CXX ?= g++
CXXFLAGS ?= -O2 -fPIC -fno-exceptions -fno-rtti -fvisibility=hidden -Wall -Wextra
LDFLAGS_SO ?= -shared -Wl,--version-script=fpm-exports.map -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none -Wl,-z,relro,-z,now -s

CXX_WIN64 ?= x86_64-w64-mingw32-g++
WIN64_CXXFLAGS ?= -O2 -fno-exceptions -fno-rtti -fvisibility=hidden -Wall -Wextra -DFREEARC_WIN
WIN64_LDFLAGS_DLL ?= -shared -static-libgcc -static-libstdc++ -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s

OUT_DIR := build/linux
WIN64_OUT_DIR := build/win64

.PHONY: all win64 clean manifest

all: manifest

manifest: $(OUT_DIR)/fpm-manifest.so

win64: $(WIN64_OUT_DIR)/fpm-manifest.dll

$(OUT_DIR):
	mkdir -p $(OUT_DIR)

$(WIN64_OUT_DIR):
	mkdir -p $(WIN64_OUT_DIR)

$(OUT_DIR)/fpm-manifest.so: fpm-manifest/fpm-manifest.cpp fpm.h fpm-exports.map | $(OUT_DIR)
	$(CXX) $(CXXFLAGS) -I. $< $(LDFLAGS_SO) -o $@

$(WIN64_OUT_DIR)/fpm-manifest.dll: fpm-manifest/fpm-manifest.cpp fpm.h | $(WIN64_OUT_DIR)
	$(CXX_WIN64) $(WIN64_CXXFLAGS) -I. $< $(WIN64_LDFLAGS_DLL) -o $@

clean:
	rm -rf build

