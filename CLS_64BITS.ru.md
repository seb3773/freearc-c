# Руководство по 64-битным плагинам CLS в FreeArc-c (Windows x64 и Linux)

> **Язык:** [English](CLS_64BITS.md) · **Русский**

Это руководство объясняет, как плагины **CLS (Compression Library Standard)** работают в **FreeArc-c**, почему по сравнению с устаревшим FreeArc `0.67` требуются выделенные **64-битные** сборки, как собирать и использовать поставляемый в комплекте набор плагинов ([`cls/`](cls/)), а также как написать собственный кроссплатформенный плагин CLS (или обернуть внешний CLI-инструмент через [`cls_stdio_bridge.hpp`](cls/common/cls_stdio_bridge.hpp)) для **Windows** и **Linux**.

---

## 1. Зачем нужны выделенные 64-битные фильтры CLS

В историческом FreeArc `0.67` файлы `Arc.exe`, `unarc.exe` и `unarc.dll` были **32-битными (`i386`)** бинарными файлами Windows. Поэтому распространяемые сообществом файлы `cls-*.dll` с FileForums и из старых репаков (например, `cls-lolz.dll`, `cls-srep.dll`, `cls-diskspan.dll`, 32-битные выпуски `cls-zstd.dll` и т. д.) почти все являются **32-битными (`PE32`) DLL**.

Поскольку **FreeArc-c** является нативно **64-битным (`x86_64` / `aarch64` / `riscv64`)**:
1. **Правило загрузчика ОС**: в Windows 64-битный исполняемый файл или DLL (`arc.exe`, `unarc.exe`, `unarc.dll`, `arc.sfx.exe`) **не может** выполнить `LoadLibrary` для 32-битной `.dll` внутри процесса (Windows корректно отклоняет такую загрузку). Для внутрипроцессной загрузки CLS требуются перекомпилированные **64-битные плагины `cls-*.dll`**.
2. **Закрытые 32-битные DLL-мосты (например, `cls-lolz.dll`)**: многие инструменты для репаков уже поставляются с **64-битным рабочим `.exe`** (`lolz_x64.exe` / `cls-lolz_x64.exe`) в паре с небольшой 32-битной DLL-мостом `cls-lolz.dll`, предназначенной для 32-битного `unarc`. В FreeArc-c пропустите 32-битную DLL-мост и вызывайте 64-битный `.exe` напрямую через `[External compressor:lolz]` с `header = 0` в `arc.ini` (готовый к копированию фрагмент находится в [`cls/presets/lolz/`](cls/presets/lolz/)).
3. **Настоящая поддержка CLS в Linux (`cls-*.so`)**: устаревший `C_CLS.cpp` был ограничен `#ifdef FREEARC_WIN`. В FreeArc-c `C_CLS.cpp` модернизирован (`CLS v0.10/v0.11`, `CLS_API_VERSION 11`), поэтому **Linux (`x86_64`, `ARM64`, `RISC-V 64`)** нативно загружает `cls-<name>.so` через `dlopen` / `dlsym(..., "ClsMain")`, обеспечивая полный паритет с Windows `cls-<name>.dll`.

> [!NOTE]
> **Почему нет плагина `cls-diskspan`:** устаревшая `cls-diskspan.dll` была костылём только для Windows, позволявшим разбивать непрерывные (solid) архивы по дискам без временного слияния на диске. **FreeArc-c нативно заменяет её на всех платформах** с помощью `-v<SIZE>[,<REST>]` (например, `arc a -v4200m,4480m -msrep+lzma data.arc files/`, резервируя место под бинарный файл установщика на первом диске и заполняя последующие тома `.002`, `.003`, ... до 4480 MiB), а `unarc` / `unarc.dll` / `libunarc.so` потоково читают тома `.001` / `.partN.arc` напрямую без предварительной сборки.

> **Напоминание о совместимости:** как и все внешние компрессоры, архивы, упакованные с помощью плагина CLS (`zstd`, `lz4` и т. д.), при распаковке требуют тот же `cls-<name>.dll` / `cls-<name>.so` (или совместимый декодер) — либо могут быть упакованы в единый самодостаточный SFX-файл с помощью **`--embed-cls` / `-ec`** ([`SFX_REFERENCE.md`](SFX_REFERENCE.md)). Встроенные кодеки (`lzma`, `tor`, `ppmd`, `grzip`, `tta`, `srep`, `rep`, `delta`, `dict`, `lzp`, `bcj`, `mm`) остаются встроены в каждый бинарный файл FreeArc-c и не требуют внешних плагинов.

---

## 2. Как FreeArc-c обнаруживает и запускает плагины CLS

FreeArc-c автоматически сканирует и загружает `cls-<method>.dll` (Windows x64) или `cls-<method>.so` (Linux), экспортирующие `ClsMain`, в следующем порядке каталогов (побеждает первое совпадение для имени метода):

0. **Временный каталог встроенных CLS в SFX** (только для SFX-бинарников, собранных с `--embed-cls` / `-ec`): распаковывается лениво в приватный временный каталог (`0700` на POSIX) при выполнении `x`/`e`/`t`/`p`, имеет строгий приоритет над любым внешним плагином в рабочем каталоге или каталоге исполняемого файла и выгружается/удаляется при выходе.
1. **Явный `--cls-dir=<dir>`** (флаг CLI для `arc`/`unarc`, проверяется сразу после любого встроенного каталога SFX, раньше всех автоматически обнаруженных каталогов).
2. **Каталог модуля** `unarc.dll` (`GetModuleHandleExW`) или `libunarc.so` (`dladdr`) — критически важно для Inno Setup / `FAExtract` или хост-приложений, чей `.exe` находится в другом каталоге, чем `unarc.dll`.
3. **Каталог исполняемого файла** `arc` / `unarc` / `arc.sfx` (`GetModuleFileNameW(NULL)` / `/proc/self/exe`).
4. **Каталог активного `arc.ini`** (обнаруженного автоматически или переданного через `-cfg=/path/to/arc.ini`).
5. **Системные пути библиотек Linux** (резервные): `/usr/local/lib/freearc` и `/usr/lib/freearc`.

### Ключевые гарантии времени выполнения
- **`arc.ini` не требуется:** положите `cls-zstd.dll` (Windows) или `cls-zstd.so` (Linux) рядом с `arc` / `unarc` и запускайте `arc a -mzstd ...` даже с `-cfg-` / `--no-config`.
- **Приоритет методов:** встроенный `srep` имеет приоритет для `srep`, если не передан флаг `--external-srep`. Для любого другого имени метода соответствующий плагин `cls-<name>` имеет приоритет над `[External compressor:<name>]` в `arc.ini` (потоковая обработка в памяти; ноль временных файлов для нативных кодеков — только опциональный путь CLI `.ini`/PrecompEXE в `cls-xtool` создаёт приватный временный каталог, удаляемый до возврата), что соответствует поведению FreeArc `0.67`.
- **Полная поддержка опкодов CLS v0.10/v0.11 и потокобезопасности:** поддерживаются `CLS_INIT` (`CLS_ID`, `CLS_VERSION`, `CLS_THREAD_SAFE`, опциональные для v0.11 `CLS_STREAM_MODE`, `CLS_DESC = 105` — однострочное описание, `CLS_HELP = 106` — краткая справка по использованию/параметрам), `CLS_DONE`, `CLS_PREPARE_METHOD`, `CLS_COMPRESS`, `CLS_DECOMPRESS`, `CLS_FLUSH`, опциональный для v0.11 `CLS_PROBE` (возвращает уверенность `0..100` по префиксу в памяти либо `CLS_ERROR_NOT_IMPLEMENTED = -2` для устаревших плагинов v0.10), `CLS_FULL_READ`/`CLS_PARTIAL_READ`, `CLS_FULL_WRITE`/`CLS_PARTIAL_WRITE`, `CLS_MALLOC`/`CLS_FREE`, `CLS_GET_PARAMSTR`/`CLS_SET_PARAMSTR`, `CLS_THREADS`, `CLS_MEMORY`, `CLS_DECOMPRESSION_MEMORY`, `CLS_DECOMPRESSOR_VERSION`, `CLS_BLOCK` и `CLS_EXPAND_DATA`. Плагины, не объявляющие `CLS_THREAD_SAFE = 1`, автоматически и безопасно сериализуются между рабочими потоками (`4x4`, многоблочная распаковка). v0.11 на 100% ABI-совместим с существующими плагинами v0.10 (вспомогательные функции хоста: `GetClsStreamMode()` / `GetClsPluginPath()` / `ProbeClsPlugin()` / `ListClsPlugins()` / `ShowClsPluginInfo()`, доступны через `arc --list-cls`, `arc --cls-info <name>`, опциональный `arc --auto-cls` и опциональные `arc --copy-cls` / `--auto-cls-copy`; см. также [`arc.groups.example`](arc.groups.example)).
- **Канонические заголовки и копии Rust FFI:** канонические заголовки CLS v0.11 находятся в `src/Compression/_CLS/` (`cls.h`, `cls.pas`, `freearc_cls.rs`); каталога `cls/include/` нет. Четыре Rust-крейта (`cls-orz`, `cls-paqi`, `cls-pco`, `cls-precomp2`) содержат побайтово идентичные локальные копии `freearc_cls.rs` (включая `CLS_DESC` / `CLS_HELP` и `ClsPlugin::DESC` / `ClsPlugin::HELP`), которые необходимо поддерживать в синхронизации.
- **Контракт потоковых ошибок:** плагин может записать проверенные фрагменты до возврата отрицательного кода ошибки на усечённом/повреждённом входе (например, `brotli`, `lzma2`, `zlib`, `pcap`). Хосты ОБЯЗАНЫ отбрасывать частично записанный вывод при любом отрицательном возврате из `CLS_COMPRESS`/`CLS_DECOMPRESS`/`CLS_PROBE`. Коды возврата `-9` (`CLS_ERROR_NO_MORE_DATA_REQUIRED`) из callback-функций чтения пробрасываются дословно; в `CLS_PROBE` вызов `CLS_PARTIAL_READ` может вернуть `-2` (плагины переключаются на `CLS_FULL_READ`).
- **Оценки потребления памяти по умолчанию для тяжёлых плагинов (сжатие / распаковка):** `glza` ~1 110 / 28 MiB (`r=`), `mesh` 704 / 448 MiB (`b=`), `mcm` 546 / 506 MiB (`b=`), `ktx2` 448 / 640 MiB (`b=`), `cso` 400 / 272 MiB (`b=`), `lz6` 395 / 48 MiB (`b=`), `nest` 384 / 320 MiB (`b=`), `ppa` 320 / 304 MiB (`b=`), `pco` 96 / 304 MiB (`maxout=`), `wwise` 160 / 448 MiB.

---

## 3. Сборка и использование встроенных плагинов (`cls/`)

Каталог [`cls/`](cls/) содержит переносимые, самодостаточные нативные плагины CLS v0.10/v0.11, собираемые напрямую из включённых в репозиторий исходников в [`cls/third_party/`](cls/third_party/):

| Плагин | Upstream / движок | Типичное применение | Сильные стороны |
|---|---|---|---|
| [`cls-zstd`](cls/cls-zstd/) | [`facebook/zstd`](https://github.com/facebook/zstd) v1.6.0 | Общие данные, сборки, повседневные архивы | Сбалансированное потоковое сжатие от быстрого до высокого (`l=1..22`, `ldm`, MT) |
| [`cls-lz4`](cls/cls-lz4/) | [`lz4/lz4`](https://github.com/lz4/lz4) v1.12.0 | Временные бэкапы, распаковка в реальном времени / быстрая | Сверхбыстрое сжатие и распаковка на скорости в несколько ГБ/с |
| [`cls-zpaq`](cls/cls-zpaq/) | [`zpaq/zpaq`](https://github.com/zpaq/zpaq) (`libzpaq` v7.15) | Компактные / сложные архивы с максимальным сжатием | Контекстное смешивание с высоким коэффициентом (`0..5`, строгий формат уровня 2, JIT на x64) |
| [`cls-brotli`](cls/cls-brotli/) | [`google/brotli`](https://github.com/google/brotli) v1.2.1 | Веб-ресурсы, JSON/HTML/JS/CSS, текст | Отличный коэффициент на тексте/HTML/JSON/JS (`q=0..11`, `:t`, большое окно) |
| [`cls-bzip3`](cls/cls-bzip3/) | [`iczelia/bzip3`](https://github.com/iczelia/bzip3) v1.5.5 | Текстовые корпусы, деревья исходников, логи | Сильное сжатие BWT+LZP+CM (`BZ3v1`, плагин LGPL-3.0-or-later) |
| [`cls-lizard`](cls/cls-lizard/) | [`inikep/lizard`](https://github.com/inikep/lizard) v2.2 | Конвейеры быстрой распаковки, сильнее LZ4 | Быстрый LZ + опциональный Хаффман (`10..49`) с распаковкой на ГБ/с |
| [`cls-lzav`](cls/cls-lzav/) | [`avaneev/lzav`](https://github.com/avaneev/lzav) v7.2 | Легковесные общие потоки | LZ с минимальным следом в памяти (`default`/`hi`) и откатом к raw |
| [`cls-bcm`](cls/cls-bcm/) | [`encode84/bcm`](https://github.com/encode84/bcm) + [`libsais`](https://github.com/IlyaGrebnov/libsais) | Текст и однородные бинарные потоки | Компактный потокобезопасный BWT+CM (`BCM!`, без глобальных переменных) |
| [`cls-bitshuffle`](cls/cls-bitshuffle/) | [`kiyo-masui/bitshuffle`](https://github.com/kiyo-masui/bitshuffle) | Тензоры Float32/64, `.npy`, структуры с фиксированным шагом | Транспонирование бит SSE2/NEON (`mode=bit`, по умолч.) + опц. byte-shuffle+delta на чистом C99 (`mode=bytedelta`, `stride=auto\|1..64`) |
| [`cls-reflate`](cls/cls-reflate/) | [`madler/zlib`](https://github.com/madler/zlib) + [`ebiggers/libdeflate`](https://github.com/ebiggers/libdeflate) | Префильтр `.zip`, `.docx`, `.apk`, `.png`, `.gz` | Потоковый пре-декомпрессор без потерь для ZIP/GZIP/ZLIB/PNG-`IDAT` |
| [`cls-base64`](cls/cls-base64/) | [`aklomp/base64`](https://github.com/aklomp/base64) | XML/JSON/MIME/SQL со встроенным Base64 | Структурный пре-декодер Base64 без потерь для XML/JSON/MIME (SIMD + синергия `base64+reflate`) |
| [`cls-uharc`](cls/cls-uharc/) | [`seb3773/uharc`](https://github.com/seb3773/uharc) 0.6b | Старые архивы UHARC, небольшие смешанные пакеты | Блочный UHARC ALZ (`m1`–`m3`), PPM-II (`mx`), LZP (`mz`), фильтры EXE/MM |
| [`cls-sqx`](cls/cls-sqx/) | [`seb3773/Squeez-c`](https://github.com/seb3773/Squeez-c) 2.0 | Устаревшие профили SQX, текст (PPMd), WAV, общие архивы | Блочный SQX v1.1/v2.0 (`SQX1`, `m=1..7` LZH/Audio/PPMd/Ultra, `fmt=11\|20`, `d=32k..64m`, `order=2..16`, `mem=1..256`, `b=64k..64m`, `verify=0\|1`, откат к raw, чистый C99) |
| [`cls-rz`](cls/cls-rz/) | [`seb3773/RZ-c`](https://github.com/seb3773/RZ-c) 1.03.7 | Архивы общего назначения с высоким сжатием, смешанные/мультимедиа/x86 | Чанковый Razor RZ 1.03.7 (`RZC1`, `d=`/`w=1m..1023m`, `b=64k..64m`, `verify=0\|1`, сохранение без сжатия при невыигрыше, чистый C11) |
| [`cls-nintendo`](cls/cls-nintendo/) | Оригинальный чистый C11 (MIT) | ROM и ресурсы Nintendo (`.szs`, `.sarc`, `.bfres`, `.bclim`, `.arc`) | Побайтово точный прекомпрессор **Yaz0 / Yay0 / MIO0** (+ явный `fmt=lz10\|lz11`), непрерывный `raw` + компактный `recipe` (`NTD1`, `verify=0\|1`, `CLS_THREAD_SAFE = 1`) |
| [`cls-wavpack`](cls/cls-wavpack/) | [`dbry/WavPack`](https://github.com/dbry/WavPack) (`libwavpack`) | Float32 `.wav`, `.aiff`, RF64/BW64, сырой PCM | Потоковый побитово точный WAV PCM/float32 (RIFF/RF64/BW64), AIFF/AIFF-C и аудио `raw=` (`f`/`d`/`h`/`hh`, `x=0..6`) |
| [`cls-kanzi`](cls/cls-kanzi/) | [`flanglet/kanzi-cpp`](https://github.com/flanglet/kanzi-cpp) v2.6.0 | Логи, текст, структурированные бинарники, ДНК | Многостадийные преобразования + энтропия BWT/FPAQ/CM/TPAQ (`l=0..9`, `t=`, `e=`, `b=`, `check=`) |
| [`cls-nanozip`](cls/cls-nanozip/) | [`YadeWira/nanozip-re`](https://github.com/YadeWira/nanozip-re) (MIT) | Устаревшие профили NanoZip на смешанных данных | Внутрипроцессные движки NanoZip (`f`/`F`/`d`/`D`/`o`/`O`/`c`: `lzpf`/`lzhd`/`optimum`/`CM`, `mem=`, `b=`, сериализован `CLS_THREAD_SAFE = 0`) |
| [`cls-precomp`](cls/cls-precomp/) | [`schnaader/precomp-cpp`](https://github.com/schnaader/precomp-cpp) (Apache-2.0 + кодеки) | Прекомпрессия PDF/SWF/ZIP/PNG/JPG/MP3/GIF | Внутрипроцессный / в-памяти VFS `precomp` (`preflate`, `Brunsli`/`PackJPG`, `PackMP3`, `giflib`, `bzip2`; блочный режим `-cn`, `CLS_THREAD_SAFE = 0`) |
| [`cls-xtool`](cls/cls-xtool/) | [`Razor12911/xtool`](https://github.com/Razor12911/xtool) + [`xtool-plugins`](https://github.com/Razor12911/xtool-plugins) C++17 порт | Игровые репаки (Oodle/Zstd/LZ4/Zlib/`.ini`) | Потокобезопасная прекомпрессия (`preflate`, `LZ4`/`LZ4F`, `Zstd`, `LZO1x`, CPU `GDeflate`, `CRILAYLA`, `LZ4Dunia`, крипто, игровые парсеры, CLI `.ini` + `PrecompEXE`, загрузчик Oodle, плагины `_PrecompFuncs`; усиленный `XTPK` v1) |
| [`cls-zlib`](cls/cls-zlib/) | [`madler/zlib`](https://github.com/madler/zlib) v1.4 | Классические zlib-совместимые архивы | Классический потоковый RFC 1950 zlib (`l=0..9`, `m=1..9`, `w=8..15`, `s=`, `CLS_THREAD_SAFE = 1`) |
| [`cls-bsc`](cls/cls-bsc/) | [`inikep/libbsc`](https://github.com/inikep/libbsc) v3.4.1 | Структурированные логи, JSON, CSV, текстовые БД | Высокоскоростной BWT и Sort Transform `ST3`–`ST8` + LZP + QLFC (`m=6:e=2` отлично работает на структурированных логах/JSON/CSV; `CLS_THREAD_SAFE = 1`) |
| [`cls-lzma2`](cls/cls-lzma2/) | [`conor42/fast-lzma2`](https://github.com/conor42/fast-lzma2) v1.2.1 (через [`YadeWira/ultra-fast-lzma2`](https://github.com/YadeWira/ultra-fast-lzma2)) | Параллельное высокоэффективное сжатие общих / игровых данных | Параллельный LZMA2 с radix-MF (`l=1..10`, `high`/`ultra`, `d=`, `t=`, `ov=`, `strategy=`; более быстрое MT-кодирование и чистый `CLS_THREAD_SAFE = 1`) |
| [`cls-webp`](cls/cls-webp/) | [`webmproject/libwebp`](https://github.com/webmproject/libwebp) v1.6.0 | Фото-подобные 24/32-битные `.bmp`, `.tga`, RGBA-текстуры | Контейнерный фильтр VP8L без потерь для естественных/фото-подобных 24/32-битных BMP/TGA и текстур `raw=` RGBA/BGR (100% побитово точные заголовки и `exact=1`; `CLS_THREAD_SAFE = 1`) |
| [`cls-unpackmp2`](cls/cls-unpackmp2/) | C99-порт от [`seb3773`](https://github.com/seb3773) (реконструирован из [`Shegorat/cls-unpackmp2`](https://github.com/Shegorat/cls-unpackmp2), BSD-3-Clause) | Аудиопотоки `.mp2` MPEG Layer II | Потоковый прекомпрессор MP2 Layer II (совместим по формату `.um2` с устаревшим `cls-unpackmp2-x64.dll`; `fpb=1..65535`, `CLS_THREAD_SAFE = 1`; уступает по сжатию `cls-mp12`, если совместимость со старым `.um2` не нужна) |
| [`cls-mp12`](cls/cls-mp12/) | C99-порт движка Layer I/II из [`YadeWira/PMPA`](https://github.com/YadeWira/PMPA) (MIT) | Аудио `.mp1` / `.mp2` MPEG Audio Layer I и II | Прямой рекомпрессор MPEG-1/2 Layer I и II без потерь с контекстно-смешанным арифметическим кодером (`b=64k..64m`, `minrun=1..16`, `verify=0\|1`, `raw=`, `MP12` v1 с двойным CRC-32; сжимает MP1/MP2 самостоятельно и превосходит `-munpackmp2+lzma` на MP2; `CLS_THREAD_SAFE = 1`) |
| [`cls-dds`](cls/cls-dds/) | Самодостаточный чистый C99 | Игровые текстуры и мипмапы `.dds` **BC1–BC7** (вкл. **BC6H** DXGI 94–96, **BC7** DXGI 97–99) | Потоковый прекомпрессор DDS BC1–BC7 (сохраняет заголовки 128/148B побитово точно, `auto` по умолчанию, `delta`/`nodelta`/`bytesplit`, `bc1`–`bc7`, `raw=`, `DDSP` v2 с чтением v1, `CLS_PROBE`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-pcap`](cls/cls-pcap/) | Самодостаточный чистый C99 | Сетевые и CAN-дампы `.pcap` / `.pcapng` | Потоковый прекомпрессор Classic PCAP (LE/BE, мкс/нс) и PCAPNG (LE/BE, SHB/IDB/EPB/SPB) (64-битные метки времени DoD, разделение заголовок/данные, группировка по длине, `PCPP` v1 CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-lzham`](cls/cls-lzham/) | [`richgel999/lzham_codec_devel`](https://github.com/richgel999/lzham_codec_devel) v1.1 (Public Domain / MIT) | Устаревшие игровые архивы с быстрой распаковкой | Устаревший LZ+Хаффман+арифметический кодер с быстрой распаковкой (`l=0..4`, `d=15..29`, `u=`, `t=`, `x`, `LZH1`, `CLS_THREAD_SAFE = 1`; `cls-zstd` обычно быстрее и сильнее на современных архивах) |
| [`cls-ecm`](cls/cls-ecm/) | [`RDCH106/ECM`](https://github.com/RDCH106/ECM) (`ecm.c`, автор Neill Corlett, GPL-3.0-or-later) | Сырые образы дисков CD-ROM `.bin` / `.img` | Потоковый прекомпрессор CD-ROM `.bin`/`.img` (убирает sync/EDC/ECC в Mode 1 / Mode 2 XA Form 1 и 2 с памятью O(1), проверка EDC всего потока, `CLS_THREAD_SAFE = 1`) |
| [`cls-brunsli`](cls/cls-brunsli/) | [`google/brunsli`](https://github.com/google/brunsli) + [`google/brotli`](https://github.com/google/brotli) (MIT) | Фотографии и коллекции `.jpg` (`$jpg`) | Специализированный компрессор/рекомпрессор `$jpg` без потерь (~20–22% экономии JPEG, в 2–3 раза быстрее PackJPG/Lepton, парсер маркеров EXIF/progressive, `brotli=0\|1`, `verify=0\|1`, `BRN1` CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-balrogg`](cls/cls-balrogg/) | [`iczelia/balrogg`](https://github.com/iczelia/balrogg) (GPL-3.0) | Аудио `.ogg` (`$ogg`/Opus), `.mp3`, `.mod`/`.it`/`.s3m`/`.xm` | Внутрипроцессный рекомпрессор без потерь `Ogg Vorbis` (`$ogg`) / `Opus` / `MP3` / `MOD` / `IT` / `S3M` / `XM` (чистый C99 SSE2/AVX2/PCLMUL/CRC-32C, `l=1..20`, сканер многопоточных Ogg, `BLG1` CRC-32, сериализован `CLS_THREAD_SAFE = 0` + мьютекс ОС) |
| [`cls-lzo`](cls/cls-lzo/) | [Oberhumer LZO 2.10](http://www.oberhumer.com/opensource/lzo/) (GPL-2.0-or-later) | Быстрое сжатие в реальном времени и совместимость со старым `cls-lzo` | Потоковая поддержка всех 9 алгоритмов LZO 2.10 (`lzo1`/`1a`/`1b`/`1c`/`1f`/`1x`/`1y`/`1z`/`2a`, `b=4k..256m`, `l=`, усиленный `LZOC` v1 CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-packpnm`](cls/cls-packpnm/) | [`packjpg/packPNM`](https://github.com/packjpg/packPNM) (LGPL-3.0) | Несжатые `.bmp`, `.ppm` (`P6`), `.pgm` (`P5`), `.pbm` (`P4`) | Специализированный рекомпрессор BMP/PNM без потерь (HDR отключён; `b=64k..256m`, `min=64..16m`, `bmp=0\|1`, `pnm=0\|1`, `verify=0\|1` с откатом к raw, усиленный `PPN1` v1 с CRC-32 на запись, сериализован `CLS_THREAD_SAFE = 0`) |
| [`cls-glza`](cls/cls-glza/) | [`kidq330/GLZA`](https://github.com/kidq330/GLZA), автор Kennon Conrad (Apache-2.0) | Текст, исходный код, JSON/XML, структурированные записи | Грамматический компрессор на чистом C с препроцессором cap/delta (`b=4k..256m`, `r=`, `x`, `d=`, `l=`, `c=`, `m=`, `w=`, `p=`, `o=`; быстрая распаковка с малым объёмом ОЗУ, усиленный `GLZ1` v1 с двойным CRC-32 до декодирования, сериализован `CLS_THREAD_SAFE = 0`) |
| [`cls-raw16`](cls/cls-raw16/) | [`team-charls/charls`](https://github.com/team-charls/charls) (JPEG-LS, BSD-3-Clause) | 8/16-битные TIFF, FITS, PGM/PPM-16, сырые DEM/карты высот (`.hgt`/`.r16`) | Фильтр без состояния JPEG-LS без потерь (`NEAR=0`), побитово точно сохраняющий заголовки (`b=64k..256m`, `tiff`/`fits`/`pnm`, `raw=WxH:bpp=16:be=1:signed=1`, `verify=0\|1`, `R161` v1 двойной CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-cso`](cls/cls-cso/) | Самодостаточный + включённые `preflate` (Apache-2.0) и `lz4` (BSD-2-Clause) | Образы дисков PSP/PS2 `.cso` (v1/v2) и `.zso` | Прекомпрессор без состояния CSO v1/v2 и ZSO v1 без потерь (разворачивает сектора в один непрерывный поток ISO для `srep+lzma`, побитово точно сохраняет заголовки/индекс/выравнивание `index_shift`, `CSO1` v1 двойной CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-ktx2`](cls/cls-ktx2/) | Самодостаточный + включённые `zstd` (BSD-3-Clause), `zlib` и miniz 2.2.0 (MIT) | Текстуры Khronos / glTF `.ktx2` | Прекомпрессор без состояния KTX2 без потерь (разворачивает мипы Zstd и ZLIB/miniz, восстанавливает исходные фреймы побитово точно, BasisLZ копируется как есть, `KT2P` v1 двойной CRC-32, `CLS_PROBE`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`) |
| [`cls-wwise`](cls/cls-wwise/) | ww2ogg 0.24 (BSD) + WavPack (BSD) + balrogg (GPL-3.0) | Wwise `.wem`/`.bnk`, FSB5 PCM | Прекомпрессор Wwise/FSB5 без потерь (WavPack для PCM, balrogg для Wwise Vorbis и Wwise Opus `0x3040`/`0x3041` моно/стерео/многоканальный, побитово точное восстановление изменённых пакетов, `opus=0\|1`, `WWAV` v1 двойной CRC-32, `CLS_PROBE`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 0`) |
| [`cls-mesh`](cls/cls-mesh/) | Включённый [zeux/meshoptimizer](https://github.com/zeux/meshoptimizer) v1.3 (`f098fa617d9e063e47b1729a05bd15ba6e1db9e7`, MIT) + пробный кодировщик LZMA SDK 25.01 из репозитория (`src/Compression/LZMA2/sdk25/lzma_fastenc.c`, public domain) | Меши glTF 2.0 / GLB, ассеты `EXT_meshopt_compression` и `KHR_meshopt_compression`, сырые буферы вершин/индексов | Прекомпрессор мешей без потерь (разворачивает view, сжатые meshopt, с точной проверкой повторного кодирования и защитами плотности/float32, кодирует однозначные несжатые целочисленные/индексные view с откатом к сохраняющей порядок последовательности, base64-буферы `.gltf`, явная разметка сырых данных `vtx=`/`idx=`; атрибутные view float32 остаются raw; безусловная проверка всего файла на всех путях преобразования (GLB, JSON и явная raw-разметка): метаданные `<= 512 B`, encode-only glTF/GLB обязан сэкономить `>= 128 B`, каждый кандидат проходит детерминированный однопоточный тест LZMA1 в пределах `+64 B` от исходного теста, иначе raw-копия; потоковая raw-копия; `MSH1` v1 двойной CRC-32, `CLS_PROBE`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`) |
| [`cls-minecraftw`](cls/cls-minecraftw/) | Самодостаточный (идея кривой Гильберта из [`ChaoticTrials/sbk`](https://github.com/ChaoticTrials/sbk), MIT) + включённые `preflate` и `lz4` | Файлы миров Minecraft Java Anvil / McRegion (`.mca`, `.mcr`) | Прекомпрессор без состояния `.mca`/`.mcr` без потерь (gzip/zlib через `preflate`, raw, Java `LZ4BlockOutputStream` типа 4; переупорядочивание чанков по **кривой Гильберта 32×32** + разделение данных и метаданных; побитово точно сохраняет заголовки, выравнивание и пропуски; `MCW1` v1 двойной CRC-32, `CLS_PROBE`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`) |
| [`cls-balz`](cls/cls-balz/) | Ilya Muravyov BALZ v1.20 (Public Domain) | Общие / текстовые / x86 PE-бинарники (классический FreeArc ROLZ) | Сверхкомпактный ROLZ + CM + E8/E9 без состояния (`l=0\|1` / `x` макс., `e8e9=0\|1`, `b=64k..32m`, усилены strict-aliasing/проверки границ, `BLZ1` v1 двойной CRC-32, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-orz`](cls/cls-orz/) *(опц. Rust)* | [`richox/orz`](https://github.com/richox/orz) v1.6.1 (`29414c6`, MIT / Apache-2.0) | Быстрое сжатие общих / текстовых архивов (ROLZ + MTF + Хаффман) | Высокоскоростной порт ROLZ на стабильном Rust (`l=0..2`, ~13× быстрее `zstd -19` при сопоставимом сжатии на `enwik8`, `ORZ1` v1 двойной CRC-32, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`). Сборка: `make cls-rust` или `make -C cls orz` |
| [`cls-paqi`](cls/cls-paqi/) *(опц. Rust)* | [`baiango/paqi`](https://github.com/baiango/paqi) (`cc92e36216d6`, MIT-0) | Побайтово точные baseline JPEG и несжатые BMP/PPM/TGA | 2D-кодек смешивания контекстов без `image`/AV2 (`mode=auto\|jpeg\|pix`, `verify=0\|1`, `max=1m..256m`, `PAQI` v1 двойной CRC-32, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`). **Только побайтово точные форматы** (PNG/TIFF/WebP/progressive JPEG → `REC_RAW`). Сборка: `make cls-rust` или `make -C cls paqi` |
| [`cls-hatanaka`](cls/cls-hatanaka/) | GSI RNXCMP ver.4.1.0 ([`valgur/hatanaka`](https://github.com/valgur/hatanaka), `1a20699`, GSI Terms) | Файлы наблюдений GNSS RINEX 2/3/4 (`.rnx`, `.??o`) | Реентерабельный Hatanaka `rnx2crx`/`crx2rnx` на чистом C99 (`ep=`, `skip=`, `crlf=`, `verify=`, фиксированная детерминированная дата CRINEX, `CRX1` v1 двойной CRC-32, `CLS_PROBE` `95`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`) |
| [`cls-mcm`](cls/cls-mcm/) | [`mathieuchartier/mcm`](https://github.com/mathieuchartier/mcm) v0.84 (`1c44c95`, GPL-3.0) | Универсальный **CM** (текст, C/исходники, x86 ELF/PE, смешанные данные) | Адаптированный движок контекстного смешивания на C++17 (режимы `t`/`f`/`m`/`h`/`x`/`s`, `l=0..10`, `b=`, `maxout=`, `lzp=`, `filt=`, `verify=`, усиленный `MCM1` v1 двойной CRC-32, побайтово идентичный x86_64 SSE2 ↔ ARM64 scalar, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`; **примечание:** не совместим по формату со старой закрытой 32-битной `cls-mcm.dll`) |
| [`cls-lz6`](cls/cls-lz6/) | [`YadeWira/lz6`](https://github.com/YadeWira/lz6) v2.5.0 (`fff97bf`, только `lib/`: MIT + BSD-2-Clause) | Универсальный LZ/seq/HC2 (уровень сжатия класса LZMA, распаковка ~1–3 ГБ/с) | Обёртка над библиотекой на чистом C99 (без GPL-файлов из `programs/`; для `entropy/*.c` принудительно `-O2`, `-DXXH_NAMESPACE=LZ6_`; режимы `seq` `-2`/`-1`/`1..15`, `hc2` `1..15`, `lz` `0..15`, `LZ61` v1 двойной CRC-32, побайтово идентичный `x86_64` ↔ `Win64` ↔ `ARM64`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-zxc`](cls/cls-zxc/) | [`hellobertrand/zxc`](https://github.com/hellobertrand/zxc) v1.1.0 (`bc4df80`, BSD-3-Clause + rapidhash MIT) | Универсальный асимметричный компрессор (быстрая распаковка, уровни `1..7`) | Обёртка над библиотекой на чистом C17 с динамической диспетчеризацией SIMD (SSE2/AVX2/AVX-512 на x86_64, NEON на ARM64), `l=1..7`, `b=64k..64m`, `chk=0\|1`, `ZXC1` v1 двойной CRC-32 (`cls_crc32.h`), `CLS_PROBE = -2`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1` |
| [`cls-misa77`](cls/cls-misa77/) | [`welcome-to-the-sunny-side/misa77`](https://github.com/welcome-to-the-sunny-side/misa77) v0.9.1 (`5769bd9b`, MIT) | Общие архивы «одна запись — много чтений» (сверхбыстрая распаковка, постоянное ОЗУ при сжатии) | Обёртка на чистом C99 (динамическая диспетчеризация SSE2/AVX2 со строгим порядком линковки SSE2 перед AVX2, NEON на ARM64, ELF `.S` ядра распаковки на Linux x86_64/ARM64, безопасный C++ на Win64; `l=1..6` чистый LZ, `l=11..13` LZ+Entropy, `b=64k..64m`, зафиксированный формат pre-1.0 внутри усиленного `M771` v1 двойной CRC-32, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-wlz4`](cls/cls-wlz4/) | [`icodywu/WZIP`](https://github.com/icodywu/WZIP) (`WLZ4` v1.3.0, `51865d5`, BSD-2-Clause) | Многооконные байт-выровненные общие архивы с быстрой распаковкой (`~1.5–2.7 ГБ/с` с проверкой, мало ОЗУ) | Обёртка на чистом C99 над `WLZ4.c` (ноль зависимостей; зависящие от длины окна 256 Б / 32 КиБ / 8 МиБ, `l=-2..12` / `fast` / `lazy`, `b=64k..64m` по умолчанию `8m`, только безопасный `WLZ_Decompress()`, усиленный `WLZ1` v1 двойной CRC-32, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-flac`](cls/cls-flac/) | Самодостаточный движок RFC 9639 на чистом C99 (FreeArc-c) | Аудиопотоки **`.flac`** без потерь (16/24-бит, `1–8` кан., метаданные/MD5 сохраняются дословно) | Побитово точный прекомпрессор FLAC → `RIFF` `WAVE` + компактный рецепт (`0.1–0.5%` от WAV) с побайтовой самопроверкой сжатия (`b=64k..64m`, `FLC1` v1 двойной CRC-32, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`; цепочка `-mflac+tta` для 16-бит или `-mflac+wavpack` для 24-бит) |
| [`cls-zipnn`](cls/cls-zipnn/) | Самодостаточный чистый C99 (вдохновлён [`zipnn/zipnn`](https://github.com/zipnn/zipnn), Apache-2.0) | Веса ИИ-моделей: **`.safetensors`**, **`.gguf`** v2/v3, сырые **BF16 / FP16 / FP32** блобы | Разделение байтовых плоскостей экспоненты/знака/мантиссы без потерь в стиле ZipNN (автоопределение `.safetensors` и `.gguf` v2/v3, сохраняет заголовки/метаданные/квантованные тензоры дословно, опциональный `raw=bf16\|fp16\|fp32`, `b=64k..64m`, `ZNN1` v1 двойной CRC-32, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`; цепочка `-mzipnn+zstd:3` или `-mzipnn+lzma:16m`) |
| [`cls-nest`](cls/cls-nest/) | Самодостаточный + включённые `preflate` (Apache-2.0), `brunsli`/`brotli` (MIT), `zstd` (BSD-3-Clause) | Вложенные контейнеры (`.zip`/`.docx`/`.apk`/`.epub`, `.tar.gz`, `.tar.zst`, `.tar.Z`, `.png`, `.jpg`, `.pcx`, Ascii85) | Рекурсивный побитово точный прекомпрессор с разделением на 3 потока `data`/`meta`/`coded` (`b=64k..256m`, `depth=1..8`, `maxexp=1m..512m`, `zip`/`gz`/`tar`/`png`/`zstd`/`jpeg`/`base85`/`lzw`/`rle`, опц. `eol=0\|1`/`swap16=0\|1`, `brotli=0\|1`, `verify=0\|1`, `flat=0\|1`; без WOFF, `NST1` v1 двойной CRC-32, `CLS_THREAD_SAFE = 1`) |
| [`cls-decalpha`](cls/cls-decalpha/) | Самодостаточный clean-room C99 | 64-битные бинарники DEC Alpha ELF/COFF | Биективный фильтр 21-битных смещений переходов `BR`/`BSR` (`0x30`/`0x34`) (`b=64k..256m`, `ALP1` v1 двойной CRC-32, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`) |
| [`cls-dispack`](cls/cls-dispack/) | [`YadeWira/PArc`](https://github.com/YadeWira/PArc) `parc_dispack` (`9f160f23`, MIT; порт на чистом C99) | Бинарники x86 / x86-64 (PE32/PE64, ELF32/ELF64, сырые дампы) | 8-поточный фильтр разделения инструкций (`b=64k..64m`, `mode=auto\|32\|64`, пропускает .NET, упреждение 64 КиБ между блоками, эвристика плотности вызовов на 4 КиБ, `DSP1` v1 двойной CRC-32, откат к `REC_RAW`, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 13`, `CLS_THREAD_SAFE = 1`; **~11%** меньше, чем `exe+lzma:16m` на ELF64/PE64; не совместим по формату со старым закрытым `dispack070`) |
| [`cls-precomp2`](cls/cls-precomp2/) *(опц. Rust)* | [`darkskygit/precomp2`](https://github.com/darkskygit/precomp2) v0.3.4 (`ba299bc`, Apache-2.0) | PNG RGBA (`alpha==0` → WebP без потерь), потоки PDF, JPEG/Lepton, Deflate/Gzip/Zip/SWF, Base64, bzip2, UnityFS | Первый продакшн Rust-плагин CLS (`freearc_cls.rs`, `PC21` v1 двойной CRC-32, блочное чтение по `256 KiB`, по умолчанию `pngwebp=1`/`pdfpred=1`, `recover=false`, `CLS_THREAD_SAFE = 1`, `CLS_PROBE`, `CLS_STREAM_MODE`). Собирается отдельно: `make -C cls precomp2` (требуется Cargo + загрузка из git; Win64 использует API-set DLL из Windows 8+/10+ от Rust `std`) |
| [`cls-paia`](cls/cls-paia/) *(опц. Free Pascal)* | [`YadeWira/PAIA`](https://github.com/YadeWira/PAIA) (`73b28a4`, MIT) | Анимированные и упакованные изображения: **GIF**, **WebP** (`VP8L`/`VP8`), **FLI/FLC**, **ANI**, **IFF ANIM**, **FLIF** | Первый продакшн плагин CLS v0.11 на Free Pascal (`cls.pas`, исправление кучи Win64 DLL `paiaheap`, `cthreads` на Unix, `PAI1` v1 двойной CRC-32, чтение срезами по `256 KiB`, `CLS_PROBE` для всех 6 форматов, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`; C-модели пикселей слинкованы без `libgcc`/`libstdc++`). Собирается отдельно: `make -C cls paia` |
| [`cls-ppa`](cls/cls-ppa/) *(опц. Free Pascal)* | [`YadeWira/PPA`](https://github.com/YadeWira/PPA) v0.9.5 (`960a6dd`, MIT) | **PNG**, **APNG**, **MNG**, **JNG**, **Apple CgBI** | Рекомпрессор семейства PNG с замороженным форматом 0.9.0 (`cls.pas`, исправление кучи Win64 DLL `ppaheap`, `cthreads` на Unix, `NeutralizeEnv`, `build_c.sh` вкл. `zlib-ng`/`libdeflate`/`zopfli`/`pja`, `PPA1` v1 двойной CRC-32, `l=1..5`, `CLS_PROBE`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`). Собирается отдельно: `make -C cls ppa` |
| [`cls-tovyct`](cls/cls-tovyct/) *(опц. Free Pascal)* | [`YadeWira/tovyCT`](https://github.com/YadeWira/tovyCT) v1.2.0 (`d977e10`, MIT) | Универсальный **BWT + QLFC** (текст, код, логи, смешанные данные) | Замороженный формат v4 (+ опционально v5/v6) (`cls.pas`, исправление кучи Win64 DLL `tovyct_heap`, `cthreads` на Unix, `libsais` 2.10.4 + `libbsc` 3.4.0 QLFC + `pjablake3`, переносимая динамическая диспетчеризация AVX на x86-64, побайтово идентичные кросс-архитектурные потоки TVC1, `TVC1` v1 двойной CRC-32, `c=1..3`, `text=`, `seg=`, `t=`, `CLS_THREAD_SAFE = 1`). Сборка: `make cls-pascal` или `make -C cls tovyct` |
| [`cls-pja`](cls/cls-pja/) *(опц. Free Pascal)* | [`YadeWira/PJA`](https://github.com/YadeWira/PJA) v0.9.27 (`63b2386`, MIT) | **JPEG** (вкл. арифметический, 12-битный, без потерь, MPO, Ultra HDR), **JPEG-LS**, **JPEG 2000 и HTJ2K** | Побитово точный рекомпрессор (`cls.pas`, исправление кучи Win64 DLL `pjaheap`, `cthreads` на Unix, 8 C-модулей без libc, `PJA1` v1 двойной CRC-32, `v7=0\|1`, `fast=0\|1`, `t=1..64`, `b=64k..256m`, `jpg=0\|1`, `j2k=0\|1`, `verify=0\|1`, `CLS_PROBE = -2`, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`). Сборка: `make cls-pascal` или `make -C cls pja` |
| [`cls-pco`](cls/cls-pco/) *(опц. Rust)* | [`pcodec/pcodec`](https://github.com/pcodec/pcodec) (`pco` v1.1.0, Apache-2.0) | NumPy **`.npy`** (`f16`/`f32`/`f64`/`i*`/`u*`), сырые числовые/телеметрические потоки | Побитово точный компрессор чисел IEEE-754 без потерь (`freearc_cls.rs`, автоопределение `.npy` v1–v3 + `CLS_PROBE`, `type=`, `be=`, `hdr=`, `cols=` деинтерливинг столбцов, `PCO1` v1 двойной CRC-32, `CLS_STREAM_MODE = 11`, `CLS_THREAD_SAFE = 1`). Собирается отдельно: `make -C cls pco` |

> [!TIP]
> **`cls-wavpack` против встроенного `tta`:** оставляйте встроенный `-mtta`, когда цель — максимальное сжатие стандартных 16/24-битных целочисленных WAV или 7.1 PCM; используйте `cls-wavpack` для **IEEE 32-bit float WAV** (`~9–50` процентных пунктов меньше), **AIFF / AIFF-C** (пропускаемых `tta`), **RF64 / BW64** (`> 4 GiB`), потоков без заголовка `raw=` или **в ~2–4 раза более быстрой распаковки** (см. [`cls/cls-wavpack/README.md`](cls/cls-wavpack/README.md)).
>
> **Нужен нестандартный JPEG (12-бит / арифметический / без потерь) или JPEG-LS / JPEG 2000?** Оставьте [`cls-brunsli`](cls/cls-brunsli/) для быстрого кроссплатформенного `$jpg` либо соберите опциональный Free Pascal плагин [`cls-pja`](cls/cls-pja/) (`make -C cls pja`) — или вызывайте автономный CLI [`YadeWira/PJA`](https://github.com/YadeWira/PJA) через [`[External compressor:pja]`](cls/presets/pja/).

```bash
# Сборка Linux x86_64 (.so), Windows x64 (.dll) и Linux ARM64 (.so)
make -C cls all-platforms
```

Результаты записываются в `cls/build/linux/`, `cls/build/win64/` и `cls/build/linux-arm64/` без каких-либо несистемных runtime-зависимостей от DLL.

### Примеры использования

Скопируйте `cls-zstd.dll` / `cls-lz4.dll` (или `.so` на Linux) рядом с `arc` / `unarc` / `unarc.dll` / `arc.sfx`:

```bash
# 1. Прямой потоковый Zstandard (уровень по умолчанию 3) и быстрый LZ4 (arc.ini не нужен)
arc a -mzstd archive_zstd.arc data/
arc a -mlz4 archive_lz4.arc data/

# 2. Высокое сжатие Zstd (уровень 19 + поиск дальних совпадений) и LZ4-HC уровня 9
arc a -mzstd:l=19:ldm archive_zstd19.arc data/
arc a -mlz4:hc:l=9:b=4m archive_lz4hc.arc data/

# 3. Предфильтрованные / гибридные конвейеры со встроенными фильтрами FreeArc-c
arc a -mrep:512m+zstd:l=15 archive.arc data/
arc a -msrep+zstd:l=19 archive.arc data/
arc a -mexe+rep:256m+lz4:hc:l=12 archive.arc data/

# 4. Внутрипоточное параллельное сжатие (работает в несколько потоков при потокобезопасности)
arc a -mt4 -m4x4:b16m:zstd:l=9 archive.arc data/

# 5. Распаковка и проверка через unarc / arc.sfx
unarc t archive_zstd19.arc
unarc x archive_zstd19.arc -dpout/

# Самораспаковывающийся архив (поместите cls-zstd.so / cls-zstd.dll рядом с SFX)
arc a -sfx -mzstd:l=9 setup archive_input/
```

### Использование псевдонимов методов в `arc.ini`

Каждый подкаталог плагина содержит файл `arc.ini` (например, [`cls/cls-zstd/arc.ini`](cls/cls-zstd/arc.ini), [`cls/cls-lz4/arc.ini`](cls/cls-lz4/arc.ini)) с удобными сокращениями вида:

```ini
[Compression methods]
zstdultra = zstd:l=19:ldm
lz4hc     = lz4:m=hc:l=9:b=4m
```

С ними в вашем `arc.ini` достаточно запускать:

```bash
arc a -mzstdultra archive.arc data/
arc a -mlz4hc archive.arc data/
```

### Направление конкретных расширений в плагины CLS (`arc.groups` + `-nobitexact`)

Пользовательские файлы `arc.groups` (переданные через `--groups=<FILE>` либо размещённые рядом с `arc` / в рабочем каталоге) и явные маршруты групп через слэш (`-m$group=.../`) отлично работают с `-nobitexact`:

- Файлы, попадающие под правило, отличное от `$default`, в вашем `arc.groups` (или под явную группу `$group` в `-m$.../...`), пропускают автоопределение содержимого `-nobitexact` и остаются изолированными в своей группе без объединения мелких групп.
- Все остальные файлы по-прежнему используют определение по содержимому `-nobitexact` (`$text`, `$code`, `$exe` и т. д.).

Пример `custom.groups`, направляющего 32-битные float-тензоры в `cls-bitshuffle`, а ZIP-ресурсы — в `cls-reflate`, с сохранением автоопределения `-nobitexact` для всего остального (по одному токену на строку: заголовок `$group` на отдельной строке, затем по одному glob-шаблону на строку):

```text
$tensors
*.f32
*.npy

$assets
*.zip

$default
*
```

```bash
arc a -nobitexact --groups=custom.groups \
    -m '$tensors=bitshuffle:e=4+zstd:3/$assets=reflate+zstd:3/$text=brotli:6/lzma' \
    bundle.arc payload/
```

---

## 4. Написание и компиляция собственного 64-битного плагина CLS

> **КРИТИЧЕСКОЕ ПРЕДУПРЕЖДЕНИЕ ОБ ABI:** всегда подключайте через `#include` официальный заголовок FreeArc [`src/Compression/_CLS/cls.h`](src/Compression/_CLS/cls.h) (`CLS_API_VERSION 11`). **Не** хардкодьте числовые константы опкодов из сторонних блогов или сгенерированных ИИ фрагментов (некоторые гуляющие по сети заметки ошибочно указывают `CLS_COMPRESS = 4` или `CLS_FULL_READ = 1`, тогда как реальный ABI определяет `CLS_COMPRESS = 3`, `CLS_DECOMPRESS = 4`, `CLS_FULL_READ = 4096`, `CLS_PARTIAL_READ = 5120`, `CLS_FULL_WRITE = 6144`, `CLS_GET_PARAMSTR = 3`).

### Минимальный кроссплатформенный C-плагин (`cls-xor.c`)

```c
#include <stdlib.h>
#include <string.h>
#include "cls.h"

#ifdef _WIN32
#define CLS_EXPORT __declspec(dllexport)
#else
#define CLS_EXPORT __attribute__((visibility("default")))
#endif

static unsigned char parse_key(CLS_CALLBACK cb, void *inst) {
    char params[256];
    memset(params, 0, sizeof(params));
    if (cb(inst, CLS_GET_PARAMSTR, params, sizeof(params)) >= 0 && params[0])
        return (unsigned char)strtoul(params, NULL, 0);
    return 0xAA;
}

CLS_EXPORT int __cdecl ClsMain(int op, CLS_CALLBACK callback, void *instance) {
    switch (op) {
    case CLS_INIT:
        callback(instance, CLS_ID, (void *)"example.xor", 0);
        callback(instance, CLS_VERSION, (void *)"1.0.0", 0);
        callback(instance, CLS_THREAD_SAFE, NULL, 1); /* Безопасно для параллельных 4x4 / unarc */
        return CLS_OK;

    case CLS_DONE:
        return CLS_OK;

    case CLS_PREPARE_METHOD: {
        char params[256];
        memset(params, 0, sizeof(params));
        callback(instance, CLS_GET_PARAMSTR, params, sizeof(params));
        /* Проверьте параметры здесь; верните CLS_ERROR_INVALID_COMPRESSOR при ошибке синтаксиса */
        return CLS_OK;
    }

    case CLS_COMPRESS:
    case CLS_DECOMPRESS: {
        unsigned char key = parse_key(callback, instance);
        const int BUFSZ = 65536;
        unsigned char *buf = (unsigned char *)malloc((size_t)BUFSZ);
        if (!buf) return CLS_ERROR_NOT_ENOUGH_MEMORY;

        for (;;) {
            int n = callback(instance, CLS_PARTIAL_READ, buf, BUFSZ);
            if (n < 0) { free(buf); return n; }
            if (n == 0) break;

            for (int i = 0; i < n; i++)
                buf[i] ^= key;

            int w = callback(instance, CLS_FULL_WRITE, buf, n);
            if (w != n) {
                /* ВАЖНО: w может быть CLS_ERROR_NO_MORE_DATA_REQUIRED (-9) при распаковке,
                 * когда unarc нужна лишь часть solid-блока — пробрасывайте отрицательный w! */
                free(buf);
                return (w < 0) ? w : CLS_ERROR_WRITE;
            }
        }
        free(buf);
        return CLS_OK;
    }

    default:
        return CLS_ERROR_NOT_IMPLEMENTED;
    }
}
```

### Компиляция на Linux и Windows

- **Linux (`x86_64`)**:
  ```bash
  gcc -O3 -shared -fPIC -fvisibility=hidden -s -Isrc/Compression/_CLS cls-xor.c -o cls-xor.so
  ```
- **Linux (кросс-компиляция `ARM64`)**:
  ```bash
  aarch64-linux-gnu-gcc -O3 -shared -fPIC -fvisibility=hidden -s -Isrc/Compression/_CLS cls-xor.c -o cls-xor.so
  ```
- **Windows 64-bit (кросс-компиляция MinGW-w64 на Linux или MSYS2 на Windows)**:
  ```bash
  x86_64-w64-mingw32-gcc -O3 -shared -static-libgcc -s -Isrc/Compression/_CLS cls-xor.c -o cls-xor.dll
  ```
- **Windows 64-bit (MSVC x64 Native Tools Command Prompt)**:
  ```cmd
  cl /O2 /LD /Isrc\Compression\_CLS cls-xor.c /Fe:cls-xor.dll
  ```

Проверьте сразу же без `arc.ini`:

```bash
arc a -cfg- -mxor:0x42+lzma test.arc payload/
unarc x -cfg- -y -dpout/ test.arc
```

### Руководство и шаблон для 64-битного Free Pascal (`fpc`, `cls.pas`)

Многие фильтры сжатия для Windows в сообществе написаны на Delphi или Free Pascal. Чтобы портировать или написать **64-битный** плагин CLS на Free Pascal, совместимый с **FreeArc-c** (Linux `.so` и Windows `.dll`):

1. **Используйте канонический модуль Pascal ABI [`src/Compression/_CLS/cls.pas`](src/Compression/_CLS/cls.pas)** (`CLS_API_VERSION = 11`, `-Fu...`): никогда не копируйте устаревшие 32-битные константы опкодов или приведения указателей размером с `Integer`. Используйте `ctypes.cint`, `PtrUInt`/`PtrInt` и явные соглашения о вызовах `cdecl` для `TClsCallback` и `ClsMain`.
2. **Инициализируйте `cthreads` для многопоточности в Linux**: если объявляете `CLS_THREAD_SAFE = 1` (нужно для `-m4x4` или параллельной распаковки блоков), поместите `{$IFDEF UNIX} cthreads, {$ENDIF}` **самым первым модулем** в секции `uses` вашей `library`, чтобы созданные C++ потоки имели корректное состояние FPC runtime/TLS. Если кодек хранит изменяемое глобальное состояние, передайте `False` (`0`) в `ClsSetThreadSafe`, чтобы FreeArc-c безопасно сериализовал вызовы.
3. **Перехватывайте все исключения Pascal внутри `ClsMain`**: оберните всё тело `ClsMain` в `try ... except` (`EOutOfMemory` -> `CLS_ERROR_NOT_ENOUGH_MEMORY`, прочие `Exception` -> `CLS_ERROR_GENERAL`), чтобы ни одно исключение Delphi/FPC не пересекло границу C ABI.
4. **Пробрасывайте отрицательные коды `CLS_FULL_WRITE`**: сохраняйте `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`) при частичной/выборочной распаковке solid-архивов вместо возврата `CLS_ERROR_WRITE` (`-5`).
5. **Экспортируйте `ClsMain` чисто, без префикса `lib` в Linux**: добавьте `exports ClsMain name 'ClsMain';`, компилируйте в Linux с `-Cg -k-z -knoexecstack -ocls-<name>.so`, а в Win64 — с `-Twin64 -Px86_64 -ocls-<name>.dll`.

Готовый к сборке стартовый набор в [`cls/templates/pascal/`](cls/templates/pascal/) (`cls-xor.lpr`, `Makefile`, `README.md`):

```bash
# Сборка Linux x86_64 cls-xor.so (fpc 3.2+)
make -C cls/templates/pascal

# Windows x64 cls-xor.dll (нативный FPC на Windows или кросс-FPC с RTL x86_64-win64)
make -C cls/templates/pascal win64
```

### 64-битный SDK и шаблон для Rust (`cargo`, `freearc_cls.rs`)

Для создания современных 64-битных фильтров CLS на Rust (или обёрток над кодеками из `crates.io`) используйте модуль ABI без зависимостей [`src/Compression/_CLS/freearc_cls.rs`](src/Compression/_CLS/freearc_cls.rs) и стартовый набор в [`cls/templates/rust/`](cls/templates/rust/) (`Cargo.toml`, `src/lib.rs`, `Makefile`, `README.md`):

- **Безопасная граница FFI**: реализуйте трейт `ClsPlugin` и вызовите `export_cls!(MyPlugin);` — паники перехватываются с помощью `catch_unwind` и отображаются в `CLS_ERROR_GENERAL` (`-1`), а нулевые указатели callback безопасно отклоняются.
- **Идиоматичный ввод-вывод без UB**: `ClsHost::partial_read` / `full_read` принимают `&mut [u8]` (устраняя UB алиасинга неизменяемых срезов, встречающееся в старых сниппетах сообщества), а `host.stream()` реализует `std::io::Read` + `std::io::Write` с точным восстановлением `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`) через `From<io::Error> for ClsError`.
- **Никакого загрязнения `stdout`**: никогда не вызывайте `println!` внутри `ClsMain`, чтобы вывод при распаковке в канал (`-so` / `unarc p`) оставался чистым.
- **Именование библиотек**: Cargo создаёт `libcls_xor.so` / `cls_xor.dll`; `Makefile` переименовывает их в `cls-xor.so` / `cls-xor.dll`, как требует FreeArc-c.

```bash
# Сборка Linux x86_64 cls-xor.so
make -C cls/templates/rust

# Windows x64 cls-xor.dll (требуется x86_64-pc-windows-gnu + MinGW-w64)
make -C cls/templates/rust win64

# Linux ARM64 cls-xor-arm64.so (требуется aarch64-unknown-linux-gnu + кросс gcc)
make -C cls/templates/rust arm64
```

### Обёртка любого внешнего CLI-инструмента в ~30 строк (`cls_stdio_bridge.hpp`)

Для CLI-инструментов, читающих из `stdin` и пишущих в `stdout` (например, `paq8px` или будущих Linux-портов инструментов репака для Windows), подключите [`cls/common/cls_stdio_bridge.hpp`](cls/common/cls_stdio_bridge.hpp). Он предоставляет `cls_bridge::run_stdio_filter(...)` с POSIX `pipe/fork/execvp`, Win64 `CreatePipe/CreateProcessW`, поиском исполняемого файла в каталоге плагина и двухпоточным циклом каналов с защитой от взаимной блокировки.

### Рекомендации по реализации
1. **Всегда пробрасывайте отрицательные коды возврата `CLS_FULL_WRITE`**: при solid-распаковке (`unarc x`, извлекающем подмножество файлов, или в конце многоблочного потока) FreeArc может вернуть `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`) из `CLS_FULL_WRITE`. Возврат `w` (`-9`) вместо перезаписи значением `CLS_ERROR_WRITE` (`-5`) гарантирует корректное завершение распаковки.
2. **Всегда честно сообщайте `CLS_THREAD_SAFE`**: если ваш кодек не хранит разделяемых изменяемых глобальных переменных, вызовите `callback(instance, CLS_THREAD_SAFE, NULL, 1)` во время `CLS_INIT`, чтобы `4x4` и параллельная распаковка блоков выполнялись одновременно. В противном случае не вызывайте его (`false`), и FreeArc-c автоматически сериализует доступ.
3. **Никогда не смешивайте 32-битные и 64-битные DLL**: помещайте 64-битные `cls-*.dll` рядом с 64-битными `arc.exe` / `unarc.exe` / `unarc.dll` / `arc.sfx.exe` на Windows, а `cls-*.so` — рядом с бинарниками Linux (или в `/usr/local/lib/freearc`).
4. **Всегда отклоняйте `NULL` указатели callback** в начале `ClsMain`: `if (!callback) return CLS_ERROR_INVALID_COMPRESSOR;` (или `CLS_ERROR_GENERAL`).
5. **Никогда не пишите в `stdout`**: не направляйте диагностический вывод в `stdout` (и по умолчанию работайте тихо), чтобы не повредить распаковку в канал (`unarc p` / `-so`).
6. **Никогда не позволяйте исключениям C++/Rust/Pascal пересекать C ABI**: собирайте C++ плагины с `-fno-exceptions -fno-rtti` (или оборачивайте `ClsMain` в `try`/`catch`), Rust плагины — с `catch_unwind` (выполняется автоматически в `freearc_cls.rs`), а плагины FPC — с `try ... except`.

---

### Полный справочник CLS v0.11 ABI (`src/Compression/_CLS/cls.h`)

Все приведённые ниже константы соответствуют [`src/Compression/_CLS/cls.h`](src/Compression/_CLS/cls.h) (`#pragma pack(push, CLS, 1)`, `CLS_API_VERSION = 11`).

#### Операции (`operation`, передаваемая в `ClsMain`)
| Константа | Значение | Обязательна? | Назначение и возвращаемое значение |
|---|---:|---|---|
| `CLS_INIT` | `1` | Да | Вызывается один раз при загрузке. Зарегистрируйте `CLS_ID`, `CLS_VERSION`, `CLS_THREAD_SAFE` и опционально `CLS_STREAM_MODE`, `CLS_DESC`, `CLS_HELP`. Верните `CLS_OK` (`0`). |
| `CLS_DONE` | `2` | Да | Вызывается перед выгрузкой. Освободите глобальные ресурсы, если они есть. Верните `CLS_OK` (`0`). |
| `CLS_COMPRESS` | `3` | Да | Прочитайте входной поток через `CLS_*_READ`, запишите закодированный поток через `CLS_*_WRITE`. Верните `CLS_OK` (`0`) или отрицательный `CLS_ERROR_*`. |
| `CLS_DECOMPRESS` | `4` | Да | Прочитайте входной поток через `CLS_*_READ`, запишите исходные байты через `CLS_*_WRITE`. Верните `CLS_OK` (`0`) или отрицательный `CLS_ERROR_*`. |
| `CLS_PREPARE_METHOD` | `5` | Да | Проверьте/нормализуйте параметры из `CLS_GET_PARAMSTR` (и опционально перезапишите через `CLS_SET_PARAMSTR` либо сообщите `CLS_MEMORY`, `CLS_DECOMPRESSION_MEMORY`, `CLS_THREADS`, `CLS_BLOCK`, `CLS_EXPAND_DATA`). Верните `CLS_ERROR_INVALID_COMPRESSOR` (`-7`) при неверном синтаксисе. |
| `CLS_FLUSH` | `6` | Опционально | Освободите переиспользуемые временные буферы/кэши моделей после пакета. Верните `CLS_OK` или `CLS_ERROR_NOT_IMPLEMENTED` (`-2`). |
| `CLS_PROBE` | `7` | Опционально (v0.11) | Проанализируйте префикс в памяти, прочитанный через `CLS_PARTIAL_READ` (при `-2` переключитесь на `CLS_FULL_READ`). Верните уверенность `0..100` (высокую — только при недвусмысленной сигнатуре/заголовке формата) или `CLS_ERROR_NOT_IMPLEMENTED` (`-2`), если не поддерживается. |

#### Операции callback (`callback_operation`, передаваемая в `callback`)
| Константа | Значение | Направление / семантика |
|---|---:|---|
| `CLS_MALLOC` | `1` | Выделить `n` байт; сохраняет указатель в `*(void**)ptr`. |
| `CLS_FREE` | `2` | Освободить указатель `ptr`, ранее выделенный через `CLS_MALLOC`. |
| `CLS_GET_PARAMSTR` | `3` | Скопировать ASCIIZ-строку параметров (после `<method>:`) в `ptr` (ёмкость `n`, макс. `CLS_MAX_PARAMSTR_SIZE = 256`). |
| `CLS_SET_PARAMSTR` | `4` | Записать нормализованную ASCIIZ-строку параметров `ptr` обратно хосту (во время `CLS_PREPARE_METHOD`). |
| `CLS_THREADS` | `5` | Сообщить число потоков × 100 (`n`). |
| `CLS_MEMORY` | `6` | Сообщить/запросить бюджет ОЗУ для сжатия (в байтах или по соглашению хоста). |
| `CLS_DECOMPRESSION_MEMORY` | `7` | Сообщить/запросить бюджет ОЗУ для распаковки. |
| `CLS_DECOMPRESSOR_VERSION` | `8` | Сообщить минимальную версию декодера. |
| `CLS_BLOCK` | `9` | Сообщить размер блока (для поблочных преобразований). |
| `CLS_EXPAND_DATA` | `10` | Ненулевое значение, если преобразование способно увеличивать входные данные (например, `precomp`, `reflate`). |
| `CLS_ID` | `101` | (`CLS_INIT`) Уникальная ASCIIZ-строка ID (`ptr`, `n = 0`), например `"mycodec.freearc-c"`. |
| `CLS_VERSION` | `102` | (`CLS_INIT`) ASCIIZ-строка версии (`ptr`, `n = 0`), например `"1.0.0"`. |
| `CLS_THREAD_SAFE` | `103` | (`CLS_INIT`) `n = 1`, если параллельные вызовы `ClsMain()` безопасны; `n = 0` (или не вызывать), чтобы хост сериализовал доступ. |
| `CLS_STREAM_MODE` | `104` | (`CLS_INIT`, v0.11) Битовая маска в `n` (`ptr = NULL`): `CLS_MODE_STREAMING (1<<0)`, `CLS_MODE_WHOLE_FILE (1<<1)`, `CLS_MODE_BLOCK_SAFE (1<<2)`, `CLS_MODE_DETERMINISTIC (1<<3)`. |
| `CLS_DESC` | `105` | (`CLS_INIT`, v0.11) Короткое однострочное ASCIIZ-описание (`ptr`, `n = 0`), показываемое командами `arc --list-cls` и `--cls-info`. |
| `CLS_HELP` | `106` | (`CLS_INIT`, v0.11) Краткая многострочная ASCIIZ-справка по использованию и параметрам (`ptr`, `n = 0`), показываемая командой `arc --cls-info <name>`. |
| `CLS_FULL_READ` | `4096` | Заполнить буфер `ptr:n` полностью (неполное чтение только в конце файла). `+i` выбирает поток `i`. Возвращает `<0` при ошибке, `0` в EOF, `>0` прочитанных байт. |
| `CLS_PARTIAL_READ` | `5120` | Прочитать доступные байты, не более `n` (может вернуть `< n` до EOF). `+i` выбирает поток `i`. Тот же контракт возврата. |
| `CLS_FULL_WRITE` | `6144` | Записать все `n` байт из `ptr`. `+i` выбирает поток `i`. **Пробрасывайте любой отрицательный возврат дословно (особенно `-9`).** |
| `CLS_PARTIAL_WRITE` | `7168` | Записать до `n` байт; возвращает фактическое количество или отрицательный код ошибки. |

#### Коды ошибок / статуса
| Константа | Значение | Значение / смысл |
|---|---:|---|
| `CLS_OK` | `0` | Успех. |
| `CLS_ERROR_GENERAL` | `-1` | Неклассифицированная внутренняя ошибка. |
| `CLS_ERROR_NOT_IMPLEMENTED` | `-2` | Неподдерживаемая операция (должна возвращаться для неизвестных опкодов и неподдерживаемого `CLS_PROBE`). |
| `CLS_ERROR_NOT_ENOUGH_MEMORY` | `-3` | Ошибка выделения памяти / превышение бюджета. |
| `CLS_ERROR_READ` | `-4` | Ошибка ввода/вывода при чтении либо неожиданный EOF / усечение. |
| `CLS_ERROR_WRITE` | `-5` | Ошибка ввода/вывода при записи. |
| `CLS_ERROR_ONLY_DECOMPRESS` | `-6` | Плагин поддерживает только распаковку. |
| `CLS_ERROR_INVALID_COMPRESSOR` | `-7` | Неверный синтаксис параметров или значение вне допустимого диапазона. |
| `CLS_ERROR_BAD_COMPRESSED_DATA` | `-8` | Повреждённый заголовок, неверный CRC-32, лишние байты в конце или некорректная полезная нагрузка. |
| `CLS_ERROR_NO_MORE_DATA_REQUIRED` | `-9` | Хост уже извлёк все нужные байты из solid-блока — **пробрасывайте дословно!** |
| `CLS_ERROR_OUTBLOCK_TOO_SMALL` | `-10` | Недостаточный размер выходного буфера во вспомогательных путях память-в-память. |

---

### Рекомендуемое соглашение о фреймированном контейнере (двойной CRC-32)

Для новых кодеков или прекомпрессоров, чей нативный формат не имеет строгого фрейминга, ограничений длины или проверок целостности, оборачивайте каждый поток в простой версионируемый контейнер:

```text
Заголовок (фиксированный размер, little-endian):
  magic[4]       = ASCII-тег + '1' (напр., "DSP1", "WLZ1", "FLC1", "M771")
  version        = uint8_t  (1)
  flags          = uint8_t  (параметры кодека / биты отката к raw)
  block_size     = uint32_t (макс. размер несжатого блока, проверяется <= лимита)
  header_crc32   = uint32_t (CRC-32 по предшествующим байтам заголовка)

Повторяющаяся запись:
  rec_type       = uint8_t  (0 = REC_EOF, 1 = REC_COMPRESSED, 2 = REC_RAW)
  orig_len       = uint32_t (0 для REC_EOF; строго проверяется <= block_size)
  comp_len       = uint32_t (0 для REC_EOF; == orig_len для REC_RAW; ограничено от бомб)
  payload_crc32  = uint32_t (CRC-32 по сырым/несжатым байтам — либо оба CRC-32 для orig и comp)
  payload[comp_len]
```

**Требования безопасности и корректности, проверяемые `tests/test_cls_abi.py`:**
- **Откат к raw (`REC_RAW`)**: если кодирование не уменьшает блок (или не превосходит исходную длину), сохраняйте данные дословно как `REC_RAW`, чтобы несжимаемые данные никогда сильно не раздувались.
- **Строгие проверки усечения и лишних байтов**: отсутствие `REC_EOF`, усечённая запись или **лишние мусорные байты после `REC_EOF`** должны возвращать `CLS_ERROR_BAD_COMPRESSED_DATA` (`-8`) или `CLS_ERROR_READ` (`-4`).
- **Обнаружение повреждений**: проверяйте CRC-32 заголовка и CRC-32 полезной нагрузки до/после декодирования; инверсия битов в заголовке или данных должна возвращать отрицательный код ошибки (никогда не молчаливый мусор).
- **Жёсткие лимиты на выделение памяти и размеры**: отклоняйте абсурдные `block_size` / `orig_len` / `comp_len` до вызова `malloc`; защищайтесь от переполнения целых чисел (арифметика `uint64_t`) и zip-бомб (проверка `MAX_OUT_BYTES`).
- **Детерминированный вывод**: одинаковый вход + параметры должны выдавать побайтово идентичный вывод при повторных запусках (и между x86-64 / Win64 / ARM64 / RISC-V 64 везде, где это достижимо).
- **Гигиена памяти**: ноль утечек памяти при повторных циклах `CLS_INIT` → `CLS_COMPRESS` → `CLS_DECOMPRESS` → `CLS_DONE` (проверяйте с `RUN_VALGRIND=1`).

---

### Правила сборки, усиления защиты и мультиплатформенности

Каждый поставляемый плагин должен компилироваться чисто **только с системными runtime-зависимостями** и проходить все статические проверки усиления защиты в [`tests/test_cls_abi.py`](tests/test_cls_abi.py):

| Цель | Инструментарий / выход | Обязательные правила усиления и экспорта |
|---|---|---|
| **Linux x86-64** | `gcc`/`g++` → `cls/build/linux/cls-<name>.so` | `-O2/-O3 -fPIC -fvisibility=hidden -Wl,--version-script=cls-exports.map -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none -Wl,-z,relro,-z,now -s` (экспортирует **только `ClsMain`**, Full RELRO, NX stack, без RPATH, stripped). |
| **Linux ARM64** | `aarch64-linux-gnu-gcc`/`g++` → `cls/build/linux-arm64/cls-<name>.so` | Те же флаги усиления ELF; защищайте x86 SIMD (`#if defined(__x86_64__)`) веткой NEON или скалярной реализацией. |
| **Linux RISC-V 64** | `riscv64-linux-gnu-gcc`/`g++` → `cls/build/linux-riscv64/cls-<name>.so` | Добавьте правило в [`cls/Makefile.riscv64`](cls/Makefile.riscv64) (чисто скалярный откат там, где используется ассемблер или SIMD x86/ARM; `-latomic` при использовании 1-байтных атомиков). |
| **Windows x64** | `x86_64-w64-mingw32-gcc`/`g++` → `cls/build/win64/cls-<name>.dll` | `-shared -static-libgcc -static-libstdc++ -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s` + запуск `python3 cls/common/pe_harden.py <dll>`, чтобы заголовок PE32+ имел `DllCharacteristics & 0x0160 == 0x0160` (`HIGH_ENTROPY_VA \| DYNAMIC_BASE \| NX_COMPAT`). Экспортирует **только `ClsMain`**; чистые импорты (`KERNEL32.dll`, `msvcrt.dll`). |

**Разрешённые библиотеки Linux `DT_NEEDED`:** `libc.so.6`, `libstdc++.so.6`, `libm.so.6`, `libgcc_s.so.1`, `libpthread.so.0`, `libdl.so.2` (и `libatomic.so.1` на RISC-V 64 только при строгой необходимости). Никогда не линкуйте динамические сторонние `.so`/`.dll` в плагин.

**Критические нюансы линковки и ABI:**
- **Смешанные единицы трансляции SSE2/AVX2**: ставьте динамически диспетчеризуемый `target_sse2.cpp` строго *перед* `target_avx2.cpp` в командной строке линковщика без LTO (иначе общие inline-хелперы могут сгенерировать инструкции AVX2 → `SIGILL` на старых процессорах).
- **Копии Rust FFI**: `cls/cls-{orz,pco,precomp2}/src/freearc_cls.rs` обязаны оставаться **побайтово идентичными** каноническому `src/Compression/_CLS/freearc_cls.rs`.
- **Free Pascal**: включайте `cthreads` первым в `uses` на Unix, оборачивайте `ClsMain` в `try ... except` и сохраняйте исправления кучи Win64 DLL (`*heap`) для потокобезопасности. Учтите, что RISC-V 64 требует FPC `3.3.1` (`ppcrossrv64`).

---

### Чек-лист интеграции для контрибьюторов и проверка

1. Создайте `cls/cls-<name>/` с `cls-<name>.{c,cpp}` (или проектом Rust/FPC), `README.md` (параметры, формат, бенчмарки, ссылка на upstream) и фрагментом псевдонимов `arc.ini` (опционально).
2. Включите минимальные исходники upstream в `cls/third_party/<name>/`, сохранив `LICENSE` / `NOTICE` дословно. **Не** тяните без необходимости CLI `programs/`, наборы тестов или GPL-бинарники.
3. Реализуйте `CLS_INIT` (`CLS_ID`, `CLS_VERSION`, `CLS_THREAD_SAFE`, `CLS_STREAM_MODE`, **`CLS_DESC`**, **`CLS_HELP`**), `CLS_DONE`, `CLS_PREPARE_METHOD`, `CLS_COMPRESS`, `CLS_DECOMPRESS` и опциональный `CLS_PROBE`.
4. Добавьте правила сборки в [`cls/Makefile`](cls/Makefile) (`all`, `win64`, `arm64`, плюс `pe_harden.py` для Win64) и [`cls/Makefile.riscv64`](cls/Makefile.riscv64).
5. Запустите проверку:
   ```bash
   make -C cls -j4 build/linux/cls-<name>.so build/win64/cls-<name>.dll build/linux-arm64/cls-<name>.so build/linux-riscv64/cls-<name>.so
   python3 tests/test_cls_abi.py                      # Все 6 наборов: усиление ELF/PE, жизненный цикл, повреждения, probe, проброс -9
   RUN_VALGRIND=1 python3 tests/test_cls_abi.py       # Опциональная проверка утечек
   build/linux/arc --cls-dir=cls/build/linux --list-cls
   build/linux/arc --cls-dir=cls/build/linux --cls-info <name>
   # Тест туда-обратно (включая пустой файл, 1 Б, несжимаемый рандом, большой многоблочный, канал -so, -m4x4 при TS=1)
   build/linux/arc a --cls-dir=cls/build/linux -m<name> test.arc sample_dir/
   build/linux/unarc t --cls-dir=cls/build/linux test.arc
   build/linux/unarc x --cls-dir=cls/build/linux test.arc -dpout/ && diff -rq sample_dir/ out/
   wine build/win64/arc.exe --cls-dir=cls/build/win64 --cls-info <name>
   qemu-riscv64 -L /usr/riscv64-linux-gnu build/linux-riscv64/arc --cls-dir=cls/build/linux-riscv64 --cls-info <name>
   ```
6. Обновите документацию: `CLS_64BITS.md` (таблица + благодарности), `cls/README.md`, `README.md`, `docs/freearc-c-handbook.html`, `docs/freearc-c-handbook.fr.html`, `docs/freearc-c-handbook.ru.html` + перегенерируйте все три `.lz0.html` (`make handbook` или `python3 docs/minify_handbook.py <src> <dst>` для каждого языка) и (если уместно) `fpm/common/cls_detect.h` / `fpm/fpm-repack/`.

---

## 5. Благодарности сторонним проектам и лицензии (`cls/`)

Ядро движка FreeArc-c (`arc`, `unarc`, `arc.sfx`, `libunarc`) лицензируется под **GPL-2.0**. Поставляемые и опциональные плагины `cls-*.so` / `cls-*.dll` являются независимо компилируемыми динамическими библиотеками, загружаемыми во время выполнения через ABI CLS v0.10/v0.11 (`ClsMain`), и каждый несёт лицензию своего соответствующего upstream-проекта (см. отдельные файлы `LICENSE` / `NOTICE` в [`cls/`](cls/) и [`cls/third_party/`](cls/third_party/)):

| Плагин | Upstream-репозиторий и автор(ы) | Версия / коммит | Лицензия |
|---|---|---|---|
| `cls-zstd` | [facebook/zstd](https://github.com/facebook/zstd) (Meta) | v1.6.0 | BSD-3-Clause |
| `cls-lz4` | [lz4/lz4](https://github.com/lz4/lz4) (Yann Collet) | v1.12.0 | BSD-2-Clause |
| `cls-zpaq` | [zpaq/zpaq](https://github.com/zpaq/zpaq) / [mattmahoney.net/zpaq](https://mattmahoney.net/zpaq/) (`libzpaq`, Matt Mahoney) | v7.15 | Public Domain / Unlicense |
| `cls-brotli` | [google/brotli](https://github.com/google/brotli) (Google) | v1.2.1 | MIT |
| `cls-bzip3` | [iczelia/bzip3](https://github.com/iczelia/bzip3) (Kamila Szewczyk) | v1.5.5 | LGPL-3.0-or-later |
| `cls-lizard` | [inikep/lizard](https://github.com/inikep/lizard) (Przemysław Skibiński) | v2.2 (`45be437`) | BSD-2-Clause |
| `cls-lzav` | [avaneev/lzav](https://github.com/avaneev/lzav) (Aleksey Vaneev) | v7.2 | MIT |
| `cls-bcm` | [encode84/bcm](https://github.com/encode84/bcm) (Ilya Muravyov) и [IlyaGrebnov/libsais](https://github.com/IlyaGrebnov/libsais) | — | Apache-2.0 (+ LLVM Exceptions для `libsais`) |
| `cls-bitshuffle` | [kiyo-masui/bitshuffle](https://github.com/kiyo-masui/bitshuffle) (Kiyoshi Masui) | — | MIT |
| `cls-reflate` | [madler/zlib](https://github.com/madler/zlib) и [ebiggers/libdeflate](https://github.com/ebiggers/libdeflate) (Eric Biggers) | zlib 1.4, libdeflate 1.27 | zlib / MIT |
| `cls-base64` | [aklomp/base64](https://github.com/aklomp/base64) (Alfred Klomp) | — | BSD-2-Clause |
| `cls-uharc` | [seb3773/uharc](https://github.com/seb3773/uharc) (переработка на чистом C99 по мотивам Uwe Herklotz и `roytam1`) | 0.6b | MIT |
| `cls-sqx` | [seb3773/Squeez-c](https://github.com/seb3773/Squeez-c) (переработка SQX v1.1/v2.0 на чистом ANSI C99, `-lm` на ELF) | 2.0 | MIT |
| `cls-rz` | [seb3773/RZ-c](https://github.com/seb3773/RZ-c) (переработка Razor RZ 1.03.7 на чистом C11, без зависимостей) | 1.03.7 | MIT |
| `cls-nintendo` | Оригинальный чистый C11 побайтово точный прекомпрессор Yaz0/Yay0/MIO0/LZ10/LZ11 (без зависимостей) | 1.0.0 | MIT |
| `cls-wavpack` | [dbry/WavPack](https://github.com/dbry/WavPack) (David Bryant) | `libwavpack` | BSD-3-Clause |
| `cls-kanzi` | [flanglet/kanzi-cpp](https://github.com/flanglet/kanzi-cpp) (Frédéric Langlet) | v2.6.0 | Apache-2.0 |
| `cls-nanozip` | [YadeWira/nanozip-re](https://github.com/YadeWira/nanozip-re) (Yade Bravo / YadeWira) | — | MIT |
| `cls-precomp` | [schnaader/precomp-cpp](https://github.com/schnaader/precomp-cpp) (`preflate`, `Brunsli`, `PackJPG`, `PackMP3`, `giflib`, `bzip2`) | — | Apache-2.0 + лицензии кодеков |
| `cls-xtool` | [Razor12911/xtool](https://github.com/Razor12911/xtool) и [Razor12911/xtool-plugins](https://github.com/Razor12911/xtool-plugins) (`preflate`, `LZ4`, `Zstd`, `minilzo`, CPU `gdeflate`, `xxHash`) | — | Apache-2.0 / MIT / GPL-2.0 (`lzo`) |
| `cls-zlib` | [madler/zlib](https://github.com/madler/zlib) (Jean-loup Gailly и Mark Adler) | v1.4 | zlib |
| `cls-bsc` | [inikep/libbsc](https://github.com/inikep/libbsc) (Ilya Grebnov) | v3.4.1 | Apache-2.0 |
| `cls-lzma2` | [conor42/fast-lzma2](https://github.com/conor42/fast-lzma2) (Conor McCarthy, через [YadeWira/ultra-fast-lzma2](https://github.com/YadeWira/ultra-fast-lzma2)) | v1.2.1 | BSD-3-Clause + Public Domain LZMA2 |
| `cls-webp` | [webmproject/libwebp](https://github.com/webmproject/libwebp) (Google) | v1.6.0 | BSD-3-Clause |
| `cls-unpackmp2` | C99-порт от [seb3773](https://github.com/seb3773); формат и эталонный бинарник от [Shegorat/cls-unpackmp2](https://github.com/Shegorat/cls-unpackmp2) | — | BSD-3-Clause |
| `cls-mp12` | [YadeWira/PMPA](https://github.com/YadeWira/PMPA) (Yade Bravo / YadeWira; порт Layer I/II на чистом C99) | — | MIT |
| `cls-dds` | Самодостаточный чистый C99 (FreeArc-c) | — | GPL-2.0 |
| `cls-pcap` | Самодостаточный чистый C99 (FreeArc-c) | — | GPL-2.0 |
| `cls-lzham` | [richgel999/lzham_codec_devel](https://github.com/richgel999/lzham_codec_devel) (Rich Geldreich) | v1.1 | Public Domain / MIT |
| `cls-ecm` | [RDCH106/ECM](https://github.com/RDCH106/ECM) (`ecm.c`, автор Neill Corlett) | — | GPL-3.0-or-later |
| `cls-brunsli` | [google/brunsli](https://github.com/google/brunsli) и [google/brotli](https://github.com/google/brotli) (Google) | — | MIT |
| `cls-balrogg` | [iczelia/balrogg](https://github.com/iczelia/balrogg) (Kamila Szewczyk; парсер `libopus` BSD-3-Clause) | — | GPL-3.0 |
| `cls-lzo` | [Oberhumer LZO](http://www.oberhumer.com/opensource/lzo/) (Markus Oberhumer) | 2.10 | GPL-2.0-or-later |
| `cls-packpnm` | [packjpg/packPNM](https://github.com/packjpg/packPNM) (Matthias Stirner) | — | LGPL-3.0 |
| `cls-glza` | [kidq330/GLZA](https://github.com/kidq330/GLZA) (Kennon Conrad) | — | Apache-2.0 |
| `cls-raw16` | [team-charls/charls](https://github.com/team-charls/charls) (Team CharLS, JPEG-LS) | — | BSD-3-Clause |
| `cls-cso` | Самодостаточный + включённые `preflate` и [lz4/lz4](https://github.com/lz4/lz4) | — | Apache-2.0 / BSD-2-Clause |
| `cls-ktx2` | Самодостаточный + включённые [facebook/zstd](https://github.com/facebook/zstd), zlib и [richgel999/miniz](https://github.com/richgel999/miniz) 2.2.0 | 1.6.0 / 2.2.0 | BSD-3-Clause / zlib / MIT |
| `cls-wwise` | [hcs64/ww2ogg](https://github.com/hcs64/ww2ogg) 0.24 + WavPack + [iczelia/balrogg](https://github.com/iczelia/balrogg) | 0.24 | BSD / BSD / GPL-3.0 |
| `cls-mesh` | [zeux/meshoptimizer](https://github.com/zeux/meshoptimizer) (Arseny Kapoulkine) — локальный патч добавляет потокобезопасные `meshopt_encodeIndexBufferVersion` / `meshopt_encodeIndexSequenceVersion` (битовый поток не изменён) | v1.3+ (`f098fa617d9e063e47b1729a05bd15ba6e1db9e7`) | MIT |
| `cls-minecraftw` | Самодостаточный (идея кривой Гильберта 32×32 из [ChaoticTrials/sbk](https://github.com/ChaoticTrials/sbk), MIT) + включённые `preflate` и [lz4/lz4](https://github.com/lz4/lz4) | — | GPL-2.0 / Apache-2.0 / BSD-2-Clause |
| `cls-nest` | Самодостаточный + включённые `preflate`, [google/brunsli](https://github.com/google/brunsli), [google/brotli](https://github.com/google/brotli), [facebook/zstd](https://github.com/facebook/zstd) | — | Apache-2.0 / MIT / BSD-3-Clause |
| `cls-precomp2` *(опц. Rust)* | [darkskygit/precomp2](https://github.com/darkskygit/precomp2) (DarkSky) | v0.3.4 (`ba299bc`) | Apache-2.0 |
| `cls-paia` *(опц. FPC)* | [YadeWira/PAIA](https://github.com/YadeWira/PAIA) (Yade Bravo / YadeWira) — включает порт декодера [FLIF-hub/FLIF](https://github.com/FLIF-hub/FLIF) v0.4 (Apache-2.0), таблицы VP8 из [libwebp](https://github.com/webmproject/libwebp) 1.5.0 (BSD-3-Clause) и `paiaheap`/BLAKE3 из [YadeWira/PJA](https://github.com/YadeWira/PJA) (MIT) | `73b28a4` | MIT (см. [`cls-paia/NOTICE`](cls/cls-paia/NOTICE)) |
| `cls-ppa` *(опц. FPC)* | [YadeWira/PPA](https://github.com/YadeWira/PPA) (Yade Bravo / YadeWira) — включает [YadeWira/PJA](https://github.com/YadeWira/PJA) 0.9.26 и [YadeWira/pBLAKE3](https://github.com/YadeWira/pBLAKE3) (MIT), [ebiggers/libdeflate](https://github.com/ebiggers/libdeflate) 1.26 (MIT), [zlib-ng/zlib-ng](https://github.com/zlib-ng/zlib-ng) 2.3.3 (zlib), [google/zopfli](https://github.com/google/zopfli) 1.0.3 (Apache-2.0), плюс порты `zlib`/`miniz` | v0.9.5 (`960a6dd`) | MIT (см. [`cls-ppa/NOTICE`](cls/cls-ppa/NOTICE)) |
| `cls-tovyct` *(опц. FPC)* | [YadeWira/tovyCT](https://github.com/YadeWira/tovyCT) (YadeWira) — включает [IlyaGrebnov/libsais](https://github.com/IlyaGrebnov/libsais) 2.10.4 (Apache-2.0), подмножество QLFC из [IlyaGrebnov/libbsc](https://github.com/IlyaGrebnov/libbsc) 3.4.0 (Apache-2.0) и `pjablake3` из [YadeWira/PJA](https://github.com/YadeWira/PJA) `542504b` (MIT) | v1.2.0 (`d977e10`) | MIT (см. [`cls-tovyct/NOTICE`](cls/cls-tovyct/NOTICE)) |
| `cls-pja` *(опц. FPC)* | [YadeWira/PJA](https://github.com/YadeWira/PJA) (Yade Bravo / YadeWira) — 8 автономных C-модулей без libc + модули кодеков/моделей Free Pascal | v0.9.27 (`63b2386`) | MIT (см. [`cls-pja/NOTICE`](cls/cls-pja/NOTICE)) |
| `cls-pco` *(опц. Rust)* | [pcodec/pcodec](https://github.com/pcodec/pcodec) (крейт `pco`, контрибьюторы Pcodec) | v1.1.0 | Apache-2.0 |
| `cls-balz` | BALZ v1.20, автор Ilya Muravyov (SourceForge `balz`, классический ROLZ + CM) | v1.20 | Public Domain (обёртка GPL-2.0) |
| `cls-orz` *(опц. Rust)* | [richox/orz](https://github.com/richox/orz) (Zhang Li; порт на стабильном Rust) | v1.6.1 (`29414c6`) | MIT OR Apache-2.0 |
| `cls-paqi` *(опц. Rust)* | [baiango/paqi](https://github.com/baiango/paqi) (ядро без `image`/AV2, только точные JPEG/BMP/PPM/TGA) | `cc92e36216d6` | MIT-0 |
| `cls-hatanaka` | RNXCMP, автор Yuki Hatanaka, Geospatial Information Authority of Japan (через [valgur/hatanaka](https://github.com/valgur/hatanaka); сс. *Hatanaka 2008, Bull. GSI 55, 21–30*) | ver.4.1.0 (`1a20699`) | GSI Terms (см. [`cls-hatanaka/LICENSE`](cls/cls-hatanaka/LICENSE)) |
| `cls-mcm` | [mathieuchartier/mcm](https://github.com/mathieuchartier/mcm), автор Mathieu Chartier (адаптированный движок в памяти на C++17) | v0.84 (`1c44c95`) | GPL-3.0 (см. [`cls-mcm/LICENSE`](cls/cls-mcm/LICENSE)) |
| `cls-lz6` | [YadeWira/lz6](https://github.com/YadeWira/lz6) (только `lib/`: `entropy/` и `hc2/` от Yade Bravo, `lz6`/`lz6hc`/`lz6frame`/`xxhash` от Yann Collet и Przemyslaw Skibinski; без GPL `programs/`) | v2.5.0 (`fff97bf`) | MIT + BSD-2-Clause (см. [`cls-lz6/NOTICE`](cls/cls-lz6/NOTICE)) |
| `cls-zxc` | [hellobertrand/zxc](https://github.com/hellobertrand/zxc), авторы Bertrand Lebonnois и контрибьюторы (только библиотека + rapidhash от Nicolas De Carli) | v1.1.0 (`bc4df80`) | BSD-3-Clause + MIT (см. [`cls-zxc/NOTICE`](cls/cls-zxc/NOTICE)) |
| `cls-misa77` | [welcome-to-the-sunny-side/misa77](https://github.com/welcome-to-the-sunny-side/misa77), автор Shreyas Ghildiyal (обёртка с зафиксированным форматом pre-1.0 `M771` v1) | v0.9.1 (`5769bd9b`) | MIT (см. [`cls/third_party/misa77/LICENSE`](cls/third_party/misa77/LICENSE)) |
| `cls-wlz4` | [icodywu/WZIP](https://github.com/icodywu/WZIP), автор Yingquan (Cody) Wu (только `WLZ4.c`; части основаны на LZ4 от Yann Collet) | v1.3.0 (`51865d5`) | BSD-2-Clause (см. [`cls/third_party/wlz4/LICENSE`](cls/third_party/wlz4/LICENSE), [`NOTICE`](cls/third_party/wlz4/NOTICE)) |
| `cls-decalpha` | Самодостаточный clean-room C99 (FreeArc-c) | — | GPL-2.0 |
| `cls-dispack` | [YadeWira/PArc](https://github.com/YadeWira/PArc) clean-room `dispack` (`parc_dispack.pas` + `parc_dispack_walk.inc`, порт на чистом C99) | `9f160f23` | MIT (см. [`cls-dispack/LICENSE`](cls/cls-dispack/LICENSE)) |
| `cls-flac` | Самодостаточный декодер/ре-энкодер RFC 9639 на чистом C99 (FreeArc-c) | — | GPL-2.0 |
| `cls-zipnn` | Самодостаточный прекомпрессор с вращением экспонент на чистом C99 (техника вдохновлена IBM Research [`zipnn/zipnn`](https://github.com/zipnn/zipnn), Apache-2.0) | — | GPL-2.0 |
