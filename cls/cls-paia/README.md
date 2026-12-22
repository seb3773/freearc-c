# cls-paia — plugin CLS v0.11 Free Pascal pour PAIA

`cls-paia` est un plugin **CLS v0.11** (FreeArc-c) écrit en **Free Pascal** qui
encapsule **YadeWira/PAIA** (licence MIT) pour la recompression **bit-exact** des
formats d'images/animation suivants :

- **GIF** (GIF87a/GIF89a, images et animations, LZW reconstruit bit à bit)
- **WebP** existants (`VP8L` lossless + alpha lossless, images clés `VP8` lossy)
- **FLI / FLC** (8/15/16/24 bits)
- **ANI** (curseurs/icônes 1–32 bits)
- **IFF ANIM** (deltas Amiga 3, 5, 7, 8, 74/`J`, 100, 101, 108)
- **FLIF** (rejeu du range coder)

Le plugin fonctionne sur **Linux x86_64**, **Windows x64** et **Linux ARM64**.
Il n'écrit jamais sur `stdout`/`stderr`, n'appelle ni `Halt` ni `ExitProcess`, et
confine toutes les exceptions Pascal à l'intérieur de `ClsMain`.

## Contenu du livrable

```text
cls-deliverable/
├── cls.pas                 Copie verbatim de src/Compression/_CLS/cls.pas (SDK CLS v0.11)
├── cls_paia.lpr            Point d'entrée CLS (library cls_paia, ClsMain)
├── paia_opts.pas           Options -mpaia, valeurs par défaut, chaîne canonique
├── paia_probe.pas          Détecteur de format partagé + CLS_PROBE
├── paia_io.pas             Lecture/écriture des callbacks CLS (tranches 256 KiB)
├── paia_pai1.pas           Conteneur PAI1 v1 + orchestration PAIA (compress/decompress)
├── paia_crc32.pas          CRC-32 IEEE (table constante 256 entrées, thread-safe)
├── Makefile                all / linux / win64 / arm64 / verify / clean
├── build/linux/cls-paia.so          Linux x86_64 (strippé)
├── build/win64/cls-paia.dll         Windows x64 (strippé)
├── build/linux-arm64/cls-paia.so    Linux ARM64 (strippé)
├── arc.ini                 Aliases FreeArc-c optionnels (paia = paia+lzma, ...)
├── LICENSE                 MIT (copié depuis upstream_paia/)
├── NOTICE                  NOTICE upstream + commit épinglé
├── README.md               Ce document
├── verify_harness.c        Harnais adversarial C (203 vérifications, dlopen)
└── verify.sh               Suite autonome de vérification (exit 0)
```

Upstream épinglé : `https://github.com/YadeWira/PAIA.git` commit
`151dc87ee6d7edda6f56838ce25788f0c4497774` (flux interne PAIA `STREAM_VERSION = 9`,
lecture rétrocompatible `v8` via `paia8codec.pas`).

## Compilation

Prérequis déjà présents sur la machine de build : FPC 3.2.2 (`ppcx64`), cross-units
Win64 dans `~/.local/fpc/units/x86_64-win64/rtl`, `ppcrossa64` dans
`~/.local/fpc/bin/` avec units dans `~/.local/fpc/units/aarch64-linux/rtl`,
`x86_64-w64-mingw32-gcc`, `aarch64-linux-gnu-gcc`, `wine`, `qemu-aarch64`.

```sh
make all          # linux + win64 + arm64
make linux        # build/linux/cls-paia.so
make win64        # build/win64/cls-paia.dll
make arm64        # build/linux-arm64/cls-paia.so
make verify       # lance ./verify.sh
make clean        # supprime build/
```

### Mode de compilation retenu

Les 3 cibles sont compilées avec **`-dPAIA_FAST`** et le **modèle pixel C** lié :
`upstream_paia/pas/paiapix.c` et `paia8pix.c` sont compilés en objets C purs
(`gcc -O3 -fwrapv -ffp-contract=off -fno-stack-protector -fno-builtin
-fno-tree-loop-distribute-patterns`, `-fPIC` sous Linux/ARM64 ; sans `libgcc` ni
`libstdc++`), puis liés dans la DLL/SO.

Le code est découpé en unités à responsabilité unique : `paia_opts.pas`
(options, chaîne canonique), `paia_probe.pas` (détecteur de format partagé et
`CLS_PROBE`), `paia_io.pas` (lecture/écriture des callbacks CLS),
`paia_pai1.pas` (conteneur PAI1 v1 et orchestration PAIA) et `cls_paia.lpr`
(cycle de vie CLS, `ClsMain`, `CLS_PREPARE_METHOD`).

Ce choix est validé par le harnais adversarial C (`verify_harness.c`, lancé par
`verify.sh` section 7 : **203 vérifications**, 0 échec, aucun SIGSEGV/AV, y
compris payloads PAIA internes corrompus avec `pay_crc` recalculé, CRC de
records bruts altérés, effets des toggles, repli GIF invalide, plafond `maxout`
à l'encodage, flux multi-chunks `>2×b`, propagation des erreurs de callback
(lecture, écriture, `-9` sur en-tête/charge/END) et concurrence 4 threads). Le mode vérifié `$R+`/`$Q+` (sans
`-dPAIA_FAST`) reste disponible en retirant `-dPAIA_FAST` de `COMMON_FPC_FLAGS`
dans le `Makefile` si l'on préfère la sécurité de bornes à la vitesse.

Drapeaux FPC/ld notables : `-O3 -n` (ignore `/etc/fpc.cfg`), `-Cg` (PIC),
`-k-z -knoexecstack` (pile non exécutable), `strip --strip-unneeded`.
Sous Windows, `paiaheap` est le **premier** unit de la clause `uses` (contournement
du verrou de tas FPC 3.2.2 dans une DLL) ; sous Unix, `cthreads` est **en premier**
(runtime/tas FPC thread-safe) et `IsMultiThread := True` est positionné à
l'initialisation de la bibliothèque.

## Intégration CLS v0.11

- `CLS_ID` = `paia.freearc-c`
- `CLS_VERSION` = `0.2.0-cls1`
- `CLS_THREAD_SAFE` = `1` (validé par le test concurrent 4 threads du harnais et
  par `-mt4 -m4x4:b256k:paia` ; tables PAIA en lecture seule)
- `CLS_STREAM_MODE` = `CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE |
  CLS_MODE_DETERMINISTIC` = **11** ; si un vieil hôte CLS v0.10 renvoie `-2`
  (`CLS_ERROR_NOT_IMPLEMENTED`) pour `CLS_STREAM_MODE`, l'erreur est ignorée et
  `CLS_INIT` réussit quand même.
- `CLS_PREPARE_METHOD` valide strictement les options, puis appelle :
  - `CLS_BLOCK` = `b` (défaut `16m`),
  - `CLS_MEMORY` = `min(b * 4 + 64 Mio, INT_MAX)`,
  - `CLS_DECOMPRESSION_MEMORY` = `min(b * 3 + 64 Mio, INT_MAX)`,
  - `CLS_EXPAND_DATA = 1`,
  - `CLS_SET_PARAMSTR` avec la chaîne canonique
    `b=<n>:maxout=<n>:gif=<0|1>:webp=<0|1>:fli=<0|1>:ani=<0|1>:anim=<0|1>:flif=<0|1>:verify=<0|1>`
    (tailles formatées `m`/`k`/octets).
  Les codes d'erreur négatifs renvoyés par les callbacks `CLS_BLOCK`,
  `CLS_MEMORY`, `CLS_DECOMPRESSION_MEMORY` et `CLS_EXPAND_DATA` (ainsi que par
  `CLS_ID`, `CLS_VERSION`, `CLS_THREAD_SAFE`) sont propagés tels quels ; seul
  `CLS_ERROR_NOT_IMPLEMENTED = -2` sur `CLS_STREAM_MODE` et `CLS_SET_PARAMSTR`
  est toléré pour les vieux hôtes.
- `CLS_PROBE` lit jusqu'à 4096 octets via `CLS_PARTIAL_READ`/`CLS_FULL_READ` en
  boucle (lectures courtes/0 EOF gérés) et retourne :

| Signature | Score |
|---|---:|
| `GIF87a`/`GIF89a` à l'offset 0 ou 128 (en-tête MacBinary) | 95 |
| `RIFF` + taille + `WEBP` | 95 |
| `FLIF` à l'offset 0 | 95 |
| `RIFF` + taille + `ACON` (ANI) | 95 |
| `FORM` + taille + `ANIM` (IFF ANIM) | 95 |
| FLIC : offset 4 ∈ {`$AF11`,`$AF12`,`$AF44`,`$AF30`,`$AF31`} (LE) et taille offset 0 ≥ 128 | 90 |
| Sinon (bruit, texte, vide, trop court) | 0 |

- Propagation exacte de `CLS_ERROR_NO_MORE_DATA_REQUIRED = -9` : sur
  `CLS_FULL_WRITE`, tout code négatif du callback (dont `-9` en extraction
  sélective d'une archive solide) est retourné **verbatim**, immédiatement.
- Toutes les lectures d'en-têtes/blocs utilisent une boucle `ReadFull` / lecture
  par tranches (aucune supposition qu'un seul appel remplit le tampon).

## Options `-mpaia:...`

Parser strict, insensible à la casse, segments `:key=value`. Toute clé inconnue,
segment vide (`::`, `:`, `:` final), valeur hors plage ou suffixe inconnu est
rejeté avec `CLS_ERROR_INVALID_COMPRESSOR = -7`.

| Option | Défaut | Plage | Effet |
|---|---|---|---|
| `b=<taille>` | `16m` | `64k..256m` | Taille de bloc lue par passe (`k`/`m` = puissances de 1024, ou octets bruts) |
| `maxout=<taille>` | `256m` | `1m..1g` | Plafond anti-bombe encodage/décodage |
| `gif=0\|1` | `1` | `0`/`1` | Pré-filtre GIF |
| `webp=0\|1` | `1` | `0`/`1` | Pré-filtre WebP (`VP8L`/`VP8`) |
| `fli=0\|1` | `1` | `0`/`1` | Pré-filtre FLI/FLC |
| `ani=0\|1` | `1` | `0`/`1` | Pré-filtre ANI |
| `anim=0\|1` | `1` | `0`/`1` | Pré-filtre IFF ANIM |
| `flif=0\|1` | `1` | `0`/`1` | Pré-filtre FLIF |
| `verify=0\|1` | `1` | `0`/`1` | Vérification round-trip bit-exact avant émission (fallback `kRecRaw` si échec) |

Avant `paiacodec.Compress`, le plugin vérifie le magic du chunk selon les flags
actifs (GIF aussi à l'offset 128 ; FLIC : taille ≥ 128 et magics `$AFxx`). Si
aucun item n'est pris, si la sortie PAIA n'est pas plus petite que l'entrée, ou si
`verify=1` échoue (écart/exception), le chunk est émis en `kRecRaw`.

La taille de chunk réellement lue en compression est **`min(b, maxout)`** : un
réglage `b=16m:maxout=1m` émet donc des records d'au plus 1 Mio et le flux reste
décodable avec les mêmes options (aucun record ne dépasse `maxout`).

## Format de flux `PAI1` v1

Tout est little-endian, CRC-32 IEEE (polynôme réfléchi `0xEDB88320`, init
`0xFFFFFFFF`, final XOR `0xFFFFFFFF`), sans dépendance externe.

### En-tête de flux (12 octets)

| Offset | Taille | Champ | Valeur |
|---:|---:|---|---|
| 0 | 4 | `magic` | `'PAI1'` |
| 4 | 1 | `version` | `1` |
| 5 | 1 | `flags` | `0` (sinon rejet) |
| 6 | 2 | `reserved` | `0` (sinon rejet) |
| 8 | 4 | `hdr_crc` | CRC-32 IEEE des octets `[0..7]` |

### Enregistrements (en-tête de 20 octets + `pay_len` octets)

| Offset | Taille | Champ | Rôle |
|---:|---:|---|---|
| 0 | 1 | `kind` | `0x00` = `kRecRaw`, `0x01` = `kRecPaia`, `0xFF` = `kRecEnd` |
| 1 | 3 | `reserved` | `0,0,0` (sinon rejet) |
| 4 | 4 | `raw_len` | `u32` LE : `1..min(maxout, 256 MiB)` pour un record de données ; `low32(total_raw)` pour `kRecEnd` |
| 8 | 4 | `pay_len` | `u32` LE : taille du payload (`1..maxout` ; `== raw_len` pour `kRecRaw`) pour `kRecRaw`/`kRecPaia` ; `high32(total_raw)` pour `kRecEnd` |
| 12 | 4 | `raw_crc` | CRC-32 IEEE des données brutes |
| 16 | 4 | `pay_crc` | CRC-32 IEEE du payload stocké |

- `kRecRaw` : `raw_len == pay_len`, `raw_crc == pay_crc == CRC(payload)`,
  payload = données brutes.
- `kRecPaia` : payload = flux PAIA (`paiacodec.Compress`), `raw_len` = taille
  d'origine, `raw_crc` = CRC des données brutes.
- `kRecEnd` (20 octets, sans payload) : choix retenu (identique à `cls-nest` /
  `cls-cso`) : `raw_len = low32(total_raw)`, `pay_len = high32(total_raw)`,
  `raw_crc = stream_crc` (CRC-32 courant de toutes les données brutes),
  `pay_crc = 0`.
- **Flux vide (0 B)** : en-tête 12 B + `kRecEnd` 20 B = **32 octets** ; la
  décompression restitue 0 B.

### Ordre de vérification et durcissement

1. En-tête : magic/version/flags/reserved/`hdr_crc` vérifiés avant tout.
2. Chaque enregistrement : `reserved == 0`, `kind` connu ; pour un record de
   données `raw_len` ∈ `1..min(maxout, 256 MiB)` et `pay_len <= maxout` ;
   `kRecRaw` exige `pay_len == raw_len` et `pay_crc == raw_crc`, `kRecPaia`
   exige `pay_len >= 1` ; pour `kRecEnd`, `raw_len = low32(total_raw)` et
   `pay_len = high32(total_raw)` sont validés contre `total_raw` cumulé,
   `raw_crc == stream_crc` et `pay_crc == 0`.
3. **Lecture par tranches de 256 KiB** : le payload n'est jamais alloué d'un
   bloc sur `pay_len` ; un en-tête forgé annonçant 256 MiB suivi d'EOF est rejeté
   dès la première tranche (pas de pic mémoire).
4. **Double CRC-32 dans l'ordre** : `pay_crc` est vérifié **avant** d'appeler
   `paiacodec.Decompress` ; si échec → `CLS_ERROR_BAD_COMPRESSED_DATA = -8` sans
   entrer dans le décodeur. Après décodage : `Length(decoded) == raw_len` **et**
   `crc32(decoded) == raw_crc`, sinon `-8`.
5. `kRecEnd` : lecture d'un octet supplémentaire ; tout octet parasite après
   `END` → `-8`. EOF prématuré, record tronqué, `reserved != 0`, `kind` inconnu,
   longueurs incohérentes → `-8`.

## Performances (fixtures officielles)

Tailles d'archive FreeArc en octets (en-tête d'archive inclus ; un seul fichier
par archive, nom relatif). `-mpaia+lzma` = plugin PAIA puis LZMA.

| Fixture | Brut | `-m9` | `-mpaia+lzma` | Brut → PAIA |
|---|---:|---:|---:|---:|
| `gif/interlaced.gif` | 10021 | 10094 | **6748** | 67.3 % |
| `webp/plasma_lossless.webp` | 7646 | 8013 | **6934** | 90.7 % |
| `webp/plasma_lossy_q50.webp` | 1094 | 1405 | 1438 | 131.4 % |
| `fli/dta16.flc` | 25388 | 2401 | **1340** | 5.3 % |
| `ani/cursor32.ani` | 25896 | 1155 | **975** | 3.8 % |
| `anim/deltaJ_cols.anim` | 23248 | 939 | **901** | 3.9 % |
| `flif/photo.flif` | 5208 | 5553 | **5092** | 97.8 % |

`-mpaia+lzma < -m9` est vérifié par `verify.sh` sur `gif`, `webp` lossless,
`fli`, `ani`, `anim` et `flif`. Sur la seule fixture WebP lossy,
`-mpaia+lzma` n'est pas meilleur que `-m9` (petit fichier, suppression du gain
PAIA par LZMA) ; `verify.sh` l'affiche sans l'imposer.

## Utilisation

Une fois `cls-paia.so` (Linux/ARM64) ou `cls-paia.dll` (Windows) placé à côté de
`arc`/`unarc`/`unarc.dll` (ou dans le dossier de `arc.ini`) :

```sh
arc a -cfg- -mpaia+lzma archive.arc dossier/
arc a -cfg- -mpaia:b=64m:verify=1+lzma archive.arc fichiers/
arc a -cfg- -mt4 -m4x4:b256k:paia archive.arc dossier/
unarc x -cfg- -y -dp sortie archive.arc
unarc p -cfg- -y archive.arc ./image.gif > image.gif
```

Aliases optionnels fournis dans `arc.ini` : `paia = paia+lzma`,
`paial = paia+lzma:max`, `paiaz = paia+zstd:19:ldm`.

## Hygiène binaire et compatibilité croisée

- Linux x86_64 : `build/linux/cls-paia.so` — ELF 64-bit, export dynamique
  **`ClsMain` uniquement**, `GNU_STACK` = **`RW`** (non exécutable), `NEEDED` =
  `libc.so.6` uniquement.
- Linux ARM64 : `build/linux-arm64/cls-paia.so` — ELF 64-bit AArch64, export
  **`ClsMain` uniquement**, `GNU_STACK` = **`RW`**, `NEEDED` = `libc.so.6`
  uniquement.
- Windows x64 : `build/win64/cls-paia.dll` — PE32+ x86-64, export **`ClsMain`
  uniquement**, imports limités aux DLL système Windows
  `kernel32.dll`, `oleaut32.dll`, `user32.dll` (aucun `libgcc_s_seh-1.dll`,
  `libwinpthread-1.dll` ni `libstdc++-6.dll`).
- Tailles (binaires strippés, build `-O3 -dPAIA_FAST` + C pixel model) :
  - `build/linux/cls-paia.so` : **1 204 712 octets**
  - `build/win64/cls-paia.dll` : **564 736 octets**
  - `build/linux-arm64/cls-paia.so` : **1 321 696 octets**

`verify.sh` couvre : build propre des 3 cibles, hygiène, round-trips bit-exact
sur les 6 familles + vide + 64 KiB de bruit, tableau de ratios, 8 toggles
(effet vérifié par le harnais C), régression `maxout` à l'encodage et flux
multi-chunks `>2×b`, `-mt4 -m4x4:b256k:paia`, solide `-s100m` + extraction
sélective (`-9`), pipe `unarc p`, rejet de 6 options invalides, Wine Win64
(`arc.exe`/`unarc.exe`/`unarc.dll` via harnais MinGW) + croisé Linux↔Win64,
QEMU ARM64 + croisé x86_64↔ARM64, harnais adversarial C (`verify_harness.c`,
`dlopen`, 203 checks),
et vérifie que `git -C /home/cdef/_PROJETS/ARC status -s` est vide.

## Licence

PAIA et ce plugin sont distribués sous licence **MIT** (voir `LICENSE` et
`NOTICE`, qui reprend aussi les tiers BLAKE3/FLIF/VP8/VP8L/zpaq-std).
