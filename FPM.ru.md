# Руководство по модулям плагинов FreeArc (FPM) и C SDK

> **Язык:** [English](FPM.md) · **Русский**

В этом руководстве описаны **FPM (FreeArc Plugin Modules)** — легковесная высокоуровневая система плагинов расширения FreeArc-c (ABI v1, [`fpm/fpm.h`](fpm/fpm.h)), работающая поверх потоковых кодеков [`cls/`](cls/) без изменения классического формата контейнера `.arc` и без накладных расходов, когда плагины не используются.

---

## 1. Концепция: FPM и CLS

| Аспект | CLS (`cls-*.so` / `cls-*.dll`) | FPM (`fpm-*.so` / `fpm-*.dll`) |
|---|---|---|
| Уровень | **Потоковый кодек** внутри solid-блока | **Расширение уровня архива** вокруг операций CLI |
| Точка входа | `ClsMain` ([`cls.h`](src/Compression/_CLS/cls.h)) | `FpmMain` ([`fpm/fpm.h`](fpm/fpm.h)) |
| Обнаружение | Автосканирование для `--auto-cls` / `-m<name>` | **Строго ленивая загрузка** только при передаче `--fpm=` |
| Поиск в CWD | Разрешён при поиске библиотек кодеков | **Никогда** не ищется автоматически (только явный `--fpm-dir`, `<exe_dir>/fpm`, `<exe_dir>` или путь) |
| Влияет на байты `.arc`? | Да (кодирует содержимое блоков) | **Нет** (формат `.arc` остаётся на 100% совместим с legacy, bit-exact или `-nobitexact`) |
| Входит в SFX / `libunarc`? | Да (для распаковки / `--embed-cls`) | **Нет** (`#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)`) |

### Запланированные семейства возможностей (capabilities)
`FPM_API_VERSION 1` определяет биты возможностей через `FPM_CAP_*`:
- **`FPM_CAP_HOOK`** *(активен в v1)* — хуки жизненного цикла и метаданных (`FPM_ARCHIVE_BEGIN`, `FPM_ENTRY`, `FPM_ARCHIVE_END`). Используется в [`fpm-manifest`](fpm/fpm-manifest/).
- **`FPM_CAP_VERIFY`** *(зарезервирован)* — зарезервированный бит для отдельной host-операции только проверки (текущая подпись/проверка архивов реализована в [`fpm-sign`](fpm/fpm-sign/) через `FPM_CAP_HOOK` + `FPM_CAP_ARC_TAP`).
- **`FPM_CAP_CONTAINER`** *(активен в v1)* — чтение и конвертация внешних контейнеров (`FPM_CONTAINER_EXTRACT`, двухфазный вызов `FPM_CONTAINER_FLAG_PROBE` + распаковка во временный каталог хоста перед `PRE_ADD` / `write_archive`). Используется в [`fpm-convert`](fpm/fpm-convert/).
- **`FPM_CAP_STORAGE`** *(зарезервирован)* — виртуальные/удалённые бэкенды ввода-вывода архивов (SFTP, S3, WebDAV).
- **`FPM_CAP_KEY`** *(зарезервирован)* — внешние провайдеры ключей и секретов (системный keyring, SSH agent, vault).
- **`FPM_CAP_ARC_TAP`** *(активен в v1)* — потоковый перехватчик записи (`FPM_ARC_BYTES`), получающий байты архива на лету по мере записи томов. Используется в [`fpm-hash`](fpm/fpm-hash/).
- **`FPM_CAP_PRE_ADD`** *(активен в v1)* — опциональный хук перед записью записи (`FPM_STAGE_PRE_ADD`), возвращающий `ALLOW`/`SKIP`/`ABORT`/`STOP` до вызова `write_archive`. Используется в [`fpm-pathcheck`](fpm/fpm-pathcheck/) и [`fpm-probe`](fpm/fpm-probe/).

---

## 2. Использование из CLI, обнаружение и безопасность

```bash
# Короткое имя (ищет в --fpm-dir, затем в <exe_dir>/fpm/, затем в <exe_dir>/)
arc a --fpm=manifest backup.arc ./data

# С опциями плагина после ':'
arc a --fpm=manifest:fmt=csv,out=inventory.csv backup.arc ./data

# Можно повторять для нескольких плагинов
arc a --fpm=manifest:fmt=jsonl --fpm=manifest:fmt=csv,out=inv.csv backup.arc ./data

# Явный каталог поиска или прямой путь к плагину
arc a --fpm-dir=/opt/freearc/fpm --fpm=manifest backup.arc ./data
arc a --fpm=/opt/freearc/fpm/fpm-manifest.so:stem=1 backup.arc ./data

# Команды распаковщика (передаются в unarc автоматически)
arc l --fpm=manifest backup.arc
arc t --fpm=manifest:fmt=csv backup.arc
arc x --fpm=manifest backup.arc -dp./out

# Обнаружение и краткая справка по опциям (сканируются строго --fpm-dir, <exe_dir>/fpm/, <exe_dir>/; никогда CWD)
arc --list-fpm
arc --fpm-dir=/opt/freearc/fpm --list-fpm
arc --fpm-info sign
arc --fpm-info /opt/freearc/fpm/fpm-sign.so
```

Поддерживаемые команды хоста:
- **`arc`**: `a`, `m`, `mf` (внутренний id `M`), `u`, `f`, `d`, `j` (передаёт как вновь записанные записи, так и `verbatim_blocks` с точным `compressor` для каждого блока).
- **`unarc`**: `l`, `v`, `lt`, `lb`, `t`, `x`, `e`, `p` (передаёт точный индекс solid-блока и `compressor` из `DIRECTORY_BLOCK`).

### Модель безопасности
Поскольку плагины FPM работают вне песочницы потока кодека (произвольный файловый ввод-вывод, хуки, в будущем — сеть):
1. **Нулевая автозагрузка из CWD**: размещение `fpm-manifest.so` / `fpm-manifest.dll` в текущем рабочем каталоге **не** приведёт к его загрузке при указании `--fpm=manifest`.
2. **Только доверенный `arc.ini`**: опции `--fpm` и `--fpm-dir` в секции `[Default options]` работают из `-cfg=<path>`, `<exe_dir>/arc.ini` и `/etc/arc.ini`, но **игнорируются с предупреждением** при автоматическом обнаружении из `./arc.ini` (CWD).
3. **Порядок поиска для коротких имён** (`<name>` → `fpm-<name>.so` / `fpm-<name>.dll`, в нижнем регистре):
   1. `--fpm-dir=<dir>` (если указан явно)
   2. `<exe_dir>/fpm/`
   3. `<exe_dir>/`
4. **Явные пути** (содержащие `/` или `\`) загружаются напрямую.
5. **Буквы дисков Windows** (например, `C:\path\fpm-manifest.dll:fmt=csv`) сохраняются при разделении `<path>:<params>`.

### Настройка значений по умолчанию через `arc.ini`
Используйте секцию `[Default options]` в **доверенном** `arc.ini` (см. [`arc.ini.example`](arc.ini.example)):
```ini
[Default options]
a = --fpm=manifest:fmt=jsonl
arc = --fpm=notify:on=error,desktop=1
unarc = --fpm=xattr:optional=1
```
Переопределение для одной команды с помощью `--no-fpm` (или `--fpm-`):
```bash
arc a --no-fpm backup.arc ./data
arc a --no-fpm --fpm=manifest backup.arc ./data
```

### Влияние на размер бинарников (измерено, stripped)
Переключатель времени компиляции: `make ENABLE_FPM=0` полностью удаляет весь код хоста FPM (заглушки SFX и `libunarc` всегда собираются без FPM).

| Платформа | Бинарник | Текущий размер (stripped) | Примечание |
|---|---|---:|---|
| **Win64** | `arc.exe` | `2 296 320 B` | FPM включён (`+12 800 B` на базовом измерении ABI v1) |
| **Win64** | `unarc.exe` | `892 416 B` | FPM включён (`+8 192 B` на базовом измерении ABI v1) |
| **Win64** | `arc.sfx.exe` | `812 544 B` | Без FPM (`+0 B`, 0 строк FPM) |
| **Win64** | `arc-mini.sfx.exe` | `456 192 B` | Без FPM (`+0 B`, 0 строк FPM) |
| **Win64** | `unarc.dll` | `799 232 B` | Без FPM (`+0 B`, 0 строк FPM) |
| **Win64** | `fpm-manifest.dll` | `205 824 B` | Статический libgcc/libstdc++, экспортирует только `FpmMain` |
| **Linux** | `arc` | `1 821 696 B` | FPM включён (`+12 288 B` на базовом измерении ABI v1) |
| **Linux** | `unarc` | `578 272 B` | FPM включён (`+4 096 B` на базовом измерении ABI v1) |
| **Linux** | `arc.sfx` / `arc-mini.sfx` | `508 608 B` / `204 820 B` | Без FPM (`+0 B`, проверено: `0 строк FPM`) |
| **Linux** | `libunarc.so` | `535 136 B` | Без FPM (`+0 B`, проверено: `0 строк FPM`) |
| **Linux** | `fpm-manifest.so` | `30 456 B` | Экспортирует только `FpmMain`, 0 лишних `.so`-зависимостей |

*Размеры всех 22 встроенных плагинов (Linux / Win64) приведены в справочнике (`docs/freearc-c-handbook.ru.html` §7b). `tests/test_fpm_abi.py` проверяет отсутствие строк FPM в `arc.sfx`, `arc-mini.sfx` и `libunarc.so`.*

**Накладные расходы во время выполнения, когда FPM не используется:** ноль вызовов `dlopen`, ноль сканирований каталогов, ноль лишних аллокаций и ноль инструкций внутри циклов сжатия/распаковки.

---

## 3. Справочник по ABI v1 (`fpm/fpm.h`)

Каждый плагин экспортирует **единственный символ C**:
```c
typedef int __cdecl FPM_CALLBACK(void *instance, int op, void *ptr, int64_t n);
typedef int __cdecl FPM_MAIN(int operation, FPM_CALLBACK callback, void *instance);
FPM_EXPORT FPM_MAIN FpmMain;
```
Все структуры используют `#pragma pack(push, FPM, 1)` и начинаются с поля `uint32_t struct_size` для прямой совместимости. При чтении полезных данных событий всегда проверяйте `sz >= (int)sizeof(Struct)`.

### Операции (`operation`)
| Операция | Значение | Данные через `FPM_CB_GET_EVENT_DATA` |
|---|---:|---|
| `FPM_INIT` | `1` | — (регистрация ID, версии, описания, справки, возможностей, чтение параметров) |
| `FPM_DONE` | `2` | — (освобождение ресурсов перед выгрузкой) |
| `FPM_ARCHIVE_BEGIN` | `10` | `const FpmArchiveInfo *` |
| `FPM_ENTRY` | `11` | `const FpmEntryInfo *` |
| `FPM_ARCHIVE_END` | `12` | `const FpmArchiveSummary *` |
| `FPM_ARC_BYTES` | `13` | `const FpmArcBytes *` (потоковый перехват записи во время создания архива, требует `FPM_CAP_ARC_TAP`) |
| `FPM_CONTAINER_EXTRACT` | `14` | `FpmContainerRequest *` (проверка или распаковка внешнего контейнера во временный каталог хоста, требует `FPM_CAP_CONTAINER`) |

### Точный порядок жизненного цикла хоста (критично!)

Понимание точного порядка вызовов предотвращает неочевидные ошибки со сбросом состояния:

- **При создании в `arc` (`a` / `m` / `M`):**
  1. `FPM_INIT` (один раз на каждую опцию `--fpm=`; повторяющиеся флаги получают разные указатели `instance`)
  2. `FPM_CONTAINER_EXTRACT` (только `FPM_CAP_CONTAINER`):
     - Первый проход с `flags = FPM_CONTAINER_FLAG_PROBE`, `dest_dir = NULL` — быстро возвращайте `FPM_ACTION_SKIP` для не-контейнеров (временные каталоги не создаются).
     - Второй проход с `flags = 0`, `dest_dir = <host temp dir>` — распакуйте содержимое, заполните `out_file_count`, `out_total_bytes` и при необходимости `out_flags |= FPM_CONTAINER_FLAG_KEEP_ROOT`.
  3. `FPM_ARCHIVE_BEGIN` + `FPM_ENTRY` (`stage = FPM_STAGE_PRE_ADD`) (только `FPM_CAP_PRE_ADD`) — возвращайте `FPM_ACTION_ALLOW` (`0`), `FPM_ACTION_SKIP` (`1`), `FPM_ACTION_ABORT` (`2`, код выхода ≠ 0) или `FPM_ACTION_STOP` (`3`, чистое завершение dry-run с кодом `0`).
  4. `write_archive`: **`FPM_ARC_BYTES` (только `FPM_CAP_ARC_TAP`) передаёт байты потоково *во время* записи архива — *до* пост-записывающего `FPM_ARCHIVE_BEGIN`!** Возврат `FPM_ACTION_ABORT` (`2`) или фатальной отрицательной ошибки корректно прерывает запись (код выхода ≠ 0).
     - **Правило:** никогда не сбрасывайте буферы потокового хеша/подписи внутри `FPM_ARCHIVE_BEGIN`! Сбрасывайте состояние запуска внутри `FPM_ARCHIVE_END` (и лениво инициализируйте в `FPM_INIT`).
  5. `FPM_ARCHIVE_BEGIN` (только `FPM_CAP_HOOK`) — пропускается, если `begin_sent` уже был доставлен этому экземпляру плагина.
  6. `FPM_ENTRY` (`stage = FPM_STAGE_ADD`, только `FPM_CAP_HOOK`) — передаёт все обычные файлы и verbatim-блоки с точными `block_index` и `compressor`.
  7. `FPM_ARCHIVE_END` (только `FPM_CAP_HOOK`) — гарантированно вызывается даже при фатальных ошибках (из `atexit()` с `exit_code != 0`).
  8. Хост удаляет временные каталоги контейнеров **после** `FPM_ARCHIVE_END` (чтобы хуки после записи ещё могли инспектировать распакованные файлы).
  9. `FPM_DONE` (вызывается в обратном порядке загрузки перед `dlclose`/`FreeLibrary`).
- **В `unarc` (`l` / `v` / `lt` / `lb` / `t` / `x` / `e` / `p`):**
  1. `FPM_INIT` → `FPM_ARCHIVE_BEGIN` (обратите внимание: fail-closed плагины, такие как `fpm-sign`, проверяют подписи **здесь**, до того как распаковка запишет хотя бы один файл!) → `FPM_ENTRY` (`LIST`/`TEST`/`EXTRACT`) → `FPM_ARCHIVE_END` → `FPM_DONE`.

### Битовая маска возможностей (`FPM_CB_SET_CAPS`, `n`)
| Флаг | Бит | Описание |
|---|---:|---|
| `FPM_CAP_HOOK` | `1 << 0` | Хуки жизненного цикла (`FPM_ARCHIVE_BEGIN`, `FPM_ENTRY`, `FPM_ARCHIVE_END`). |
| `FPM_CAP_VERIFY` | `1 << 1` | Зарезервирован для будущей отдельной host-операции только проверки. |
| `FPM_CAP_CONTAINER` | `1 << 2` | Активен в v1: проверка и распаковка внешних контейнеров (`FPM_CONTAINER_EXTRACT`). |
| `FPM_CAP_STORAGE` | `1 << 3` | Зарезервирован для удалённых/виртуальных бэкендов ввода-вывода архивов. |
| `FPM_CAP_KEY` | `1 << 4` | Зарезервирован для внешних провайдеров ключей/секретов. |
| `FPM_CAP_ARC_TAP` | `1 << 5` | Активен в v1: потоковый перехватчик записи на лету (`FPM_ARC_BYTES`). |
| `FPM_CAP_PRE_ADD` | `1 << 6` | Активен в v1: опциональный фильтр/анализатор записей перед записью (`FPM_STAGE_PRE_ADD`). |

### Полные упакованные структуры событий (`#pragma pack(push, FPM, 1)`)

```c
typedef struct FpmArchiveInfo {
  uint32_t    struct_size;    /* sizeof(FpmArchiveInfo) */
  uint32_t    flags;          /* FPM_ARC_FLAG_SOLID(1), MULTIVOL(2), ENCRYPTED(4), SFX(8), STEM_NAME(16) */
  int32_t     cmd;            /* 'a','u','f','m','M','l','v','L','b','t','x','e','p' */
  uint32_t    volume_count;   /* Количество томов (1 для однофайлового архива) */
  uint64_t    entry_count;    /* Известное количество записей (0, если неизвестно) */
  uint64_t    archive_size;   /* Общий размер архива в байтах (0, если неизвестен) */
  const char *archive_path;   /* Базовый путь архива в UTF-8 */
  const char *method;         /* Метод сжатия в UTF-8 (может быть NULL/пустым) */
} FpmArchiveInfo;

typedef struct FpmEntryInfo {
  uint32_t    struct_size;        /* sizeof(FpmEntryInfo) */
  uint32_t    flags;              /* IS_DIR(1), IS_SYMLINK(2), HAS_CRC(4), HAS_MODE(8), HAS_COMPSIZE(16), HAS_UID_GID(32), HAS_VOL_INDEX(64) */
  int32_t     stage;              /* ADD(1), LIST(2), TEST(3), EXTRACT(4), PRE_ADD(5) */
  int32_t     status;             /* OK/EXTRACTED(0), SKIPPED(1), ERROR(2), OVERWRITTEN(3) */
  int32_t     block_index;        /* Индекс solid-блока (-1, если неизвестен) */
  uint32_t    crc32;              /* Корректен при установленном FPM_ENTRY_HAS_CRC */
  uint32_t    mode;               /* POSIX mode/attrs при установленном FPM_ENTRY_HAS_MODE */
  uint32_t    reserved;           /* Устанавливается в 0 */
  int64_t     mtime;              /* Метка времени Unix в секундах (0, если неизвестна) */
  uint64_t    size;               /* Несжатый размер в байтах */
  uint64_t    compsize;           /* Упакованный размер solid-блока при установленном FPM_ENTRY_HAS_COMPSIZE */
  const char *rel_path;           /* Сохранённый путь внутри архива в UTF-8 */
  const char *disk_path;          /* Исходный/целевой путь на диске в UTF-8 (может быть NULL) */
  const char *symlink_target;     /* Цель символьной ссылки в UTF-8 (может быть NULL) */
  const char *compressor;         /* Компрессор solid-блока в UTF-8 (может быть NULL) */
  uint32_t    uid;                /* POSIX uid при установленном FPM_ENTRY_HAS_UID_GID */
  uint32_t    gid;                /* POSIX gid при установленном FPM_ENTRY_HAS_UID_GID */
  uint32_t    first_volume_index; /* Номер первого тома (с 1) при установленном FPM_ENTRY_HAS_VOL_INDEX */
} FpmEntryInfo;

typedef struct FpmArchiveSummary {
  uint32_t    struct_size;        /* sizeof(FpmArchiveSummary) */
  int32_t     cmd;
  int32_t     exit_code;          /* 0 при успехе, не 0 при ошибке */
  uint32_t    volume_count;
  uint64_t    elapsed_ms;
  uint64_t    entry_count;
  uint64_t    file_count;
  uint64_t    dir_count;
  uint64_t    skipped_count;
  uint64_t    error_count;
  uint64_t    total_orig_bytes;
  uint64_t    total_packed_bytes;
  const char *archive_path;
  const char *first_volume_path;  /* Всегда проверяйте первым при многотомной верификации! */
} FpmArchiveSummary;

typedef struct FpmArcBytes {
  uint32_t    struct_size;  /* sizeof(FpmArcBytes) */
  uint32_t    volume_index; /* Индекс тома, начиная с 1 */
  uint64_t    offset;       /* Смещение в байтах внутри данного тома */
  uint64_t    len;          /* Количество байт в data */
  const void *data;         /* Буфер байт только для чтения */
} FpmArcBytes;

typedef struct FpmContainerRequest {
  uint32_t    struct_size;     /* sizeof(FpmContainerRequest) */
  uint32_t    flags;           /* Вход: FPM_CONTAINER_FLAG_PROBE (1<<0) */
  uint32_t    out_flags;       /* Выход: FPM_CONTAINER_FLAG_KEEP_ROOT (1<<1) */
  uint32_t    reserved;        /* Устанавливается в 0 */
  const char *src_path;        /* Путь исходного контейнера на диске в UTF-8 */
  const char *dest_dir;        /* Временный каталог хоста в UTF-8 (NULL во время PROBE) */
  uint64_t    max_files;       /* Необязательное ограничение хоста (0 = значение по умолчанию плагина) */
  uint64_t    max_bytes;       /* Необязательное ограничение хоста (0 = значение по умолчанию плагина) */
  uint64_t    out_file_count;  /* Выход: количество распакованных не-каталогов */
  uint64_t    out_total_bytes; /* Выход: общий объём распакованных байт */
} FpmContainerRequest;
```

### Общие header-only хелперы (`fpm/common/`)

Используйте эти проверенные заголовки без внешних зависимостей вместо повторной реализации криптографии или эвристик распознавания:

| Заголовок | Назначение |
|---|---|
| `common/b3.h` | Автономный хешер BLAKE3 (потоковый режим + дедупликация по полным файлам). |
| `common/blake2b.h` | Хешер BLAKE2b-512 / с переменной длиной выхода (используется в `fpm-sign`). |
| `common/cls_detect.h` | Сканер установленных плагинов `cls-*` только по именам файлов (без побочных эффектов) плюс список из 18 плагинов `--auto-cls` (`is_auto_cls`, зеркало `kAutoClsOrder[]`) и небольшие JSON/CSV-помощники. |
| `common/crc32.h` | Быстрый CRC-32 (SFV/IEEE). |
| `common/ed25519.h` | Портативная подпись/проверка Ed25519 (совместимая с Minisign, отклоняет ключи малого порядка). |
| `common/fpm_util.h` | Общие безопасные утилиты: `AtomicFile` / `write_all_atomic`, UTF-8 Win32 I/O, строгий разбор параметров, экранирование JSON (RFC-8259), `secure_zero`. |
| `common/gzip_stream.h` | Потоковый читатель gzip/BGZF (использует встроенное подмножество zlib `Z_SOLO`; обнаруживает усечённые потоки). |
| `common/lang_detect.h` | Контекстно-защищённые эвристики определения языка/региона для игровых деревьев каталогов. |
| `common/md5.h` | Потоковый хешер MD5. |
| `common/sha256.h` | Потоковый хешер SHA-256. |
| `common/sha512.h` | Потоковый хешер SHA-512 (используется в Ed25519). |
| `common/utf8.h` | Валидатор UTF-8, нормализация NFC и case-folding для кириллицы, детектор устаревших кодировок. |

### Callback-функции хоста (`op`)
| Callback | Значение | Семантика |
|---|---:|---|
| `FPM_CB_GET_PARAMSTR` | `1` | Копирует строку опций UTF-8 в `ptr` (ёмкость `n`); возвращает длину. |
| `FPM_CB_LOG` | `2` | Записывает строку UTF-8 `ptr` с уровнем `n` (`FPM_LOG_INFO=0`, `WARN=1`, `ERROR=2`). |
| `FPM_CB_GET_ARCHIVE_PATH` | `3` | Копирует текущий путь архива UTF-8 в `ptr` (ёмкость `n`). |
| `FPM_CB_GET_EXE_DIR` | `4` | Копирует каталог исполняемого файла хоста UTF-8 в `ptr` (ёмкость `n`). |
| `FPM_CB_GET_VERSION` | `5` | Копирует строку версии хоста (например, `"1.5.1"`) в `ptr` (ёмкость `n`). |
| `FPM_CB_GET_EVENT_DATA` | `6` | Записывает указатель на данные текущего события в `*(const void **)ptr`; возвращает `struct_size`. |
| `FPM_CB_GET_SIDECAR_PATH` | `7` | Вход: ASCIIZ-суффикс в `ptr` (например, `".xattr"`); выход: разрешённый путь sidecar-файла с учётом `--checksum-stem` (ёмкость `n`). |
| `FPM_CB_SET_CAPS` | `101` | (`FPM_INIT`) Регистрирует битовую маску `FPM_CAP_*`, переданную в `n`. |
| `FPM_CB_SET_ID` | `102` | (`FPM_INIT`) Регистрирует ASCIIZ-идентификатор плагина (`ptr`). |
| `FPM_CB_SET_VERSION` | `103` | (`FPM_INIT`) Регистрирует ASCIIZ-версию плагина (`ptr`). |
| `FPM_CB_SET_DESC` | `104` | (`FPM_INIT`) Регистрирует краткое ASCIIZ-описание (`ptr`, отображается в `arc --list-fpm` и `--fpm-info`). |
| `FPM_CB_SET_SOFT_FAIL` | `105` | (`FPM_INIT`) Если `n=1`, ошибки плагина выводят предупреждение, не прерывая команду хоста. |
| `FPM_CB_SET_HELP` | `106` | (`FPM_INIT`, опционально) Регистрирует краткую многострочную ASCIIZ-справку по использованию и опциям (`ptr`, отображается в `arc --fpm-info <name>`). |

### Коды возврата
- `FPM_OK` / `FPM_ACTION_ALLOW` (`0`), `FPM_ACTION_SKIP` (`1`, пропуск на этапе pre-add), `FPM_ACTION_ABORT` (`2`, аварийное завершение `rc != 0`), `FPM_ACTION_STOP` (`3`, чистая остановка dry-run `rc == 0`).
- Статусы записей (`FpmEntryInfo.status`): `FPM_STATUS_OK` / `FPM_STATUS_EXTRACTED` (`0`), `FPM_STATUS_SKIPPED` (`1`), `FPM_STATUS_ERROR` (`2`), `FPM_STATUS_OVERWRITTEN` (`3`).
- Ошибки: `FPM_ERROR_GENERAL` (`-1`), `FPM_ERROR_NOT_IMPLEMENTED` (`-2`), `FPM_ERROR_INVALID_PARAM` (`-3`), `FPM_ERROR_IO` (`-4`), `FPM_ERROR_SOFT` (`-5`, нефатальное предупреждение).

### Структуры событий
- **`FpmArchiveInfo`**: `struct_size`, `flags` (`SOLID`, `MULTIVOL`, `ENCRYPTED`, `SFX`, `STEM_NAME`), `cmd`, `volume_count`, `entry_count`, `archive_size`, `archive_path`, `method`.
- **`FpmEntryInfo`**: `struct_size`, `flags` (`IS_DIR`, `IS_SYMLINK`, `HAS_CRC`, `HAS_MODE`, `HAS_COMPSIZE`, `HAS_UID_GID`, `HAS_VOL_INDEX`), `stage` (`ADD`, `LIST`, `TEST`, `EXTRACT`, `PRE_ADD`), `status` (`OK`/`EXTRACTED`, `SKIPPED`, `ERROR`, `OVERWRITTEN`), `block_index`, `crc32`, `mode`, `reserved`, `mtime`, `size`, `compsize` *(упакованный размер solid-блока)*, `rel_path`, `disk_path`, `symlink_target`, `compressor`, `uid`, `gid`, `first_volume_index` *(начальный том, с 1)*.
- **`FpmArchiveSummary`**: `struct_size`, `cmd`, `exit_code`, `elapsed_ms`, `entry_count`, `file_count`, `dir_count`, `skipped_count`, `error_count`, `total_orig_bytes`, `total_packed_bytes`, `volume_count`, `archive_path`, `first_volume_path`.
- **`FpmArcBytes`**: `struct_size`, `volume_index` (с 1), `offset` (внутри тома), `len`, `data` (фрагмент только для чтения).
- **`FpmContainerRequest`**: `struct_size`, `flags` (`FPM_CONTAINER_FLAG_PROBE=1`, `FPM_CONTAINER_FLAG_KEEP_ROOT=2`), `out_flags`, `reserved`, `src_path`, `dest_dir` (`NULL` во время probe), `max_files`, `max_bytes`, `out_file_count`, `out_total_bytes`.

---

## 4. Написание собственного плагина на C

Поскольку `fpm/fpm.h` — это чистый C ABI заголовок, писать плагины на C можно без лишних накладных расходов рантайма (примеры SDK для Rust и Free Pascal появятся после стабилизации дополнительных семейств возможностей).

Сохраните этот минимальный пример как `fpm/fpm-hello/fpm-hello.c`:

```c
#include <stdio.h>
#include "fpm.h"

static uint64_t g_entries = 0;

FPM_EXPORT int __cdecl FpmMain(int op, FPM_CALLBACK cb, void *inst) {
  if (!cb) return FPM_ERROR_INVALID_PARAM;

  switch (op) {
  case FPM_INIT:
    cb(inst, FPM_CB_SET_ID, "hello", 0);
    cb(inst, FPM_CB_SET_VERSION, "1.0.0", 0);
    cb(inst, FPM_CB_SET_DESC, "Minimal FPM lifecycle counter example", 0);
    cb(inst, FPM_CB_SET_HELP, "Usage: --fpm=hello (no options)", 0);
    cb(inst, FPM_CB_SET_CAPS, NULL, FPM_CAP_HOOK);
    cb(inst, FPM_CB_SET_SOFT_FAIL, NULL, 1);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN:
    g_entries = 0;
    return FPM_OK;

  case FPM_ENTRY: {
    const FpmEntryInfo *e = NULL;
    int sz = cb(inst, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz >= (int)sizeof(FpmEntryInfo) && e)
      g_entries++;
    return FPM_OK;
  }

  case FPM_ARCHIVE_END: {
    char msg[128];
    snprintf(msg, sizeof(msg), "seen %llu entries", (unsigned long long)g_entries);
    cb(inst, FPM_CB_LOG, msg, FPM_LOG_INFO);
    return FPM_OK;
  }

  case FPM_DONE:
    return FPM_OK;

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
```

### Команды сборки

**Linux (`.so`, экспорт только `FpmMain`):**
```bash
gcc -O2 -fPIC -fvisibility=hidden -Wall -Wextra -Ifpm \
    fpm/fpm-hello/fpm-hello.c \
    -shared -Wl,--version-script=fpm/fpm-exports.map \
    -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s \
    -o fpm/build/linux/fpm-hello.so
```

**Windows x64 (`.dll` через MinGW-w64):**
```bash
x86_64-w64-mingw32-gcc -O2 -fvisibility=hidden -Wall -Wextra -Ifpm \
    fpm/fpm-hello/fpm-hello.c \
    -shared -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s \
    -o fpm/build/win64/fpm-hello.dll
```

**Проверка:**
```bash
arc a --fpm-dir=fpm/build/linux --fpm=hello test.arc ./some_dir
```

### Замечания для будущих плагинов на Rust и Free Pascal
- Экспортируйте единственный неискажённый (unmangled) символ C с именем `FpmMain` и соглашением о вызовах `cdecl` (Rust: `#[no_mangle] pub extern "C" fn FpmMain(...)`, FPC: `function FpmMain(...): LongInt; cdecl; export;`).
- Соответствуйте `#pragma pack(push, FPM, 1)` (`#[repr(C, packed)]` в Rust, `packed record` в Free Pascal) и всегда проверяйте `struct_size`, возвращаемый `FPM_CB_GET_EVENT_DATA`.
- **Никаких статических деструкторов C++ и хранение состояния на экземпляр**: в POSIX обработчик `FPM_ARCHIVE_END` может выполниться из `atexit()` хоста *после* того, как деструкторы `__cxa_atexit` загруженной через `dlopen()` библиотеки выполнятся в порядке LIFO, а повторяющиеся флаги `--fpm=<name>:...` разделяют одно отображение библиотеки. Все встроенные C++-плагины хранят состояние в куче в `std::map<void *, State> *` с ключом `instance` и освобождают его в `FPM_DONE`.
- По мере развития FPM в `fpm/templates/` будут добавлены отдельные шаблоны для Rust и Free Pascal.

### Чек-лист усиления безопасности, сборки и проверки
- **Экспорты и зависимости (проверяется через `python3 tests/test_fpm_abi.py`)**:
  - Linux / RISC-V 64: экспортировать **только `FpmMain`** (`-Wl,--version-script=fpm-exports.map -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -Wl,--build-id=none -Wl,-z,relro,-z,now -s`, `-fno-exceptions -fno-rtti -fvisibility=hidden`). Разрешённые `DT_NEEDED`: `libc.so.6`, `libstdc++.so.6`, `libm.so.6`, `libgcc_s.so.1`, `libpthread.so.0`, `libdl.so.2`.
  - Windows x64: экспортировать **только `FpmMain`** (`-static-libgcc -static-libstdc++ -Wl,-O1 -Wl,--gc-sections -Wl,--as-needed -s`). Разрешённые импорты: **только `KERNEL32.dll`, `msvcrt.dll`** (опциональные внешние библиотеки вроде `libarchive` или `libnotify` подгружайте через `dlopen`/`LoadLibraryW`, а не линкуйте напрямую).
  - Всегда проверяйте `if (!cb) return FPM_ERROR_INVALID_PARAM;` в самом начале `FpmMain`.
  - Всегда проверяйте `sz >= (int)sizeof(Struct)` при каждом вызове `FPM_CB_GET_EVENT_DATA`.
  - Используйте **UTF-16 wide Win32 API** (`CreateFileW`, `_wfopen`, `FindFirstFileW`, `CreateProcessW`) для работы с Unicode-путями в Windows.
  - **Никакой инъекции команд оболочки**: никогда не вызывайте `system()` или `/bin/sh -c`; используйте `fork`/`execvp` (POSIX) или `CreateProcessW` (Win32).
  - **Пути sidecar-файлов**: запрашивайте `FPM_CB_GET_SIDECAR_PATH`, чтобы опция `--checksum-stem` учитывалась автоматически.
  - **Плагины контейнеров (`FPM_CAP_CONTAINER`)**: всегда обеспечивайте защиту от zip-slip (`..`, абсолютные пути, буквы дисков, управляющие символы, выходящие за пределы каталога симлинки), а также ограничения `max_files`, `max_bytes` и `max_ratio` на *каждом* бэкенде (возвращая `FPM_ACTION_ABORT` даже при `soft=1`).
- **Команды сборки и тестирования**:
  ```bash
  # Добавьте <name> в FPM_PLUGINS, all, win64 в fpm/Makefile (riscv64 подхватывает FPM_PLUGINS автоматически)
  make -C fpm -j4 build/linux/fpm-<name>.so build/win64/fpm-<name>.dll build/linux-riscv64/fpm-<name>.so
  python3 tests/test_fpm_abi.py
  build/linux/arc --fpm-dir=fpm/build/linux --list-fpm
  build/linux/arc --fpm-dir=fpm/build/linux --fpm-info <name>
  wine build/win64/arc.exe --fpm-dir=fpm/build/win64 --list-fpm
  qemu-riscv64 -L /usr/riscv64-linux-gnu build/linux-riscv64/arc --fpm-dir=fpm/build/linux-riscv64 --list-fpm
  ```

---

## 5. Встроенные плагины

| Плагин | README | Результат |
|---|---|---|
| `fpm-manifest` | [`fpm/fpm-manifest/README.md`](fpm/fpm-manifest/README.md) | Sidecar-инвентаризация JSONL / CSV с метаданными записей, индексом блока, `compressor` и сводкой |
| `fpm-xattr` | [`fpm/fpm-xattr/README.md`](fpm/fpm-xattr/README.md) | Сохраняет/восстанавливает POSIX xattrs (по умолчанию `user.*`, без перехода по симлинкам) или переносимые атрибуты Win32 в `<archive>.xattr` / `<stem>.xattr` |
| `fpm-notify` | [`fpm/fpm-notify/README.md`](fpm/fpm-notify/README.md) | Уведомления о завершении/ошибках (`FPM_ARCHIVE_END` гарантирован при `rc != 0`) через `cmd=`, webhook, `libnotify.so.4`/`notify-send` или `syslog` (`FPM_ERROR_SOFT` по умолчанию) |
| `fpm-hash` | [`fpm/fpm-hash/README.md`](fpm/fpm-hash/README.md) | Потоковый расчёт на лету sidecar-файлов BLAKE3 (`.b3`), SHA-256 (`.sha256`), MD5 (`.md5`), SFV/CRC-32 (`.sfv`), XXH3-64 (`.xxh3`) и XXH3-128 (`.xxh128`) для томов через `FPM_ARC_BYTES` (без повторного чтения, `repack`/`all`/`both`, `eol=`, `mode=`, поддержка многотомности) |
| `fpm-pathcheck` | [`fpm/fpm-pathcheck/README.md`](fpm/fpm-pathcheck/README.md) | Кроссплатформенный валидатор путей и коллизий (`FPM_CAP_PRE_ADD` `warn`/`skip`/`abort` до записи + аудит в `unarc`) |
| `fpm-probe` | [`fpm/fpm-probe/README.md`](fpm/fpm-probe/README.md) | Выборочный предварительный анализатор корпуса (энтропия, выборочный `XXH3-64` или опциональный `exact=1` полный **BLAKE3**-поиск дубликатов + `dup_out=`, сканер установленных CLS через `common/cls_detect.h`, `cls_dir=`, `dry_run=1`, вывод JSON) |
| `fpm-filehash` | [`fpm/fpm-filehash/README.md`](fpm/fpm-filehash/README.md) | Пофайловые списки BLAKE3 (`.files.b3`), SHA-256 (`.files.sha256`), MD5 (`.files.md5`), SFV/CRC-32 (`.files.sfv`), XXH3-64 (`.files.xxh3`) и XXH3-128 (`.files.xxh128`) (совместимы с `b3sum`/`sha256sum`/`md5sum`/`xxhsum`/RSFV/QuickSFV/RapidCRC/NewCrc; `eol=`, `sep=`, `mode=`, `check=<path>`) с проверкой после распаковки |
| `fpm-repack` | [`fpm/fpm-repack/README.md`](fpm/fpm-repack/README.md) | Инвентаризация игровых каталогов для репаков (21 семейство, вкл. `dispack`, `flac`, `zipnn`, `.wem`/`FSB5`, `balrogg`, `pja`/`ppa`/`paia`, `cso`/`ecm`, научные данные), сканер установленных CLS (`cls_dir=`), аудит вложенных контейнеров (ZIP CD/bit-3, UE `.pak`, `.Z`) и redist/PE, отчёты JSON/JSONL и генератор `arc.groups` (`dry_run=1`, `LIST`) |
| `fpm-rinex` | [`fpm/fpm-rinex/README.md`](fpm/fpm-rinex/README.md) | Инспектор метаданных GNSS RINEX v2/v3/v4 и CRINEX v1.0/v3.0 с опциональной проверкой полноты эпох `body=1` (JSONL/CSV, `dry_run=1`) |
| `fpm-metrics` | [`fpm/fpm-metrics/README.md`](fpm/fpm-metrics/README.md) | Экспортёр метрик уровня команды в форматах JSON / JSONL / Prometheus textfile на `FPM_ARCHIVE_END` (атомарная запись, `soft=1` по умолчанию, включая ошибки) |
| `fpm-fits` | [`fpm/fpm-fits/README.md`](fpm/fpm-fits/README.md) | Каталогизатор заголовков и HDU для FITS / `.fits.gz` без зависимости от CFITSIO (блоки по 2880 байт, без загрузки пикселей, `.fitscat.jsonl`, `dry_run=1`, `LIST`) |
| `fpm-fastq` | [`fpm/fpm-fastq/README.md`](fpm/fpm-fastq/README.md) | Потоковый O(1) QC-анализ FASTQ / `.fastq.gz` (с поддержкой BGZF) с определением Phred `+33`/`+64`/`ambiguous` и без сохранения последовательностей в памяти (`dry_run=1`, `LIST`) |
| `fpm-geo` | [`fpm/fpm-geo/README.md`](fpm/fpm-geo/README.md) | Каталогизатор IFD и GeoKeys (`34735`/`34736`/`34737`) для TIFF v42 / BigTIFF v43 / GeoTIFF без внешних зависимостей, с `bbox`, `GDAL_NODATA` и без загрузки пикселей (`.geocat.jsonl`, `dry_run=1`, `LIST`) |
| `fpm-selective` | [`fpm/fpm-selective/README.md`](fpm/fpm-selective/README.md) | Селективный классификатор игровых деревьев (`rules=` + общие эвристики `common/lang_detect.h`, `keep_lang=`, `lang=`, `minconf=`), экспортирующий `@listfile`-списки только файлов (`.selective.{required,optional,lang-*,4k,dlc,bonus,soundtrack,artbook,tools}`) и `.selective.jsonl` (`dry_run=1`, `ADD`, `LIST`) |
| `fpm-exif` | [`fpm/fpm-exif/README.md`](fpm/fpm-exif/README.md) | Аудитор метаданных и EXIF для JPEG/PNG/TIFF/WebP/GIF без внешних зависимостей (64-битный `fseeko`, `gps=0` по умолчанию, `has_xmp`/`has_icc`/`has_comment`/`has_thumb`/`has_anim`/`metadata_bytes`, `list=`, `fail=gps\|meta`, JSONL/CSV, `dry_run=1`, `LIST` `no_source`) |
| `fpm-dicom` | [`fpm/fpm-dicom/README.md`](fpm/fpm-dicom/README.md) | Безопасный для приватности каталогизатор DICOM Part 10 без внешних зависимостей (`pii=0` по умолчанию, `hashuid=1` с опциональной `salt=`, Explicit/Implicit LE + Explicit BE + пропуск `SQ` с неопределённой длиной, остановка до `PixelData`, `.dicomcat.jsonl`, `dry_run=1`, `LIST` `no_source`) |
| `fpm-1c` | [`fpm/fpm-1c/README.md`](fpm/fpm-1c/README.md) · [`RU`](fpm/fpm-1c/README.ru.md) | Инвентаризатор бэкапов 1С:Предприятие и проверщик «холодных» бэкапов без внешних зависимостей (`1CD` 4K/8K–64K, `.dt` `1CIBDmpF0..3`, `.cf*`/`.epf`/`.erf`, проверка диск+запись `live=warn\|fail\|off`, потоковый SHA-256, `.1c.jsonl` и `@listfile`-списки, `dry_run=1`, `LIST` `no_source`) |
| `fpm-charset` | [`fpm/fpm-charset/README.md`](fpm/fpm-charset/README.md) · [`RU`](fpm/fpm-charset/README.ru.md) | Аудитор UTF-8 путей (`raw_path_hex`), NFC/регистровых коллизий кириллицы и устаревших текстовых кодировок без ICU (`CP1251`/`CP866`/`KOI8-R`/`ISO-8859-5`/`UTF-16`, `scan=<dir>`, `fail=off\|names\|any`, общий `common/utf8.h`) |
| `fpm-hdf5` | [`fpm/fpm-hdf5/README.md`](fpm/fpm-hdf5/README.md) | Каталогизатор метаданных HDF5 / NetCDF-4 / MATLAB v7.3 / NetCDF Classic (`CDF-1/2/5`) без внешних зависимостей (суперблоки v0–v3, `OHDR` v1/v2, `TREE`/`SNOD`/`HEAP` + плотные `FRHP`/`FHDB`/`FHIB` + `BTHD`/`BTIN`/`BTLF`, разметки v1–v4, фильтры v1/v2, атрибуты `GCOL` `vlen`, `.h5cat.jsonl`, `dry_run=1`, `LIST` `no_source`) |
| `fpm-sign` | [`fpm/fpm-sign/README.md`](fpm/fpm-sign/README.md) | Совместимое с Minisign подписывание архивов Ed25519 и fail-closed проверка до распаковки без внешних зависимостей (`.minisig` `"ED"`, на лету через `FPM_ARC_BYTES`, многотомная подпись и проверка, `keygen=` `0600` POSIX, `optional=0\|1`, `--checksum-stem`, в v1 отклоняет ключи scrypt `"Sc"`) |
| `fpm-ignore` | [`fpm/fpm-ignore/README.md`](fpm/fpm-ignore/README.md) | Фильтр `PRE_ADD` по правилам `.arcignore` / `.gitignore` и размеру без внешних зависимостей (отрицание `!`, `**`, `dir/`, `preset=dev\|cache\|all`, `max_size=`/`min_size=`/`skip_empty=`, `dry_run=1`, JSONL `out=`) |
| `fpm-convert` | [`fpm/fpm-convert/README.md`](fpm/fpm-convert/README.md) | Одношаговый конвертер внешних архивов (`.zip`/`.7z`/`.tar.*`/`.rar`/...) через статический минимальный `libarchive 3.8.12` (декодер `xz 5.8.5` + `zlib`/`bzip2`/`zstd`/`lz4` из репо) + опциональный fallback на `7z`/`unar` (без shell), проверки безопасности, `keep_root=0\|1`, `password=` (`arc a --fpm=convert out.arc input.7z -m5`) |
