# cls-hatanaka — plugin CLS v0.11 FreeArc-c pour Compact RINEX (RNXCMP)

Plugin natif **C99 64 bits** pour FreeArc-c (ABI **CLS v0.11**, `CLS_API_VERSION = 11`)
nommé **`hatanaka`**. Il enveloppe les moteurs officiels **RNXCMP** `rnx2crx` /
`crx2rnx` (Yuki Hatanaka, GSI Japon, **ver.4.1.0**) portés en bibliothèques
réentrantes, en mémoire, sans `stdio` ni `exit()`, dans un conteneur durci et
auto-vérifiant `CRX1` v1.

- `CLS_ID` = `hatanaka`, `CLS_VERSION` = `4.1.0-cls1`
- `CLS_THREAD_SAFE` = `1` (aucun état global mutable)
- `CLS_STREAM_MODE` = `11` (`STREAMING | WHOLE_FILE | DETERMINISTIC`) ; `-2`
  (`NOT_IMPLEMENTED`) toléré pour les anciens hôtes, toute autre erreur propagée
- `CLS_PROBE` : lit jusqu'à 256 octets par `CLS_PARTIAL_READ` en accumulant
  les lectures courtes (repli `CLS_FULL_READ` sur `-2`, autres erreurs
  négatives propagées), puis retourne `95` pour un en-tête RINEX Observation
  (`'O'` en colonne 20, `RINEX VERSION / TYPE` en colonnes 60..79, version
  2/3/4), `0` sinon
- `CLS_EXPAND_DATA` = `1`

## Fichiers

| Fichier | Rôle |
|---|---|
| `cls-hatanaka.c` | Plugin CLS : options, conteneur CRX1, CRC32, CRLF, probe, `ClsMain` |
| `rnx_ctx.h` | Déclarations partagées, `RnxMemIn`/`RnxMemOut`, contexte `RnxIo` embarqué par chaque moteur et helpers communs `static inline` (E/S bornées, arithmétique vérifiée, `rnx_io_exit`) |
| `rnx2crx_lib.c` | Portage réentrant de `rnx2crx.c` 4.1.0 + utilitaires (sortie mémoire, formateur borné) |
| `crx2rnx_lib.c` | Portage réentrant de `crx2rnx.c` 4.1.0 |
| `Makefile` | Compilation des 3 cibles (`linux`, `win64`, `linux-arm64`), drapeaux durcis |
| `arc.ini` | Alias `[Compression methods]` (sans jamais redéfinir `hatanaka` nu) |
| `LICENSE` | Copie exacte de `upstream_hatanaka/rnxcmp/docs/LICENSE.txt` + note wrapper |
| `NOTICE` | Attribution GSI, citation Hatanaka 2008, commit upstream |
| `verify_harness.c` | Harnais adversarial `dlopen` (ASan/UBSan/LSan, 4 threads) |
| `verify.sh` | Matrice de vérification complète (exit `0` si tout passe) |
| `build/linux/cls-hatanaka.so` | Linux x86_64 strippé |
| `build/win64/cls-hatanaka.dll` | Windows x64 (MinGW-w64) strippé |
| `build/linux-arm64/cls-hatanaka.so` | Linux ARM64 strippé |

## Compilation

```sh
make clean all      # gcc, x86_64-w64-mingw32-gcc, aarch64-linux-gnu-gcc
make linux | make win64 | make arm64
```

Drapeaux : `-std=c99 -O3 -DNDEBUG -fvisibility=hidden -Wall -Wextra -Werror
-Wundef -Wshadow -Wconversion -Wno-sign-conversion -fno-strict-aliasing
-fno-asynchronous-unwind-tables -fno-unwind-tables -fno-ident`, liens
`-shared -Wl,-z,noexecstack -Wl,--build-id=none -s` (Win64 : `-static-libgcc -s`).
ARM64 et Win64 utilisent `-fno-stack-protector` pour éviter toute dépendance
induite (`__stack_chk_guard` / `ld-linux-aarch64.so.1`).

## Déploiement et utilisation

Copier `cls-hatanaka.so` (ou `cls-hatanaka.dll`) à côté de `arc` / `unarc` /
`libunarc.so` (ou `arc.exe` / `unarc.exe` / `unarc.dll`), ou dans le dossier
de l'`arc.ini` passé par `-cfg=`.

```sh
arc a -cfg- -mhatanaka+lzma archive.arc obs.rnx
arc a -cfg- -mhatanaka:ep=50+lzma archive.arc obs.rnx
arc a -cfg=arc.ini -mhatanakalzma archive.arc obs.rnx
unarc x -cfg- -y -dout archive.arc
unarc p -cfg- archive.arc obs.rnx > obs_copie.rnx
```

Alias fournis par `arc.ini` (le nom nu `hatanaka` n'est **jamais** redéfini) :

```ini
[Compression methods]
hatanakalzma  = hatanaka+lzma
hatanakazstd  = hatanaka+zstd      ; nécessite un codec zstd disponible (cls-zstd)
hatanakareset = hatanaka:ep=100+lzma
```

## Options

Syntaxe `clé=valeur` séparée par `:`, validée strictement ; toute clé inconnue,
valeur hors plage ou syntaxe invalide retourne `CLS_ERROR_INVALID_COMPRESSOR` (`-7`).

| Option | Défaut | Plage / valeurs | Rôle |
|---|---|---|---|
| `b=` | `16m` | `64k..256m`, avec `b <= maxout` (`k`/`m`/`g`, `kb`/`mb`/`gb`, ou octets) | Taille de chunk (`CLS_BLOCK`) |
| `maxout=` | `256m` | `1m..512m`, avec `maxout >= b` | Plafond de sortie décodée par enregistrement (anti-bombe) |
| `skip=` | `0` | `0\|1` | Option `-s` de `rnx2crx` (époques étranges) |
| `ep=` | `0` | `0` ou `10..1000000` | Réinitialisation d'époque `-e` (`0` = défaut RNXCMP) |
| `crlf=` | `1` | `0\|1` | Normalisation/restauration des fins de ligne `\r\n` |
| `verify=` | `1` | `0\|1` | Vérification round-trip à l'encodage + `raw_crc32` au décodage |

Contrainte : `b <= maxout` (un chunk tient dans un enregistrement décodé) ;
toute combinaison `b > maxout` est refusée à la préparation (`-7`), ce qui
exclut les archives qu'un décodeur plafonné à `maxout` ne pourrait pas lire.
Un enregistrement `REC_CRX` ne peut pas non plus décoder au-delà de `raw_len`
(longueur déclarée) : `crx2rnx_mem` et l'expansion CRLF sont plafonnés à
`raw_len`, et la longueur obtenue doit toujours égaler `raw_len`.

`CLS_PREPARE_METHOD` canonise la chaîne via `CLS_SET_PARAMSTR` :
`b=16m:maxout=256m:skip=0:ep=0:crlf=1:verify=1` (tolère `-2`), et renseigne
`CLS_BLOCK = min(b, INT_MAX)`, `CLS_MEMORY = min(b*4 + 16 MiB, INT_MAX)`,
`CLS_DECOMPRESSION_MEMORY = min(b*3 + 16 MiB, INT_MAX)`, `CLS_EXPAND_DATA = 1`.

## Conteneur `CRX1` v1

- **En-tête de flux (12 B)** : `"CRX1"`, `version=1`, `flags=0`, `reserved=0`
  (u16 LE), `hdr_crc32` (u32 LE sur les 8 premiers octets).
- **Enregistrement (en-tête 20 B)** : `kind` (u8), `reserved[3]=0`, `raw_len`,
  `pay_len`, `raw_crc32`, `pay_crc32` (u32 LE).
  - `REC_RAW = 0x00` : `raw_len == pay_len`, `raw_crc32 == pay_crc32`.
  - `REC_CRX = 0x01` : 1 octet `flags` (bit 0 = `FLAG_CRLF`, autres bits
    interdits) suivi du flux Compact RINEX. À la décompression : `pay_crc32`
    est vérifié **avant** `crx2rnx`, `raw_len <= maxout` est contrôlé, puis
    longueur exacte et `raw_crc32` si `verify=1`.
  - `REC_END = 0xFF` : tous les champs à 0 ; tout octet parasite après
    `REC_END` est rejeté (`CLS_ERROR_BAD_COMPRESSED_DATA = -8`).
- **Lectures bornées** : charges utiles lues par tranches de `256 KiB`
  (`IO_QUANTUM`) avec allocation progressive plafonnée à `pay_len` : une
  longueur forgée `0xFFFFFFFF` est rejetée immédiatement (`> maxout`), sans
  pré-allocation OOM.
- **Propagation exacte des erreurs** : tout code négatif de `CLS_PARTIAL_READ`,
  `CLS_FULL_READ`, `CLS_FULL_WRITE` (notamment `-9`
  `CLS_ERROR_NO_MORE_DATA_REQUIRED`) est retourné tel quel.
- **Flux vide** : 32 octets (`CRX1` + `REC_END`) ; restaure 0 octet.

### Repli `REC_RAW` et garantie bit-exacte

Pour chaque chunk de `b` octets :

1. Tout chunk contenant un octet `\0` part directement en `REC_RAW`.
2. Si `crlf=1` et que le chunk est en CRLF pur, `\r\n` est normalisé en `\n`
   pour `rnx2crx` et le bit `FLAG_CRLF` est posé (restauration à la décompression).
3. `rnx2crx` est exécuté en mémoire (date CRINEX fixe `01-Jan-00 00:00`,
   sortie plafonnée à la taille brute).
4. Si `verify=1`, le CRX est décodé en mémoire par `crx2rnx` (avec restauration
   CRLF si `FLAG_CRLF`) et comparé octet pour octet au chunk brut.
5. Repli automatique en `REC_RAW` (sans erreur) si `rnx2crx` échoue, si la
   vérification diffère d'un seul octet, ou si le CRX n'est pas strictement
   plus petit que le brut.

Chaque chunk est encodé indépendamment : avec un petit `b=`, seul le chunk
contenant l'en-tête RINEX se compresse ; les chunks suivants (qui commencent
au milieu des données) retombent en `REC_RAW` — le round-trip reste bit-exact.
Les fichiers plus petits que l'en-tête CRINEX (ex. `tests/sample.rnx`, 1228 B)
retombent naturellement en `REC_RAW`.

## Ratios mesurés

Mesures `verify.sh` (archive FreeArc complète, un seul fichier par archive,
fixtures synthétiques déterministes : RINEX 3.01 LF 320 époques × 12 satellites,
RINEX 2.11 CRLF 320 époques × 8 satellites, RINEX 3.04 avec slips/LLI/champs vides) :

| Fixture | Brut (B) | `-m9` (B) | `-mhatanaka+lzma` (B) | `-mhatanaka:ep=50+lzma` (B) | Gain vs `-m9` |
|---|---:|---:|---:|---:|---:|
| `rinex301.rnx` (RINEX 3.01 LF) | 355 033 | 48 584 | **41 436** | 42 613 | **−15 %** |
| `rinex211_crlf.rnx` (RINEX 2.11 CRLF) | 315 837 | 45 124 | **34 941** | 35 983 | **−23 %** |
| `rinex304_slips.rnx` (RINEX 3.04 slips) | 76 341 | 11 960 | **9 753** | 10 016 | −18 % |

Sans LZMA (`-mhatanaka` seul), le conteneur CRX1 fait 139 221 B pour
`rinex301.rnx` et 120 851 B pour `rinex211_crlf.rnx` (preuve que `REC_CRX`
est bien utilisé). Les ratios dépendent beaucoup des données : les fixtures
synthétiques servent à vérifier la stricte supériorité sur `-m9`, pas à
prédire un ratio réel. Les valeurs du tableau sont celles du dernier
`verify.sh` (les tailles d'archive peuvent varier de ±2 octets d'un run à
l'autre ; `verify.sh` affiche les mesures courantes).

## Hygiène binaire (vérifiée par `verify.sh`)

| Cible | Taille | Exports | NEEDED / imports | GNU_STACK |
|---|---:|---|---|---|
| Linux x86_64 | 55 152 B | `ClsMain` seulement | `libc.so.6` | `RW` |
| Linux ARM64 | 67 456 B | `ClsMain` seulement | `libc.so.6` | `RW` |
| Windows x64 | 52 736 B | `ClsMain` seulement | `KERNEL32.dll`, `msvcrt.dll` | n/a |

## Tests

```sh
./verify.sh
```

`verify.sh` (exit `0`) enchaîne : compilation propre des 3 cibles, hygiène
binaire, génération Python des fixtures, compatibilité croisée avec les outils
RNXCMP officiels compilés depuis `upstream_hatanaka` (`sample.rnx` ↔
`sample.crx` et CRX RINEX 3.01), round-trips `arc`/`unarc` bit-exacts sur
toutes les fixtures et cas limites (vide, bruit, texte, navigation, `\0`,
tronqué, espaces finaux), assertion de ratio `< -m9`, alias `arc.ini`,
`-mt4 -m4x4:b256k:hatanaka`, archive solide `-s100m` + extraction sélective,
`unarc p` (stdout bit-exact, stderr vide), 19 options invalides rejetées
(dont `b > maxout`),
Wine Win64 (`arc.exe`, `unarc.exe`, `unarc.dll` via `host_dll.exe`), alias
`hatanakazstd` exécuté avec `cls-zstd`, QEMU
ARM64, compatibilité croisée Linux ↔ Win64 ↔ ARM64, et `verify_harness.c`
sous ASan + UBSan + LSan (plus de 1190 checks, 0 échec, 0 fuite, 0 UB,
4 threads concurrents, corruptions CRC/longueurs forgées/troncatures/fuzz
CRINEX à CRC valide, propagation exacte de `-9` à chaque étape d'E/S). Le
nombre exact de checks est affiché par le script.

Prérequis de `verify.sh` : `make`, `gcc`, `python3`, `readelf`, `nm`, `stat`,
`git`, `x86_64-w64-mingw32-gcc` + `x86_64-w64-mingw32-objdump`,
`aarch64-linux-gnu-gcc`, `wine` + `winepath`, `qemu-aarch64` (avec
`/usr/aarch64-linux-gnu`). Le script est autonome : le petit hôte Windows
`host_dll.exe` embarque ses propres déclarations minimales de l'API C
`unarc_run` / `unarc_cleanup` (aucun en-tête externe requis). L'alias
`hatanakazstd` est testé en exécution lorsque `cls/build/linux/cls-zstd.so`
est précompilé dans le dépôt (sinon sa définition est vérifiée seulement).
L'étape de propreté compare `git status -s` au début et à la fin du script :
les entrées hors de `_work/hatanaka_ws/` déjà présentes (travail concurrent
dans le dépôt partagé) sont affichées en `[INFO]`, et toute entrée nouvelle
hors workspace apparue pendant l'exécution fait échouer le script. Le script
utilise `/var/tmp` (ou `$TMPDIR`) comme dossier temporaire et désactive
`LD_PRELOAD` pour les binaires ASan.

## Limites connues

- `verify=0` désactive la vérification round-trip à l'encodage : un fichier
  CRLF avec `crlf=0:verify=0` produit alors un CRX dont le décodage rend des
  fins de ligne LF (non bit-exact). Le défaut `verify=1` garantit le bit-exact.
- `crlf=1` ne normalise que les chunks en CRLF **pur** ; les fins de ligne
  mixtes ou atypiques retombent en `REC_RAW` (bit-exact).
- Avec `crlf=0`, une entrée CRLF retombe en `REC_RAW` (le CRX pur perdrait les
  `\r` et la vérification échouerait) : bit-exact mais sans gain Hatanaka.
- `maxout` s'applique par enregistrement (pas au flux complet) ; `b` borne la
  taille d'un enregistrement brut.
- Les chunks suivant le premier ne contiennent pas d'en-tête RINEX et
  retombent en `REC_RAW` : préférer `b=16m` (défaut) ou plus pour les gros
  fichiers (jusqu'à 256m).
- `hatanakazstd` suppose un codec `zstd` disponible dans l'hôte (par ex. le
  plugin `cls-zstd`) ; `verify.sh` exécute cet alias avec
  `cls/build/linux/cls-zstd.so` lorsque ce binaire précompilé est présent.
- Le flux CRX embarqué est compatible `crx2rnx` officiel ; la ligne de date
  CRINEX est fixée à `01-Jan-00 00:00` pour le déterminisme.

## Licence et attribution

`rnx2crx_lib.c` et `crx2rnx_lib.c` sont des **versions modifiées** des sources
officielles GSI `rnx2crx.c` / `crx2rnx.c` (RNXCMP ver.4.1.0, commit upstream
`1a206997dd049fc14c0a3b105aa2f2e765257249`). Voir `LICENSE` (copie exacte de
`LICENSE.txt` GSI + note wrapper) et `NOTICE`.

Copyright (c) 2007 Geospatial Information Authority of Japan. All rights reserved.

Hatanaka, Y. (2008), *A Compression Format and Tools for GNSS Observation
Data*, Bulletin of the Geospatial Information Authority of Japan, 55, 21-30.
https://www.gsi.go.jp/ENGLISH/Bulletin55.html
