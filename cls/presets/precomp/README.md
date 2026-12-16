# precomp External CLI & `cls_stdio_bridge.hpp` Preset (`cls/presets/precomp/`)

If you need full **Precomp** container coverage beyond DEFLATE/ZLIB/GZIP/ZIP/PNG (such as JPG `packMP3`, bzip2, LZMA, or PDF streams via the external `precomp` CLI binary), you can either:

1. Use `arc.ini` `[External compressor:precomp]` directly, **or**
2. Compile [`cls-precomp.cpp`](cls-precomp.cpp) (~30 lines wrapping `precomp` via [`../../common/cls_stdio_bridge.hpp`](../../common/cls_stdio_bridge.hpp)) into a drop-in `cls-precomp.so` / `cls-precomp.dll`:

```bash
# Linux
g++ -O3 -shared -fPIC -std=c++11 -Isrc/Compression/_CLS -Icls/common \
  cls/presets/precomp/cls-precomp.cpp -lpthread -o cls-precomp.so

# Windows x64 (MinGW)
x86_64-w64-mingw32-g++ -O3 -shared -std=c++11 -static-libgcc -static-libstdc++ \
  -Isrc/Compression/_CLS -Icls/common cls/presets/precomp/cls-precomp.cpp -o cls-precomp.dll
```

Place the resulting plugin alongside the `precomp` / `precomp.exe` CLI binary and `arc` / `unarc` / `unarc.dll`.

> For pure DEFLATE / ZLIB / GZIP / ZIP / PNG without any external executable, prefer the bundled native [`cls-reflate`](../../cls-reflate/) plugin.

