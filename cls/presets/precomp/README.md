# `precomp` External CLI Preset & Temp-Dir CLS Wrapper (`cls/presets/precomp/`)

If you need full **Precomp** container coverage beyond DEFLATE/ZLIB/GZIP/ZIP/PNG (such as JPG `Brunsli`/`packJPG`, MP3 `packMP3`, GIF, bzip2, PDF, or SWF streams via the external `precomp` CLI binary), you can either:

1. Use `arc.ini` `[External compressor:precomp]` directly, **or**
2. Compile [`cls-precomp.cpp`](cls-precomp.cpp) into a drop-in `cls-precomp.so` / `cls-precomp.dll` that runs `precomp` inside an isolated temporary directory (`-cn -oout.pcf in.dat` / `-r -oout.dat in.pcf`, because upstream `schnaader/precomp-cpp` requires `fseek`/`ftell` on disk files and does not support `stdin`/`stdout` pipes):

```bash
# Linux
g++ -O3 -shared -fPIC -std=c++11 -Isrc/Compression/_CLS \
  cls/presets/precomp/cls-precomp.cpp -ldl -o cls-precomp.so

# Windows x64 (MinGW)
x86_64-w64-mingw32-g++ -O3 -shared -std=c++11 -static-libgcc -static-libstdc++ \
  -Isrc/Compression/_CLS cls/presets/precomp/cls-precomp.cpp -o cls-precomp.dll
```

Place the resulting plugin alongside the `precomp` / `precomp.exe` CLI binary and `arc` / `unarc` / `unarc.dll`.

> For pure DEFLATE / ZLIB / GZIP / ZIP / PNG streaming **in-memory** without temporary files or external executables, prefer the bundled native [`cls-reflate`](../../cls-reflate/) plugin.
