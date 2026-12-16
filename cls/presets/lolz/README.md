# LOLZ Preset (`arc.ini` External Compressor)

Closed-source repacking tools such as **LOLZ** ship a **32-bit (`i386`) bridge DLL** (`cls-lolz.dll`) alongside **64-bit worker executables** (`lolz_x64.exe` and `cls-lolz_x64.exe` + `CLS.ini`).

Because FreeArc-c is **native 64-bit (`x86_64`)**:
- Legacy 32-bit `cls-lolz.dll` cannot be loaded in-process by 64-bit `arc.exe` / `unarc.dll`.
- Instead, FreeArc-c supports `header = 0` raw framing natively via `[External compressor:lolz]` directly driving `lolz_x64.exe` / `cls-lolz_x64.exe` — producing archives **100% compatible** with FreeArc `0.67`, modern `unarc.exe`, and `unarc.dll` (tested with `FAExtract`/Inno hosts too).
- When a native Linux port of the LOLZ CLI is placed next to `arc` / `unarc`, the exact same `[External compressor:lolz]` block (Unix placeholder escaping for `$$arcdatafile$$.tmp` / `$$arcpackedfile$$.tmp` is handled automatically by FreeArc-c) works on Linux as well.

See [arc.ini](arc.ini) in this folder for the drop-in configuration snippet.

