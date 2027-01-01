#include <algorithm>
#include <cmath>
#include <deque>
#include <dirent.h>
#include <errno.h>
#include <libgen.h>
#include <limits.h>
#include <map>
#include <set>
#include <unordered_map>
#include <stdarg.h>
#include <stdint.h>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

#include <unistd.h>
#include <vector>

#include "Compression/Compression.h"
#include "Compression/CLS/C_CLS.h"
#include "Environment.h"
#include "FpmHost.h"
#include "nbx_feat.h"
extern "C" {
#include "Compression/MM/mmdet.h"
}
#define FREEARC_WIN_POSIX_UTF8
#include "ArcIni.h"
#include "Version.h"
#include "Checksum.h"
#include "Recovery.h"
#include "SfxEmbedCls.h"
#include "WinCompat.h"

static ArcIni g_ini;
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <pthread.h>
#include <sys/statvfs.h>
#endif
#ifdef _WIN32
static inline void append_quoted_win_arg(std::wstring &out,
                                         const std::wstring &arg) {
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
    out += arg;
    return;
  }
  out.push_back(L'"');
  for (size_t i = 0; i < arg.size(); i++) {
    size_t backslashes = 0;
    while (i < arg.size() && arg[i] == L'\\') {
      backslashes++;
      i++;
    }
    if (i == arg.size()) {
      out.append(backslashes * 2, L'\\');
      break;
    } else if (arg[i] == L'"') {
      out.append(backslashes * 2 + 1, L'\\');
      out.push_back(L'"');
    } else {
      out.append(backslashes, L'\\');
      out.push_back(arg[i]);
    }
  }
  out.push_back(L'"');
}

static inline int run_win_utf8_spawn(const char *bin, int argc, char **argv) {
  std::wstring wbin = win_utf8_to_wide(bin);
  std::wstring cmdline;
  append_quoted_win_arg(cmdline, wbin);
  for (int i = 1; i < argc; i++) {
    cmdline.push_back(L' ');
    append_quoted_win_arg(cmdline, win_utf8_to_wide(argv[i]));
  }
  std::vector<wchar_t> mutable_cmd(cmdline.begin(), cmdline.end());
  mutable_cmd.push_back(L'\0');

  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  ZeroMemory(&si, sizeof(si));
  si.cb = sizeof(si);
  ZeroMemory(&pi, sizeof(pi));
  if (!CreateProcessW(NULL, &mutable_cmd[0], NULL, NULL, TRUE, 0, NULL, NULL,
                      &si, &pi)) {
    errno = ENOENT;
    return -1;
  }
  WaitForSingleObject(pi.hProcess, INFINITE);
  DWORD code = 1;
  GetExitCodeProcess(pi.hProcess, &code);
  CloseHandle(pi.hProcess);
  CloseHandle(pi.hThread);
  return (int)code;
}
#endif
static inline int arc_rename(const char *oldp, const char *newp) {
#ifdef _WIN32
  return win_rename_utf8(oldp, newp);
#else
  return rename(oldp, newp);
#endif
}

#include "ArcStructure.h"
#define aARCHIVE_VERSION make4byte(0, 0, 5, 9)
#define aNO_COMPRESSION "storing"
#define aDEFAULT_DIR_COMPRESSION "lzma:mfbt4:d1m"

FILE *g_logfile = NULL;

static void err_msg(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  if (g_logfile) {
    va_list ap2;
    va_copy(ap2, ap);
    vfprintf(g_logfile, fmt, ap2);
    fflush(g_logfile);
    va_end(ap2);
  }
  vfprintf(stderr, fmt, ap);
  va_end(ap);
}

#undef ON_CHECK_FAIL
#define ON_CHECK_FAIL()                                                        \
  do {                                                                         \
    if (g_logfile) {                                                           \
      fputs("\n", g_logfile);                                                  \
      fflush(g_logfile);                                                       \
    }                                                                          \
    fprintf(stderr, "\n");                                                     \
    exit(FREEARC_EXIT_ERROR);                                                  \
  } while (0)

static const char *g_usage =
    FREEARC_C_BANNER
    "Usage: arc <command> [options] archive[.arc] [files...]\n"
    "Commands:\n"
    "  a, add, create     add files to archive (creates if absent, appends if "
    "existing)\n"
    "  c                  add/update archive comment\n"
    "  cw                 write archive comment to file (or stdout)\n"
    "  ch, modify         modify archive (options, comment, lock, recompress)\n"
    "  k                  lock archive against further modifications\n"
    "  j                  join archives into destination archive\n"
    "  u, update          update newer files and add new files\n"
    "  f, freshen         freshen existing files in archive (no new files "
    "added)\n"
    "  d, delete          delete files/patterns from archive\n"
    "  m, move            move files & empty dirs to archive\n"
    "  mf                 move files only to archive (keep directories)\n"
    "  l, list            display archive listing (delegates to unarc)\n"
    "  lb                 display bare list of filenames\n"
    "  v                  display verbose archive listing with Unix "
    "attributes\n"
    "  lt                 display technical archive listing (files, CRC-32, "
    "blocks, ratios)\n"
    "  t, test            test archive integrity\n"
    "  e                  extract files without pathnames\n"
    "  x, extract         extract files with pathnames\n"
    "  p                  extract files to standard output (pipe)\n"
    "  r, repair          repair damaged archive using Reed-Solomon recovery "
    "record\n"
    "  rr[spec]           add/replace Reed-Solomon recovery record (e.g. "
    "rr5%)\n"
    "  s                  convert archive to self-extracting executable (SFX)\n"
    "Options:\n"
    "  -dp<DIR>, --diskpath=<DIR>  base directory on disk\n"
    "  -mt<N>, --multithreaded=<N> number of compression threads\n"
    "  -m METHOD          storing, lzma, tor, ppmd, grzip, tta\n"
    "                     levels: -m0..-m9, -mx/-max (= -m9), -m1x..-m9x\n"
    "                     chains: -m exe+lzma, -m rep+lzma, -m dict+ppmd, "
    "etc.\n"
    "  -ms / -ms-         store already-compressed files / disable\n"
    "  -md<SIZE>          override dictionary size (e.g. -md64m, -mda..-mdp)\n"
    "  -mc-ALGO / -mcd-   disable compression stage/filter (or +ALGO, A/B)\n"
    "  -dm<METHOD>        compression method for archive directory block\n"
    "  -bcj               activate x86 executable filter (alias: -exe)\n"
    "  -rep               activate repetition filter (rep:64m)\n"
    "  -srep[:OPTS]       activate built-in SREP deduplication preprocessor\n"
    "  -delta             activate delta filter\n"
    "  -dict              activate dictionary filter\n"
    "  -lzp               activate LZP filter\n"
    "  -mm                activate multimedia filter\n"
    "  -v<size>[,<rest>]  create multi-volume archive (e.g. -v10m, "
    "-v390m,400m)\n"
    "  -s                 solid archive (default)\n"
    "  -s-                one data block per file (nonsolid)\n"
    "  -s<size>           solid block size (e.g. -s64m)\n"
    "  -s<N>f             solid block by file count (e.g. -s10f)\n"
    "  -r                 recurse directories (default)\n"
    "  -r-                do not recurse\n"
    "  -rr[spec]          add Reed-Solomon recovery record (default 3%; e.g. "
    "-rr5%, -rr10m, -rr5%;4k, -rr100*4k; -rr- disables)\n"
    "  --dirs             store directory entries including empty dirs "
    "(default)\n"
    "  -ed, --nodirs      do not store directory entries / empty dirs\n"
    "  -ep, -ep0          store basenames only\n"
    "  -ep1               strip the first path component\n"
    "  -ep2, -ep3         expand to full path (leading root stripped safely)\n"
    "  -sl<SIZE>          select files strictly smaller than SIZE\n"
    "  -sm<SIZE>          select files strictly larger than SIZE\n"
    "  -k, --lock         lock archive against further modifications\n"
    "  -tk, --keeptime    preserve original archive timestamp on modify\n"
    "  --sync             synchronize archive with disk contents\n"
    "  --recompress       recompress existing archive blocks\n"
    "  -sfx[=STUB]        create SFX executable (aliases: mini, gui, inst, "
    "win64[-gui|-mini|-inst], linux, arm64, riscv64)\n"
    "  --embed-cls[=LIST] (-ec) embed required CLS plugins inside SFX (+ "
    "optional satellites)\n"
    "  -ap<path>          set archive path prefix\n"
    "  -z TEXT            archive comment (or -zFILE to read a file)\n"
    "  -x PATTERN         exclude files matching pattern (@listfile "
    "supported)\n"
    "  -i PATTERN         include only files matching pattern (@listfile "
    "supported)\n"
    "  -n PATTERN         include filter (0.67 alias for -i; bare -n is a "
    "no-op on create)\n"
    "  -p PASS            encrypt file data only (filenames remain visible)\n"
    "  -hp PASS            encrypt headers and data\n"
    "  -kf FILE, --keyfile=FILE  encrypt/decrypt using binary keyfile\n"
    "  -op PASS, -okf FILE old password/keyfile for reading existing archives\n"
    "  -ae ALG            aes (default), aes-128, aes-192, aes-256, "
    "aes-256-gcm (AEAD+Argon2id), aes-192-gcm, aes-128-gcm, blowfish, "
    "twofish, serpent\n"
    "  -ld<mem>           limit decompression memory (e.g. -ld64m, "
    "--LimitDecompMem)\n"
    "  -lc<mem>           limit compression memory (e.g. -lc128m, "
    "--LimitCompMem)\n"
    "  --logfile=<file>   write operation log to specified file (-lo)\n"
    "  -q                 quiet\n"
    "  --noarcext         do not append .arc to the archive name\n"
    "  -cfg<file>, --config=<file> use configuration file (default: arc.ini)\n"
    "  -cfg-, --no-config disable configuration file\n"
    "  --print-config     display definitions of compression methods\n"
    "  --version          display version and codename and exit\n"
    "  --external-srep    force external [External compressor:srep] instead of "
    "built-in SREP\n"
    "  --sha256, --md5    write SHA-256 / MD5 sidecar checksum file after "
    "archiving\n"
    "  --checksum=<alg>   write sidecar checksum: sha256, md5, both, or none\n"
    "  --checksum-stem    write <stem>.sha256/.md5 instead of "
    "<archive>.sha256/.md5\n"
    "  --verify-checksum  (t/x/e/p) verify .sha256/.md5 sidecar before "
    "unpack/test\n"
    "  --crc-poly=HEX     (l/v/lt/lb/t/e/x/p) use custom reflected CRC-32 "
    "polynomial\n"
    "  -nobitexact, --max-ratio   maximize ratio, format-compatible with "
    "legacy unarc\n"
    "  --auto-cls                 opt-in content-based CLS_PROBE routing via "
    "installed plugins\n"
    "  --copy-cls, --auto-cls-copy  copy used CLS plugins beside the output "
    "archive (skipped with --embed-cls)\n"
    "  --list-cls                 list all detected CLS plugins and exit\n"
    "  --cls-dir=<dir>            explicit search directory for CLS plugins\n"
    "  --cls-info <name>          show metadata & options help for a CLS plugin\n"
    "  --list-fpm                 list detected FPM plugins (never CWD) and exit\n"
    "  --fpm-info <name|path>     show metadata & options help for an FPM plugin\n"
    "  --fpm=<name|path>[:opts]   load an FPM extension plugin (repeatable)\n"
    "  --fpm-dir=<dir>            explicit search directory for FPM plugins\n"
    "  --no-fpm, --fpm-           disable FPM plugins configured in arc.ini\n"
    "  -mc=N                      set LZMA match finder search cycles "
    "(16..1000)\n"
    "  -fb=N                      set LZMA fast bytes / nice match length "
    "(32..273)\n"
    "  @LIST              read file names from LIST (one path per line)\n";

static int g_quiet = 0;
bool g_opt_nobitexact = false;
static bool g_opt_auto_cls = false;
static bool g_opt_copy_cls = false;
static bool g_opt_solid_continuous = false;
static std::string g_sort_order = "gerpn";
static bool g_sort_explicit = false;
static std::string g_opt_groups_file = "--";
static std::string g_work_dir;
static std::string g_effective_block_temp_dir;
static int g_opt_autodetect = -1;
static std::string g_opt_solid_raw;
static bool g_has_solid_raw = false;
static const char *g_self_argv0 = NULL;
static bool g_opt_embed_cls = false;
static std::string g_opt_embed_cls_spec;
static std::string g_opt_sfx_spec;
static uint64 default_parallel_mem_budget(uint64 limit_comp_mem);
static uint64 concurrent_block_mem(const std::string &chain);
int g_opt_mc = 0;
int g_opt_fb = 0;

struct MethodChange {
  char op; // '+', '-', '/'
  std::vector<std::string> groups;
  std::string algo1;
  std::string algo2;
};

static bool g_has_size_more = false;
static uint64 g_opt_size_more = 0;
static bool g_has_size_less = false;
static uint64 g_opt_size_less = 0;
static bool g_opt_store_compressed = false;
static bool g_opt_store_compressed_disable = false;
static uint64 g_opt_dict_size = 0;
static std::string g_opt_dir_method;
static bool g_opt_lock = false;
static int g_opt_locked_write = 0;
static bool g_opt_keeptime = false;
static bool g_opt_sync = false;
static bool g_opt_recompress = false;
static std::vector<MethodChange> g_mc_changes;
static std::string g_data_secret;
static bool g_has_data_secret = false;
static std::string g_hdr_secret;
static bool g_has_hdr_secret = false;
static std::string g_decrypt_secret;
static bool g_has_decrypt_secret = false;

static bool read_binary_file_bytes(const std::string &path, std::string &out) {
  out.clear();
#ifdef _WIN32
  FILE *f = win_fopen_utf8(path.c_str(), "rb");
#else
  FILE *f = fopen(path.c_str(), "rb");
#endif
  if (!f)
    return false;
  const size_t MAX_KEYFILE_BYTES = 1024u * 1024u;
  char buf[4096];
  size_t n;
  bool ok = true;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
    if (n > MAX_KEYFILE_BYTES - out.size()) {
      ok = false;
      errno = EFBIG;
      break;
    }
    out.append(buf, n);
  }
  volatile char *vb = (volatile char *)buf;
  for (size_t i = 0; i < sizeof(buf); i++)
    vb[i] = 0;
  if (ok)
    ok = (ferror(f) == 0);
  fclose(f);
  if (!ok && !out.empty()) {
    volatile char *vo = (volatile char *)&out[0];
    for (size_t i = 0; i < out.size(); i++)
      vo[i] = 0;
    out.clear();
  }
  return ok;
}

static bool parse_legacy_size_arg(const char *s, uint64 &out) {
  out = 0;
  if (!s || !*s)
    return false;
  if (*s == '=')
    s++;
  if (!*s || !isdigit((unsigned char)*s))
    return false;
  char *end = NULL;
  errno = 0;
  unsigned long long v = strtoull(s, &end, 10);
  if (errno != 0 || end == s)
    return false;
  uint64 mult = 1;
  if (*end) {
    char u = (char)tolower((unsigned char)*end);
    if (u == 'b')
      mult = 1;
    else if (u == 'k')
      mult = kb;
    else if (u == 'm')
      mult = mb;
    else if (u == 'g')
      mult = 1024ull * mb;
    else if (u == 't')
      mult = 1024ull * 1024ull * mb;
    else
      return false;
    end++;
    if (*end && tolower((unsigned char)*end) == 'b')
      end++;
    if (*end != '\0')
      return false;
  }
  if (v > UINT64_MAX / mult)
    return false;
  out = (uint64)v * mult;
  return true;
}

static const int MAX_VOL_SCAN = 999999;

static bool parse_legacy_dict_spec(const char *s, uint64 &out) {
  out = 0;
  if (!s || !*s)
    return false;
  if (s[0] && s[1] == '\0' && isalpha((unsigned char)s[0])) {
    int idx = tolower((unsigned char)s[0]) - 'a';
    if (idx < 0 || idx > 15)
      return false;
    out = 1ull << (16 + idx);
    return true;
  }
  if (!isdigit((unsigned char)s[0]))
    return false;
  char *end = NULL;
  errno = 0;
  unsigned long long v = strtoull(s, &end, 10);
  if (errno != 0 || end == s || v == 0)
    return false;
  uint64 mult = mb; // FreeArc 0.67: bare number means megabytes
  if (*end) {
    char u = (char)tolower((unsigned char)*end);
    if (u == 'b')
      mult = 1;
    else if (u == 'k')
      mult = kb;
    else if (u == 'm')
      mult = mb;
    else if (u == 'g')
      mult = 1024ull * mb;
    else if (u == 't')
      mult = 1024ull * 1024ull * mb;
    else
      return false;
    end++;
    if (*end && tolower((unsigned char)*end) == 'b')
      end++;
    if (*end != '\0')
      return false;
  }
  if (v > UINT64_MAX / mult)
    return false;
  out = (uint64)v * mult;
  return true;
}

static bool is_valid_ma_option(const char *a, int &out_level) {
  const char *aptr = NULL;
  if (start_with(a, "--autodetect")) {
    aptr = a + 12;
  } else if (start_with(a, "-ma")) {
    aptr = a + 3;
  } else {
    return false;
  }
  if (*aptr == '=')
    aptr++;
  if (*aptr == '\0' || strequ(aptr, "+") || strequ(aptr, "--")) {
    out_level = -1;
    return true;
  }
  if (strequ(aptr, "-")) {
    out_level = 0;
    return true;
  }
  if (aptr[0] >= '0' && aptr[0] <= '9' && aptr[1] == '\0') {
    out_level = aptr[0] - '0';
    return true;
  }
  return false;
}

static std::string map_legacy_rar_abbrev(const std::string &name) {
  if (name == "d")
    return "delta";
  if (name == "e")
    return "exe";
  if (name == "l")
    return "lzp";
  if (name == "r")
    return "rep";
  if (name == "z")
    return "dict";
  if (name == "a")
    return "$wav";
  if (name == "c")
    return "$bmp";
  if (name == "t")
    return "$text";
  return name;
}

static bool parse_legacy_mc_toggle(const char *rest, MethodChange &out) {
  if (!rest || !*rest)
    return false;
  std::string s(rest);
  bool has_slash_algo = (s.find('/') != std::string::npos &&
                         s.find("/$") == std::string::npos);
  bool looks_like_toggle =
      (s[0] == '-' || s[0] == '+' || s[0] == ':' || s[0] == '$' ||
       s[s.size() - 1] == '-' || s[s.size() - 1] == '+' || has_slash_algo);
  if (!looks_like_toggle)
    return false;

  out.groups.clear();
  out.algo1.clear();
  out.algo2.clear();
  std::string op_str = s;
  if (s[0] == '$') {
    size_t sep = s.find_first_of(":-+");
    if (sep == std::string::npos)
      return false;
    std::string gs = s.substr(0, sep);
    size_t p = 0;
    while (p < gs.size()) {
      size_t comma = gs.find(',', p);
      std::string g =
          (comma == std::string::npos) ? gs.substr(p) : gs.substr(p, comma - p);
      if (g.empty() || g[0] != '$')
        return false;
      if (g == "$default")
        g.clear();
      out.groups.push_back(g);
      if (comma == std::string::npos)
        break;
      p = comma + 1;
    }
    op_str = s.substr(sep);
  }
  if (!op_str.empty() && op_str[0] == ':')
    op_str = op_str.substr(1);
  if (op_str.empty())
    return false;

  if (op_str[0] == '+' || op_str[op_str.size() - 1] == '+') {
    if (op_str[0] == '+')
      op_str.erase(0, 1);
    if (!op_str.empty() && op_str[op_str.size() - 1] == '+')
      op_str.erase(op_str.size() - 1, 1);
    if (op_str.empty())
      return false;
    out.op = '+';
    out.algo1 = map_legacy_rar_abbrev(op_str);
    return true;
  }
  if (op_str[0] == '-' || op_str[op_str.size() - 1] == '-') {
    if (op_str[0] == '-')
      op_str.erase(0, 1);
    if (!op_str.empty() && op_str[op_str.size() - 1] == '-')
      op_str.erase(op_str.size() - 1, 1);
    if (op_str.empty())
      return false;
    out.op = '-';
    out.algo1 = map_legacy_rar_abbrev(op_str);
    return true;
  }
  size_t sl = op_str.find('/');
  if (sl != std::string::npos && sl > 0 && sl + 1 < op_str.size()) {
    out.op = '/';
    out.algo1 = map_legacy_rar_abbrev(op_str.substr(0, sl));
    out.algo2 = map_legacy_rar_abbrev(op_str.substr(sl + 1));
    return true;
  }
  return false;
}

static std::string stage_head_lower(const std::string &stage) {
  size_t c = stage.find(':');
  std::string h = (c == std::string::npos) ? stage : stage.substr(0, c);
  for (size_t i = 0; i < h.size(); i++)
    h[i] = (char)tolower((unsigned char)h[i]);
  return h;
}

static std::string format_dict_mb_or_bytes(uint64 bytes) {
  char buf[64];
  if (bytes >= (1024ull * mb) && (bytes % (1024ull * mb)) == 0)
    snprintf(buf, sizeof(buf), "%llug", (unsigned long long)(bytes / (1024ull * mb)));
  else if (bytes >= mb && (bytes % mb) == 0)
    snprintf(buf, sizeof(buf), "%llum", (unsigned long long)(bytes / mb));
  else if (bytes >= kb && (bytes % kb) == 0)
    snprintf(buf, sizeof(buf), "%lluk", (unsigned long long)(bytes / kb));
  else
    snprintf(buf, sizeof(buf), "%llub", (unsigned long long)bytes);
  return std::string(buf);
}

static std::string apply_dict_to_stage(const std::string &stage,
                                       uint64 dict_bytes) {
  std::string head = stage_head_lower(stage);
  std::string dstr = format_dict_mb_or_bytes(dict_bytes);
  if (head == "lzma" || head == "lzma2" || head == "rep" || head == "tor" ||
      head == "lzp" || head == "dict") {
    std::string rest = (stage.size() > head.size()) ? stage.substr(head.size() + 1) : std::string();
    std::vector<std::string> parts;
    if (!rest.empty()) {
      size_t p = 0;
      while (p < rest.size()) {
        size_t col = rest.find(':', p);
        parts.push_back(col == std::string::npos ? rest.substr(p) : rest.substr(p, col - p));
        if (col == std::string::npos)
          break;
        p = col + 1;
      }
    }
    bool replaced = false;
    for (size_t i = 0; i < parts.size(); i++) {
      if (parts[i].empty())
        continue;
      char c0 = parts[i][0];
      if ((c0 == 'd' && parts[i].size() >= 2 && isdigit((unsigned char)parts[i][1])) ||
          isdigit((unsigned char)c0)) {
        if (head == "lzma" || head == "lzma2") {
          parts[i] = (c0 == 'd') ? ("d" + dstr) : dstr;
          replaced = true;
          break;
        }
        if (isdigit((unsigned char)c0)) {
          parts[i] = dstr;
          replaced = true;
          break;
        }
      }
    }
    if (!replaced)
      parts.insert(parts.begin(), (head == "lzma" || head == "lzma2") ? ("d" + dstr) : dstr);
    std::string res = head;
    for (size_t i = 0; i < parts.size(); i++)
      res += ":" + parts[i];
    return res;
  }
  if (head == "ppmd") {
    std::string rest = (stage.size() > head.size()) ? stage.substr(head.size() + 1) : std::string();
    std::vector<std::string> parts;
    if (!rest.empty()) {
      size_t p = 0;
      while (p < rest.size()) {
        size_t col = rest.find(':', p);
        parts.push_back(col == std::string::npos ? rest.substr(p) : rest.substr(p, col - p));
        if (col == std::string::npos)
          break;
        p = col + 1;
      }
    }
    bool replaced = false;
    for (size_t i = 0; i < parts.size(); i++) {
      if (parts[i].size() >= 2 && isdigit((unsigned char)parts[i][0])) {
        char last = (char)tolower((unsigned char)parts[i][parts[i].size() - 1]);
        if (last == 'k' || last == 'm' || last == 'g' || last == 'b') {
          parts[i] = dstr;
          replaced = true;
          break;
        }
      }
    }
    if (!replaced)
      parts.push_back(dstr);
    std::string res = head;
    for (size_t i = 0; i < parts.size(); i++)
      res += ":" + parts[i];
    return res;
  }
  if (head == "tor") {
    std::string rest = (stage.size() > head.size()) ? stage.substr(head.size() + 1) : std::string();
    std::vector<std::string> parts;
    if (!rest.empty()) {
      size_t p = 0;
      while (p < rest.size()) {
        size_t col = rest.find(':', p);
        parts.push_back(col == std::string::npos ? rest.substr(p) : rest.substr(p, col - p));
        if (col == std::string::npos)
          break;
        p = col + 1;
      }
    }
    bool replaced = false;
    bool skipped_preset = false;
    for (size_t i = 0; i < parts.size(); i++) {
      if (parts[i].empty())
        continue;
      char c0 = parts[i][0];
      if (c0 == 'b' && parts[i].size() >= 2 && isdigit((unsigned char)parts[i][1])) {
        parts[i] = "b" + dstr;
        replaced = true;
        break;
      }
      bool all_digits = true;
      for (size_t k = 0; k < parts[i].size(); k++) {
        if (!isdigit((unsigned char)parts[i][k])) { all_digits = false; break; }
      }
      if (all_digits && !skipped_preset) {
        skipped_preset = true;
        continue;
      }
      if (isdigit((unsigned char)c0) && !all_digits) {
        parts[i] = dstr;
        replaced = true;
        break;
      }
    }
    if (!replaced)
      parts.push_back(dstr);
    std::string res = head;
    for (size_t i = 0; i < parts.size(); i++)
      res += ":" + parts[i];
    return res;
  }
  if (head == "4x4" && stage.size() > 4) {
    size_t pos = 4;
    while (pos < stage.size()) {
      size_t col = stage.find(':', pos);
      std::string tok = (col == std::string::npos) ? stage.substr(pos) : stage.substr(pos, col - pos);
      if (tok.empty())
        break;
      char c0 = tok[0];
      bool is_4x4_opt = ((c0 == 't' || c0 == 'i' || c0 == 'b') && tok.size() >= 2 && isdigit((unsigned char)tok[1]));
      if (!is_4x4_opt) {
        bool all_digits = true;
        for (size_t k = 0; k < tok.size(); k++)
          if (!isdigit((unsigned char)tok[k])) { all_digits = false; break; }
        is_4x4_opt = all_digits;
      }
      if (!is_4x4_opt || col == std::string::npos)
        break;
      pos = col + 1;
    }
    return stage.substr(0, pos) + apply_dict_to_stage(stage.substr(pos), dict_bytes);
  }
  return stage;
}

static bool mc_group_matches(const MethodChange &mc, const std::string &grp) {
  if (mc.groups.empty())
    return true;
  for (size_t i = 0; i < mc.groups.size(); i++) {
    if (mc.groups[i] == grp)
      return true;
  }
  return false;
}

static std::string apply_mc_and_dict_to_chain(const std::string &chain,
                                              const std::string &grp) {
  std::string cur = chain;
  if (!g_mc_changes.empty()) {
    std::vector<std::string> stages;
    size_t p = 0;
    while (p < cur.size()) {
      size_t pl = cur.find('+', p);
      std::string st = (pl == std::string::npos) ? cur.substr(p) : cur.substr(p, pl - p);
      if (!st.empty())
        stages.push_back(st);
      if (pl == std::string::npos)
        break;
      p = pl + 1;
    }
    for (size_t ci = 0; ci < g_mc_changes.size(); ci++) {
      const MethodChange &mc = g_mc_changes[ci];
      if (!mc_group_matches(mc, grp))
        continue;
      if (mc.op == '-') {
        if (!mc.algo1.empty() && mc.algo1[0] == '$')
          continue;
        std::vector<std::string> kept;
        for (size_t si = 0; si < stages.size(); si++) {
          std::string sh = stage_head_lower(stages[si]);
          if (sh == mc.algo1)
            continue;
          kept.push_back(stages[si]);
        }
        stages.swap(kept);
      } else if (mc.op == '+') {
        stages.insert(stages.begin(), mc.algo1);
      } else if (mc.op == '/') {
        for (size_t si = 0; si < stages.size(); si++) {
          if (stage_head_lower(stages[si]) == mc.algo1)
            stages[si] = mc.algo2;
        }
      }
    }
    if (stages.empty()) {
      cur = "storing";
    } else {
      cur.clear();
      for (size_t si = 0; si < stages.size(); si++) {
        if (si > 0)
          cur += "+";
        cur += stages[si];
      }
    }
  }
  if (g_opt_dict_size > 0 && cur != aNO_COMPRESSION) {
    std::vector<std::string> stages;
    size_t p = 0;
    while (p < cur.size()) {
      size_t pl = cur.find('+', p);
      std::string st = (pl == std::string::npos) ? cur.substr(p) : cur.substr(p, pl - p);
      if (!st.empty())
        stages.push_back(apply_dict_to_stage(st, g_opt_dict_size));
      if (pl == std::string::npos)
        break;
      p = pl + 1;
    }
    cur.clear();
    for (size_t si = 0; si < stages.size(); si++) {
      if (si > 0)
        cur += "+";
      cur += stages[si];
    }
  }
  if (g_opt_mc > 0 && cur != aNO_COMPRESSION) {
    char mcbuf[32];
    snprintf(mcbuf, sizeof(mcbuf), "mc%d", g_opt_mc);
    std::vector<std::string> stages;
    size_t p = 0;
    while (p < cur.size()) {
      size_t pl = cur.find('+', p);
      std::string st = (pl == std::string::npos) ? cur.substr(p) : cur.substr(p, pl - p);
      if (!st.empty()) {
        std::string sh = stage_head_lower(st);
        if (sh == "lzma" || (sh == "4x4" && st.find(":lzma") != std::string::npos)) {
          // Override any existing :mc<digits> token or append if missing
          std::vector<std::string> toks;
          size_t tp = 0;
          bool replaced = false;
          while (tp < st.size()) {
            size_t col = st.find(':', tp);
            std::string tk = (col == std::string::npos) ? st.substr(tp) : st.substr(tp, col - tp);
            if (!replaced && tk.size() >= 3 && tk[0] == 'm' && tk[1] == 'c' &&
                isdigit((unsigned char)tk[2])) {
              tk = mcbuf;
              replaced = true;
            }
            toks.push_back(tk);
            if (col == std::string::npos) break;
            tp = col + 1;
          }
          if (!replaced) toks.push_back(mcbuf);
          st.clear();
          for (size_t ti = 0; ti < toks.size(); ti++) {
            if (ti > 0) st += ":";
            st += toks[ti];
          }
        }
        stages.push_back(st);
      }
      if (pl == std::string::npos)
        break;
      p = pl + 1;
    }
    cur.clear();
    for (size_t si = 0; si < stages.size(); si++) {
      if (si > 0)
        cur += "+";
      cur += stages[si];
    }
  }
  return cur;
}

static void apply_mc_and_dict_to_groups(
    std::vector<std::pair<std::string, std::string>> &auto_groups) {
  if (g_opt_store_compressed) {
    bool found = false;
    for (size_t gi = 0; gi < auto_groups.size(); gi++) {
      if (auto_groups[gi].first == "$compressed") {
        auto_groups[gi].second = aNO_COMPRESSION;
        found = true;
      }
    }
    if (!found)
      auto_groups.push_back(std::make_pair("$compressed", aNO_COMPRESSION));
  }
  if (g_opt_store_compressed_disable) {
    for (size_t gi = 0; gi < auto_groups.size();) {
      if (auto_groups[gi].first == "$compressed")
        auto_groups.erase(auto_groups.begin() + gi);
      else
        gi++;
    }
  }
  for (size_t gi = 0; gi < g_mc_changes.size(); gi++) {
    const MethodChange &mc = g_mc_changes[gi];
    if (mc.op == '-' && !mc.algo1.empty() && mc.algo1[0] == '$') {
      for (size_t ai = 0; ai < auto_groups.size();) {
        if (auto_groups[ai].first == mc.algo1)
          auto_groups.erase(auto_groups.begin() + ai);
        else
          ai++;
      }
    }
  }
  for (size_t gi = 0; gi < auto_groups.size(); gi++) {
    auto_groups[gi].second =
        apply_mc_and_dict_to_chain(auto_groups[gi].second, auto_groups[gi].first);
  }
}

static uint64 parse_vol_size(const char *s);

static bool parse_strict_solid_arg(const char *sp, int &solid,
                                   uint64 &solid_block_size,
                                   int &solid_block_files) {
  if (!sp || !*sp) {
    solid = 1;
    solid_block_size = 0;
    solid_block_files = 0;
    return true;
  }
  if (strcasecmp(sp, "7z") == 0 || strcasecmp(sp, "cab") == 0) {
    solid = 1;
    solid_block_size = 0;
    solid_block_files = 0;
    return true;
  }
  if (strcasecmp(sp, "zip") == 0 || strcasecmp(sp, "arj") == 0 ||
      strequ(sp, "-")) {
    solid = 0;
    solid_block_size = 0;
    solid_block_files = 0;
    return true;
  }
  const char *dat = strchr(sp, ';');
  dat = dat ? dat + 1 : sp;
  if (!*dat) {
    solid = 1;
    solid_block_size = 0;
    solid_block_files = 0;
    return true;
  }
  const char *p = dat;
  bool any = false;
  while (*p) {
    if (*p == 'e' || *p == 'E') {
      any = true;
      p++;
      continue;
    }
    if (!isdigit((unsigned char)*p))
      return false;
    while (isdigit((unsigned char)*p))
      p++;
    any = true;
    if (!*p)
      break;
    char u = (char)tolower((unsigned char)*p);
    if (u == 'f') {
      p++;
    } else if (u == 'b' || u == 'k' || u == 'm' || u == 'g' || u == 't') {
      p++;
      if (u != 'b' && (*p == 'b' || *p == 'B'))
        p++;
    } else if (u != 'e') {
      return false;
    }
  }
  if (!any)
    return false;
  size_t slen = strlen(dat);
  if (slen > 0 && (dat[slen - 1] == 'f' || dat[slen - 1] == 'F')) {
    char *endf = NULL;
    errno = 0;
    long nf = strtol(dat, &endf, 10);
    if (errno != 0 || endf == dat || nf <= 0 || nf > INT_MAX)
      return false;
    solid = 2;
    solid_block_files = (int)nf;
    solid_block_size = 0;
  } else if (isdigit((unsigned char)dat[0])) {
    char *endn = NULL;
    errno = 0;
    unsigned long long nf = strtoull(dat, &endn, 10);
    if (errno == 0 && endn != dat && *endn == '\0') {
      if (nf <= 1) {
        solid = 0;
        solid_block_files = 0;
        solid_block_size = 0;
      } else {
        solid = 2;
        solid_block_files = (nf > (unsigned long long)INT_MAX) ? INT_MAX : (int)nf;
        solid_block_size = 0;
      }
    } else {
      uint64 val = parse_vol_size(dat);
      solid = 2;
      solid_block_size = val;
      solid_block_files = 0;
    }
  } else {
    solid = 1;
    solid_block_size = 0;
    solid_block_files = 0;
  }
  return true;
}

#ifdef _WIN32
#include <sys/utime.h>
static void preserve_archive_mtime(const std::string &arcname, time_t mtime,
                                   time_t atime, bool is_multivol) {
  if (mtime <= 0)
    return;
  struct _utimbuf ut;
  ut.actime = atime > 0 ? atime : mtime;
  ut.modtime = mtime;
  if (!is_multivol) {
    std::wstring wp = win_utf8_to_wide(arcname.c_str());
    if (!wp.empty())
      _wutime(wp.c_str(), &ut);
  } else {
    for (int i = 1; i <= MAX_VOL_SCAN; i++) {
      char vbuf[MY_FILENAME_MAX * 4];
      snprintf(vbuf, sizeof(vbuf), "%s.%03d", arcname.c_str(), i);
      std::wstring wp = win_utf8_to_wide(vbuf);
      if (wp.empty() || _wutime(wp.c_str(), &ut) != 0)
        break;
    }
  }
}
#else
static void preserve_archive_mtime(const std::string &arcname, time_t mtime,
                                   time_t atime, bool is_multivol) {
  if (mtime <= 0)
    return;
  struct utimbuf ut;
  ut.actime = atime > 0 ? atime : mtime;
  ut.modtime = mtime;
  if (!is_multivol) {
    if (utime(arcname.c_str(), &ut) != 0)
      err_msg("WARNING: failed to preserve timestamp on %s: %s\n",
              arcname.c_str(), strerror(errno));
  } else {
    for (int i = 1; i <= MAX_VOL_SCAN; i++) {
      char vbuf[MY_FILENAME_MAX * 4];
      snprintf(vbuf, sizeof(vbuf), "%s.%03d", arcname.c_str(), i);
      if (utime(vbuf, &ut) != 0)
        break;
    }
  }
}
#endif

static void msg(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  if (g_logfile) {
    va_list ap2;
    va_copy(ap2, ap);
    vfprintf(g_logfile, fmt, ap2);
    fflush(g_logfile);
    va_end(ap2);
  }
  if (!g_quiet) {
    vprintf(fmt, ap);
  }
  va_end(ap);
}

struct FileRec {
  std::string path;
  std::string dir;
  std::string name;
  uint64 size;
  uint32 mtime;
  uint8 isdir;
  uint32 crc;
  uint32 mode;
  bool is_symlink;
  std::string symlink_target;
  std::string datatype;
  uint64 content_sig;
  bool has_sig;
  uint64 simhash;
  bool has_simhash;
  int arc_group;

  FileRec()
      : size(0), mtime(0), isdir(0), crc(0), mode(0), is_symlink(false),
        content_sig(0), has_sig(false), simhash(0), has_simhash(false),
        arc_group(-1) {}
};

struct BlockInfo {
  int type;
  char compressor[MAX_METHOD_STRLEN];
  FILESIZE pos;
  FILESIZE origsize;
  FILESIZE compsize;
  uint32 crc;
};

class ByteWriter {
public:
  std::vector<char> buf;
  size_t pos;

  ByteWriter() : pos(0) {}

  size_t size() const { return pos; }
  void *data() { return pos ? &buf[0] : NULL; }

  void ensure(size_t n) {
    if (pos + n > buf.size())
      buf.resize(pos + n + 64);
  }

  void write_raw(const void *p, size_t n) {
    ensure(n);
    memcpy(&buf[pos], p, n);
    pos += n;
  }

  void write_u8(uint8 v) { write_raw(&v, 1); }
  void write_u32(uint32 v) { write_raw(&v, 4); }
  void write_u64(uint64 v) { write_raw(&v, 8); }

  void writeInteger(uint64 x) {
    if (x < 128ull) {
      ensure(4);
      uint32 v = (uint32)(x * 2u + 0u);
      memcpy(&buf[pos], &v, 4);
      pos += 1;
    } else if (x < 128ull * 128ull) {
      ensure(4);
      uint32 v = (uint32)(x * 4u + 1u);
      memcpy(&buf[pos], &v, 4);
      pos += 2;
    } else if (x < 128ull * 128ull * 128ull) {
      ensure(4);
      uint32 v = (uint32)(x * 8u + 3u);
      memcpy(&buf[pos], &v, 4);
      pos += 3;
    } else if (x < 128ull * 128ull * 128ull * 128ull) {
      ensure(4);
      uint32 v = (uint32)(x * 16u + 7u);
      memcpy(&buf[pos], &v, 4);
      pos += 4;
    } else if (x < (1ull << 35)) {
      ensure(8);
      uint64 v = (x << 5) + 15ull;
      memcpy(&buf[pos], &v, 8);
      pos += 5;
    } else if (x < (1ull << 42)) {
      ensure(8);
      uint64 v = (x << 6) + 31ull;
      memcpy(&buf[pos], &v, 8);
      pos += 6;
    } else if (x < (1ull << 49)) {
      ensure(8);
      uint64 v = (x << 7) + 63ull;
      memcpy(&buf[pos], &v, 8);
      pos += 7;
    } else if (x < (1ull << 56)) {
      ensure(8);
      uint64 v = (x << 8) + 127ull;
      memcpy(&buf[pos], &v, 8);
      pos += 8;
    } else {
      ensure(9);
      buf[pos] = (char)255;
      memcpy(&buf[pos + 1], &x, 8);
      pos += 9;
    }
  }

  void writeString(const char *s) { write_raw(s, strlen(s) + 1); }
};

static bool parse_single_vol_size(const char *s, size_t len, uint64 &out) {
  out = 0;
  if (!s || len == 0)
    return false;
  while (len > 0 && isspace((unsigned char)*s)) {
    s++;
    len--;
  }
  while (len > 0 && isspace((unsigned char)s[len - 1]))
    len--;
  if (len == 0 || !isdigit((unsigned char)s[0]))
    return false;

  uint64 val = 0;
  size_t i = 0;
  while (i < len && isdigit((unsigned char)s[i])) {
    uint64 d = (uint64)(s[i] - '0');
    if (val > (UINT64_MAX - d) / 10ULL)
      return false;
    val = val * 10ULL + d;
    i++;
  }
  while (i < len && isspace((unsigned char)s[i]))
    i++;

  uint64 mult = 1ULL;
  if (i < len) {
    char c = (char)tolower((unsigned char)s[i]);
    if (c == 'k')
      mult = 1024ULL;
    else if (c == 'm')
      mult = 1024ULL * 1024ULL;
    else if (c == 'g')
      mult = 1024ULL * 1024ULL * 1024ULL;
    else if (c == 'b')
      mult = 1ULL;
    else
      return false;
    i++;
    if (c != 'b' && i < len && tolower((unsigned char)s[i]) == 'b')
      i++;
    if (i != len)
      return false;
  }
  if (mult > 1ULL && val > UINT64_MAX / mult)
    return false;
  out = val * mult;
  return true;
}

static uint64 parse_vol_size(const char *s) {
  if (!s || !*s)
    return 0;
  if (*s == '=')
    s++;
  uint64 val = 0;
  if (!parse_single_vol_size(s, strlen(s), val))
    return 0;
  return val;
}

static bool parse_vol_spec(const char *s, uint64 &first_sz, uint64 &rest_sz) {
  first_sz = 0;
  rest_sz = 0;
  if (!s || !*s)
    return false;
  if (*s == '=')
    s++;
  const char *comma = strchr(s, ',');
  if (!comma) {
    uint64 val = 0;
    if (!parse_single_vol_size(s, strlen(s), val) || val == 0)
      return false;
    first_sz = val;
    rest_sz = val;
    return true;
  }
  if (strchr(comma + 1, ',') != NULL)
    return false;
  uint64 v1 = 0, v2 = 0;
  if (!parse_single_vol_size(s, (size_t)(comma - s), v1) ||
      !parse_single_vol_size(comma + 1, strlen(comma + 1), v2))
    return false;
  if (v1 == 0 || v2 == 0)
    return false;
  first_sz = v1;
  rest_sz = v2;
  return true;
}

static std::string clean_option_path(const std::string &raw) {
  std::string s = raw;
  while (!s.empty() &&
         (s[0] == ' ' || s[0] == '\t' || s[0] == '\r' || s[0] == '\n'))
    s.erase(s.begin());
  while (!s.empty() && (s[s.size() - 1] == ' ' || s[s.size() - 1] == '\t' ||
                        s[s.size() - 1] == '\r' || s[s.size() - 1] == '\n'))
    s.resize(s.size() - 1);

  bool changed = true;
  while (changed && s.size() >= 2) {
    changed = false;
    if ((s[0] == '"' && s[s.size() - 1] == '"') ||
        (s[0] == '\'' && s[s.size() - 1] == '\'')) {
      s = s.substr(1, s.size() - 2);
      changed = true;
    }
  }
  // FreeArc brace syntax {disk_prefix}stored_dir -> strip braces for filesystem
  // access
  std::string no_braces;
  no_braces.reserve(s.size());
  for (size_t i = 0; i < s.size(); i++) {
    if (s[i] != '{' && s[i] != '}')
      no_braces.push_back(s[i]);
  }
  s.swap(no_braces);
  while (s.size() > 1 && (s[s.size() - 1] == '/' || s[s.size() - 1] == '\\')) {
#ifdef _WIN32
    if (s.size() == 3 && isalpha((unsigned char)s[0]) && s[1] == ':')
      break;
#endif
    s.resize(s.size() - 1);
  }
  return s;
}

static bool is_diskpath_opt(const char *a, std::string &out_val,
                            bool &need_next_arg) {
  need_next_arg = false;
  out_val.clear();
  if (strcasecmp(a, "-dp") == 0 || strcasecmp(a, "--diskpath") == 0) {
    need_next_arg = true;
    return true;
  }
  if (strncasecmp(a, "-dp=", 4) == 0) {
    out_val = a + 4;
    return true;
  }
  if (strncasecmp(a, "-dp", 3) == 0 && a[3] != '\0') {
    out_val = a + 3;
    return true;
  }
  if (strncasecmp(a, "--diskpath=", 11) == 0) {
    out_val = a + 11;
    return true;
  }
  return false;
}

static void create_dir_recursive(const std::string &path) {
  if (path.empty())
    return;
  std::string buf = path;
  for (size_t i = 1; i < buf.size(); i++) {
    if (buf[i] == '/' || buf[i] == '\\') {
      if (i == 2 && buf[1] == ':')
        continue; // Skip Windows drive root like "C:\"
      char save = buf[i];
      buf[i] = '\0';
#ifdef _WIN32
      mkdir(buf.c_str());
#else
      mkdir(buf.c_str(), 0777);
#endif
      buf[i] = save;
    }
  }
#ifdef _WIN32
  mkdir(buf.c_str());
#else
  mkdir(buf.c_str(), 0777);
#endif
}

static void ensure_parent_dirs(const std::string &filepath) {
  std::string s = clean_option_path(filepath);
  size_t pos = s.find_last_of("/\\");
  if (pos != std::string::npos && pos > 0) {
    std::string dir = s.substr(0, pos);
    if (dir.size() == 2 && dir[1] == ':')
      return;
    create_dir_recursive(dir);
  }
}

static inline bool is_limit_decomp_opt(const char *a, std::string &out_val,
                                       bool &need_next_arg) {
  need_next_arg = false;
  out_val.clear();
  if (strcasecmp(a, "-ld") == 0 || strcasecmp(a, "--limitdecompmem") == 0) {
    need_next_arg = true;
    return true;
  }
  if (strncasecmp(a, "-ld=", 4) == 0) {
    out_val = a + 4;
    return true;
  }
  if (strncasecmp(a, "-ld", 3) == 0 && a[3] != '\0') {
    out_val = a + 3;
    return true;
  }
  if (strncasecmp(a, "--limitdecompmem=", 17) == 0) {
    out_val = a + 17;
    return true;
  }
  return false;
}

static inline bool is_limit_comp_opt(const char *a, std::string &out_val,
                                     bool &need_next_arg) {
  need_next_arg = false;
  out_val.clear();
  if (strcasecmp(a, "-lc") == 0 || strcasecmp(a, "--limitcompmem") == 0) {
    need_next_arg = true;
    return true;
  }
  if (strncasecmp(a, "-lc=", 4) == 0) {
    out_val = a + 4;
    return true;
  }
  if (strncasecmp(a, "-lc", 3) == 0 && a[3] != '\0') {
    out_val = a + 3;
    return true;
  }
  if (strncasecmp(a, "--limitcompmem=", 15) == 0) {
    out_val = a + 15;
    return true;
  }
  return false;
}

static inline bool is_logfile_opt(const char *a, std::string &out_val,
                                  bool &need_next_arg) {
  need_next_arg = false;
  out_val.clear();
  if (strcasecmp(a, "-lo") == 0 || strcasecmp(a, "--logfile") == 0) {
    need_next_arg = true;
    return true;
  }
  if (strncasecmp(a, "-lo=", 4) == 0) {
    out_val = a + 4;
    return true;
  }
  if (strncasecmp(a, "-lo", 3) == 0 && a[3] != '\0') {
    out_val = a + 3;
    return true;
  }
  if (strncasecmp(a, "--logfile=", 10) == 0) {
    out_val = a + 10;
    return true;
  }
  return false;
}

static inline bool is_multithread_opt(const char *a, std::string &out_val,
                                      bool &need_next_arg) {
  need_next_arg = false;
  out_val.clear();
  if (strcasecmp(a, "-mt") == 0 || strcasecmp(a, "--multithreaded") == 0) {
    need_next_arg = true;
    return true;
  }
  if (strncasecmp(a, "-mt=", 4) == 0) {
    out_val = a + 4;
    return true;
  }
  if (strncasecmp(a, "-mt", 3) == 0 && a[3] >= '0' && a[3] <= '9') {
    out_val = a + 3;
    return true;
  }
  if (strncasecmp(a, "--multithreaded=", 16) == 0) {
    out_val = a + 16;
    return true;
  }
  return false;
}

static uint64 parse_mem_limit(const char *s, bool *out_ok = NULL) {
  if (out_ok)
    *out_ok = false;
  if (!s || !*s)
    return 0;
  if (*s == '=')
    s++;
  while (*s == ' ' || *s == '\t')
    s++;
  if (!isdigit((unsigned char)*s))
    return 0;
  char *endp = NULL;
  errno = 0;
  unsigned long long val = strtoull(s, &endp, 10);
  if (errno != 0 || !endp || endp == s)
    return 0;
  while (*endp == ' ' || *endp == '\t')
    endp++;
  unsigned long long mult = 1ULL;
  if (*endp == 'k' || *endp == 'K') {
    mult = 1024ULL;
    endp++;
  } else if (*endp == 'm' || *endp == 'M') {
    mult = 1024ULL * 1024ULL;
    endp++;
  } else if (*endp == 'g' || *endp == 'G') {
    mult = 1024ULL * 1024ULL * 1024ULL;
    endp++;
  } else if (*endp == 'b' || *endp == 'B') {
    mult = 1ULL;
    endp++;
  } else if (*endp == '\0') {
    if (val <= 65536ULL)
      mult = 1024ULL * 1024ULL;
  } else {
    return 0;
  }
  if (*endp == 'b' || *endp == 'B')
    endp++;
  while (*endp == ' ' || *endp == '\t')
    endp++;
  if (*endp != '\0')
    return 0;
  if (mult > 1ULL && val > UINT64_MAX / mult)
    return 0;
  if (out_ok)
    *out_ok = true;
  return (uint64)(val * mult);
}

static int parse_threads_val(const char *s) {
  if (!s || !*s)
    return 0;
  if (*s == '=')
    s++;
  char *endp = NULL;
  errno = 0;
  long v = strtol(s, &endp, 10);
  if (errno != 0 || endp == s || *endp != '\0' || v <= 0)
    return 0;
  if (v > 256)
    v = 256;
  return (int)v;
}

static void open_logfile(const std::string &path) {
  if (path.empty())
    return;
  if (g_logfile) {
    fclose(g_logfile);
    g_logfile = NULL;
  }
  std::string cleaned = clean_option_path(path);
  ensure_parent_dirs(cleaned);
  g_logfile = fopen(cleaned.c_str(), "a+");
  if (!g_logfile) {
    err_msg("WARNING: cannot open logfile '%s': %s\n", cleaned.c_str(),
            strerror(errno));
  }
}

static void close_logfile() {
  if (g_logfile) {
    fclose(g_logfile);
    g_logfile = NULL;
  }
}

static std::string apply_mem_limits(const std::string &method_str,
                                    uint64 limit_decomp, uint64 limit_comp) {
  if (limit_decomp == 0 && limit_comp == 0)
    return method_str;
  std::string result;
  const char *p = method_str.c_str();
  while (*p) {
    const char *plus = strchr(p, '+');
    std::string part = plus ? std::string(p, plus - p) : std::string(p);
    char buf[MAX_METHOD_STRLEN];
    strncopy(buf, (char *)part.c_str(), sizeof(buf));
    if (limit_decomp > 0) {
      char limited[MAX_METHOD_STRLEN];
      MemSize ld = (limit_decomp > (uint64)(MemSize)-1) ? (MemSize)-1
                                                        : (MemSize)limit_decomp;
      int rc = LimitDecompressionMem(buf, ld, limited);
      if (rc == FREEARC_OK) {
        strncopy(buf, limited, sizeof(buf));
      }
    }
    if (limit_comp > 0) {
      char limited[MAX_METHOD_STRLEN];
      int rc = LimitCompressionMem64(buf, limit_comp, limited);
      if (rc == FREEARC_OK) {
        strncopy(buf, limited, sizeof(buf));
      }
    }
    if (!result.empty())
      result += '+';
    result += buf;
    if (!plus)
      break;
    p = plus + 1;
  }
  return result;
}

static FILESIZE haskell_dict_limit(FILESIZE orig) {
  if (orig <= 0)
    return 0;
  uint64 padded = (uint64)orig + (uint64)orig / 100 + 512;
  if (padded > (uint64)(MemSize)-1)
    padded = (uint64)(MemSize)-1;
  MemSize mem = (MemSize)padded;
  if (mem >= 4096 * kb)
    return (FILESIZE)roundUp(mem, mb);
  return (FILESIZE)roundUp(mem, kb);
}

static std::string canonize_method_chain(const std::string &method_str,
                                         FILESIZE limit_dict) {
  std::string result;
  const char *p = method_str.c_str();
  while (*p) {
    const char *plus = strchr(p, '+');
    std::string part = plus ? std::string(p, plus - p) : std::string(p);
    char buf[MAX_METHOD_STRLEN];
    strncopy(buf, (char *)part.c_str(), sizeof(buf));
    if (limit_dict > 0) {
      char limited[MAX_METHOD_STRLEN];
      if (LimitDictionary(buf, (MemSize)limit_dict, limited) == FREEARC_OK)
        strncopy(buf, limited, sizeof(buf));
    }
    char canon[MAX_METHOD_STRLEN];
    if (CanonizeCompressionMethod(buf, canon) == FREEARC_OK)
      strncopy(buf, canon, sizeof(buf));
    if (!result.empty())
      result += '+';
    result += buf;
    if (!plus)
      break;
    p = plus + 1;
  }
  return result.empty() ? method_str : result;
}

static std::string purify_stored_method(const std::string &method_str) {
  std::string result;
  const char *p = method_str.c_str();
  while (*p) {
    const char *plus = strchr(p, '+');
    std::string part = plus ? std::string(p, plus - p) : std::string(p);
    if (part.size() >= 4 && part.compare(0, 4, "rep:") == 0) {
      std::string cleaned;
      cleaned.reserve(part.size());
      for (size_t i = 0; i < part.size();) {
        if (part[i] == ':' && i + 2 < part.size() && part[i + 1] == 'c' &&
            isdigit((unsigned char)part[i + 2])) {
          i += 2;
          while (i < part.size() && isdigit((unsigned char)part[i]))
            i++;
          continue;
        }
        cleaned += part[i++];
      }
      part.swap(cleaned);
    } else if (part.size() > 4 && part.compare(0, 4, "4x4:") == 0) {
      std::string cleaned = "4x4";
      size_t q = 4;
      while (q < part.size()) {
        size_t colon = part.find(':', q);
        std::string tok = (colon == std::string::npos)
                              ? part.substr(q)
                              : part.substr(q, colon - q);
        bool is_4x4_opt = !tok.empty() &&
                          (isdigit((unsigned char)tok[0]) ||
                           (tok.size() >= 2 && isdigit((unsigned char)tok[1])));
        if (!is_4x4_opt) {
          cleaned += ':';
          cleaned += part.substr(q);
          break;
        }
        bool all_digits = true;
        for (size_t k = 0; k < tok.size(); k++) {
          if (!isdigit((unsigned char)tok[k])) {
            all_digits = false;
            break;
          }
        }
        bool is_t_opt = all_digits ||
                        (tok.size() >= 2 && (tok[0] == 't' || tok[0] == 'i') &&
                         isdigit((unsigned char)tok[1]));
        if (!is_t_opt) {
          cleaned += ':';
          cleaned += tok;
        }
        if (colon == std::string::npos)
          break;
        q = colon + 1;
      }
      part.swap(cleaned);
    }
    if (!result.empty())
      result += '+';
    result += part;
    if (!plus)
      break;
    p = plus + 1;
  }
  return result.empty() ? method_str : result;
}

static bool is_absolute_path(const std::string &path) {
  if (path.empty())
    return false;
  if (path[0] == '/' || path[0] == '\\')
    return true;
#ifdef _WIN32
  if (path.size() >= 2 && isalpha((unsigned char)path[0]) && path[1] == ':')
    return true;
#endif
  return false;
}

static std::string join_fspath(const std::string &base,
                               const std::string &rel) {
  if (base.empty())
    return rel;
  if (rel.empty())
    return base;
  if (is_absolute_path(rel))
    return rel;
  char last = base[base.size() - 1];
  if (last == '/' || last == '\\')
    return base + rel;
#ifdef _WIN32
  return base + "\\" + rel;
#else
  return base + "/" + rel;
#endif
}

static char parse_arc_cmd(const char *s, std::string *rr_cmd_spec = NULL) {
  if (strcasecmp(s, "a") == 0 || strcasecmp(s, "add") == 0 ||
      strcasecmp(s, "create") == 0)
    return 'a';
  if (strcasecmp(s, "c") == 0)
    return 'c';
  if (strcasecmp(s, "cw") == 0)
    return 'w';
  if (strcasecmp(s, "ch") == 0 || strcasecmp(s, "modify") == 0)
    return 'C';
  if (strcasecmp(s, "k") == 0)
    return 'k';
  if (strcasecmp(s, "j") == 0)
    return 'j';
  if (strcasecmp(s, "u") == 0 || strcasecmp(s, "update") == 0)
    return 'u';
  if (strcasecmp(s, "f") == 0 || strcasecmp(s, "freshen") == 0)
    return 'f';
  if (strcasecmp(s, "d") == 0 || strcasecmp(s, "delete") == 0)
    return 'd';
  if (strcasecmp(s, "m") == 0 || strcasecmp(s, "move") == 0)
    return 'm';
  if (strcasecmp(s, "mf") == 0)
    return 'M';
  if (strcasecmp(s, "r") == 0 || strcasecmp(s, "repair") == 0)
    return 'r';
  if (strncasecmp(s, "rr", 2) == 0) {
    const char *spec = s + 2;
    if (*spec == '\0' || recovery_spec_valid(spec)) {
      if (rr_cmd_spec)
        *rr_cmd_spec = spec;
      return 'R';
    }
  }
  if (strcasecmp(s, "s") == 0)
    return 's';
  return 0;
}

static bool is_unpacker_cmd(const char *s) {
  if (strcasecmp(s, "l") == 0 || strcasecmp(s, "list") == 0)
    return true;
  if (strcasecmp(s, "v") == 0 || strcasecmp(s, "view") == 0)
    return true;
  if (strcasecmp(s, "lt") == 0)
    return true;
  if (strcasecmp(s, "lb") == 0)
    return true;
  if (strcasecmp(s, "t") == 0 || strcasecmp(s, "test") == 0)
    return true;
  if (strcasecmp(s, "e") == 0)
    return true;
  if (strcasecmp(s, "x") == 0 || strcasecmp(s, "extract") == 0)
    return true;
  if (strcasecmp(s, "p") == 0)
    return true;
  return false;
}

struct IArchiveWriter {
  virtual bool write(const void *buf, size_t n) = 0;
  virtual FILESIZE tell() const = 0;
  virtual ~IArchiveWriter() {}
};

static FILE *g_cleanup_open_fp = NULL;

class VolumeWriter : public IArchiveWriter {
public:
  std::string base_name;
  uint64 vol_first_size;
  uint64 vol_rest_size;
  uint64 total_written;
  uint64 cur_vol_written;
  int cur_vol_num;
  FILE *cur_f;
  std::vector<std::string> volume_names;

  VolumeWriter(const std::string &base, uint64 v_first, uint64 v_rest = 0)
      : base_name(base), vol_first_size(v_first),
        vol_rest_size(v_rest ? v_rest : v_first), total_written(0),
        cur_vol_written(0), cur_vol_num(0), cur_f(NULL) {}

  ~VolumeWriter() { close(); }

  uint64 current_vol_limit() const {
    return (cur_vol_num <= 1) ? vol_first_size : vol_rest_size;
  }

  std::string get_vol_name(int num) {
    if (vol_first_size == 0)
      return base_name;
    char buf[MY_FILENAME_MAX * 4];
    int n = snprintf(buf, sizeof(buf), "%s.%03d", base_name.c_str(), num);
    CHECK(n > 0 && (size_t)n < sizeof(buf),
          (s, "ERROR: volume path exceeds maximum path length"));
    return std::string(buf, (size_t)n);
  }

  static FILE *fopen_exclusive_write(const char *path, bool replace_regular = true) {
#ifdef _WIN32
    std::wstring wp = win_utf8_to_wide(path);
    HANDLE h = CreateFileW(wp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, NULL,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_EXISTS && replace_regular) {
      DWORD attr = GetFileAttributesW(wp.c_str());
      if (attr != INVALID_FILE_ATTRIBUTES &&
          !(attr & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        DeleteFileW(wp.c_str());
        h = CreateFileW(wp.c_str(), GENERIC_WRITE, FILE_SHARE_READ, NULL,
                        CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
      }
    }
    if (h == INVALID_HANDLE_VALUE)
      return NULL;
    int fd = _open_osfhandle((intptr_t)h, _O_WRONLY | _O_BINARY);
    if (fd < 0) {
      CloseHandle(h);
      return NULL;
    }
    FILE *fp = _fdopen(fd, "wb");
    if (!fp) {
      _close(fd);
      return NULL;
    }
    return fp;
#else
    int fd = ::open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0666);
    if (fd < 0 && errno == EEXIST && replace_regular) {
      struct stat st;
      if (lstat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        if (unlink(path) == 0)
          fd = ::open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0666);
      }
    }
    if (fd < 0)
      return NULL;
    FILE *fp = fdopen(fd, "wb");
    if (!fp) {
      ::close(fd);
      return NULL;
    }
    return fp;
#endif
  }

  bool open_next_vol() {
    if (cur_f) {
      if (g_cleanup_open_fp == cur_f)
        g_cleanup_open_fp = NULL;
      fclose(cur_f);
      cur_f = NULL;
    }
    cur_vol_num++;
    std::string vname = get_vol_name(cur_vol_num);
    ensure_parent_dirs(vname);
    cur_f = fopen_exclusive_write(vname.c_str(), true);
    if (!cur_f) {
      err_msg("ERROR: can't create volume %s (%s)\n", vname.c_str(),
              strerror(errno));
      return false;
    }
    g_cleanup_open_fp = cur_f;
    volume_names.push_back(vname);
    cur_vol_written = 0;
    if (current_vol_limit() > 0) {
      msg("Creating volume %s...\n", vname.c_str());
    }
    return true;
  }

  bool open() { return open_next_vol(); }

  FILESIZE tell() const { return (FILESIZE)total_written; }

  bool write(const void *buf, size_t n) {
    const char *p = (const char *)buf;
    while (n > 0) {
      if (!cur_f && !open_next_vol())
        return false;

      size_t to_write = n;
      uint64 limit = current_vol_limit();
      if (limit > 0) {
        if (cur_vol_written >= limit) {
          if (!open_next_vol())
            return false;
          limit = current_vol_limit();
        }
        uint64 space_in_vol = limit - cur_vol_written;
        if ((uint64)to_write > space_in_vol)
          to_write = (size_t)space_in_vol;
      }

      size_t written = fwrite(p, 1, to_write, cur_f);
      if (written != to_write) {
        err_msg("ERROR: volume write failed\n");
        return false;
      }
      if (fpm_host_has_arc_tap()) {
        int tap_rc = fpm_host_arc_bytes(
            p, (uint64_t)written, (uint32_t)cur_vol_num,
            (uint64_t)cur_vol_written,
            volume_names.empty() ? NULL : volume_names.back().c_str());
        if (tap_rc != 0) {
          err_msg("ERROR: FPM archive-tap plugin failed (%d)\n", tap_rc);
          return false;
        }
      }
      cur_vol_written += written;
      total_written += written;
      p += written;
      n -= written;
    }
    return true;
  }

  void flush() {
    if (cur_f)
      fflush(cur_f);
  }

  // Reads already-written bytes across created volumes (used by -rr builder)
  bool read_written_range(uint64_t offset, uint8_t *buf, size_t len) {
    flush();
    if (len == 0)
      return true;
    if (offset + len > total_written)
      return false;
    size_t done = 0;
    uint64_t voff = 0;
    for (size_t i = 0; i < volume_names.size() && done < len; i++) {
      uint64_t vsz = (i + 1 < volume_names.size())
                         ? ((i == 0) ? vol_first_size : vol_rest_size)
                         : cur_vol_written;
      if (offset + done >= voff + vsz) {
        voff += vsz;
        continue;
      }
      uint64_t local_off = (offset + done) - voff;
      size_t take =
          (size_t)std::min<uint64_t>(len - done, vsz - local_off);
      FILE *rf = fopen(volume_names[i].c_str(), "rb");
      if (!rf)
        return false;
#ifdef _WIN32
      bool sok = (_fseeki64(rf, (__int64)local_off, SEEK_SET) == 0);
#else
      bool sok = (fseeko(rf, (off_t)local_off, SEEK_SET) == 0);
#endif
      size_t nr = sok ? fread(buf + done, 1, take, rf) : 0;
      fclose(rf);
      if (nr != take)
        return false;
      done += nr;
      voff += vsz;
    }
    return done == len;
  }

  bool close() {
    if (cur_f) {
      if (g_cleanup_open_fp == cur_f)
        g_cleanup_open_fp = NULL;
      int fl = fflush(cur_f);
      int cl = fclose(cur_f);
      cur_f = NULL;
      if (fl != 0 || cl != 0)
        return false;
    }
    return true;
  }
};

struct MemInFileOut {
  const char *in;
  int in_left;
  VolumeWriter *out;
  uint64 written;
};

struct SolidInFileOut {
  FileRec *files;
  int nfiles;
  int idx;
  int end;
  FILE *cur;
  uint64 left_in_file;
  uint file_crc;
  IArchiveWriter *out;
  uint64 written;
};

static int mem_callback(const char *what, void *data, int size, void *aux) {
  MemInFileOut *c = (MemInFileOut *)aux;
  if (strequ(what, "read")) {
    int n = c->in_left < size ? c->in_left : size;
    if (n > 0) {
      memcpy(data, c->in, n);
      c->in += n;
      c->in_left -= n;
    }
    return n;
  }
  if (strequ(what, "write")) {
    if (size > 0 && !c->out->write(data, (size_t)size))
      return FREEARC_ERRCODE_WRITE;
    c->written += (uint64)size;
    return size;
  }
  return 0;
}

static int open_next_data_file(SolidInFileOut *c) {
  while (c->idx < c->end) {
    FileRec &f = c->files[c->idx];
    if (f.isdir || f.size == 0 || f.is_symlink) {
      f.crc = 0;
      c->idx++;
      continue;
    }
    c->cur = fopen(f.path.c_str(), "rb");
    CHECK(c->cur, (s, "ERROR: can't open file %s", f.path.c_str()));
    c->left_in_file = f.size;
    c->file_crc = INIT_CRC;
    return 1;
  }
  c->cur = NULL;
  return 0;
}

static int solid_callback(const char *what, void *data, int size, void *aux) {
  SolidInFileOut *c = (SolidInFileOut *)aux;
  if (strequ(what, "read")) {
    int got = 0;
    char *dst = (char *)data;
    while (got < size) {
      if (!c->cur && !open_next_data_file(c))
        break;
      size_t want = (size_t)(c->left_in_file < (uint64)(size - got)
                                 ? c->left_in_file
                                 : (uint64)(size - got));
      size_t n = want ? fread(dst + got, 1, want, c->cur) : 0;
      CHECK(n == want, (s, "ERROR: file read failed"));
      c->file_crc = UpdateCRC(dst + got, (uint)n, c->file_crc);
      c->left_in_file -= n;
      got += (int)n;
      if (c->left_in_file == 0) {
        c->files[c->idx].crc = c->file_crc ^ INIT_CRC;
        fclose(c->cur);
        c->cur = NULL;
        c->idx++;
      }
    }
    return got;
  }
  if (strequ(what, "write")) {
    if (size > 0 && !c->out->write(data, (size_t)size))
      return FREEARC_ERRCODE_WRITE;
    c->written += (uint64)size;
    return size;
  }
  return 0;
}

/* --- Asynchronous I/O Pipeline primitives (§2.3) --- */

#ifdef _WIN32
struct ArcMutex {
  CRITICAL_SECTION cs;
  ArcMutex() { InitializeCriticalSection(&cs); }
  ~ArcMutex() { DeleteCriticalSection(&cs); }
  void lock() { EnterCriticalSection(&cs); }
  void unlock() { LeaveCriticalSection(&cs); }
};
struct ArcCond {
  CONDITION_VARIABLE cv;
  ArcCond() { InitializeConditionVariable(&cv); }
  void wait(ArcMutex &m) { SleepConditionVariableCS(&cv, &m.cs, INFINITE); }
  void signal() { WakeConditionVariable(&cv); }
  void broadcast() { WakeAllConditionVariable(&cv); }
};
typedef HANDLE ArcThread;
typedef DWORD(WINAPI *ArcThreadFunc)(void *);
#define ARC_THREAD_CALL DWORD WINAPI
#define ARC_THREAD_RET DWORD
#define ARC_THREAD_RET_VAL 0
inline ArcThread arc_spawn_thread(ArcThreadFunc fn, void *arg) {
  return CreateThread(NULL, 0, fn, arg, 0, NULL);
}
inline void arc_wait_thread(ArcThread th) {
  if (th) {
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
  }
}
#else
struct ArcMutex {
  pthread_mutex_t m;
  ArcMutex() { pthread_mutex_init(&m, NULL); }
  ~ArcMutex() { pthread_mutex_destroy(&m); }
  void lock() { pthread_mutex_lock(&m); }
  void unlock() { pthread_mutex_unlock(&m); }
};
struct ArcCond {
  pthread_cond_t cv;
  ArcCond() { pthread_cond_init(&cv, NULL); }
  ~ArcCond() { pthread_cond_destroy(&cv); }
  void wait(ArcMutex &m) { pthread_cond_wait(&cv, &m.m); }
  void signal() { pthread_cond_signal(&cv); }
  void broadcast() { pthread_cond_broadcast(&cv); }
};
typedef pthread_t ArcThread;
typedef void *(*ArcThreadFunc)(void *);
#define ARC_THREAD_CALL void *
#define ARC_THREAD_RET void *
#define ARC_THREAD_RET_VAL NULL
inline ArcThread arc_spawn_thread(ArcThreadFunc fn, void *arg) {
  pthread_t t = 0;
  if (pthread_create(&t, NULL, fn, arg) != 0)
    return (ArcThread)0;
  return t;
}
inline void arc_wait_thread(ArcThread th) {
  if (th) {
    pthread_join(th, NULL);
  }
}
#endif

struct ArcChunk {
  char *data;
  size_t capacity;
  size_t size;
  size_t pos;
  bool is_eof;

  ArcChunk(size_t cap = 0)
      : data(NULL), capacity(0), size(0), pos(0), is_eof(false) {
    if (cap > 0) {
      data = (char *)malloc(cap);
      capacity = cap;
    }
  }
  ~ArcChunk() {
    if (data)
      free(data);
  }
  bool ensure_capacity(size_t need) {
    if (need > capacity) {
      size_t new_cap = need < capacity * 2 ? capacity * 2 : need;
      char *p = (char *)realloc(data, new_cap);
      if (!p)
        return false;
      data = p;
      capacity = new_cap;
    }
    return true;
  }
};

class ArcChunkQueue {
  std::vector<ArcChunk *> items;
  size_t max_items;
  size_t head;
  size_t tail;
  size_t count;
  bool stopped;
  ArcMutex mutex;
  ArcCond not_empty;
  ArcCond not_full;

public:
  ArcChunkQueue(size_t max_size = 4)
      : items(max_size, (ArcChunk *)NULL), max_items(max_size), head(0),
        tail(0), count(0), stopped(false) {}

  void push(ArcChunk *chunk) {
    mutex.lock();
    while (count == max_items && !stopped) {
      not_full.wait(mutex);
    }
    if (stopped) {
      mutex.unlock();
      delete chunk;
      return;
    }
    items[tail] = chunk;
    tail = (tail + 1) % max_items;
    count++;
    not_empty.signal();
    mutex.unlock();
  }

  ArcChunk *pop() {
    mutex.lock();
    while (count == 0 && !stopped) {
      not_empty.wait(mutex);
    }
    if (count == 0 && stopped) {
      mutex.unlock();
      return NULL;
    }
    ArcChunk *item = items[head];
    head = (head + 1) % max_items;
    count--;
    not_full.signal();
    mutex.unlock();
    return item;
  }

  void stop() {
    mutex.lock();
    stopped = true;
    not_empty.broadcast();
    not_full.broadcast();
    mutex.unlock();
  }

  void clear_and_delete() {
    mutex.lock();
    stopped = true;
    while (count > 0) {
      delete items[head];
      head = (head + 1) % max_items;
      count--;
    }
    mutex.unlock();
  }
};

struct PipeReaderContext {
  FileRec *files;
  int idx;
  int end;
  ArcChunkQueue *in_queue;
  ArcChunkQueue *free_in_chunks;
  volatile int error_code;
  volatile bool done;
};

static ARC_THREAD_CALL pipe_reader_func(void *arg) {
  PipeReaderContext *ctx = (PipeReaderContext *)arg;
  const size_t CHUNK_SIZE = 1024 * 1024; // 1 MB
  while (ctx->idx < ctx->end && ctx->error_code == 0) {
    FileRec &f = ctx->files[ctx->idx];
    if (f.isdir || f.size == 0 || f.is_symlink) {
      f.crc = 0;
      ctx->idx++;
      continue;
    }
    FILE *fp = fopen(f.path.c_str(), "rb");
    if (!fp) {
      ctx->error_code = FREEARC_ERRCODE_READ;
      ctx->in_queue->stop();
      break;
    }
    uint64 left = f.size;
    uint crc = INIT_CRC;
    while (left > 0 && ctx->error_code == 0) {
      ArcChunk *chunk = ctx->free_in_chunks->pop();
      if (!chunk)
        break;
      if (!chunk->ensure_capacity(CHUNK_SIZE)) {
        ctx->error_code = FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
        ctx->free_in_chunks->push(chunk);
        ctx->in_queue->stop();
        break;
      }
      size_t want =
          (size_t)(left < (uint64)CHUNK_SIZE ? left : (uint64)CHUNK_SIZE);
      size_t n = fread(chunk->data, 1, want, fp);
      if (n != want) {
        ctx->error_code = FREEARC_ERRCODE_READ;
        ctx->free_in_chunks->push(chunk);
        ctx->in_queue->stop();
        break;
      }
      crc = UpdateCRC(chunk->data, (uint)n, crc);
      left -= n;
      chunk->size = n;
      chunk->pos = 0;
      chunk->is_eof = false;
      ctx->in_queue->push(chunk);
    }
    fclose(fp);
    if (ctx->error_code != 0)
      break;
    f.crc = crc ^ INIT_CRC;
    ctx->idx++;
  }
  ArcChunk *eof_chunk = new ArcChunk();
  eof_chunk->is_eof = true;
  eof_chunk->size = 0;
  ctx->in_queue->push(eof_chunk);
  ctx->done = true;
  return ARC_THREAD_RET_VAL;
}

struct PipeWriterContext {
  IArchiveWriter *out;
  ArcChunkQueue *out_queue;
  ArcChunkQueue *free_out_chunks;
  uint64 written;
  volatile int error_code;
  volatile bool done;
};

static ARC_THREAD_CALL pipe_writer_func(void *arg) {
  PipeWriterContext *ctx = (PipeWriterContext *)arg;
  while (true) {
    ArcChunk *chunk = ctx->out_queue->pop();
    if (!chunk)
      break;
    if (chunk->is_eof) {
      delete chunk;
      break;
    }
    if (ctx->error_code == 0 && chunk->size > 0) {
      if (!ctx->out->write(chunk->data, chunk->size)) {
        ctx->error_code = FREEARC_ERRCODE_WRITE;
        ctx->out_queue->stop();
      } else {
        ctx->written += chunk->size;
      }
    }
    ctx->free_out_chunks->push(chunk);
  }
  ctx->done = true;
  return ARC_THREAD_RET_VAL;
}

struct PipelinedCallbackState {
  PipeReaderContext *reader_ctx;
  PipeWriterContext *writer_ctx;
  ArcChunk *cur_in_chunk;
  bool in_eof;
};

static int pipelined_solid_callback(const char *what, void *data, int size,
                                    void *aux) {
  PipelinedCallbackState *s = (PipelinedCallbackState *)aux;
  if (strequ(what, "read")) {
    if (s->in_eof)
      return 0;
    int got = 0;
    char *dst = (char *)data;
    while (got < size) {
      if (s->reader_ctx->error_code != 0)
        return s->reader_ctx->error_code;
      if (!s->cur_in_chunk) {
        s->cur_in_chunk = s->reader_ctx->in_queue->pop();
        if (!s->cur_in_chunk || s->cur_in_chunk->is_eof) {
          s->in_eof = true;
          if (s->cur_in_chunk) {
            delete s->cur_in_chunk;
            s->cur_in_chunk = NULL;
          }
          break; // EOF
        }
      }
      size_t avail = s->cur_in_chunk->size - s->cur_in_chunk->pos;
      size_t want = (size_t)(size - got);
      size_t take = avail < want ? avail : want;
      if (take > 0) {
        memcpy(dst + got, s->cur_in_chunk->data + s->cur_in_chunk->pos, take);
        s->cur_in_chunk->pos += take;
        got += (int)take;
      }
      if (s->cur_in_chunk->pos >= s->cur_in_chunk->size) {
        s->reader_ctx->free_in_chunks->push(s->cur_in_chunk);
        s->cur_in_chunk = NULL;
      }
    }
    return got;
  }
  if (strequ(what, "write")) {
    if (s->writer_ctx->error_code != 0)
      return s->writer_ctx->error_code;
    if (size <= 0)
      return 0;
    ArcChunk *chunk = s->writer_ctx->free_out_chunks->pop();
    if (!chunk)
      return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
    if (!chunk->ensure_capacity((size_t)size)) {
      s->writer_ctx->free_out_chunks->push(chunk);
      return FREEARC_ERRCODE_NOT_ENOUGH_MEMORY;
    }
    memcpy(chunk->data, data, (size_t)size);
    chunk->size = (size_t)size;
    chunk->pos = 0;
    chunk->is_eof = false;
    s->writer_ctx->out_queue->push(chunk);
    return size;
  }
  return 0;
}

static void split_path(const char *path, std::string &dir, std::string &name) {
  while (*path == '/' || *path == '\\')
    path++;
  const char *slash = strrchr(path, '/');
  const char *bslash = strrchr(path, '\\');
  if (bslash && (!slash || bslash > slash))
    slash = bslash;
  if (!slash) {
    dir.clear();
    name = path;
    return;
  }
  dir.assign(path, slash - path);
  name = slash + 1;
}

static std::string str_lower_copy(const char *s) {
  std::string r = s ? s : "";
  for (size_t i = 0; i < r.size(); i++)
    r[i] = (char)tolower((unsigned char)r[i]);
  return r;
}

static const char *arc067_rep(int lvl) {
  static const char *const kRep[9] = {
      "rep:96m:256:c256", "rep:96m:256:c256", "rep:96m",
      "rep:96m",          "rep:96m",          "rep:256m",
      "rep:512m",         "rep:1024m",        "rep:2040m"};
  return (lvl >= 1 && lvl <= 9) ? kRep[lvl - 1] : "rep:96m";
}

static std::string arc067_ex_binary(int lvl) {
  static const char *const kExBin[9] = {"4x4:tor:3:8mb",
                                        "4x4:tor:5",
                                        "4x4:lzma:96mb:fast:32:mc4",
                                        "4x4:lzma:96mb:normal:16:mc8",
                                        "4x4:lzma:96mb:normal:32:mc32",
                                        "4x4:i0:lzma:8mb:max",
                                        "4x4:i0:lzma:16mb:max",
                                        "4x4:i0:lzma:32mb:max",
                                        "4x4:i0:lzma:64mb:max"};
  return (lvl >= 1 && lvl <= 9) ? kExBin[lvl - 1] : kExBin[3];
}

static std::string arc067_binary(int lvl, int cpus) {
  bool mt = cpus >= 2;
  bool mt3 = cpus >= 3;
  switch (lvl) {
  case 1:
    return mt ? "4x4:tor:3:8mb" : "tor:4";
  case 2:
    return mt ? "4x4:tor:5" : "tor:6";
  case 3:
    return mt ? "4x4:lzma:96mb:fast:32:mc4" : "lzma:96m:fast:32:mc4";
  case 4:
    return mt3 ? "4x4:lzma:96mb:normal:16:mc8" : "lzma:96m:normal:16:mc8";
  case 5:
    return mt3 ? "4x4:lzma:96mb:normal:32:mc32" : "lzma:96m:normal:32:mc32";
  case 6:
    return "lzma:32m:max";
  case 7:
    return "lzma:64m:max";
  case 8:
    return "lzma:128m:max";
  case 9:
    return "lzma:254m:max";
  default:
    return "lzma:96m:normal:16:mc8";
  }
}

static std::string arc067_xb(int lvl, int cpus) {
  std::string bin = arc067_binary(lvl, cpus);
  return (lvl <= 2) ? bin : ("delta+" + bin);
}

static std::string arc067_ex_b(int lvl) {
  std::string bin = arc067_ex_binary(lvl);
  return (lvl <= 2) ? bin : ("delta+" + bin);
}

static std::string arc067_b(int lvl, int cpus) {
  return std::string(arc067_rep(lvl)) + "+" + arc067_xb(lvl, cpus);
}

static std::string arc067_ex_t(int lvl) {
  switch (lvl) {
  case 1:
    return arc067_ex_b(1);
  case 2:
    return "grzip:m4";
  case 3:
    return "grzip:m2";
  case 4:
    return "grzip:m1";
  case 5:
    return "dict:p:64m:80%+lzp:64m:65:d1m:s32:h22:90%+4x4:b7mb:ppmd:8:96m";
  case 6:
    return "dict:p:64m:80%+lzp:80m:105:d1m:s32:h22:92%+4x4:b7mb:ppmd:12:192m";
  default:
    return "dict:p:128m:80%+lzp:160m:145:d1m:s32:h23:92%+4x4:b7mb:ppmd:16:384m";
  }
}

static std::string arc067_t(int lvl, int cpus) {
  bool mt = cpus >= 2;
  switch (lvl) {
  case 1:
    return arc067_b(1, cpus);
  case 2:
    return mt ? "grzip:m4" : "grzip:m4:8m:32:h15";
  case 3:
    return mt ? "grzip:m2" : "dict:p:64m:85%+lzp:64m:24:h20:92%+grzip:m3:8m:l";
  case 4:
    return mt ? "grzip:m1"
              : "dict:p:64m:80%+lzp:64m:65:d1m:s16:h20:90%+ppmd:8:96m";
  case 5:
    return mt ? "dict:p:64m:80%+lzp:64m:65:d1m:s32:h22:90%+4x4:b7mb:ppmd:8:96mb"
              : "dict:p:64m:80%+lzp:80m:105:d1m:s32:h22:92%+ppmd:12:192m";
  default:
    return "dict:p:128m:80%+lzp:160m:145:d1m:s32:h23:92%+ppmd:16:384m";
  }
}

static std::string arc067_xt(int lvl, int cpus) {
  if (lvl == 1)
    return arc067_xb(1, cpus);
  if (lvl == 2)
    return arc067_xb(2, cpus);
  if (lvl == 3)
    return "dict:64m:80%+tor:7:96m:h64m";
  if (lvl == 4)
    return "dict:64m:75%+" + arc067_binary(4, cpus);
  return "dict:128m:75%+" + arc067_binary(lvl, cpus);
}

static std::string map_one_method(const char *m,
                                  int cpus = GetCompressionThreads()) {
  if (!m || !*m || strequ(m, "0") || strequ(m, "storing") || strequ(m, "copy"))
    return "storing";
  if (strequ(m, "1"))
    return "tor:4";
  if (strequ(m, "2"))
    return "tor:6";
  if (strequ(m, "3"))
    return g_opt_nobitexact ? "lzma:96m:normal:32:mc16"
                            : "lzma:96m:fast:32:mc4";
  if (strequ(m, "lzma")) {
    if (g_opt_nobitexact) {
      int fb = (g_opt_fb > 0) ? g_opt_fb : 64;
      int mc = (g_opt_mc > 0) ? g_opt_mc : 256;
      char buf[128];
      snprintf(buf, sizeof(buf), "lzma:96m:max:%d:mc%d", fb, mc);
      return buf;
    }
    return "lzma:8m";
  }
  if (strequ(m, "tor") || strequ(m, "tornado"))
    return "tor:3";
  if (strequ(m, "ppmd"))
    return g_opt_nobitexact ? "ppmd:16:256m" : "ppmd:8:1m";
  if (strequ(m, "bcj") || strequ(m, "exe"))
    return "exe";
  if (strequ(m, "rep"))
    return "rep:64m";
  if (strequ(m, "delta"))
    return "delta";
  if (strequ(m, "dict"))
    return "dict";
  if (strequ(m, "lzp"))
    return "lzp";
  if (strequ(m, "mm"))
    return "mm";
  if (strequ(m, "grzip"))
    return "grzip";
  if (strequ(m, "tta"))
    return "tta";

  // Split optional ":params" suffix so family aliases preserve trailing options
  std::string raw(m);
  size_t colon = raw.find(':');
  std::string head = str_lower_copy(
      colon == std::string::npos ? raw.c_str() : raw.substr(0, colon).c_str());
  std::string tail =
      (colon == std::string::npos) ? std::string() : raw.substr(colon);
  bool mt = cpus >= 2;

  if (head == "xtor")
    return std::string("4x4:tor") + tail;
  if (head == "xlzma")
    return std::string("4x4:lzma") + tail;
  if (head == "xppmd")
    return std::string("4x4:b7mb:ppmd") + tail;
  if (head == "etor")
    return (mt ? "4x4:tor" : (tail.empty() ? "tor:3" : "tor")) + tail;
  if (head == "elzma")
    return (mt ? "4x4:lzma" : (tail.empty() ? "lzma:8m" : "lzma")) + tail;
  if (head == "eppmd")
    return (mt ? "4x4:b7mb:ppmd" : (tail.empty() ? "ppmd:8:1m" : "ppmd")) +
           tail;
  if (head == "wav")
    return std::string("tta") + tail;
  if (head == "wavfast")
    return std::string("tta:m1") + tail;
  if (head == "bmp")
    return std::string("mm+grzip:m1:l2048:a") + tail;
  if (head == "bmpfast")
    return std::string("mm+grzip:m4:l:a") + tail;
  if (head == "bmpfastest")
    return std::string("mm:d1+") + arc067_binary(1, cpus) + ":t0" + tail;

  if (head.size() >= 2 && head[0] >= '1' && head[0] <= '9') {
    int lvl = head[0] - '0';
    std::string kind = head.substr(1);
    if (kind == "rep")
      return std::string(arc067_rep(lvl)) + tail;
    if (kind == "binary")
      return arc067_binary(lvl, cpus) + tail;
    if (kind == "b")
      return arc067_b(lvl, cpus) + tail;
    if (kind == "xb" || kind == "bx")
      return arc067_xb(lvl, cpus) + tail;
    if (kind == "t")
      return arc067_t(lvl, cpus) + tail;
    if (kind == "xt" || kind == "tx")
      return arc067_xt(lvl, cpus) + tail;
  }
  if (head.size() >= 3 && head.compare(0, 2, "ex") == 0 && head[2] >= '1' &&
      head[2] <= '9') {
    int lvl = head[2] - '0';
    std::string kind = head.substr(3);
    if (kind == "binary")
      return arc067_ex_binary(lvl) + tail;
    if (kind == "b")
      return arc067_ex_b(lvl) + tail;
    if (kind == "t")
      return arc067_ex_t(lvl) + tail;
  }

  return m;
}

static std::string map_enc_alg(const char *a) {
  if (!a || !*a)
    return "aes-256/ctr";
  std::string full(a);
  std::string head = full;
  std::string suffix;
  size_t colon = full.find(':');
  if (colon != std::string::npos) {
    head = full.substr(0, colon);
    suffix = full.substr(colon);
  }
  if (head == "aes" || head == "aes-256")
    return "aes-256/ctr" + suffix;
  if (head == "aes-128")
    return "aes-128/ctr" + suffix;
  if (head == "aes-192")
    return "aes-192/ctr" + suffix;
  if (head == "aes-gcm" || head == "aes-256-gcm" || head == "gcm")
    return "aes-256/gcm" + suffix;
  if (head == "aes-192-gcm")
    return "aes-192/gcm" + suffix;
  if (head == "aes-128-gcm")
    return "aes-128/gcm" + suffix;
  if (head == "blowfish")
    return "blowfish/ctr" + suffix;
  if (head == "twofish")
    return "twofish/ctr" + suffix;
  if (head == "serpent")
    return "serpent/ctr" + suffix;
  return full;
}

static void wrap_encryption_bytes(const char *base, const char *password,
                                  size_t pwd_len, const char *algorithm,
                                  char *compress_m, char *store_m) {
  if (!password || pwd_len == 0) {
    strncopy(compress_m, (char *)base, MAX_METHOD_STRLEN);
    strncopy(store_m, (char *)base, MAX_METHOD_STRLEN);
    return;
  }
  char enc[MAX_METHOD_STRLEN];
  enc[0] = 0;
  struct BufWiper {
    char *p;
    size_t n;
    ~BufWiper() {
      volatile char *vp = (volatile char *)p;
      for (size_t k = 0; k < n; k++) vp[k] = 0;
    }
  } _enc_wiper = {enc, sizeof(enc)};
  std::string alg = map_enc_alg(algorithm);
  int rc =
      GenerateEncryptionMethodEx((char *)alg.c_str(), password, pwd_len, enc);
  CHECK(rc >= 0, (s, "ERROR: encryption setup failed (%d) algorithm \"%s\"", rc,
                  algorithm ? algorithm : "default"));
  char stored_enc[MAX_METHOD_STRLEN];
  HideEncryptionKeys(enc, stored_enc);
  if (!base || !*base) {
    strncopy(compress_m, enc, MAX_METHOD_STRLEN);
    strncopy(store_m, stored_enc, MAX_METHOD_STRLEN);
  } else {
    int n1 = snprintf(compress_m, MAX_METHOD_STRLEN, "%s+%s", base, enc);
    int n2 = snprintf(store_m, MAX_METHOD_STRLEN, "%s+%s", base, stored_enc);
    CHECK(n1 >= 0 && n1 < MAX_METHOD_STRLEN && n2 >= 0 && n2 < MAX_METHOD_STRLEN,
          (s, "ERROR: combined method + encryption string exceeds maximum length"));
  }
}

static void wrap_encryption(const char *base, const char *password,
                            const char *algorithm, char *compress_m,
                            char *store_m) {
  wrap_encryption_bytes(base, password, password ? strlen(password) : 0,
                        algorithm, compress_m, store_m);
}

static std::string map_method(const char *m) {
  if (!m || !*m)
    return "storing";
  std::string out;
  const char *p = m;
  while (*p) {
    const char *plus = strchr(p, '+');
    std::string part = plus ? std::string(p, plus - p) : std::string(p);
    if (!out.empty())
      out += '+';
    out += map_one_method(part.c_str());
    if (!plus)
      break;
    p = plus + 1;
  }
  return out.empty() ? std::string("storing") : out;
}

enum AutoVariant { AUTO_STD = 0, AUTO_X, AUTO_EX, AUTO_D };

static bool parse_auto_method(const char *name, int &lvl, AutoVariant &var) {
  if (!name || !*name)
    return false;
  std::string s = str_lower_copy(name);
  if (s == "x" || s == "mx" || s == "max" || s == "ultra") {
    lvl = 9;
    var = AUTO_STD;
    return true;
  }
  if (s.size() == 1 && s[0] >= '1' && s[0] <= '9') {
    lvl = s[0] - '0';
    var = AUTO_STD;
    return true;
  }
  if (s.size() == 2 && s[0] >= '1' && s[0] <= '9') {
    if (s[1] == 'x') {
      lvl = s[0] - '0';
      var = AUTO_X;
      return true;
    }
    if (s[1] == 'd') {
      lvl = s[0] - '0';
      var = AUTO_D;
      return true;
    }
  }
  if (s.size() == 2 && s[0] == 'x' && s[1] >= '1' && s[1] <= '9') {
    lvl = s[1] - '0';
    var = AUTO_X;
    return true;
  }
  if (s.size() == 3 &&
      ((s[0] == 'e' && s[1] == 'x' && s[2] >= '1' && s[2] <= '9') ||
       (s[0] >= '1' && s[0] <= '9' && s[1] == 'e' && s[2] == 'x'))) {
    lvl = (s[0] == 'e') ? (s[2] - '0') : (s[0] - '0');
    var = AUTO_EX;
    return true;
  }
  return false;
}

static int auto_method_level(const char *name) {
  int lvl = 4;
  AutoVariant var = AUTO_STD;
  if (parse_auto_method(name, lvl, var))
    return lvl;
  return 4;
}

static bool is_auto_method_name(const char *m) {
  int lvl = 0;
  AutoVariant var = AUTO_STD;
  return parse_auto_method(m, lvl, var);
}

static bool is_standard_or_x_auto(const char *m) {
  int lvl = 0;
  AutoVariant var = AUTO_STD;
  if (!parse_auto_method(m, lvl, var))
    return false;
  return var == AUTO_STD || var == AUTO_X;
}

static bool method_is_nonsolid(const std::string &method_str) {
  if (method_str.empty())
    return false;
  std::string first = method_str;
  size_t plus = first.find('+');
  if (plus != std::string::npos)
    first.resize(plus);
  if (first.empty())
    return false;
  int r = CompressionService((char *)first.c_str(), (char *)"nosolid?");
  return r > 0;
}

static std::string
apply_extra_filters(const std::string &base,
                    const std::vector<std::string> &filters) {
  std::string r = base;
  for (size_t i = 0; i < filters.size(); i++) {
    const std::string &f = filters[i];
    if (f.empty())
      continue;
    r = f + '+' + r;
  }
  return r;
}

static std::vector<std::pair<std::string, std::string>>
parse_slash_auto_groups(const char *m) {
  std::vector<std::pair<std::string, std::string>> groups;
  if (!m || !*m)
    return groups;
  const char *p = m;
  while (*p) {
    const char *slash = strchr(p, '/');
    std::string part = slash ? std::string(p, slash - p) : std::string(p);
    size_t start = 0;
    while (start < part.size() && (part[start] == ' ' || part[start] == '\t'))
      start++;
    size_t end = part.size();
    while (end > start && (part[end - 1] == ' ' || part[end - 1] == '\t'))
      end--;
    part = part.substr(start, end - start);
    if (!part.empty()) {
      size_t eq = part.find('=');
      if (eq != std::string::npos && part[0] == '$') {
        std::string typ = part.substr(0, eq);
        for (size_t k = 0; k < typ.size(); k++)
          typ[k] = (char)tolower((unsigned char)typ[k]);
        std::string mth = map_method(part.substr(eq + 1).c_str());
        groups.push_back(std::make_pair(typ, mth));
      } else {
        std::string mth = map_method(part.c_str());
        groups.push_back(std::make_pair(std::string(""), mth));
      }
    }
    if (!slash)
      break;
    p = slash + 1;
  }
  return groups;
}

static std::string auto_method_for_type(
    const std::vector<std::pair<std::string, std::string>> &groups,
    const std::string &typ) {
  if (typ == "$incomp")
    return auto_method_for_type(groups, "$compressed");
  if (typ.size() > 4 && typ.compare(0, 4, "$mm:") == 0) {
    std::string bmp = auto_method_for_type(groups, "$bmp");
    std::string spec = typ.substr(1) + "+";
    if (bmp.compare(0, 3, "mm+") == 0)
      return spec + bmp.substr(3);
    size_t pos = bmp.find("+mm+");
    if (pos != std::string::npos)
      return bmp.substr(0, pos + 1) + spec + bmp.substr(pos + 4);
    return spec + bmp;
  }
  const std::string *fallback = NULL;
  for (size_t i = 0; i < groups.size(); i++) {
    if (groups[i].first.empty())
      fallback = &groups[i].second;
    else if (groups[i].first == typ)
      return groups[i].second;
  }
  return fallback ? *fallback : std::string("storing");
}

static std::string nbx_format_4x4_stage(int workers, int extra_bufs,
                                        uint64 block_sz,
                                        const std::string &extra_opts,
                                        const std::string &inner) {
  char pfx[96];
  char bs_str[32];
  bs_str[0] = '\0';
  if (block_sz > 0) {
    if (block_sz % mb == 0)
      snprintf(bs_str, sizeof(bs_str), ":b%llum",
               (unsigned long long)(block_sz / mb));
    else
      snprintf(bs_str, sizeof(bs_str), ":b%lluk",
               (unsigned long long)(block_sz / kb));
  }
  if (extra_bufs >= 0) {
    snprintf(pfx, sizeof(pfx), "4x4:t%d:i%d%s%s:", workers, extra_bufs, bs_str,
             extra_opts.c_str());
  } else {
    snprintf(pfx, sizeof(pfx), "4x4:t%d%s%s:", workers, bs_str,
             extra_opts.c_str());
  }
  return std::string(pfx) + inner;
}

static uint64 nbx_4x4_avail_budget(const std::string &prefix_stages,
                                   uint64 comp_budget) {
  uint64 budget = comp_budget ? comp_budget : default_parallel_mem_budget(0);
  uint64 prefix_mem =
      prefix_stages.empty() ? 0 : concurrent_block_mem(prefix_stages);
  // Leave a 10% safety headroom under the parallel RAM budget so 4x4 slots +
  // allocator/OS buffers never spill to swap or pagefile.
  uint64 cap = (budget / 10) * 9;
  return (cap > prefix_mem) ? (cap - prefix_mem) : (512ull * mb);
}

static uint64 nbx_probe_4x4_slot_mem(uint64 block_sz,
                                     const std::string &extra_opts,
                                     const std::string &inner) {
  std::string probe = nbx_format_4x4_stage(1, 0, block_sz, extra_opts, inner);
  char buf[MAX_METHOD_STRLEN];
  strncopy(buf, (char *)probe.c_str(), MAX_METHOD_STRLEN);
  return GetCompressionMem64(buf);
}

static std::string
nbx_fit_4x4_workers(const std::string &prefix_stages, const std::string &inner,
                    uint64 block_sz, const std::string &extra_opts,
                    int target_w, bool prefer_i0, uint64 comp_budget) {
  target_w = std::max(1, target_w);
  uint64 avail_4x4 = nbx_4x4_avail_budget(prefix_stages, comp_budget);
  uint64 per_slot = nbx_probe_4x4_slot_mem(block_sz, extra_opts, inner);
  int max_w = (per_slot > 0) ? (int)(avail_4x4 / per_slot) : target_w;
  int w = std::max(1, std::min(target_w, max_w));
  bool use_i0 = prefer_i0 || per_slot >= 192ull * mb ||
                (per_slot > 0 && (uint64)(w + 2) * per_slot > avail_4x4);
  return nbx_format_4x4_stage(w, use_i0 ? 0 : -1, block_sz, extra_opts, inner);
}

static std::string nbx_scaled_rep_window(int lvl, uint64 eff_budget) {
  static const char *const kDefaultRep[4] = {"384m", "512m", "1024m", "2040m"};
  if (lvl < 6 || lvl > 9)
    return arc067_rep(lvl);
  if (eff_budget == 0)
    return kDefaultRep[lvl - 6];
  if (lvl == 6)
    return (eff_budget < 5ull * gb) ? "256m" : "384m";
  if (lvl == 7)
    return (eff_budget < 5ull * gb) ? "384m" : "512m";
  if (lvl == 8) {
    if (eff_budget >= 13ull * gb)
      return "1024m";
    if (eff_budget >= 7ull * gb)
      return "640m";
    return (eff_budget >= 5ull * gb) ? "576m" : "448m";
  }
  if (eff_budget >= 20ull * gb)
    return "2040m";
  if (eff_budget >= 11ull * gb)
    return "1280m";
  if (eff_budget >= 7ull * gb)
    return "768m";
  return (eff_budget >= 5ull * gb) ? "640m" : "512m";
}

static std::string nbx_build_4x4_lzma(const std::string &prefix_stages,
                                      const char *const *dicts, int n_dicts,
                                      const char *alg_opts, int fb, int mc,
                                      const char *extra_inner, int target_w,
                                      uint64 comp_budget) {
  target_w = std::max(1, target_w);
  // Prefer full core saturation (>= 7/8 of hardware threads; 100% up to 8
  // threads) over a larger per-chunk dictionary that would leave cores idle.
  int min_acceptable =
      (target_w <= 8) ? target_w : std::min(target_w, (target_w * 7 + 7) / 8);
  bool can_2t_lzma =
      (alg_opts && strncmp(alg_opts, "fast", 4) != 0 && target_w >= 4);
  int half_w = can_2t_lzma ? std::max(2, target_w / 2) : target_w;
  uint64 avail_4x4 = nbx_4x4_avail_budget(prefix_stages, comp_budget);
  for (int i = 0; i < n_dicts; i++) {
    char inner[160];
    snprintf(inner, sizeof(inner), "lzma:%s:%s:%d:mc%d%s", dicts[i], alg_opts,
             fb, mc, extra_inner ? extra_inner : "");
    uint64 per_slot = nbx_probe_4x4_slot_mem(0, "", inner);
    int max_w = (per_slot > 0) ? (int)(avail_4x4 / per_slot) : target_w;
    if (max_w >= min_acceptable) {
      int w = std::max(1, std::min(target_w, max_w));
      int extra_bufs = 0;
      if (per_slot > 0) {
        if (per_slot < 512ull * mb && (uint64)(w + 2) * per_slot <= avail_4x4)
          extra_bufs = -1;
        else if ((uint64)(w + 1) * per_slot <= avail_4x4)
          extra_bufs = 1;
      }
      return nbx_format_4x4_stage(w, extra_bufs, 0, "", inner);
    }
    // When full 1T workers don't fit the RAM budget for a large dictionary,
    // use half workers * 2-thread LZMA (nbx_lzma_num_threads == 2) so all
    // hardware threads stay saturated at half the memory footprint.
    if (can_2t_lzma && max_w >= half_w) {
      int w = half_w;
      int extra_bufs =
          (per_slot > 0 && (uint64)(w + 1) * per_slot <= avail_4x4) ? 1 : 0;
      return nbx_format_4x4_stage(w, extra_bufs, 0, "", inner);
    }
    if (i == n_dicts - 1) {
      int w = std::max(1, std::min(target_w, max_w));
      int extra_bufs =
          (per_slot > 0 && (uint64)(w + 1) * per_slot <= avail_4x4) ? 1 : 0;
      return nbx_format_4x4_stage(w, extra_bufs, 0, "", inner);
    }
  }
  return "4x4:lzma:64m:normal:bt4:32:mc32";
}

static std::vector<std::pair<std::string, std::string>>
expand_auto_groups(const char *name, int cpus, uint64 comp_budget = 0) {
  std::vector<std::pair<std::string, std::string>> out;
  int lvl = 4;
  AutoVariant var = AUTO_STD;
  if (!parse_auto_method(name, lvl, var))
    return out;
  bool mt = cpus >= 2;
  bool mt3 = cpus >= 3;
  uint64 phys_nbx = g_opt_nobitexact ? GetPhysicalMemory() : 0;
  bool big_ram_nbx = (phys_nbx == 0 || phys_nbx >= 7ull * gb);
  bool huge_ram_nbx = (phys_nbx == 0 || phys_nbx >= 14ull * gb);
  int target_lz_w = std::max(1, cpus);
  std::string etor_c3 = mt ? "4x4:tor:c3" : "tor:c3";
  std::string bin1 = arc067_binary(1, cpus);
  std::string bmp = "mm+grzip:m1:l2048:a";
  std::string bmpfastest = std::string("mm:d1+") + bin1 + ":t0";

  if (var == AUTO_EX) {
    if (lvl == 1) {
      std::string ex1b = g_opt_nobitexact && mt
                             ? std::string("rep:96m:256:c256+4x4:tor:3:8mb")
                             : arc067_ex_b(1);
      out.push_back(std::make_pair(std::string(""), ex1b));
      out.push_back(std::make_pair(
          std::string("$wav"),
          g_opt_nobitexact ? std::string("tta:m1")
                           : (std::string("mm:d1+") + arc067_ex_b(1) + ":t0")));
      out.push_back(std::make_pair(
          std::string("$bmp"),
          g_opt_nobitexact ? std::string("mm:d1+4x4:tor:4:8mb:t0")
                           : (std::string("mm:d1+") + arc067_ex_b(1) + ":t0")));
      out.push_back(std::make_pair(std::string("$compressed"),
                                   mt ? std::string("rep:96m:256:c256")
                                      : std::string("storing")));
      return out;
    }
    std::string rw =
        g_opt_nobitexact && lvl >= 6
            ? std::string("rep:") +
                  nbx_scaled_rep_window(
                      lvl, comp_budget ? comp_budget
                                       : default_parallel_mem_budget(0))
            : std::string(arc067_rep(lvl));
    std::string exb = arc067_ex_b(lvl);
    if (g_opt_nobitexact && mt && !g_opt_solid_continuous) {
      if (lvl == 2) {
        exb = std::string("4x4:tor:5:16mb:l2:h4mb");
      } else if (lvl == 3) {
        static const char *const kExD3[3] = {"96m", "64m", "32m"};
        exb =
            std::string("delta+") +
            nbx_build_4x4_lzma(rw + "+exe+delta", kExD3, big_ram_nbx ? 3 : 2,
                               "fast:hc4", 32, 4, "", target_lz_w, comp_budget);
      } else {
        static const char *const kExD9[6] = {"192m", "128m", "96m",
                                             "64m",  "48m",  "32m"};
        static const char *const kExD8[5] = {"128m", "96m", "64m", "48m",
                                             "32m"};
        static const char *const kExD7[4] = {"96m", "64m", "48m", "32m"};
        static const char *const kExD46[3] = {"64m", "48m", "32m"};
        const char *const *dl = kExD46;
        int dc = 3;
        int fb_ex = (g_opt_fb > 0) ? g_opt_fb : 32;
        int mc_ex = (g_opt_mc > 0) ? g_opt_mc : 32;
        const char *alg_ex = (lvl <= 7) ? "normal:bt4" : "max";
        if (lvl == 4) {
          dl = kExD7;
          dc = big_ram_nbx ? 3 : 2;
        } else if (lvl == 5) {
          dl = kExD8;
          dc = huge_ram_nbx ? 4 : (big_ram_nbx ? 3 : 2);
          if (g_opt_fb <= 0)
            fb_ex = 64;
          if (g_opt_mc <= 0)
            mc_ex = 48;
        } else if (lvl == 6 || !big_ram_nbx) {
          dl = kExD46;
          dc = 3;
          if (g_opt_fb <= 0)
            fb_ex = 64;
          if (g_opt_mc <= 0)
            mc_ex = 32;
        } else if (lvl == 7 || !huge_ram_nbx) {
          dl = kExD7;
          dc = 4;
          if (g_opt_fb <= 0)
            fb_ex = 128;
          if (g_opt_mc <= 0)
            mc_ex = 64;
        } else if (lvl == 8) {
          dl = kExD8;
          dc = 5;
          alg_ex = "normal:bt4";
          if (g_opt_fb <= 0)
            fb_ex = 128;
          if (g_opt_mc <= 0)
            mc_ex = 48;
        } else {
          dl = kExD9;
          dc = 6;
          alg_ex = "normal:bt4";
          if (g_opt_fb <= 0)
            fb_ex = 128;
          if (g_opt_mc <= 0)
            mc_ex = 48;
        }
        exb = std::string("delta+") +
              nbx_build_4x4_lzma(rw + "+exe+delta", dl, dc, alg_ex, fb_ex,
                                 mc_ex, "", target_lz_w, comp_budget);
      }
    }
    std::string ex_text = arc067_ex_t(lvl);
    if (g_opt_nobitexact && lvl >= 5) {
      int ppmd_ord =
          (lvl >= 8) ? 12 : ((lvl == 7) ? 10 : ((lvl == 6) ? 9 : 16));
      const char *ppmd_mem =
          (lvl == 5)
              ? "256m"
              : (huge_ram_nbx ? "384m" : (big_ram_nbx ? "256m" : "128m"));
      std::string dict_ex =
          big_ram_nbx ? "dict:p:128m:80%+" : "dict:p:64m:80%+";
      char pbuf_ex[64];
      snprintf(pbuf_ex, sizeof(pbuf_ex), "ppmd:%d:%s%s", ppmd_ord, ppmd_mem,
               (lvl >= 6) ? ":r" : "");
      ex_text = rw + "+" + dict_ex +
                (mt && !g_opt_solid_continuous
                     ? nbx_fit_4x4_workers(rw + "+" + dict_ex, pbuf_ex, 32 * mb,
                                           "", cpus, true, comp_budget)
                     : std::string(pbuf_ex));
    }
    out.push_back(std::make_pair(std::string(""), rw + "+exe+" + exb));
    out.push_back(std::make_pair(std::string("$obj"), rw + "+" + exb));
    out.push_back(std::make_pair(std::string("$text"), ex_text));
    out.push_back(
        std::make_pair(std::string("$wav"), (lvl == 2) ? "tta:m1" : "tta"));
    if (lvl == 2) {
      out.push_back(std::make_pair(
          std::string("$bmp"),
          mt ? (g_opt_nobitexact ? "mm:d1+grzip:m4:l" : "mm+grzip:m4:l:a")
             : bmpfastest));
      out.push_back(std::make_pair(
          std::string("$compressed"),
          g_opt_nobitexact ? std::string("rep:96m:256:c256")
                           : (std::string("rep:96m:256:c256+") + bin1)));
    } else if (lvl == 3) {
      out.push_back(
          std::make_pair(std::string("$bmp"), mt ? bmp : "mm+grzip:m4:l:a"));
      out.push_back(std::make_pair(std::string("$compressed"),
                                   std::string("rep:96m+") + bin1));
    } else {
      out.push_back(std::make_pair(std::string("$bmp"), bmp));
      if (lvl == 4) {
        out.push_back(std::make_pair(std::string("$compressed"),
                                     std::string("rep:96m+") + etor_c3));
      } else if (g_opt_nobitexact && lvl >= 5) {
        out.push_back(std::make_pair(std::string("$compressed"),
                                     rw + ":l24:s12+" +
                                         (mt ? "4x4:tor:8m:c3" : "tor:8m:c3")));
      }
    }
    if (g_opt_nobitexact && lvl >= 4) {
      static const char *const kExDna[4] = {"128m", "96m", "64m", "32m"};
      std::string dna_ex =
          (mt && !g_opt_solid_continuous)
              ? (lvl == 4
                     ? nbx_fit_4x4_workers("rep:96m", "ppmd:7:16m", 32 * mb, "",
                                           cpus, false, comp_budget)
                     : nbx_build_4x4_lzma(
                           rw + ":l128:s64", kExDna, huge_ram_nbx ? 4 : 3,
                           "normal:bt4", 64, (lvl >= 8) ? 64 : 32,
                           ":lc3:lp0:pb0", target_lz_w, comp_budget))
              : std::string("ppmd:7:16m");
      out.push_back(
          std::make_pair(std::string("$dna"), rw + ":l128:s64+" + dna_ex));
    }
    return out;
  }

  if (var == AUTO_D) {
    std::string rw =
        g_opt_nobitexact && lvl >= 6
            ? std::string("rep:") +
                  nbx_scaled_rep_window(
                      lvl, comp_budget ? comp_budget
                                       : default_parallel_mem_budget(0))
            : std::string(arc067_rep(lvl));
    std::string bind = arc067_binary(lvl, cpus);
    std::string xbd = arc067_xb(lvl, cpus);
    if (g_opt_nobitexact && mt && !g_opt_solid_continuous && lvl >= 3) {
      static const char *const kDd[5] = {"128m", "96m", "64m", "48m", "32m"};
      int fb_d = (lvl >= 7) ? 128 : ((lvl >= 5) ? 64 : 32);
      int mc_d = (lvl >= 7) ? 64 : ((lvl >= 5) ? 32 : 4);
      const char *alg_d =
          (lvl == 3) ? "fast:hc4" : ((lvl >= 8) ? "max" : "normal:bt4");
      int dc = (lvl >= 7 && huge_ram_nbx) ? 5 : (big_ram_nbx ? 4 : 3);
      bind = nbx_build_4x4_lzma(rw + "+exe+delta", kDd, dc, alg_d, fb_d, mc_d,
                                "", target_lz_w, comp_budget);
      xbd = "delta+" + bind;
    }
    std::string bd = rw + "+" + xbd;
    out.push_back(std::make_pair(std::string(""), rw + "+exe+" + xbd));
    out.push_back(std::make_pair(std::string("$obj"), bd));
    out.push_back(
        std::make_pair(std::string("$text"), std::string("dict+") + bd));
    if (lvl == 1) {
      out.push_back(std::make_pair(std::string("$compressed"),
                                   mt ? std::string("rep:96m:256:c256")
                                      : std::string("storing")));
    } else if (lvl == 2) {
      out.push_back(std::make_pair(std::string("$compressed"),
                                   std::string("rep:96m:256:c256+") + bin1));
    } else if (lvl == 3) {
      out.push_back(std::make_pair(std::string("$compressed"),
                                   std::string("rep:96m+") + bin1));
    } else if (lvl == 4) {
      out.push_back(std::make_pair(std::string("$compressed"),
                                   std::string("rep:96m+") + etor_c3));
    }
    out.push_back(std::make_pair(std::string("$wav"), "tta:m1"));
    out.push_back(
        std::make_pair(std::string("$bmp"),
                       (lvl <= 2) ? bmpfastest : (std::string("mm+") + bind)));
    return out;
  }

  std::string lzma4 = arc067_binary(4, cpus);
  std::string lzma5 = arc067_binary(5, cpus);
  std::string bin3 = arc067_binary(3, cpus);
  std::string dna_lzma_4 =
      std::string("rep:96m:l128:s64+") + lzma4 + ":lc3:lp0:pb0";
  if (g_opt_nobitexact) {
    int fb4 = (g_opt_fb > 0) ? g_opt_fb : 32;
    int mc4 = (g_opt_mc > 0) ? g_opt_mc : 16;
    static const char *const kDicts4Big[3] = {"96m", "64m", "32m"};
    static const char *const kDicts4Std[2] = {"64m", "32m"};
    bool use_4x4_lzma = mt3 && !g_opt_solid_continuous;
    if (use_4x4_lzma) {
      lzma4 = nbx_build_4x4_lzma("rep:96m+exe+delta",
                                 big_ram_nbx ? kDicts4Big : kDicts4Std,
                                 big_ram_nbx ? 3 : 2, "normal", fb4, mc4, "",
                                 target_lz_w, comp_budget);
      dna_lzma_4 = std::string("rep:96m:l128:s64+") +
                   nbx_build_4x4_lzma("rep:96m:l128:s64",
                                      big_ram_nbx ? kDicts4Big : kDicts4Std,
                                      big_ram_nbx ? 3 : 2, "normal", fb4, mc4,
                                      ":lc3:lp0:pb0", target_lz_w, comp_budget);
    } else {
      char buf4[128], dbuf4[128];
      snprintf(buf4, sizeof(buf4), "lzma:96m:normal:%d:mc%d", fb4, mc4);
      snprintf(dbuf4, sizeof(dbuf4),
               "rep:96m:l128:s64+lzma:96m:normal:%d:mc%d:lc3:lp0:pb0", fb4,
               mc4);
      lzma4 = buf4;
      dna_lzma_4 = dbuf4;
    }
    bin3 = (mt && !g_opt_solid_continuous)
               ? nbx_build_4x4_lzma("rep:96m+exe+delta",
                                    big_ram_nbx ? kDicts4Big : kDicts4Std,
                                    big_ram_nbx ? 3 : 2, "fast", 32, 4, "",
                                    target_lz_w, comp_budget)
               : std::string("lzma:96m:fast:32:mc4");
  }
  std::string dna_ppmd_nbx = dna_lzma_4;
  std::string bin2 = arc067_binary(2, cpus);
  if (g_opt_nobitexact && lvl == 5) {
    // Keep monotonic speed/ratio/RAM balance between -m4 and -m6.
    int fb_5 = (g_opt_fb > 0) ? g_opt_fb : 48;
    int mc_5 = (g_opt_mc > 0) ? g_opt_mc : 32;
    std::string rep_pfx = "rep:192m+";
    std::string dict_lzp_5 = "dict:p:64m:80%+lzp:64m:65:d1m:s32:h22:90%+";
    std::string text_5 =
        rep_pfx + dict_lzp_5 +
        ((mt && !g_opt_solid_continuous)
             ? nbx_fit_4x4_workers(rep_pfx + dict_lzp_5, "ppmd:8:96m:r",
                                   32 * mb, "", cpus, true, comp_budget)
             : std::string("ppmd:8:96m:r"));
    std::string comp_5 =
        std::string("rep:192m:l24:s12+") + (mt ? "4x4:tor:8m:c3" : "tor:8m:c3");
    char pc_buf5[128];
    snprintf(pc_buf5, sizeof(pc_buf5), "lzma:16m:normal:bt4:%d:mc%d", fb_5,
             mc_5);
    std::string precomp_5 =
        rep_pfx + ((mt3 && !g_opt_solid_continuous)
                       ? nbx_fit_4x4_workers("rep:192m", pc_buf5, 16 * mb, "",
                                             target_lz_w, false, comp_budget)
                       : std::string(pc_buf5));
    std::string bmp_5 =
        std::string("mm+rep:192m+") +
        (mt ? nbx_fit_4x4_workers("mm+rep:192m", "grzip:m1:l2048:a", 64 * mb,
                                  "", cpus, true, comp_budget)
            : std::string("grzip:m1:l2048:a"));
    static const char *const kDicts5Big[3] = {"96m", "64m", "32m"};
    static const char *const kDicts5Std[2] = {"64m", "32m"};
    const char *const *d_list = big_ram_nbx ? kDicts5Big : kDicts5Std;
    int d_cnt = big_ram_nbx ? 3 : 2;
    std::string dna_5 =
        std::string("rep:192m:l128:s64+") +
        ((mt3 && !g_opt_solid_continuous)
             ? nbx_build_4x4_lzma("rep:192m:l128:s64", d_list, d_cnt,
                                  "normal:bt4", fb_5, 16, ":lc3:lp0:pb0",
                                  target_lz_w, comp_budget)
             : std::string("lzma:64m:normal:bt4:48:mc16:lc3:lp0:pb0"));

    std::string lz_core5, lz_code_core5;
    if (mt3 && !g_opt_solid_continuous) {
      lz_core5 =
          nbx_build_4x4_lzma("rep:192m+delta", d_list, d_cnt, "normal:bt4",
                             fb_5, mc_5, "", target_lz_w, comp_budget);
      lz_code_core5 = lz_core5 + ":lc4:lp0:pb0";
    } else {
      const char *lzma_5d = big_ram_nbx ? "96m" : "64m";
      char lz_buf5[128], lz_code5[128];
      snprintf(lz_buf5, sizeof(lz_buf5), "lzma:%s:normal:bt4:%d:mc%d", lzma_5d,
               fb_5, mc_5);
      snprintf(lz_code5, sizeof(lz_code5),
               "lzma:%s:normal:bt4:%d:mc%d:lc4:lp0:pb0", lzma_5d, fb_5, mc_5);
      lz_core5 = lz_buf5;
      lz_code_core5 = lz_code5;
    }

    out.push_back(
        std::make_pair(std::string(""), rep_pfx + "delta+" + lz_core5));
    out.push_back(
        std::make_pair(std::string("$exe"), rep_pfx + "exe+delta+" + lz_core5));
    out.push_back(
        std::make_pair(std::string("$obj"), rep_pfx + "delta+" + lz_core5));
    out.push_back(
        std::make_pair(std::string("$code"), rep_pfx + lz_code_core5));
    out.push_back(std::make_pair(std::string("$text"), text_5));
    out.push_back(std::make_pair(std::string("$compressed"), comp_5));
    out.push_back(std::make_pair(std::string("$precomp"), precomp_5));
    out.push_back(std::make_pair(std::string("$wav"), "tta"));
    out.push_back(std::make_pair(std::string("$bmp"), bmp_5));
    out.push_back(std::make_pair(std::string("$dna"), dna_5));
    return out;
  }
  if (g_opt_nobitexact && lvl >= 6 && lvl <= 9) {
    // High-ratio & high-speed -nobitexact levels 6..9 / -mx / -m6x..-m9x:
    // Keep 32-bit unarc.exe 0.67 (4 GiB LAA) compatibility while scaling
    // 4x4 workers dynamically to hardware threads and available RAM budget.
    static const struct {
      const char *rep_w;
      const char *lz_cont_huge;
      const char *lz_cont_std;
      int fb_def;
      int mc_def;
      int ppmd_order;
      const char *ppmd_mem_huge;
      const char *ppmd_mem_std;
      const char *comp_spec_4x4;
      const char *comp_spec_seq;
      const char *img_lz;
      const char *pc_lz;
      uint64 pc_b_mb;
      int dna_mc;
    } kNbx69[4] = {
        {"384m", "192m", "64m", 64, 32, 9, "384m", "256m", "4x4:tor:8m:c3",
         "tor:8m:c3", "lzma:32m:normal:ht4:32:mc8",
         "lzma:32m:normal:bt4:64:mc32", 32, 16}, // 6 / 6x
        {"512m", "192m", "96m", 128, 64, 10, "384m", "256m", "4x4:tor:8m:c3",
         "tor:8m:c3", "lzma:32m:normal:bt4:32:mc8",
         "lzma:64m:normal:bt4:128:mc64", 64, 32}, // 7 / 7x
        {"1024m", "192m", "128m", 273, 64, 12, "384m", "256m", "4x4:tor:8m:c3",
         "tor:8m:c3", "lzma:64m:normal:bt4:64:mc16", "lzma:64m:max:273:mc64",
         64, 48}, // 8 / 8x
        {"2040m", "254m", "128m", 273, 128, 12, "384m", "256m", "4x4:tor:8m:c3",
         "tor:8m:c3", "lzma:64m:max:64:mc32", "lzma:64m:max:273:mc128", 64, 64}
        // 9 / 9x / x
    };
    const int idx = lvl - 6;
    uint64 eff_budget =
        comp_budget ? comp_budget : default_parallel_mem_budget(0);
    std::string rep_w_str = nbx_scaled_rep_window(lvl, eff_budget);
    const char *rep_w = rep_w_str.c_str();
    const char *lzma_d =
        huge_ram_nbx ? kNbx69[idx].lz_cont_huge : kNbx69[idx].lz_cont_std;
    int fb_use = (g_opt_fb > 0) ? g_opt_fb : kNbx69[idx].fb_def;
    int mc_use = (g_opt_mc > 0) ? g_opt_mc : kNbx69[idx].mc_def;
    bool parallel_4x4 = mt && !g_opt_solid_continuous;
    bool is_x_variant = (var == AUTO_X);
    std::string rep_pfx = std::string("rep:") + rep_w + "+";

    std::string lz_buf, lz_exe_buf, lz_code_buf, lz_dna_buf, pc_buf;
    if (parallel_4x4) {
      static const char *const kDicts69Max[6] = {"192m", "128m", "96m",
                                                 "64m",  "48m",  "32m"};
      static const char *const kDicts69Big[5] = {"128m", "96m", "64m", "48m",
                                                 "32m"};
      static const char *const kDicts69Med[4] = {"96m", "64m", "48m", "32m"};
      static const char *const kDicts69Std[3] = {"64m", "48m", "32m"};
      const char *const *d_list = kDicts69Std;
      int d_cnt = 3;
      if (lvl == 6) {
        d_list = kDicts69Std;
        d_cnt = 3;
      } else if (lvl == 7 || !big_ram_nbx) {
        d_list = kDicts69Med;
        d_cnt = 4;
      } else if (lvl == 8 || is_x_variant) {
        d_list = kDicts69Big;
        d_cnt = 5;
      } else {
        d_list = kDicts69Max;
        d_cnt = 6;
      }
      const char *alg = (lvl <= 7) ? "normal:bt4" : "max";
      std::string main_prefix = rep_pfx + "delta";
      lz_buf = nbx_build_4x4_lzma(main_prefix, d_list, d_cnt, alg, fb_use,
                                  mc_use, "", target_lz_w, comp_budget);
      lz_exe_buf = lz_buf;
      lz_code_buf = lz_buf + ":lc4:lp0:pb0";

      const char *dna_rep_opts =
          (lvl == 9 && !is_x_variant && big_ram_nbx) ? ":l64:s16" : ":l128:s64";
      std::string dna_prefix = std::string("rep:") + rep_w + dna_rep_opts;
      if (lvl == 6 && !is_x_variant) {
        lz_dna_buf = nbx_fit_4x4_workers(dna_prefix, "ppmd:7:64m", 64 * mb, "",
                                         cpus, false, comp_budget);
      } else if (lvl == 6) {
        lz_dna_buf =
            nbx_build_4x4_lzma(dna_prefix, kDicts69Std, 3, "normal:bt4", 64, 16,
                               ":lc3:lp0:pb0", target_lz_w, comp_budget);
      } else {
        const char *const *dna_list =
            (lvl == 9 && !is_x_variant && huge_ram_nbx)
                ? kDicts69Max
                : ((lvl >= 8 && big_ram_nbx) ? kDicts69Big : d_list);
        int dna_cnt = (lvl == 9 && !is_x_variant && huge_ram_nbx)
                          ? 6
                          : ((lvl >= 8 && big_ram_nbx) ? 5 : d_cnt);
        lz_dna_buf = nbx_build_4x4_lzma(
            dna_prefix, dna_list, dna_cnt, "normal:bt4",
            (lvl == 9 && is_x_variant) ? 128 : 64, kNbx69[idx].dna_mc,
            ":lc3:lp0:pb0", target_lz_w, comp_budget);
      }
      pc_buf = nbx_fit_4x4_workers(rep_pfx, kNbx69[idx].pc_lz,
                                   kNbx69[idx].pc_b_mb * mb, ":r0", target_lz_w,
                                   true, comp_budget);
    } else {
      int fb_hi = (g_opt_fb > 0) ? g_opt_fb : 273;
      int mc_hi = (g_opt_mc > 0) ? g_opt_mc : 512;
      char lb[160], lcb[160], ldb[160], pcb[160];
      snprintf(lb, sizeof(lb), "lzma:%s:max:%d:mc%d", lzma_d, fb_hi, mc_hi);
      lz_buf = lb;
      lz_exe_buf = lb;
      snprintf(lcb, sizeof(lcb), "lzma:%s:max:%d:mc%d:lc4:lp0:pb0", lzma_d,
               fb_hi, mc_hi);
      lz_code_buf = lcb;
      if (lvl <= 7 && !is_x_variant) {
        snprintf(ldb, sizeof(ldb), "ppmd:8:64m");
      } else if (lvl <= 7) {
        snprintf(ldb, sizeof(ldb), "lzma:%s:normal:bt4:64:mc32:lc3:lp0:pb0",
                 lzma_d);
      } else if (huge_ram_nbx) {
        snprintf(ldb, sizeof(ldb), "lzma:%s:normal:bt4:64:mc64:lc3:lp0:pb0",
                 lzma_d);
      } else {
        snprintf(ldb, sizeof(ldb), "lzma:%s:normal:bt4:64:mc32:lc3:lp0:pb0",
                 lzma_d);
      }
      lz_dna_buf = ldb;
      snprintf(pcb, sizeof(pcb), "lzma:64m:max:%d:mc%d", fb_use, mc_use);
      pc_buf = pcb;
    }

    const char *ppmd_mem =
        (huge_ram_nbx ? kNbx69[idx].ppmd_mem_huge
                      : (big_ram_nbx ? kNbx69[idx].ppmd_mem_std : "128m"));
    const char *ppmd_mr = !is_x_variant ? ":r" : "";
    char ppmd_inner[64];
    snprintf(ppmd_inner, sizeof(ppmd_inner), "ppmd:%d:%s%s",
             kNbx69[idx].ppmd_order, ppmd_mem, ppmd_mr);
    std::string dict_nbx = big_ram_nbx ? "dict:p:128m:80%+" : "dict:p:64m:80%+";
    uint64 ppmd_b = 32 * mb;
    std::string text_nbx =
        rep_pfx + dict_nbx +
        (parallel_4x4 ? nbx_fit_4x4_workers(rep_pfx + dict_nbx, ppmd_inner,
                                            ppmd_b, "", cpus, true, comp_budget)
                      : std::string(ppmd_inner));
    std::string rep_cmp_pfx = std::string("rep:") + rep_w + ":l24:s12+";
    std::string comp_nbx =
        rep_cmp_pfx +
        (parallel_4x4 ? kNbx69[idx].comp_spec_4x4 : kNbx69[idx].comp_spec_seq);
    std::string comp_img_nbx =
        rep_cmp_pfx +
        (parallel_4x4 ? nbx_fit_4x4_workers(std::string("rep:") + rep_w,
                                            kNbx69[idx].img_lz, 64 * mb, ":r0",
                                            target_lz_w, true, comp_budget)
                      : std::string(kNbx69[idx].img_lz));
    std::string precomp_nbx = rep_pfx + pc_buf;
    // Place mm before rep so cross-file rep tokens never break mm channel
    // alignment. Clamp mm rep window to 256m so 32-bit 0.67 unarc.exe stays
    // well under 4 GiB.
    std::string bmp_nbx =
        std::string("mm+rep:256m+") +
        (mt ? nbx_fit_4x4_workers("mm+rep:256m", "grzip:m1:l2048:a", 64 * mb,
                                  "", cpus, true, comp_budget)
            : std::string("grzip:m1:l2048:a"));
    std::string dna_nbx =
        std::string("rep:") + rep_w +
        ((lvl == 9 && !is_x_variant && big_ram_nbx) ? ":l64:s16+"
                                                    : ":l128:s64+") +
        lz_dna_buf;

    out.push_back(std::make_pair(std::string(""), rep_pfx + "delta+" + lz_buf));
    out.push_back(std::make_pair(std::string("$exe"),
                                 rep_pfx + "exe+delta+" + lz_exe_buf));
    out.push_back(
        std::make_pair(std::string("$obj"), rep_pfx + "delta+" + lz_buf));
    out.push_back(std::make_pair(std::string("$tar"), rep_pfx + lz_buf));
    out.push_back(std::make_pair(std::string("$code"), rep_pfx + lz_code_buf));
    out.push_back(std::make_pair(std::string("$text"), text_nbx));
    out.push_back(std::make_pair(std::string("$compressed"), comp_nbx));
    out.push_back(std::make_pair(std::string("$compressed_img"), comp_img_nbx));
    out.push_back(std::make_pair(std::string("$precomp"), precomp_nbx));
    out.push_back(std::make_pair(std::string("$wav"), "tta"));
    out.push_back(std::make_pair(std::string("$bmp"), bmp_nbx));
    out.push_back(std::make_pair(std::string("$dna"), dna_nbx));
    return out;
  }

  if (lvl == 1) {
    out.push_back(std::make_pair(std::string(""),
                                 std::string("rep:96m:256:c256+") + bin1));
    out.push_back(std::make_pair(std::string("$compressed"),
                                 mt ? std::string("rep:96m:256:c256")
                                    : std::string("storing")));
    if (cpus >= 4) {
      out.push_back(std::make_pair(std::string("$wav"), "tta:m1"));
      out.push_back(std::make_pair(std::string("$bmp"), bmpfastest));
    }
    if (g_opt_nobitexact) {
      out.push_back(
          std::make_pair(std::string("$exe"),
                         mt ? std::string("rep:96m:256:c256+exe+4x4:tor:3:8mb")
                            : std::string("rep:96m:256:c256+exe+tor:4:t0")));
    }
  } else if (lvl == 2 && var == AUTO_STD) {
    std::string m2_rep = "rep:96m:256:c256+";
    std::string m2_bin =
        g_opt_nobitexact ? std::string(mt ? "4x4:tor:5" : "tor:5") : bin2;
    out.push_back(std::make_pair(std::string(""), m2_rep + "exe+" + m2_bin));
    out.push_back(std::make_pair(std::string("$obj"), m2_rep + m2_bin));
    out.push_back(std::make_pair(
        std::string("$text"),
        mt ? (g_opt_nobitexact ? "rep:96m:256:c256+grzip:m4" : "grzip:m4")
           : "grzip:m4:8m:32:h15"));
    out.push_back(std::make_pair(std::string("$compressed"),
                                 std::string("rep:96m:256:c256+") + bin1));
    out.push_back(std::make_pair(std::string("$wav"), "tta:m1"));
    out.push_back(std::make_pair(std::string("$bmp"),
                                 mt ? "mm+grzip:m4:l:a" : bmpfastest));
  } else if (lvl == 2 && var == AUTO_X) {
    out.push_back(std::make_pair(std::string(""), std::string("exe+") + bin2));
    out.push_back(std::make_pair(std::string("$obj"), bin2));
    out.push_back(std::make_pair(std::string("$text"), bin2));
    out.push_back(std::make_pair(std::string("$wav"), "tta:m1"));
    out.push_back(std::make_pair(std::string("$bmp"), bmpfastest));
    out.push_back(std::make_pair(std::string("$compressed"),
                                 std::string("rep:96m:256:c256:8m+") + bin1));
  } else if (lvl == 3 && var == AUTO_STD) {
    out.push_back(std::make_pair(std::string(""),
                                 std::string("rep:96m+exe+delta+") + bin3));
    out.push_back(std::make_pair(std::string("$obj"),
                                 std::string("rep:96m+delta+") + bin3));
    out.push_back(std::make_pair(
        std::string("$text"),
        (g_opt_nobitexact && mt)
            ? std::string("rep:96m+grzip:m2")
            : (mt ? std::string("grzip:m2")
                  : std::string(
                        "dict:p:64m:85%+lzp:64m:24:h20:92%+grzip:m3:8m:l"))));
    out.push_back(std::make_pair(std::string("$compressed"),
                                 std::string("rep:96m+") + bin1));
    out.push_back(std::make_pair(std::string("$wav"), "tta"));
    out.push_back(
        std::make_pair(std::string("$bmp"), mt ? bmp : "mm+grzip:m4:l:a"));
  } else if (lvl == 3 && var == AUTO_X) {
    out.push_back(
        std::make_pair(std::string(""), std::string("exe+delta+") + bin3));
    out.push_back(
        std::make_pair(std::string("$obj"), std::string("delta+") + bin3));
    out.push_back(
        std::make_pair(std::string("$text"), "dict:64m:80%+tor:7:96m:h64m"));
    out.push_back(std::make_pair(std::string("$wav"), "tta:m1"));
    out.push_back(
        std::make_pair(std::string("$bmp"), std::string("mm+") + bin3));
    out.push_back(std::make_pair(std::string("$compressed"),
                                 std::string("rep:96m:8m+") + bin1));
  } else if (lvl == 4 && var == AUTO_STD) {
    out.push_back(std::make_pair(std::string(""),
                                 std::string("rep:96m+exe+delta+") + lzma4));
    out.push_back(std::make_pair(std::string("$obj"),
                                 std::string("rep:96m+delta+") + lzma4));
    out.push_back(
        std::make_pair(std::string("$text"),
                       (g_opt_nobitexact && mt)
                           ? std::string("rep:96m+grzip:m1")
                           : (mt ? std::string("grzip:m1")
                                 : std::string("dict:p:64m:80%+lzp:64m:65:d1m:"
                                               "s16:h20:90%+ppmd:8:96m"))));
    out.push_back(std::make_pair(std::string("$compressed"),
                                 std::string("rep:96m+") + etor_c3));
    out.push_back(std::make_pair(std::string("$wav"), "tta"));
    out.push_back(std::make_pair(std::string("$bmp"), bmp));
    if (g_opt_nobitexact) {
      out.push_back(std::make_pair(std::string("$dna"), dna_ppmd_nbx));
    }
  } else if (lvl == 4 && var == AUTO_X) {
    out.push_back(
        std::make_pair(std::string(""), std::string("exe+delta+") + lzma4));
    out.push_back(
        std::make_pair(std::string("$obj"), std::string("delta+") + lzma4));
    out.push_back(std::make_pair(std::string("$text"),
                                 std::string("dict:64m:75%+") + lzma4));
    out.push_back(std::make_pair(std::string("$wav"), "tta:m1"));
    out.push_back(
        std::make_pair(std::string("$bmp"), std::string("mm+") + lzma4));
    out.push_back(std::make_pair(std::string("$compressed"),
                                 mt ? "4x4:tor:8m:c3" : "tor:8m:c3"));
    if (g_opt_nobitexact) {
      out.push_back(std::make_pair(std::string("$dna"), dna_ppmd_nbx));
    }
  } else if (lvl == 5 && var == AUTO_STD) {
    out.push_back(std::make_pair(std::string(""),
                                 std::string("rep:96m+exe+delta+") + lzma5));
    out.push_back(std::make_pair(std::string("$obj"),
                                 std::string("rep:96m+delta+") + lzma5));
    out.push_back(std::make_pair(
        std::string("$text"),
        mt ? "dict:p:64m:80%+lzp:64m:65:d1m:s32:h22:90%+4x4:b7mb:ppmd:8:96mb"
           : "dict:p:64m:80%+lzp:80m:105:d1m:s32:h22:92%+ppmd:12:192m"));
    out.push_back(std::make_pair(std::string("$wav"), "tta"));
    out.push_back(std::make_pair(std::string("$bmp"), bmp));
  } else if (lvl == 5 && var == AUTO_X) {
    out.push_back(
        std::make_pair(std::string(""), std::string("exe+delta+") + lzma5));
    out.push_back(
        std::make_pair(std::string("$obj"), std::string("delta+") + lzma5));
    out.push_back(std::make_pair(std::string("$text"),
                                 std::string("dict:128m:75%+") + lzma5));
    out.push_back(std::make_pair(std::string("$wav"), "tta:m1"));
    out.push_back(
        std::make_pair(std::string("$bmp"), std::string("mm+") + lzma5));
  } else if (lvl >= 6 && lvl <= 9) {
    // FreeArc 0.67 high compression levels -m6..-m9 (-mx = -m9) and fast-decomp
    // -m6x..-m9x: Always continuous streams (never 4x4-wrapped, even under -mt
    // >= 2).
    const char *rw = arc067_rep(lvl) + 4; // skip "rep:"
    std::string lzma_hi = arc067_binary(lvl, cpus);
    if (var == AUTO_X) {
      out.push_back(
          std::make_pair(std::string(""), std::string("exe+delta+") + lzma_hi));
      out.push_back(
          std::make_pair(std::string("$obj"), std::string("delta+") + lzma_hi));
      out.push_back(std::make_pair(std::string("$text"),
                                   std::string("dict:128m:75%+") + lzma_hi));
      out.push_back(std::make_pair(std::string("$wav"), "tta:m1"));
      out.push_back(
          std::make_pair(std::string("$bmp"), std::string("mm+") + lzma_hi));
    } else {
      std::string rep_pfx = std::string("rep:") + rw + "+";
      out.push_back(
          std::make_pair(std::string(""), rep_pfx + "exe+delta+" + lzma_hi));
      out.push_back(
          std::make_pair(std::string("$obj"), rep_pfx + "delta+" + lzma_hi));
      out.push_back(std::make_pair(
          std::string("$text"),
          "dict:p:128m:80%+lzp:160m:145:d1m:s32:h23:92%+ppmd:16:384m"));
      out.push_back(std::make_pair(std::string("$wav"), "tta"));
      out.push_back(std::make_pair(std::string("$bmp"), bmp));
    }
  }
  return out;
}

static std::string auto_default_method(
    const std::vector<std::pair<std::string, std::string>> &groups) {
  for (size_t i = 0; i < groups.size(); i++) {
    if (groups[i].first.empty())
      return groups[i].second;
  }
  return groups.empty() ? std::string("storing") : groups[0].second;
}

static bool auto_has_detectable_types(
    const std::vector<std::pair<std::string, std::string>> &groups) {
  for (size_t i = 0; i < groups.size(); i++) {
    if (!groups[i].first.empty())
      return true;
  }
  return false;
}

enum FileDataType { DT_DEFAULT = 0, DT_COMPRESSED, DT_TEXT };

static const int aCHUNKS = 5;
static const uint64 aCHUNK_SIZE = 64ull * 1024ull;

static bool ext_in_list(const std::string &name, const char *const *exts) {
  const char *dot = strrchr(name.c_str(), '.');
  if (!dot || dot == name.c_str() || !dot[1])
    return false;
  std::string e = dot + 1;
  for (size_t i = 0; i < e.size(); i++)
    e[i] = (char)tolower((unsigned char)e[i]);
  for (int i = 0; exts[i]; i++)
    if (e == exts[i])
      return true;
  return false;
}

static bool name_in_list(const std::string &name, const char *const *names) {
  const char *slash = strrchr(name.c_str(), '/');
#ifdef _WIN32
  const char *bslash = strrchr(name.c_str(), '\\');
  if (bslash && (!slash || bslash > slash))
    slash = bslash;
#endif
  std::string base = slash ? (slash + 1) : name;
  for (size_t i = 0; i < base.size(); i++)
    base[i] = (char)tolower((unsigned char)base[i]);
  for (int i = 0; names[i]; i++)
    if (base == names[i])
      return true;
  return false;
}

static std::string group_type_from_name(const std::string &name,
                                        bool nbx_hi = false) {
  static const char *obj_exts[] = {"dcu", "obj", "o", "a", "lib", NULL};
  static const char *bmp_exts[] = {"bmp",  "tif", "tiff", "tga", "wbm",
                                   "wbmp", "pgm", "pnm",  "ppm", NULL};
  static const char *wav_exts[] = {"wav",  "wave", "pcm", "aif", "aifc",
                                   "aiff", "au",   "snd", "xac", "iff",
                                   "voc",  "paf",  "sd2", NULL};
  static const char *text_names[] = {"file_id.diz", "descript.ion", "files.bbs",
                                     "read.me",     "readme",       "makefile",
                                     NULL};
  static const char *text_exts[] = {
      "txt",   "asc",  "lng",     "css",  "dtd",     "dtdxml", "htm",    "html",
      "shtml", "xml",  "xsl",     "xsd",  "docbook", "fo",     "vcproj", "sgml",
      "yaml",  "asp",  "cgi",     "rd",   "cue",     "1",      "man",    "pod",
      "pl",    "prl",  "pm",      "rex",  "rb",      "rbw",    "py",     "sed",
      "awk",   "tcl",  "lua",     "mlua", "php",     "m4",     "el",     "elc",
      "vim",   "sh",   "ksh",     "csh",  "bash",    "bat",    "cmd",    "btm",
      "bas",   "vbs",  "fpp",     "for",  "f",       "ada",    "adb",    "ads",
      "lfm",   "lpi",  "lrs",     "dfm",  "pas",     "src",    "s",      "asi",
      "inc",   "asm",  "xs",      "y",    "h",       "hpp",    "ipp",    "hxx",
      "c",     "cpp",  "cxx",     "c++",  "cc",      "objc",   "d",      "cs",
      "java",  "js",   "hc",      "gc",   "hsc",     "hs",     "lhs",    "mli",
      "ml",    "hrl",  "erl",     "scm",  "vi",      "lst",    "log",    "ini",
      "cfg",   "mak",  "in",      "dsp",  "dsw",     "rc",     "idl",    "tar",
      "sql",   "pkt",  "xbm",     "xpm",  "reg",     "ps",     "dvi",    "tex",
      "txi",   "texi", "texinfo", "info", "hlf",     "eng",    "rus",    "cnt",
      "tbb",   "tbi",  "toc",     "mbx",  "csv",     "rtf",    "wrd",    "wri",
      NULL};
  static const char *comp_exts[] = {
      "mp3", "ogg", "aac", "flv", "avi", "wmv", "mov",  "vob",  "3gp",  "asf",
      "mp4", "m4v", "mpg", "mkv", "ts",  "mts", "m2ts", "divx", "pmd",  "pmm",
      "pms", "bz",  "bz2", "zoo", "arc", "hyp", "pak",  "lzh",  "chz",  "arj",
      "lim", "ark", "hpk", "cab", "bs2", "bsn", "ain",  "rar",  "uc2",  "ha",
      "ufa", "bix", "7z",  "j",   "uha", "ccm", "ccmx", "chm",  "djvu", NULL};
  static const char *exe_exts[] = {"com", "exe", "scr", "sfx", "dll", "so",
                                   "ocx", "bpl", "dpl", "ovr", "ovl", "rtl",
                                   "386", "vxd", "drv", "sys", NULL};
  static const char *iso_exts[] = {
      "iso", "nrg", "bin",     "img", "mds", "mdf", "c2d", "ashdisc", "isz",
      "b6t", "b5t", "b5i",     "bwt", "bwi", "lcd", "ccd", "dvd",     "000",
      "cdi", "dao", "tao",     "cif", "xmf", "xmd", "p01", "md1",     "xa",
      "pdi", "dmg", "vaporcd", "ncd", "pxi", "rif", "rdf", "gcd",     "gi",
      "ixa", "fc4", "fcd",     "vcd", "vdi", "ima", "bif", NULL};
  static const char *precomp_exts[] = {
      "pdf",   "swf",  "zip",      "jar",  "png",  "gif",  "gz",   "tgz",
      "svgz",  "sis",  "gadget",   "fb2z", "docx", "docm", "dotx", "dotm",
      "xlsx",  "xlsm", "xltx",     "xltm", "xlam", "pptx", "pptm", "potx",
      "potm",  "ppam", "ppsx",     "ppsm", "odt",  "ott",  "odm",  "oth",
      "ods",   "ots",  "odg",      "otg",  "odp",  "otp",  "odf",  "odb",
      "oxt",   "sxw",  "stw",      "sxg",  "sxc",  "stc",  "sxi",  "sti",
      "sxd",   "std",  "sxm",      "itz",  "xmz",  "s3z",  "mdz",  "pk3",
      "pk4",   "eaz",  "age3scn",  "scx",  "xmb",  "a2c",  "acm",  "ahm",
      "frame", "jaz",  "sequence", "wd",   "rfd",  "rfh",  "gtr",  "lod",
      "ezd",   "cmo",  "nmo",      "sue",  "trc",  "clz",  "sga",  "gsv",
      NULL};

  if (g_opt_nobitexact) {
    if (nbx_hi) {
      static const char *comp_img_exts[] = {
          "jpg", "jpeg", "jpe",  "jfif", "png", "gif", "apng",
          "jng", "mng",  "webp", "jar",  "xpi", NULL};
      if (ext_in_list(name, comp_img_exts))
        return "$compressed_img";
    }
    static const char *code_names[] = {"makefile", "cmakelists.txt", NULL};
    static const char *code_exts[] = {
        "c",     "h",    "hpp", "hxx",   "hh",  "inl",    "inc",  "cpp",
        "cc",    "cxx",  "ipp", "m",     "mm",  "idl",    "py",   "pyw",
        "pyi",   "js",   "mjs", "cjs",   "ts",  "tsx",    "jsx",  "php",
        "phtml", "rb",   "rbw", "pl",    "pm",  "prl",    "lua",  "sh",
        "bash",  "zsh",  "ksh", "csh",   "bat", "cmd",    "ps1",  "rs",
        "go",    "java", "kt",  "kts",   "cs",  "fs",     "fsx",  "swift",
        "scala", "pas",  "pp",  "dpr",   "d",   "nim",    "zig",  "v",
        "sv",    "vh",   "vhd", "vhdl",  "erl", "hrl",    "ex",   "exs",
        "hs",    "lhs",  "ml",  "mli",   "clj", "cljs",   "cljc", "lisp",
        "lsp",   "scm",  "ss",  "asm",   "s",   "asi",    "for",  "f",
        "fpp",   "f90",  "f95", "f03",   "r",   "jl",     "tcl",  "awk",
        "sed",   "vim",  "el",  "cmake", "mk",  "gradle", "wat",  "ll",
        NULL};
    if (name_in_list(name, code_names) || ext_in_list(name, code_exts))
      return "$code";
  }
  if (ext_in_list(name, wav_exts))
    return "$wav";
  if (ext_in_list(name, bmp_exts))
    return "$bmp";
  if (ext_in_list(name, obj_exts))
    return "$obj";
  if (name_in_list(name, text_names) || ext_in_list(name, text_exts))
    return "$text";
  if (ext_in_list(name, comp_exts)) {
    // Under -nobitexact, .pak containers may hold uncompressed/mixed game
    // assets rather than ZIP streams; let content sampling decide whether a
    // .pak is truly $compressed or compressible default data.
    if (g_opt_nobitexact) {
      static const char *ambig_pak[] = {"pak", NULL};
      if (ext_in_list(name, ambig_pak))
        return "";
    }
    return "$compressed";
  }
  if (ext_in_list(name, exe_exts))
    return "$exe";
  if (ext_in_list(name, iso_exts))
    return "$iso";
  if (ext_in_list(name, precomp_exts)) {
    if (g_opt_nobitexact) {
      static const char *pdf_swf_exts[] = {"pdf", "swf", NULL};
      return ext_in_list(name, pdf_swf_exts) ? "$precomp" : "$compressed";
    }
    return "$precomp";
  }

  if (g_opt_nobitexact) {
    static const char *extra_text_names[] = {"cmakelists.txt", NULL};
    static const char *dna_exts[] = {"fa",  "fna", "fasta", "fastq", "fq",
                                     "sam", "vcf", "gff",   "gtf",   NULL};
    static const char *extra_text_exts[] = {
        "po",      "pot", "dic",  "json", "yaml", "yml",      "toml",  "proto",
        "graphql", "rs",  "go",   "ts",   "tsx",  "swift",    "kt",    "kts",
        "dart",    "zig", "nim",  "v",    "md",   "markdown", "rst",   "tsv",
        "nfo",     "bib", "sty",  "xslt", "diff", "patch",    "srt",   "vtt",
        "ass",     "ssa", "eml",  "mbox", "pyi",  "fsx",      "jsx",   "phtml",
        "jl",      "clj", "cljs", "cljc", "lisp", "lsp",      "ss",    "f95",
        "f03",     "dpr", "sv",   "vh",   "vhd",  "vhdl",     "cmake", "mk",
        "gradle",  "wat", "ll",   "tscn", "tres", "pem",      "crt",   "csr",
        NULL};
    static const char *extra_exe_exts[] = {"efi", "cpl", NULL};
    static const char *extra_comp_exts[] = {
        "jpg",    "jpeg",     "webp",   "avif",  "heic",  "heif", "jxl",
        "jp2",    "j2k",      "jpf",    "jpx",   "hif",   "jng",  "mng",
        "apng",   "opus",     "flac",   "alac",  "webm",  "m4a",  "mp2",
        "ac3",    "eac3",     "dts",    "spx",   "wma",   "amr",  "oga",
        "wv",     "ape",      "tak",    "ofr",   "ofs",   "shn",  "mka",
        "mks",    "f4v",      "m4s",    "m4p",   "m2v",   "h264", "264",
        "avc",    "h265",     "265",    "hevc",  "av1",   "obu",  "vp8",
        "vp9",    "woff",     "woff2",  "bam",   "cram",  "zst",  "zstandard",
        "zstd",   "tzst",     "xz",     "txz",   "lzma",  "tlz",  "br",
        "lz4",    "snappy",   "lz",     "lzo",   "rz",    "lrz",  "sz",
        "gzip",   "zipx",     "egg",    "alz",   "ace",   "xar",  "zpaq",
        "paq8px", "uha",      "apk",    "aab",   "ipa",   "appx", "whl",
        "deb",    "rpm",      "dmg",    "wim",   "nupkg", "crx",  "xpi",
        "kra",    "ora",      "usdz",   "laz",   "vma",   "cso",  "zso",
        "chd",    "squashfs", "cramfs", "erofs", "kdbx",  "age",  "gpg",
        "pgp",    "par2",     NULL};
    static const char *data_exts[] = {"pyc",   "pyo", "mo", "gmo",
                                      "class", "dex", NULL};

    if (ext_in_list(name, dna_exts))
      return "$dna";
    if (name_in_list(name, extra_text_names) ||
        ext_in_list(name, extra_text_exts))
      return "$text";
    if (ext_in_list(name, extra_comp_exts))
      return "$compressed";
    if (ext_in_list(name, extra_exe_exts))
      return "$exe";
    if (ext_in_list(name, data_exts))
      return "$obj";
  }

  return "";
}

static bool read_file_chunk(FILE *fp, uint64 pos, uint64 want,
                            std::vector<char> &buf, size_t &got) {
  if (fseeko(fp, (off_t)pos, SEEK_SET) != 0)
    return false;
  if (buf.size() < (size_t)want + 16)
    buf.resize((size_t)want + 16, 0);
  got = fread(&buf[0], 1, (size_t)want, fp);
  if (got > 0 && buf.size() >= got + 16)
    memset(&buf[got], 0, 16);
  return got > 0;
}

static bool detect_file_mm(FILE *fp, uint64 filesize, int detect_level) {
  std::vector<char> buf;
  size_t got = 0;
  uint64 hdr = filesize < 1024ull ? filesize : 1024ull;
  if (hdr > 0 && read_file_chunk(fp, 0, hdr, buf, got) &&
      detect_mm_header(detect_level, &buf[0], (int)got))
    return true;
  int bytes = detect_mm_bytes(
      detect_level, (int)(filesize > 0x7fffffff ? 0x7fffffff : filesize));
  if (bytes <= 0 || filesize == 0)
    return false;
  uint64 pos = ((filesize - (uint64)bytes) / 2);
  if (!read_file_chunk(fp, pos, (uint64)bytes, buf, got))
    return false;
  return detect_mm(detect_level, &buf[0], (int)got) != 0;
}

static int detect_x86_exec_magic(const BYTE *b, size_t n) {
  // +1: PE or ELF targeting x86/x86_64; -1: non-x86 PE/ELF or Mach-O; 0: other
  if (n >= 20 && b[0] == 0x7f && b[1] == 'E' && b[2] == 'L' && b[3] == 'F') {
    if (b[5] != 1 && b[5] != 2)
      return 0;
    uint16_t mach = (b[5] == 2) ? (uint16_t)(((uint16_t)b[18] << 8) | b[19])
                                : (uint16_t)(b[18] | ((uint16_t)b[19] << 8));
    return (mach == 3 || mach == 62) ? 1 : -1;
  }
  if (n >= 64 && b[0] == 'M' && b[1] == 'Z') {
    uint32_t pe_off = (uint32_t)b[0x3C] | ((uint32_t)b[0x3D] << 8) |
                      ((uint32_t)b[0x3E] << 16) | ((uint32_t)b[0x3F] << 24);
    if (pe_off <= n - 6 && b[pe_off] == 'P' && b[pe_off + 1] == 'E' &&
        b[pe_off + 2] == 0 && b[pe_off + 3] == 0) {
      uint16_t mach =
          (uint16_t)(b[pe_off + 4] | ((uint16_t)b[pe_off + 5] << 8));
      return (mach == 0x014c || mach == 0x8664) ? 1 : -1;
    }
  }
  if (n >= 4 &&
      ((b[0] == 0xfe && b[1] == 0xed && b[2] == 0xfa &&
        (b[3] == 0xce || b[3] == 0xcf)) ||
       ((b[0] == 0xce || b[0] == 0xcf) && b[1] == 0xfa && b[2] == 0xed &&
        b[3] == 0xfe) ||
       (b[0] == 0xca && b[1] == 0xfe && b[2] == 0xba && b[3] == 0xbe))) {
    return -1;
  }
  return 0;
}

static bool is_preserved_default_type(const std::string &t,
                                      bool nbx_hi = false) {
  if (t == "$wav" || t == "$bmp" || t == "$obj")
    return true;
  if (!g_opt_nobitexact)
    return false;
  if (nbx_hi && t == "$compressed_img")
    return true;
  return t == "$dna" || t == "$compressed" || t == "$text" || t == "$code" ||
         t == "$precomp" || t == "$exe";
}

static std::string
choose_detected_type(const std::vector<std::string> &dataTypes,
                     const std::string &defaultType, bool nbx_hi = false) {
  int total = (int)dataTypes.size();
  int n_nondef = 0;
  std::string x;
  bool x_same = true;
  for (int i = 0; i < total; i++) {
    if (dataTypes[i] == "default")
      continue;
    if (n_nondef == 0)
      x = dataTypes[i];
    else if (dataTypes[i] != x)
      x_same = false;
    n_nondef++;
  }
  std::string best = "default";
  if (n_nondef > 0 && x_same &&
      (n_nondef == total || (total >= aCHUNKS && n_nondef == total - 1) ||
       n_nondef * 12 >= total * 11))
    best = x;
  if (best == "default")
    return is_preserved_default_type(defaultType, nbx_hi)
               ? defaultType
               : std::string("default");
  return best;
}

static uint64 compute_content_sig(const BYTE *b, size_t n, bool is_dna) {
  if (!b || n == 0)
    return 0;
  size_t len = n < 16384 ? n : 16384;
  if (is_dna) {
    size_t gc = 0, at = 0;
    for (size_t i = 0; i < len; i++) {
      BYTE c = b[i];
      if (c == 'G' || c == 'C' || c == 'g' || c == 'c')
        gc++;
      else if (c == 'A' || c == 'T' || c == 'a' || c == 't')
        at++;
    }
    size_t tot = gc + at;
    uint64 gc_pct = tot ? (uint64)((gc * 100ull) / tot) : 50ull;
    return gc_pct / 4ull; // 4% GC bins for homogeneous DNA grouping
  }
  uint32 cnt[256] = {0};
  size_t b0 = 0, b1 = 0, b3 = 0;
  for (size_t i = 0; i < len; i++) {
    BYTE ch = b[i];
    cnt[ch]++;
    if (ch == 9 || ch == 10 || ch == 13 || ch == 32 || (ch >= '0' && ch <= '9'))
      b1++;
    else if (ch < 32 || ch == 127)
      b0++;
    else if (ch >= 128)
      b3++;
  }
  double h0 = 0.0;
  double inv = 1.0 / (double)len;
  for (int i = 0; i < 256; i++) {
    if (cnt[i]) {
      double p = (double)cnt[i] * inv;
      h0 -= p * (log(p) / log(2.0));
    }
  }
  uint64 sclass = (b0 == 0) ? 0ull : ((b0 * 20ull < len) ? 1ull : 2ull);
  uint64 h0_q = (uint64)(h0 * 2.0);
  if (h0_q > 15)
    h0_q = 15;
  uint64 q0 = (uint64)(b0 * 8ull / len);
  if (q0 > 7)
    q0 = 7;
  uint64 q1 = (uint64)(b1 * 8ull / len);
  if (q1 > 7)
    q1 = 7;
  uint64 q3 = (uint64)(b3 * 8ull / len);
  if (q3 > 7)
    q3 = 7;
  uint64 morton = 0;
  for (int bit = 2; bit >= 0; bit--) {
    morton = (morton << 3) | (((q0 >> bit) & 1ull) << 2) |
             (((q1 >> bit) & 1ull) << 1) | ((q3 >> bit) & 1ull);
  }
  return (sclass << 13) | (h0_q << 9) | morton;
}

static inline uint64 simhash_mix64(uint64 x) {
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

static inline int simhash_popcount64(uint64 x) {
  x -= (x >> 1) & 0x5555555555555555ULL;
  x = (x & 0x3333333333333333ULL) + ((x >> 2) & 0x3333333333333333ULL);
  x = (x + (x >> 4)) & 0x0f0f0f0f0f0f0f0fULL;
  return (int)((x * 0x0101010101010101ULL) >> 56);
}

static bool compute_simhash64(const BYTE *b, size_t n, uint64 &out_hash) {
  out_hash = 0;
  if (!b || n < 512)
    return false;
  size_t start_off =
      (n >= 2048u) ? 512u : 0u; // Skip shared PE/ELF/HTML header boilerplates
  size_t len = n < 32768u ? n : 32768u;
  size_t step = ((len - start_off) <= 8192u) ? 1u : 2u;
  unsigned char seen[1024];
  memset(seen, 0, sizeof(seen));
  int32 v[64];
  memset(v, 0, sizeof(v));
  size_t unique_cnt = 0;
  for (size_t i = start_off; i + 4 <= len; i += step) {
    BYTE b0 = b[i], b1 = b[i + 1], b2 = b[i + 2], b3 = b[i + 3];
    if (b0 == b1 && b1 == b2 && b2 == b3)
      continue; // Ignore zero/padding/space fills
    uint64 w = (uint64)b0 | ((uint64)b1 << 8) | ((uint64)b2 << 16) |
               ((uint64)b3 << 24);
    uint64 h = simhash_mix64(w);
    uint32 slot = (uint32)(h & 1023u);
    if (seen[slot] >= 3)
      continue; // Cap boilerplate dominance
    int wt = (seen[slot] == 0) ? 2 : 1;
    if (seen[slot] == 0)
      unique_cnt++;
    seen[slot]++;
    uint64 tmp = h;
    for (int bit = 0; bit < 64; bit++, tmp >>= 1) {
      v[bit] += (tmp & 1ULL) ? wt : -wt;
    }
  }
  if (unique_cnt < 32u)
    return false;
  uint64 res = 0;
  for (int bit = 0; bit < 64; bit++) {
    if (v[bit] > 0)
      res |= (1ULL << bit);
  }
  out_hash = res;
  return true;
}

static size_t nbx_base64_cover(const BYTE *p, size_t n) {
  size_t cover = 0, start = 0;
  unsigned flags = 0;
  for (size_t i = 0; i <= n; i++) {
    unsigned f = 0;
    if (i < n) {
      unsigned char c = p[i];
      if (c >= 'a' && c <= 'f')
        f = 1;
      else if (c >= 'g' && c <= 'z')
        f = 1 | 8;
      else if (c >= 'A' && c <= 'F')
        f = 2;
      else if (c >= 'G' && c <= 'Z')
        f = 2 | 8;
      else if (c >= '0' && c <= '9')
        f = 4;
      else if (c == '+' || c == '/')
        f = 8;
    }
    if (f) {
      flags |= f;
    } else {
      if (i - start >= 40 && flags == 15)
        cover += (i - start);
      start = i + 1;
      flags = 0;
    }
  }
  return cover;
}

static std::string detect_file_datatype(FileRec &f, int detect_level,
                                        bool nbx_hi = false,
                                        bool allow_nbx_extra = false) {
  f.content_sig = 0;
  f.has_sig = false;
  f.simhash = 0;
  f.has_simhash = false;
  if (f.isdir || f.is_symlink || f.size == 0 || f.path.empty())
    return "default";
  std::string defaultType = group_type_from_name(f.name, nbx_hi);
  if (detect_level <= 1) {
    if (defaultType == "$wav" || defaultType == "$bmp" ||
        defaultType == "$obj" || defaultType == "$text" ||
        defaultType == "$compressed" || defaultType == "$exe" ||
        defaultType == "$iso" || defaultType == "$precomp" ||
        (g_opt_nobitexact && (defaultType == "$dna" ||
                              (nbx_hi && defaultType == "$compressed_img"))))
      return defaultType;
    return "default";
  }
  // Under -nobitexact, $compressed/$precomp (and $compressed_img in -m6..-m9)
  // bypass disk sampling; $dna reads 8 KB for GC% sort key.
  if (g_opt_nobitexact && (defaultType == "$compressed" ||
                           (nbx_hi && defaultType == "$compressed_img") ||
                           defaultType == "$precomp"))
    return defaultType;
  if (g_opt_nobitexact && defaultType == "$dna") {
    FILE *dfp = fopen(f.path.c_str(), "rb");
    if (dfp) {
      BYTE hbuf[8192];
      size_t got = fread(hbuf, 1, sizeof(hbuf), dfp);
      fclose(dfp);
      if (got > 0) {
        f.content_sig = compute_content_sig(hbuf, got, true);
        f.has_sig = true;
      }
    }
    return defaultType;
  }

  FILE *fp = fopen(f.path.c_str(), "rb");
  if (!fp)
    return is_preserved_default_type(defaultType, nbx_hi)
               ? defaultType
               : std::string("default");
  if ((defaultType == "$wav" || defaultType == "$bmp") &&
      detect_file_mm(fp, f.size, detect_level)) {
    fclose(fp);
    return defaultType;
  }
  uint64 filesize = f.size;
  uint64 chunks = filesize / aCHUNK_SIZE + 1;
  int n;
  if ((int)chunks < aCHUNKS)
    n = (int)chunks;
  else
    n = (int)(sqrt((double)aCHUNKS * (double)chunks) + 0.5);
  if (n < 1)
    n = 1;
  uint64 blocksize = aCHUNK_SIZE;
  if (filesize / (uint64)n < blocksize)
    blocksize = filesize / (uint64)n;
  if (blocksize == 0)
    blocksize = filesize < aCHUNK_SIZE ? filesize : aCHUNK_SIZE;
  uint64 step = 0;
  if ((uint64)n * blocksize < filesize)
    step = (filesize - (uint64)n * blocksize) / (uint64)n;
  std::vector<char> buf((size_t)blocksize);
  std::vector<std::string> dataTypes;
  int exec_magic = 0;
  size_t b64_bytes = 0, b64_total = 0;
  int nbx_sampled = 0;
  int nbx_incomp_votes = 0;
  uint32_t mm_keys[5] = {0, 0, 0, 0, 0};
  int mm_counts[5] = {0, 0, 0, 0, 0};
  int mm_unique = 0;
  // Pick up to 5 evenly spaced chunk indices already read by this loop (0 extra I/O).
  int nbx_picks[5];
  int nbx_npicks = 0;
  if (allow_nbx_extra && n > 0) {
    if (n <= 5) {
      for (int k = 0; k < n; k++)
        nbx_picks[nbx_npicks++] = k;
    } else {
      nbx_picks[0] = 0;
      nbx_picks[1] = n / 4;
      nbx_picks[2] = n / 2;
      nbx_picks[3] = (3 * n) / 4;
      nbx_picks[4] = n - 1;
      nbx_npicks = 5;
    }
  }
  int nbx_pick_cursor = 0;

  for (int i = 0; i < n; i++) {
    uint64 pos = (uint64)i * (blocksize + step);
    size_t got = 0;
    if (!read_file_chunk(fp, pos, blocksize, buf, got))
      break;
    if (i == 0 && g_opt_nobitexact) {
      if (detect_level > 3) {
        f.content_sig = compute_content_sig((const BYTE *)&buf[0], got, false);
        f.has_sig = true;
        f.has_simhash =
            compute_simhash64((const BYTE *)&buf[0], got, f.simhash);
      }
      exec_magic = detect_x86_exec_magic((const BYTE *)&buf[0], got);
      if (defaultType == "$exe" && exec_magic == -1)
        defaultType.clear();
    }
    if (nbx_pick_cursor < nbx_npicks && i == nbx_picks[nbx_pick_cursor]) {
      nbx_pick_cursor++;
      if (exec_magic == 0 && got >= 4096 &&
          (defaultType.empty() || defaultType == "$iso")) {
        NbxFeat feat;
        nbx_analyze((const unsigned char *)&buf[0],
                    got > 32768u ? 32768u : got, &feat);
        nbx_sampled++;
        if (feat.incomp)
          nbx_incomp_votes++;
        if (feat.mm_word > 0) {
          uint32_t key = ((uint32_t)(feat.mm_chan & 0xFF) << 16) |
                         ((uint32_t)(feat.mm_word & 0xFF) << 8) |
                         (uint32_t)(feat.mm_float ? 1u : 0u);
          int found = -1;
          for (int m = 0; m < mm_unique; m++) {
            if (mm_keys[m] == key) {
              found = m;
              break;
            }
          }
          if (found >= 0) {
            mm_counts[found]++;
          } else if (mm_unique < 5) {
            mm_keys[mm_unique] = key;
            mm_counts[mm_unique] = 1;
            mm_unique++;
          }
        }
      }
    }
    char typ[64];
    detect_datatype_utf8((BYTE *)&buf[0], (int)got, typ,
                         g_opt_nobitexact ? 1 : 0);
    if (g_opt_nobitexact && detect_level >= 4 && strequ(typ, "$text")) {
      b64_bytes += nbx_base64_cover((const BYTE *)&buf[0], got);
      b64_total += got;
    }
    dataTypes.push_back(typ);
  }
  fclose(fp);
  if (dataTypes.empty())
    return is_preserved_default_type(defaultType, nbx_hi)
               ? defaultType
               : std::string("default");
  std::string res = choose_detected_type(dataTypes, defaultType, nbx_hi);
  if (g_opt_nobitexact && detect_level >= 4 && res == "$text" &&
      b64_total > 0 && b64_bytes * 1024 >= b64_total * 32) {
    return "default";
  }
  if (g_opt_nobitexact && exec_magic == 1 && res == "default" &&
      (defaultType.empty() || defaultType == "$iso"))
    return "$exe";
  if (allow_nbx_extra && exec_magic == 0 && nbx_sampled > 0 &&
      (res == "default" || res.empty())) {
    int best_mm = -1;
    for (int m = 0; m < mm_unique; m++) {
      if (best_mm < 0 || mm_counts[m] > mm_counts[best_mm])
        best_mm = m;
    }
    if (best_mm >= 0 && mm_counts[best_mm] >= (nbx_sampled / 2) + 1) {
      int ch = (int)((mm_keys[best_mm] >> 16) & 0xFF);
      int wd = (int)((mm_keys[best_mm] >> 8) & 0xFF);
      int fl = (int)(mm_keys[best_mm] & 1u);
      char tbuf[32];
      snprintf(tbuf, sizeof(tbuf), fl ? "$mm:%d*%df" : "$mm:%d*%d", ch, wd);
      return std::string(tbuf);
    }
    if (nbx_incomp_votes * 4 >= nbx_sampled * 3)
      return "$incomp";
  }
  return res;
}

/* PERF: content-based type detection (detect_level >= 2) reads and analyzes up
 * to ~sqrt(5*N) 64 KB chunks of every file before compression can start, on the
 * critical path of every auto profile. Files are independent and
 * detect_file_datatype() only uses local state (its own FILE* and buffers;
 * detect_datatype / detect_mm allocate their tables per call), so the files are
 * distributed over the -mt threads. Every file gets exactly the same type as
 * with the sequential loop (each result depends only on that file's contents),
 * so the archive is unchanged. */
struct DetectTypesCtx {
  std::vector<FileRec> *files;
  int detect_level;
  bool nbx_hi;
  bool allow_nbx_extra;
  volatile long next;
};

static ARC_THREAD_CALL detect_types_worker(void *arg) {
  DetectTypesCtx *ctx = (DetectTypesCtx *)arg;
  std::vector<FileRec> &files = *ctx->files;
  for (;;) {
    long i = __sync_fetch_and_add(&ctx->next, 1);
    if (i >= (long)files.size())
      break;
    if (files[i].datatype.empty())
      files[i].datatype = detect_file_datatype(
          files[i], ctx->detect_level, ctx->nbx_hi, ctx->allow_nbx_extra);
  }
  return ARC_THREAD_RET_VAL;
}

static void detect_file_types(std::vector<FileRec> &files, int detect_level,
                              bool nbx_hi = false,
                              bool allow_nbx_extra = false) {
  int threads = GetCompressionThreads();
  size_t pending = 0;
  for (size_t i = 0; i < files.size(); i++)
    if (files[i].datatype.empty() && !files[i].isdir && files[i].size > 0)
      pending++;
  if (detect_level > 1 && threads > 1 && pending > 1) {
    DetectTypesCtx ctx;
    ctx.files = &files;
    ctx.detect_level = detect_level;
    ctx.nbx_hi = nbx_hi;
    ctx.allow_nbx_extra = allow_nbx_extra;
    ctx.next = 0;
    int nw = (int)std::min((size_t)threads, pending);
    std::vector<ArcThread> workers;
    for (int w = 1; w < nw; w++)
      workers.push_back(
          arc_spawn_thread((ArcThreadFunc)detect_types_worker, &ctx));
    detect_types_worker(&ctx);
    for (size_t w = 0; w < workers.size(); w++)
      arc_wait_thread(workers[w]);
    return;
  }
  for (size_t i = 0; i < files.size(); i++) {
    if (files[i].datatype.empty())
      files[i].datatype =
          detect_file_datatype(files[i], detect_level, nbx_hi, allow_nbx_extra);
  }
}

static std::string file_ext_lc(const std::string &name) {
  const char *dot = strrchr(name.c_str(), '.');
  if (!dot || dot == name.c_str())
    return "";
  std::string e = dot + 1;
  for (size_t i = 0; i < e.size(); i++)
    e[i] = (char)tolower((unsigned char)e[i]);
  return e;
}

static std::string file_stem_lc(const std::string &name) {
  const char *dot = strrchr(name.c_str(), '.');
  std::string stem = dot ? name.substr(0, dot - name.c_str()) : name;
  for (size_t i = 0; i < stem.size(); i++)
    stem[i] = (char)tolower((unsigned char)stem[i]);
  return stem;
}

static bool ext_match(const std::string &e, const char *const *exts) {
  for (int i = 0; exts[i]; i++)
    if (e == exts[i])
      return true;
  return false;
}

static int get_extension_cluster(const std::string &e) {
  if (e.empty())
    return 55;

  static const char *const c_cpp[] = {"h",   "hpp", "hxx", "hh",  "inl",
                                      "inc", "c",   "cpp", "cc",  "cxx",
                                      "m",   "mm",  "idl", "ipp", NULL};
  static const char *const scripts[] = {
      "js",    "mjs",   "cjs", "ts",   "jsx",  "tsx",  "html", "htm",
      "shtml", "xhtml", "css", "scss", "sass", "less", "php",  "py",
      "pyw",   "rb",    "rbw", "pl",   "pm",   "prl",  "lua",  "sh",
      "bash",  "zsh",   "ksh", "csh",  "bat",  "cmd",  "ps1",  NULL};
  static const char *const compiled_src[] = {
      "rs",  "go",  "java", "kt",  "kts", "cs",  "fs",  "swift", "scala", "pas",
      "pp",  "d",   "nim",  "zig", "v",   "erl", "hrl", "ex",    "exs",   "hs",
      "lhs", "asm", "s",    "asi", "for", "f",   "f90", NULL};
  static const char *const data_cfg[] = {
      "json", "xml", "yaml", "yml",  "toml",       "csv", "tsv",
      "sql",  "ini", "cfg",  "conf", "properties", "reg", "env",
      "inf",  "xsd", "xsl",  "dtd",  NULL};
  static const char *const docs[] = {
      "txt", "md",  "markdown", "rst", "tex",  "log",  "asc",  "man",
      "po",  "pot", "dic",      "nfo", "diz",  "doc",  "docx", "rtf",
      "odt", "pdf", "ps",       "eps", "texi", "info", NULL};
  static const char *const binaries[] = {
      "exe", "dll", "so",  "dylib", "sys",  "drv",   "ocx", "com", "scr", "elf",
      "bin", "o",   "obj", "a",     "lib",  "class", "dex", "386", "vxd", "dcu",
      "pyc", "pyo", "mo",  "gmo",   "wasm", "efi",   "cpl", "ko",  NULL};
  static const char *const multimedia[] = {
      "bmp",  "dib", "raw",  "pbm", "pgm",  "ppm", "tga", "pcx", "tif",
      "tiff", "wav", "wave", "aif", "aiff", "au",  "pcm", NULL};
  static const char *const scientific[] = {
      "fa",   "fasta", "fna", "fastq", "fq",  "sam", "bam",
      "cram", "vcf",   "gff", "gtf",   "bed", "pdb", NULL};
  static const char *const archives[] = {
      "zip", "gz",  "bz2", "xz",  "txz", "lzma", "tlz",  "zst",    "tzst",
      "7z",  "rar", "arc", "tar", "tgz", "tbz2", "zpaq", "paq8px", "uha",
      "cab", "iso", "jar", "apk", "deb", "rpm",  "dmg",  NULL};
  static const char *const compressed_media[] = {
      "jpg",  "jpeg", "png", "gif",  "webp", "avif", "heic",
      "heif", "mp3",  "ogg", "flac", "aac",  "m4a",  "opus",
      "webm", "mp4",  "mkv", "avi",  "mov",  "wmv",  NULL};

  if (ext_match(e, c_cpp))
    return 10;
  if (ext_match(e, scripts))
    return 20;
  if (ext_match(e, compiled_src))
    return 30;
  if (ext_match(e, data_cfg))
    return 40;
  if (ext_match(e, docs))
    return 50;
  if (ext_match(e, binaries))
    return 60;
  if (ext_match(e, multimedia))
    return 70;
  if (ext_match(e, scientific))
    return 80;
  if (ext_match(e, archives))
    return 90;
  if (ext_match(e, compressed_media))
    return 95;
  return 100;
}

static uint64 smart_sort_sig_key(const FileRec &f, int cluster) {
  if (cluster == 10 || cluster == 70)
    return 0; // Preserve dir-first locality for C/C++ and multimedia
  if (f.datatype == "$dna")
    return f.has_sig ? f.content_sig : 0;
  bool binary_or_unknown = (cluster == 55 || cluster == 60 || cluster >= 95);
  if (binary_or_unknown && f.datatype != "$text" && f.datatype != "$code" &&
      f.datatype != "$compressed" && f.datatype != "$precomp" &&
      f.datatype != "$exe") {
    uint64 lg = (f.size >= 64ull * 1048576ull) ? 1ull : 0ull;
    uint64 sig = f.has_sig ? f.content_sig : 0ull;
    return (lg << 20) | sig;
  }
  return 0;
}

static bool file_sort_smart(const FileRec &a, const FileRec &b) {
  if (a.isdir != b.isdir)
    return a.isdir > b.isdir;
  if (a.is_symlink != b.is_symlink)
    return a.is_symlink > b.is_symlink;

  std::string ea = file_ext_lc(a.name);
  std::string eb = file_ext_lc(b.name);
  int ca = get_extension_cluster(ea);
  int cb = get_extension_cluster(eb);
  if (ca != cb)
    return ca < cb;

  bool dir_first = (ca == 10 || ca == 70);
  if (!dir_first) {
    if (ea != eb)
      return ea < eb;
    uint64 ska = smart_sort_sig_key(a, ca);
    uint64 skb = smart_sort_sig_key(b, cb);
    if (ska != skb)
      return ska < skb;
  }

  if (a.dir != b.dir)
    return a.dir < b.dir;

  std::string sa = file_stem_lc(a.name);
  std::string sb = file_stem_lc(b.name);
  if (sa != sb)
    return sa < sb;

  if (ea != eb)
    return ea < eb;
  if (a.name != b.name)
    return a.name < b.name;
  return a.size < b.size;
}

static void cluster_simhash_group(std::vector<FileRec> &grp) {
  if (grp.size() < 4)
    return;
  uint64 grp_bytes = 0;
  for (size_t i = 0; i < grp.size(); i++)
    grp_bytes += grp[i].size;
  if (grp_bytes < 240ull * mb)
    return;

  // Bounded O(N) LSH similarity reordering within huge (>= 240 MB) contiguous
  // (cluster, ext, datatype) runs. Preserves local (dir, stem) order; only
  // pulls distant (>= 240 MB, near REP window limit) near-identical files
  // together.
  const int NBANDS = 8;
  const int BBUCKETS = 4096;
  const int BAND_SHIFTS[NBANDS] = {0, 12, 24, 36, 48, 6, 18, 42};
  const int SIMHASH_MAX_DIST = 6;
  const int MAX_BUCKET_SCAN = 32;
  const uint64 MIN_FILE_SZ = 16384ull;
  const uint64 MIN_SPAN_BYTES = 240ull * mb;

  std::vector<int> band_head;
  std::vector<int> band_next;
  std::vector<uint64> cum_off;
  std::vector<unsigned char> visited;
  std::vector<FileRec> out;
  out.reserve(grp.size());

  size_t n = grp.size();
  size_t pos = 0;
  while (pos < n) {
    if (grp[pos].isdir || grp[pos].is_symlink || grp[pos].size == 0) {
      out.push_back(grp[pos++]);
      continue;
    }
    std::string e0 = file_ext_lc(grp[pos].name);
    int c0 = get_extension_cluster(e0);
    const std::string &dt0 = grp[pos].datatype;
    size_t end = pos + 1;
    uint64 run_bytes = grp[pos].size;
    size_t sig_count =
        (grp[pos].has_simhash && grp[pos].size >= MIN_FILE_SZ) ? 1 : 0;
    while (end < n && !grp[end].isdir && !grp[end].is_symlink &&
           grp[end].size > 0 && grp[end].datatype == dt0) {
      std::string ek = file_ext_lc(grp[end].name);
      if (get_extension_cluster(ek) != c0 || ek != e0)
        break;
      run_bytes += grp[end].size;
      if (grp[end].has_simhash && grp[end].size >= MIN_FILE_SZ)
        sig_count++;
      end++;
    }

    size_t m = end - pos;
    bool eligible =
        (c0 != 10 && c0 != 70 && c0 != 90 && c0 != 95 && dt0 != "$compressed" &&
         dt0 != "$precomp" && dt0 != "$dna" && m >= 4 && sig_count >= 2 &&
         run_bytes >= 240ull * mb);
    if (!eligible) {
      for (size_t k = pos; k < end; k++)
        out.push_back(grp[k]);
      pos = end;
      continue;
    }

    band_head.assign((size_t)NBANDS * (size_t)BBUCKETS, -1);
    band_next.assign((size_t)NBANDS * m, -1);
    cum_off.resize(m);
    visited.assign(m, 0);

    uint64 acc = 0;
    for (size_t idx = 0; idx < m; idx++) {
      cum_off[idx] = acc;
      acc += grp[pos + idx].size;
    }

    // Insert backwards so heads reflect original (dir, stem) order
    for (size_t ri = m; ri > 0; ri--) {
      size_t idx = ri - 1;
      const FileRec &f = grp[pos + idx];
      if (!f.has_simhash || f.size < MIN_FILE_SZ)
        continue;
      uint64 h = f.simhash;
      for (int b = 0; b < NBANDS; b++) {
        uint32 key = (uint32)((h >> BAND_SHIFTS[b]) & 0xFFFull);
        int &hd = band_head[(size_t)b * (size_t)BBUCKETS + key];
        band_next[(size_t)b * m + idx] = hd;
        hd = (int)idx;
      }
    }

    for (size_t start = 0; start < m; start++) {
      if (visited[start])
        continue;
      int curr = (int)start;
      while (curr >= 0) {
        visited[curr] = 1;
        out.push_back(grp[pos + (size_t)curr]);
        const FileRec &cf = grp[pos + (size_t)curr];
        if (!cf.has_simhash || cf.size < MIN_FILE_SZ)
          break;

        uint64 ch = cf.simhash;
        uint64 co = cum_off[curr];
        uint64 csz = cf.size;
        int best = -1;
        int best_dist = SIMHASH_MAX_DIST + 1;
        for (int b = 0; b < NBANDS; b++) {
          uint32 key = (uint32)((ch >> BAND_SHIFTS[b]) & 0xFFFull);
          size_t b_off = (size_t)b * (size_t)BBUCKETS + key;
          int prev_p = -1;
          int p = band_head[b_off];
          int scanned = 0;
          while (p >= 0 && scanned < MAX_BUCKET_SCAN) {
            int nxt = band_next[(size_t)b * m + (size_t)p];
            if (visited[p]) {
              if (prev_p < 0)
                band_head[b_off] = nxt;
              else
                band_next[(size_t)b * m + (size_t)prev_p] = nxt;
              p = nxt;
              continue;
            }
            scanned++;
            const FileRec &pf = grp[pos + (size_t)p];
            uint64 po = cum_off[p];
            uint64 span = (po > co) ? (po - co) : (co - po);
            uint64 psz = pf.size;
            if (span >= MIN_SPAN_BYTES && psz * 4ull >= csz * 3ull &&
                csz * 4ull >= psz * 3ull) {
              int d = simhash_popcount64(ch ^ pf.simhash);
              if (d < best_dist || (d == best_dist && p < best)) {
                best_dist = d;
                best = p;
              }
              if (d == 0)
                break;
            }
            prev_p = p;
            p = nxt;
          }
        }
        curr = best;
      }
    }
    pos = end;
  }
  grp.swap(out);
}

static int bitexact_icmp(const std::string &a, const std::string &b) {
  size_t na = a.size(), nb = b.size(), n = (na < nb) ? na : nb;
  for (size_t i = 0; i < n; i++) {
    unsigned char la = (unsigned char)tolower((unsigned char)a[i]);
    unsigned char lb = (unsigned char)tolower((unsigned char)b[i]);
    if (la != lb)
      return (la < lb) ? -1 : 1;
  }
  if (na != nb)
    return (na < nb) ? -1 : 1;
  for (size_t i = 0; i < n; i++) {
    if ((unsigned char)a[i] != (unsigned char)b[i])
      return ((unsigned char)a[i] < (unsigned char)b[i]) ? -1 : 1;
  }
  return 0;
}

enum { NBX_GRP_NONE = 0, NBX_GRP_CCPP = 1, NBX_GRP_MM = 2 };

static int nbx_hi_dir_group(const std::string &ext, int &out_grank) {
  static const char *const kCCppExts[] = {"h",   "hh",  "hpp", "hxx", "inl",
                                          "inc", "ipp", "c",   "cpp", "cxx",
                                          "cc",  "c++", NULL};
  static const char *const kMmExts[] = {"bmp",  "tif", "tiff", "tga", "wbm",
                                        "wbmp", "pgm", "pnm",  "ppm", NULL};
  if (ext_match(ext, kCCppExts)) {
    out_grank = 19;
    return NBX_GRP_CCPP;
  }
  if (ext_match(ext, kMmExts)) {
    out_grank = 130;
    return NBX_GRP_MM;
  }
  return NBX_GRP_NONE;
}

static int bitexact_group_rank(const FileRec &f, bool nbx_dir_groups = false) {
  std::string nlc = f.name;
  for (size_t i = 0; i < nlc.size(); i++)
    nlc[i] = (char)tolower((unsigned char)nlc[i]);
  static const char *const kSpecial0[] = {
      "file_id.diz", "descript.ion", "files.bbs", "read.me", "readme", NULL};
  for (int i = 0; kSpecial0[i]; i++) {
    if (nlc == kSpecial0[i])
      return 0;
  }
  if (nlc == "makefile")
    return 1;

  std::string ext = file_ext_lc(f.name);
  int grp_rank = 0;
  if (nbx_dir_groups && nbx_hi_dir_group(ext, grp_rank) != NBX_GRP_NONE)
    return grp_rank;

  // Built-in FreeArc 0.67 arc.groups rank order (unknown/$default sits at 100).
  static const struct {
    const char *ext;
    int rank;
  } kExtRanks[] = {
      {"txt", 2},    {"css", 3},    {"dtd", 4},    {"htm", 5},    {"html", 6},
      {"xml", 7},    {"xsl", 8},    {"yaml", 9},   {"pl", 10},    {"rb", 11},
      {"py", 12},    {"php", 13},   {"sh", 14},    {"bat", 15},   {"cmd", 16},
      {"vbs", 17},   {"pas", 18},   {"h", 19},     {"hpp", 20},   {"c", 21},
      {"cpp", 22},   {"cxx", 23},   {"cc", 24},    {"cs", 25},    {"java", 26},
      {"js", 27},    {"log", 28},   {"ini", 29},   {"cfg", 30},   {"tar", 31},
      {"sql", 32},   {"reg", 33},   {"tex", 34},   {"csv", 35},   {"rtf", 36},
      {"doc", 37},   {"inf", 101},  {"com", 102},  {"exe", 103},  {"dll", 104},
      {"so", 105},   {"ocx", 106},  {"vxd", 107},  {"drv", 108},  {"sys", 109},
      {"iso", 110},  {"bin", 111},  {"img", 112},  {"mds", 113},  {"mdf", 114},
      {"dcu", 120},  {"obj", 121},  {"o", 122},    {"a", 123},    {"lib", 124},
      {"bmp", 130},  {"tif", 131},  {"tiff", 132}, {"tga", 133},  {"wbm", 134},
      {"wbmp", 135}, {"pgm", 136},  {"pnm", 137},  {"ppm", 138},  {"wav", 140},
      {"wave", 141}, {"pcm", 142},  {"aif", 143},  {"aifc", 144}, {"aiff", 145},
      {"au", 146},   {"snd", 147},  {"xac", 148},  {"iff", 149},  {"voc", 150},
      {"paf", 151},  {"sd2", 152},  {"pdf", 160},  {"swf", 161},  {"zip", 162},
      {"png", 163},  {"gif", 164},  {"gz", 165},   {"docx", 166}, {"pak", 167},
      {"jpg", 168},  {"jpeg", 169}, {"mp3", 170},  {"ogg", 171},  {"aac", 172},
      {"avi", 173},  {"wmv", 174},  {"mov", 175},  {"mp4", 176},  {"mkv", 177},
      {"bz2", 178},  {"arc", 179},  {"cab", 180},  {"rar", 181},  {"7z", 182},
      {"djvu", 183}};
  for (size_t i = 0; i < sizeof(kExtRanks) / sizeof(kExtRanks[0]); i++) {
    if (ext == kExtRanks[i].ext)
      return kExtRanks[i].rank;
  }
  return 100;
}

template <typename T>
static void apply_index_order(std::vector<T> &vec,
                              const std::vector<size_t> &order) {
  std::vector<T> out;
  out.reserve(vec.size());
  for (size_t i = 0; i < order.size(); i++)
    out.push_back(std::move(vec[order[i]]));
  vec.swap(out);
}

static std::vector<size_t> make_identity_order(size_t n) {
  std::vector<size_t> order(n);
  for (size_t i = 0; i < n; i++)
    order[i] = i;
  return order;
}

struct FileRecIdxCmp {
  const std::vector<FileRec> *files;
  bool (*cmp)(const FileRec &, const FileRec &);
  FileRecIdxCmp(const std::vector<FileRec> *f,
                bool (*c)(const FileRec &, const FileRec &))
      : files(f), cmp(c) {}
  bool operator()(size_t a, size_t b) const { return cmp((*files)[a], (*files)[b]); }
};

struct BitexactSortItem {
  size_t file_idx;
  std::string ext;
  std::string stem;
  int grp_mode;
  int grank;
  uint64 c_tier;
  size_t orig_idx;
  size_t leader_rank;
};

static int bitexact_cmp_item_name(const std::vector<FileRec> &files,
                                  const BitexactSortItem &a,
                                  const BitexactSortItem &b) {
  if (a.grp_mode == NBX_GRP_CCPP && b.grp_mode == NBX_GRP_CCPP) {
    int cs = bitexact_icmp(a.stem, b.stem);
    if (cs != 0)
      return cs;
    int ce = bitexact_icmp(a.ext, b.ext);
    if (ce != 0)
      return ce;
  }
  return bitexact_icmp(files[a.file_idx].name, files[b.file_idx].name);
}

static bool bitexact_cmp_prefix_item(const std::vector<FileRec> &files,
                                     const BitexactSortItem &a,
                                     const BitexactSortItem &b,
                                     const std::string &keys) {
  const FileRec &fa = files[a.file_idx];
  const FileRec &fb = files[b.file_idx];
  for (size_t i = 0; i < keys.size(); i++) {
    char k = (char)tolower((unsigned char)keys[i]);
    if (k == 'g' && a.grank != b.grank)
      return a.grank < b.grank;
    if (k == 'e') {
      if (a.grp_mode != NBX_GRP_NONE && a.grp_mode == b.grp_mode)
        continue;
      int c = bitexact_icmp(a.ext, b.ext);
      if (c != 0)
        return c < 0;
    } else if (k == 'c' && a.c_tier != b.c_tier) {
      return a.c_tier < b.c_tier;
    } else if (k == 's' && fa.size != fb.size) {
      return fa.size < fb.size;
    } else if (k == 'p') {
      int c = bitexact_icmp(fa.dir, fb.dir);
      if (c != 0)
        return c < 0;
    } else if (k == 'n') {
      int c = bitexact_cmp_item_name(files, a, b);
      if (c != 0)
        return c < 0;
    }
  }
  return false;
}

struct BitexactInitialIdxCmp {
  const std::vector<FileRec> *files;
  const std::vector<BitexactSortItem> *items;
  std::string keys;
  BitexactInitialIdxCmp(const std::vector<FileRec> *f,
                        const std::vector<BitexactSortItem> *it,
                        const std::string &k)
      : files(f), items(it), keys(k) {}
  bool operator()(size_t ia, size_t ib) const {
    const BitexactSortItem &a = (*items)[ia];
    const BitexactSortItem &b = (*items)[ib];
    if (bitexact_cmp_prefix_item(*files, a, b, keys))
      return true;
    if (bitexact_cmp_prefix_item(*files, b, a, keys))
      return false;
    int cp = bitexact_icmp((*files)[a.file_idx].dir, (*files)[b.file_idx].dir);
    if (cp != 0)
      return cp < 0;
    int cn = bitexact_cmp_item_name(*files, a, b);
    if (cn != 0)
      return cn < 0;
    return a.orig_idx < b.orig_idx;
  }
};

struct BitexactRSliceIdxCmp {
  const std::vector<FileRec> *files;
  const std::vector<BitexactSortItem> *items;
  BitexactRSliceIdxCmp(const std::vector<FileRec> *f,
                       const std::vector<BitexactSortItem> *it)
      : files(f), items(it) {}
  bool operator()(size_t ia, size_t ib) const {
    const BitexactSortItem &a = (*items)[ia];
    const BitexactSortItem &b = (*items)[ib];
    if (a.leader_rank != b.leader_rank)
      return a.leader_rank < b.leader_rank;
    int cn = bitexact_icmp((*files)[a.file_idx].name, (*files)[b.file_idx].name);
    if (cn != 0)
      return cn < 0;
    int cp = bitexact_icmp((*files)[a.file_idx].dir, (*files)[b.file_idx].dir);
    if (cp != 0)
      return cp < 0;
    return a.orig_idx < b.orig_idx;
  }
};

static void sort_files_bitexact(std::vector<FileRec> &files,
                                const std::string &spec_in,
                                bool nbx_dir_groups = false) {
  if (files.size() <= 1)
    return;
  std::string spec = spec_in.empty() ? std::string("gerpn") : spec_in;
  std::vector<size_t> dir_idx;
  std::vector<BitexactSortItem> items;
  dir_idx.reserve(files.size());
  items.reserve(files.size());
  for (size_t i = 0; i < files.size(); i++) {
    if (files[i].isdir) {
      dir_idx.push_back(i);
    } else {
      BitexactSortItem it;
      it.file_idx = i;
      it.ext = file_ext_lc(files[i].name);
      int grp_rank = 0;
      it.grp_mode =
          nbx_dir_groups ? nbx_hi_dir_group(it.ext, grp_rank) : NBX_GRP_NONE;
      if (it.grp_mode == NBX_GRP_CCPP)
        it.stem = file_stem_lc(files[i].name);
      it.grank = bitexact_group_rank(files[i], nbx_dir_groups);
      it.c_tier = 0;
      it.orig_idx = i;
      it.leader_rank = i;
      items.push_back(std::move(it));
    }
  }
  std::vector<size_t> order = make_identity_order(items.size());
  if (!items.empty()) {
    size_t rpos = std::string::npos;
    bool has_c = false;
    for (size_t i = 0; i < spec.size(); i++) {
      char c = (char)tolower((unsigned char)spec[i]);
      if (c == 'r' && rpos == std::string::npos)
        rpos = i;
      if (c == 'c')
        has_c = true;
    }
    if (rpos == std::string::npos) {
      if (has_c) {
        for (size_t i = 0; i < items.size(); i++) {
          uint64 sz = files[items[i].file_idx].size;
          items[i].c_tier = (sz >= 131072ull) ? sz : 0;
        }
      }
      std::sort(order.begin(), order.end(),
                BitexactInitialIdxCmp(&files, &items, spec));
    } else {
      // 'r' groups equal-sized files (> 16 KiB) across directories at the
      // earliest directory/name slot of any member; 'c' separates >= 128 KiB
      // ascending at tail.
      std::string prefix = spec.substr(0, rpos);
      std::string init_keys = prefix;
      if (has_c) {
        for (size_t i = 0; i < items.size(); i++) {
          uint64 sz = files[items[i].file_idx].size;
          items[i].c_tier = (sz >= 131072ull) ? sz : 0;
        }
        init_keys.push_back('c');
      }
      for (size_t i = rpos + 1; i < spec.size(); i++) {
        char c = (char)tolower((unsigned char)spec[i]);
        if (c != 'c' && c != 'r')
          init_keys.push_back(c);
      }
      std::sort(order.begin(), order.end(),
                BitexactInitialIdxCmp(&files, &items, init_keys));

      std::string slice_keys = prefix;
      if (has_c)
        slice_keys.push_back('c');
      size_t start = 0;
      while (start < order.size()) {
        size_t end = start + 1;
        while (end < order.size() &&
               !bitexact_cmp_prefix_item(files, items[order[start]],
                                         items[order[end]], slice_keys) &&
               !bitexact_cmp_prefix_item(files, items[order[end]],
                                         items[order[start]], slice_keys)) {
          end++;
        }
        std::map<uint64, size_t> size_leader;
        for (size_t k = start; k < end; k++) {
          BitexactSortItem &it = items[order[k]];
          uint64 sz = files[it.file_idx].size;
          if (it.grp_mode == NBX_GRP_NONE && sz > 16384ull) {
            std::map<uint64, size_t>::const_iterator mit = size_leader.find(sz);
            if (mit == size_leader.end()) {
              size_leader[sz] = k;
              it.leader_rank = k;
            } else {
              it.leader_rank = mit->second;
            }
          } else {
            it.leader_rank = k;
          }
        }
        std::sort(order.begin() + start, order.begin() + end,
                  BitexactRSliceIdxCmp(&files, &items));
        start = end;
      }
    }
  }
  std::vector<size_t> final_order;
  final_order.reserve(files.size());
  for (size_t i = 0; i < dir_idx.size(); i++)
    final_order.push_back(dir_idx[i]);
  for (size_t i = 0; i < order.size(); i++)
    final_order.push_back(items[order[i]].file_idx);
  apply_index_order(files, final_order);
}

/* ============================================================================
 * FreeArc 0.67 Bit-Exact Engine (Fix A + Fix B)
 * Strictly isolated from -nobitexact so max-ratio heuristics never interfere
 * and changes here have zero impact on -nobitexact.
 * ============================================================================
 */

static inline unsigned char arc_ascii_lower(unsigned char c) {
  return (c >= 'A' && c <= 'Z') ? (unsigned char)(c - 'A' + 'a') : c;
}

static inline unsigned char arc_win_fold_char(unsigned char c) {
  if (c == '/')
    return '\\';
  return arc_ascii_lower(c);
}

static std::string arc_ascii_tolower_str(const std::string &s) {
  std::string out = s;
  for (size_t i = 0; i < out.size(); i++)
    out[i] = (char)arc_ascii_lower((unsigned char)out[i]);
  return out;
}

/* Matches Haskell PackedString comparePS = C-locale strcasecmp on Windows
 * backslashes ('\\' == 92 sorts after '@' == 64 and '[' == 91, and equal
 * case-folded strings compare equal with return value 0). */
static int arc_ps_icmp(const std::string &a, const std::string &b) {
  size_t na = a.size(), nb = b.size(), n = (na < nb) ? na : nb;
  for (size_t i = 0; i < n; i++) {
    unsigned char la = arc_win_fold_char((unsigned char)a[i]);
    unsigned char lb = arc_win_fold_char((unsigned char)b[i]);
    if (la != lb)
      return (la < lb) ? -1 : 1;
  }
  if (na != nb)
    return (na < nb) ? -1 : 1;
  return 0;
}

static bool arc_walk_name_less(const std::string &a, const std::string &b) {
  int c = arc_ps_icmp(a, b);
  if (c != 0)
    return c < 0;
  return a < b;
}

/* Matches Haskell fpLCExtension: lowercased suffix including leading '.',
 * or "." when basename has no '.' (e.g. "PAPER1" -> ".", ".packlist" ->
 * ".packlist"). */
static std::string arc_ext_lc(const std::string &name) {
  size_t dot = name.rfind('.');
  if (dot == std::string::npos)
    return ".";
  return arc_ascii_tolower_str(name.substr(dot));
}

static void arc_split_filename3(const std::string &spec, std::string &dir,
                                std::string &base, std::string &ext) {
  size_t sl = spec.rfind('/');
  std::string fn;
  if (sl != std::string::npos) {
    dir = spec.substr(0, sl);
    fn = spec.substr(sl + 1);
  } else {
    dir.clear();
    fn = spec;
  }
  size_t dot = fn.rfind('.');
  if (dot != std::string::npos) {
    base = fn.substr(0, dot);
    ext = fn.substr(dot);
  } else {
    base = fn;
    ext.clear();
  }
}

/* Iterative anchored wildcard matcher matching Haskell compile_RE / match_RE
 * semantics ('*' matches 0+ chars, '?' matches any 1 char). */
static bool arc_match_simple(const char *p, const char *s) {
  const char *star_p = NULL;
  const char *star_s = NULL;
  while (*s) {
    if (*p == '*') {
      star_p = ++p;
      star_s = s;
    } else if (*p == '?' || *p == *s) {
      p++;
      s++;
    } else if (star_p) {
      p = star_p;
      s = ++star_s;
    } else {
      return false;
    }
  }
  while (*p == '*')
    p++;
  return *p == '\0';
}

/* Decode next UTF-8 codepoint just like Haskell utf8_to_unicode / FileInfo.hs,
 * falling back to raw byte value on non-UTF-8 sequences. */
static uint32 arc_filename_hash(int32 seed, const std::string &s) {
  uint32 h = (uint32)seed;
  const unsigned char *p = (const unsigned char *)s.data();
  size_t n = s.size(), i = 0;
  while (i < n) {
    uint32 cp = p[i];
    if (cp < 0x80u) {
      i += 1;
    } else if ((cp & 0xE0u) == 0xC0u && i + 1 < n &&
               (p[i + 1] & 0xC0u) == 0x80u) {
      uint32 v = ((cp & 0x1Fu) << 6) | (p[i + 1] & 0x3Fu);
      if (v >= 0x80u) {
        cp = v;
        i += 2;
      } else {
        i += 1;
      }
    } else if ((cp & 0xF0u) == 0xE0u && i + 2 < n &&
               (p[i + 1] & 0xC0u) == 0x80u && (p[i + 2] & 0xC0u) == 0x80u) {
      uint32 v =
          ((cp & 0x0Fu) << 12) | ((p[i + 1] & 0x3Fu) << 6) | (p[i + 2] & 0x3Fu);
      if (v >= 0x800u) {
        cp = v;
        i += 3;
      } else {
        i += 1;
      }
    } else if ((cp & 0xF8u) == 0xF0u && i + 3 < n &&
               (p[i + 1] & 0xC0u) == 0x80u && (p[i + 2] & 0xC0u) == 0x80u &&
               (p[i + 3] & 0xC0u) == 0x80u) {
      uint32 v = ((cp & 0x07u) << 18) | ((p[i + 1] & 0x3Fu) << 12) |
                 ((p[i + 2] & 0x3Fu) << 6) | (p[i + 3] & 0x3Fu);
      if (v >= 0x10000u && v <= 0x10FFFFu) {
        cp = v;
        i += 4;
      } else {
        i += 1;
      }
    } else {
      i += 1;
    }
    h = h * 37u + cp;
  }
  return h;
}

/* GHC 6.10.4 Data.HashTable (base-3.0.3.0) Larson dynamic hashing:
 * LIFO prepends on bucket chains, first eq match wins, table doubles preserving
 * chain order when kcount - 64 > 7 * nbuckets. */
template <typename Key, typename HashFn, typename EqFn> struct LegacyHashTable {
  static const size_t TABLE_MIN = 8;
  static const size_t TABLE_MAX = 32u * 1024u * 1024u;
  static const size_t HLOAD = 7;
  static const size_t HYSTERESIS = 64;

  struct Node {
    Key key;
    size_t val;
    Node *next;
    Node(const Key &k, size_t v, Node *nx) : key(k), val(v), next(nx) {}
  };

  std::vector<Node *> buckets;
  size_t mask;
  size_t kcount;
  HashFn hash_fn;
  EqFn eq_fn;

  LegacyHashTable()
      : buckets(TABLE_MIN, (Node *)NULL), mask(TABLE_MIN - 1), kcount(0) {}
  ~LegacyHashTable() {
    for (size_t i = 0; i < buckets.size(); i++) {
      Node *cur = buckets[i];
      while (cur) {
        Node *nx = cur->next;
        delete cur;
        cur = nx;
      }
    }
  }

  bool lookup(const Key &key, size_t &out_val) const {
    uint32 h = hash_fn(key);
    for (Node *cur = buckets[(size_t)h & mask]; cur; cur = cur->next) {
      if (eq_fn(key, cur->key)) {
        out_val = cur->val;
        return true;
      }
    }
    return false;
  }

  void insert(const Key &key, size_t val) {
    uint32 h = hash_fn(key);
    size_t idx = (size_t)h & mask;
    buckets[idx] = new Node(key, val, buckets[idx]);
    kcount++;
    if (kcount > HYSTERESIS && (kcount - HYSTERESIS) > HLOAD * (mask + 1))
      expand();
  }

  void expand() {
    size_t oldsize = mask + 1;
    size_t newmask = 2 * mask + 1;
    if (newmask > TABLE_MAX - 1)
      return;
    std::vector<Node *> nb(newmask + 1, (Node *)NULL);
    for (size_t oldidx = 0; oldidx < oldsize; oldidx++) {
      Node *old_head = NULL, *old_tail = NULL;
      Node *new_head = NULL, *new_tail = NULL;
      Node *cur = buckets[oldidx];
      while (cur) {
        Node *nx = cur->next;
        cur->next = NULL;
        if (((size_t)hash_fn(cur->key) & newmask) == oldidx) {
          if (!old_head)
            old_head = cur;
          else
            old_tail->next = cur;
          old_tail = cur;
        } else {
          if (!new_head)
            new_head = cur;
          else
            new_tail->next = cur;
          new_tail = cur;
        }
        cur = nx;
      }
      nb[oldidx] = old_head;
      nb[oldidx + oldsize] = new_head;
    }
    buckets.swap(nb);
    mask = newmask;
  }
};

struct LegacyH1Key {
  std::string ext;
  uint64 size;
};
struct LegacyH1Hash {
  uint32 operator()(const LegacyH1Key &k) const {
    return arc_filename_hash((int32)(uint32)k.size, k.ext);
  }
};
struct LegacyH1Eq {
  bool operator()(const LegacyH1Key &a, const LegacyH1Key &b) const {
    return a.size == b.size && a.ext == b.ext;
  }
};

struct LegacyH2Key {
  std::string name;
  uint64 size;
};
struct LegacyH2Hash {
  uint32 operator()(const LegacyH2Key &k) const {
    return arc_filename_hash(0, k.name);
  }
};
struct LegacyH2Eq {
  bool operator()(const LegacyH2Key &k1, const LegacyH2Key &k2) const {
    if (arc_ps_icmp(k1.name, k2.name) != 0)
      return false;
    if (k1.size <= 16384ull)
      return k1.size == k2.size;
    return (k2.size / 2ull) <= k1.size && (k1.size / 2ull) <= k2.size &&
           k1.size <= k2.size * 2ull;
  }
};

struct LegacyArcGroups {
  enum MatchKind {
    MATCH_ALL = 0,
    MATCH_EXT = 1,
    MATCH_NAME = 2,
    MATCH_PATH = 3
  };
  struct Matcher {
    MatchKind kind;
    std::string pat;
  };
  std::vector<std::string> lines;
  std::vector<Matcher> matchers;
  int default_group;
  bool loaded_from_file;

  explicit LegacyArcGroups(const std::string &groups_file_opt,
                           const char *argv0)
      : default_group(0), loaded_from_file(false) {
    load(groups_file_opt, argv0);
  }

  static void split_words_lc(const std::string &line,
                             std::vector<std::string> &out) {
    out.clear();
    size_t i = 0, n = line.size();
    while (i < n) {
      while (i < n && (line[i] == ' ' || line[i] == '\t'))
        i++;
      if (i >= n)
        break;
      size_t j = i;
      while (j < n && line[j] != ' ' && line[j] != '\t')
        j++;
      out.push_back(arc_ascii_tolower_str(line.substr(i, j - i)));
      i = j;
    }
  }

  bool try_load_file(const std::string &path) {
    FILE *fp = fopen(path.c_str(), "rb");
    if (!fp)
      return false;
    lines.clear();
    char buf[4096];
    std::string cur;
    bool eof = false;
    while (!eof) {
      if (!fgets(buf, sizeof(buf), fp)) {
        eof = true;
        if (cur.empty())
          break;
      } else {
        cur += buf;
        if (cur.empty() || cur[cur.size() - 1] != '\n')
          continue;
      }
      while (!cur.empty() &&
             (cur[cur.size() - 1] == '\n' || cur[cur.size() - 1] == '\r'))
        cur.resize(cur.size() - 1);
      for (size_t i = 0; i < cur.size(); i++) {
        if (cur[i] == '\\')
          cur[i] = '/';
      }
      if (!cur.empty() && cur[0] != ';')
        lines.push_back(cur);
      cur.clear();
    }
    fclose(fp);
    return true;
  }

  void load_builtin() {
    static const char *const kBuiltin[398] = {
        "$text",     "file_id.diz", "descript.ion", "files.bbs", "read.me",
        "readme",    "readme.*",    "*.",           "*.txt",     "*.asc",
        "*.lng",     "*.css",       "*.dtd",        "*.dtdxml",  "*.htm",
        "*.html",    "*.shtml",     "*.xml",        "*.xsl",     "*.xsd",
        "*.docbook", "*.fo",        "*.vcproj",     "*.sgml",    "*.yaml",
        "*.asp",     "*.cgi",       "*.rd",         "*.cue",     "*.1",
        "*.man",     "*.pod",       "*.pl",         "*.prl",     "*.pm",
        "*.rex",     "*.rb",        "*.rbw",        "*.py",      "*.sed",
        "*.awk",     "*.tcl",       "*.lua",        "*.mlua",    "*.php",
        "*.m4",      "*.el",        "*.elc",        "*.vim",     "*.sh",
        "*.ksh",     "*.csh",       "*.bash",       "*.bat",     "*.cmd",
        "*.btm",     "*.bas",       "*.vbs",        "*.fpp",     "*.for",
        "*.f",       "*.ada",       "*.adb",        "*.ads",     "*.lfm",
        "*.lpi",     "*.lrs",       "*.dfm",        "*.pas",     "*.src",
        "*.s",       "*.asi",       "*.inc",        "*.asm",     "*.xs",
        "*.y",       "*.h",         "*.hpp",        "*.ipp",     "*.hxx",
        "*.c",       "*.cpp",       "*.cxx",        "*.c++",     "*.cc",
        "*.objc",    "*.d",         "*.cs",         "*.java",    "*.js",
        "*.hc",      "*.gc",        "*.hsc",        "*.hs",      "*.lhs",
        "*.mli",     "*.ml",        "*.hrl",        "*.erl",     "*.scm",
        "*.vi",      "*.lst",       "*.log",        "*.ini",     "*.cfg",
        "makefile",  "makefile.*",  "*.mak",        "*.in",      "*.dsp",
        "*.dsw",     "*.rc",        "*.idl",        "*.~*",      "*.bak",
        "*.tar",     "*.sql",       "*.pkt",        "*.xbm",     "*.xpm",
        "*.reg",     "*.ps",        "*.dvi",        "*.tex",     "*.txi",
        "*.texi",    "*.texinfo",   "*.info",       "*.hlf",     "*.eng",
        "*.rus",     "*.cnt",       "*.tbb",        "*.tbi",     "*.toc",
        "*.mbx",     "*.csv",       "*.rtf",        "*.wrd",     "*.wri",
        "$binary",   "*.doc",       "$default",     "*.hlp",     "*.inf",
        "*.xls",     "*.ppt",       "*.mdb",        "*.dbf",     "$exe",
        "*.com",     "*.exe",       "*.scr",        "*.sfx",     "*.dll",
        "*.so",      "*.ocx",       "*.bpl",        "*.dpl",     "*.ovr",
        "*.ovl",     "*.rtl",       "*.386",        "*.vxd",     "*.drv",
        "*.sys",     "$iso",        "*.iso",        "*.nrg",     "*.bin",
        "*.img",     "*.mds",       "*.mdf",        "*.c2d",     "*.ashdisc",
        "*.isz",     "*.b6t",       "*.b5t",        "*.b5i",     "*.bwt",
        "*.bwi",     "*.lcd",       "*.ccd",        "*.dvd",     "*.000",
        "*.cdi",     "*.dao",       "*.tao",        "*.cif",     "*.xmf",
        "*.xmd",     "*.p01",       "*.md1",        "*.xa",      "*.pdi",
        "*.dmg",     "*.VaporCD",   "*.ncd",        "*.pxi",     "*.rif",
        "*.rdf",     "*.gcd",       "*.gi",         "*.ixa",     "*.fc4",
        "*.fcd",     "*.vcd",       "*.vdi",        "*.ima",     "*.bif",
        "$obj",      "*.dcu",       "*.obj",        "*.o",       "*.a",
        "*.lib",     "$bmp",        "*.bmp",        "*.tif",     "*.tiff",
        "*.tga",     "*.wbm",       "*.wbmp",       "*.pgm",     "*.pnm",
        "*.ppm",     "$wav",        "*.wav",        "*.wave",    "*.pcm",
        "*.aif",     "*.aifc",      "*.aiff",       "*.au",      "*.snd",
        "*.xac",     "*.iff",       "*.voc",        "*.paf",     "*.sd2",
        "$mod",      "*.stm",       "*.mod",        "*.s3m",     "*.it",
        "*.xm",      "*.s3m",       "*.669",        "*.dmf",     "*.gt2",
        "*.mdl",     "*.okt",       "*.skm",        "*.umx",     "$precomp",
        "*.pdf",     "*.swf",       "*.zip",        "*.jar",     "*.png",
        "*.gif",     "*.gz",        "*.tgz",        "*.svgz",    "*.sis",
        "*.gadget",  "*.fb2z",      "*.docx",       "*.docm",    "*.dotx",
        "*.dotm",    "*.xlsx",      "*.xlsm",       "*.xltx",    "*.xltm",
        "*.xlam",    "*.pptx",      "*.pptm",       "*.potx",    "*.potm",
        "*.ppam",    "*.ppsx",      "*.ppsm",       "*.odt",     "*.ott",
        "*.odm",     "*.oth",       "*.ods",        "*.ots",     "*.odg",
        "*.otg",     "*.odp",       "*.otp",        "*.odf",     "*.odb",
        "*.oxt",     "*.sxw",       "*.stw",        "*.sxg",     "*.sxc",
        "*.stc",     "*.sxi",       "*.sti",        "*.sxd",     "*.std",
        "*.sxm",     "*.ear?",      "*.war?",       "*.itz",     "*.xmz",
        "*.s3z",     "*.mdz",       "*.pak",        "*.pk3",     "*.pk4",
        "*.eaz",     "*.age3scn",   "*.scx",        "*.xmb",     "*.a2c",
        "*.acm",     "*.ahm",       "*.frame",      "*.jaz",     "*.sequence",
        "*.wd",      "*.rfd",       "*.rfh",        "*.gtr",     "*.lod",
        "*.ezd",     "*.cmo",       "*.nmo",        "*.sue",     "*.cmo",
        "*.nmo",     "*.trc",       "*.clz",        "*.sga",     "*.gsv",
        "$jpg",      "$jpgsolid",   "*.jpg",        "*.jpeg",    "$compressed",
        "*.mp3",     "*.ogg",       "*.aac",        "*.flv",     "*.avi",
        "*.wmv",     "*.mov",       "*.vob",        "*.3gp",     "*.asf",
        "*.mp4",     "*.m4v",       "*.mpg",        "*.mkv",     "*.ts",
        "*.mts",     "*.m2ts",      "*.divx",       "*.pmd",     "*.pmm",
        "*.pms",     "*.bz",        "*.bz2",        "*.??_",     "*.??$",
        "*.zoo",     "*.arc",       "*.hyp",        "*.pak",     "*.lzh",
        "*.chz",     "*.arj",       "*.a0?",        "*.lim",     "*.ark",
        "*.hpk",     "*.cab",       "*.bs2",        "*.bsn",     "*.ain",
        "*.r0?",     "*.rar",       "*.uc2",        "*.ha",      "*.ufa",
        "*.bix",     "*.7z",        "*.j",          "*.uha",     "*.ccm",
        "*.ccmx",    "*.chm",       "*.djvu"};
    lines.assign(kBuiltin, kBuiltin + 398);
  }

  void load(const std::string &groups_file_opt, const char *argv0) {
    lines.clear();
    if (groups_file_opt.empty()) {
      lines.push_back("*");
      loaded_from_file = false;
    } else if (groups_file_opt != "--") {
      if (!try_load_file(groups_file_opt)) {
        msg("WARNING: cannot open groups file '%s'\n", groups_file_opt.c_str());
        load_builtin();
        loaded_from_file = false;
      } else {
        loaded_from_file = true;
      }
    } else {
      bool loaded = false;
      if (argv0 && *argv0) {
        std::string exe_dir = argv0;
        size_t sl = exe_dir.find_last_of("/\\");
        if (sl != std::string::npos) {
          std::string p = exe_dir.substr(0, sl + 1) + "arc.groups";
          loaded = try_load_file(p);
        }
      }
      if (!loaded)
        loaded = try_load_file("arc.groups");
      loaded_from_file = loaded;
      if (!loaded)
        load_builtin();
    }

    matchers.resize(lines.size());
    default_group = (int)lines.size();
    for (size_t i = 0; i < lines.size(); i++) {
      const std::string &spec = lines[i];
      if (default_group == (int)lines.size() &&
          arc_ascii_tolower_str(spec) == "$default")
        default_group = (int)i;
      Matcher &m = matchers[i];
      if (spec == "*") {
        m.kind = MATCH_ALL;
      } else {
        std::string d, b, e;
        arc_split_filename3(spec, d, b, e);
        if (d.empty() && b == "*") {
          m.kind = MATCH_EXT;
          m.pat = arc_ascii_tolower_str(e);
        } else if (d.empty()) {
          m.kind = MATCH_NAME;
          m.pat = arc_ascii_tolower_str(spec);
        } else {
          m.kind = MATCH_PATH;
          m.pat = arc_ascii_tolower_str(spec);
        }
      }
    }
  }

  int find_group(const FileRec &f) const {
    std::string name_lc = arc_ascii_tolower_str(f.name);
    std::string ext_lc = arc_ext_lc(f.name);
    std::string full_lc;
    bool have_full = false;
    for (size_t i = 0; i < matchers.size(); i++) {
      const Matcher &m = matchers[i];
      switch (m.kind) {
      case MATCH_ALL:
        return (int)i;
      case MATCH_EXT:
        if (arc_match_simple(m.pat.c_str(), ext_lc.c_str()))
          return (int)i;
        break;
      case MATCH_NAME:
        if (arc_match_simple(m.pat.c_str(), name_lc.c_str()))
          return (int)i;
        break;
      case MATCH_PATH:
        if (!have_full) {
          full_lc = f.dir.empty()
                        ? name_lc
                        : (arc_ascii_tolower_str(f.dir) + "/" + name_lc);
          have_full = true;
        }
        if (arc_match_simple(m.pat.c_str(), full_lc.c_str()))
          return (int)i;
        break;
      }
    }
    return default_group;
  }

  void build_group_types(
      const std::vector<std::pair<std::string, std::string>> &auto_groups,
      std::vector<int> &out_group_types) const {
    std::vector<std::string> comp_types(auto_groups.size());
    for (size_t i = 0; i < auto_groups.size(); i++)
      comp_types[i] = arc_ascii_tolower_str(auto_groups[i].first);

    std::vector<std::string> lower_lines(lines.size() + 1);
    for (size_t i = 0; i < lines.size(); i++)
      lower_lines[i] = arc_ascii_tolower_str(lines[i]);
    lower_lines[lines.size()] = "$default";

    out_group_types.resize(lower_lines.size(), 0);
    std::string cur_t = "$binary";
    std::vector<std::string> words;
    for (size_t i = 0; i < lower_lines.size(); i++) {
      const std::string &x = lower_lines[i];
      std::string tname;
      if (!x.empty() && x[0] == '$' && x != "$default") {
        tname = x;
        split_words_lc(x, words);
        std::string proper;
        for (size_t w = 0; w < words.size() && proper.empty(); w++) {
          for (size_t ct = 0; ct < comp_types.size(); ct++) {
            if (words[w] == comp_types[ct]) {
              proper = words[w];
              break;
            }
          }
        }
        cur_t = proper;
      } else {
        tname = cur_t;
      }
      int idx = 0;
      for (size_t ct = 0; ct < comp_types.size(); ct++) {
        if (tname == comp_types[ct]) {
          idx = (int)ct;
          break;
        }
      }
      out_group_types[i] = idx;
    }
  }

  /* Map each matcher line to its resolved "$group" name for -nobitexact
     override support (matches against auto_groups first, else primary $tag). */
  void build_group_names(
      const std::vector<std::pair<std::string, std::string>> &auto_groups,
      std::vector<std::string> &out_names,
      std::vector<bool> &out_explicit) const {
    std::vector<std::string> comp_types(auto_groups.size());
    for (size_t i = 0; i < auto_groups.size(); i++)
      comp_types[i] = arc_ascii_tolower_str(auto_groups[i].first);

    size_t n = lines.size();
    out_names.assign(n + 1, std::string("$default"));
    out_explicit.assign(n + 1, false);
    std::string cur_name = "$binary";
    bool cur_matched = false;
    for (size_t ct = 0; ct < comp_types.size(); ct++) {
      if (comp_types[ct] == cur_name) {
        cur_matched = true;
        break;
      }
    }

    std::vector<std::string> words;
    for (size_t i = 0; i < n; i++) {
      std::string x = arc_ascii_tolower_str(lines[i]);
      if (!x.empty() && x[0] == '$') {
        if (x == "$default") {
          cur_name = "$default";
          cur_matched = false;
        } else {
          split_words_lc(x, words);
          std::string chosen = words.empty() ? x : words[0];
          bool matched = false;
          for (size_t w = 0; w < words.size() && !matched; w++) {
            for (size_t ct = 0; ct < comp_types.size(); ct++) {
              if (!comp_types[ct].empty() && words[w] == comp_types[ct]) {
                chosen = words[w];
                matched = true;
                break;
              }
            }
          }
          cur_name = chosen;
          cur_matched = matched;
        }
        out_names[i] = cur_name;
        out_explicit[i] = cur_matched;
      } else {
        out_names[i] = cur_name;
        out_explicit[i] = cur_matched;
      }
    }
  }
};

struct LegacyReorderKey {
  size_t num;
  size_t orig;
};

struct LegacyReorderFinalIdxCmp {
  const std::vector<FileRec> *files;
  explicit LegacyReorderFinalIdxCmp(const std::vector<FileRec> *f) : files(f) {}
  bool operator()(const LegacyReorderKey &a, const LegacyReorderKey &b) const {
    if (a.num != b.num)
      return a.num < b.num;
    const FileRec &fa = (*files)[a.orig];
    const FileRec &fb = (*files)[b.orig];
    if (fa.size != fb.size)
      return fa.size < fb.size;
    int nc = arc_ps_icmp(fa.name, fb.name);
    if (nc != 0)
      return nc < 0;
    return arc_ps_icmp(fa.dir, fb.dir) < 0;
  }
};

static void legacy_reorder(std::vector<FileRec> &files) {
  if (files.size() <= 1)
    return;
  LegacyHashTable<LegacyH1Key, LegacyH1Hash, LegacyH1Eq> h1;
  LegacyHashTable<LegacyH2Key, LegacyH2Hash, LegacyH2Eq> h2;
  std::vector<LegacyReorderKey> keys(files.size());
  for (size_t num = 0; num < files.size(); num++) {
    const FileRec &f = files[num];
    uint64 sz = f.size;
    size_t newnum = num;
    if (sz > 1024ull) {
      LegacyH1Key k1;
      k1.ext = arc_ext_lc(f.name);
      k1.size = sz;
      LegacyH2Key k2;
      k2.name = f.name;
      k2.size = sz;
      bool found = false;
      if (sz > 16384ull)
        found = h1.lookup(k1, newnum);
      if (!found)
        found = h2.lookup(k2, newnum);
      if (!found)
        newnum = num;
      h1.insert(k1, newnum);
      h2.insert(k2, newnum);
    }
    keys[num].num = newnum;
    keys[num].orig = num;
  }
  std::stable_sort(keys.begin(), keys.end(), LegacyReorderFinalIdxCmp(&files));
  std::vector<size_t> order(keys.size());
  for (size_t i = 0; i < keys.size(); i++)
    order[i] = keys[i].orig;
  apply_index_order(files, order);
}

struct LegacyGenericIdxCmp {
  const std::vector<FileRec> *files;
  std::string keys;
  LegacyGenericIdxCmp(const std::vector<FileRec> *f, const std::string &k)
      : files(f), keys(k) {}
  bool operator()(size_t ia, size_t ib) const {
    const FileRec &a = (*files)[ia];
    const FileRec &b = (*files)[ib];
    for (size_t i = 0; i < keys.size(); i++) {
      char c = keys[i];
      int d = 0;
      if (c == 'p')
        d = arc_ps_icmp(a.dir, b.dir);
      else if (c == 'n')
        d = arc_ps_icmp(a.name, b.name);
      else if (c == 'e') {
        std::string ea = arc_ext_lc(a.name), eb = arc_ext_lc(b.name);
        if (ea != eb)
          return ea < eb;
      } else if (c == 's' || c == 'c' || c == 'i') {
        if (a.size != b.size)
          return a.size < b.size;
      } else if (c == 't') {
        if (a.mtime != b.mtime)
          return a.mtime < b.mtime;
      } else if (c == 'g') {
        if (a.arc_group != b.arc_group)
          return a.arc_group < b.arc_group;
      }
      if (d != 0)
        return d < 0;
    }
    return false;
  }
};

static void legacy_sort_rec(std::vector<FileRec> &lst, const std::string &order,
                            int num_groups) {
  if (order.empty() || lst.size() <= 1)
    return;
  char k = order[0];
  std::string rest = order.substr(1);
  if (k == 'g') {
    std::vector<std::vector<FileRec>> parts((size_t)num_groups);
    for (size_t i = 0; i < lst.size(); i++) {
      int g = lst[i].arc_group;
      if (g < 0 || g >= num_groups)
        g = num_groups - 1;
      parts[(size_t)g].push_back(std::move(lst[i]));
    }
    lst.clear();
    for (size_t g = 0; g < parts.size(); g++) {
      if (parts[g].empty())
        continue;
      legacy_sort_rec(parts[g], rest, num_groups);
      for (size_t j = 0; j < parts[g].size(); j++)
        lst.push_back(std::move(parts[g][j]));
    }
    return;
  }
  if (k == 'e') {
    std::map<std::string, std::vector<FileRec>> buckets;
    for (size_t i = 0; i < lst.size(); i++)
      buckets[arc_ext_lc(lst[i].name)].push_back(std::move(lst[i]));
    lst.clear();
    for (std::map<std::string, std::vector<FileRec>>::iterator it =
             buckets.begin();
         it != buckets.end(); ++it) {
      legacy_sort_rec(it->second, rest, num_groups);
      for (size_t j = 0; j < it->second.size(); j++)
        lst.push_back(std::move(it->second[j]));
    }
    return;
  }
  if (k == 'r') {
    legacy_sort_rec(lst, rest, num_groups);
    legacy_reorder(lst);
    return;
  }
  if (k == 'c') {
    std::vector<FileRec> small, large;
    small.reserve(lst.size());
    for (size_t i = 0; i < lst.size(); i++) {
      if (lst[i].size < 131072ull)
        small.push_back(std::move(lst[i]));
      else
        large.push_back(std::move(lst[i]));
    }
    legacy_sort_rec(small, rest, num_groups);
    legacy_sort_rec(large, "s", num_groups);
    lst.swap(small);
    for (size_t j = 0; j < large.size(); j++)
      lst.push_back(std::move(large[j]));
    return;
  }
  size_t ipos = order.find('i');
  if (ipos != std::string::npos) {
    std::string o1 = order.substr(0, ipos);
    std::string o2 = order.substr(ipos + 1);
    std::vector<size_t> idx = make_identity_order(lst.size());
    LegacyGenericIdxCmp o1cmp(&lst, o1);
    std::stable_sort(idx.begin(), idx.end(), o1cmp);
    LegacyGenericIdxCmp o2cmp(&lst, o2);
    LegacyGenericIdxCmp scmp(&lst, "s");
    std::vector<size_t> final_idx;
    final_idx.reserve(idx.size());
    size_t s = 0;
    while (s < idx.size()) {
      size_t e = s + 1;
      while (e < idx.size() && !o1cmp(idx[s], idx[e]) && !o1cmp(idx[e], idx[s]))
        e++;
      std::vector<size_t> grp(idx.begin() + s, idx.begin() + e);
      std::stable_sort(grp.begin(), grp.end(), o2cmp);
      std::vector<size_t> singles, full_groups;
      size_t gs = 0;
      while (gs < grp.size()) {
        std::string k3 = arc_ascii_tolower_str(lst[grp[gs]].name).substr(0, 3);
        size_t ge = gs + 1;
        while (ge < grp.size() &&
               arc_ascii_tolower_str(lst[grp[ge]].name).substr(0, 3) == k3)
          ge++;
        if (ge - gs == 1)
          singles.push_back(grp[gs]);
        else
          full_groups.insert(full_groups.end(), grp.begin() + gs,
                             grp.begin() + ge);
        gs = ge;
      }
      std::stable_sort(singles.begin(), singles.end(), scmp);
      final_idx.insert(final_idx.end(), singles.begin(), singles.end());
      final_idx.insert(final_idx.end(), full_groups.begin(), full_groups.end());
      s = e;
    }
    apply_index_order(lst, final_idx);
    return;
  }
  std::vector<size_t> idx = make_identity_order(lst.size());
  std::stable_sort(idx.begin(), idx.end(), LegacyGenericIdxCmp(&lst, order));
  apply_index_order(lst, idx);
}

static void legacy_sort_files(std::vector<FileRec> &files,
                              const LegacyArcGroups &groups,
                              const std::string &order) {
  for (size_t i = 0; i < files.size(); i++)
    files[i].arc_group = groups.find_group(files[i]);
  if (files.size() <= 1 || order.empty())
    return;
  std::vector<FileRec> dirs, normal;
  dirs.reserve(files.size());
  normal.reserve(files.size());
  for (size_t i = 0; i < files.size(); i++) {
    if (files[i].isdir)
      dirs.push_back(files[i]);
    else
      normal.push_back(files[i]);
  }
  legacy_sort_rec(normal, order, (int)groups.lines.size() + 1);
  files.swap(dirs);
  files.insert(files.end(), normal.begin(), normal.end());
}

enum LegacyGroupKind {
  LG_ALL = 0,
  LG_NONE = 1,
  LG_EXT = 2,
  LG_SIZE = 3,
  LG_BSIZE = 4,
  LG_NUMBER = 5
};

struct LegacyGroupCrit {
  LegacyGroupKind kind;
  uint64 param;
  LegacyGroupCrit(LegacyGroupKind k = LG_ALL, uint64 p = 0)
      : kind(k), param(p) {}
};

static std::vector<LegacyGroupCrit>
legacy_parse_solid_crits(bool has_solid_raw, const std::string &solid_raw,
                         int solid_flag, uint64 solid_block_size,
                         int solid_block_files) {
  std::vector<LegacyGroupCrit> crits;
  if (!has_solid_raw) {
    if (solid_flag == 0)
      crits.push_back(LegacyGroupCrit(LG_NONE, 0));
    else if (solid_block_files == 1)
      crits.push_back(LegacyGroupCrit(LG_NONE, 0));
    else if (solid_block_files > 1)
      crits.push_back(LegacyGroupCrit(LG_NUMBER, (uint64)solid_block_files));
    else if (solid_block_size > 0)
      crits.push_back(LegacyGroupCrit(LG_SIZE, solid_block_size));
    else
      crits.push_back(LegacyGroupCrit(LG_ALL, 0));
    return crits;
  }
  if (solid_raw.empty() || strcasecmp(solid_raw.c_str(), "7z") == 0 ||
      strcasecmp(solid_raw.c_str(), "cab") == 0) {
    crits.push_back(LegacyGroupCrit(LG_ALL, 0));
    return crits;
  }
  if (solid_raw == "-" || strcasecmp(solid_raw.c_str(), "zip") == 0 ||
      strcasecmp(solid_raw.c_str(), "arj") == 0) {
    crits.push_back(LegacyGroupCrit(LG_NONE, 0));
    return crits;
  }
  std::string dat = solid_raw;
  size_t semi = dat.find(';');
  if (semi != std::string::npos)
    dat = dat.substr(semi + 1);
  if (dat.empty()) {
    crits.push_back(LegacyGroupCrit(LG_ALL, 0));
    return crits;
  }
  size_t pos = 0;
  while (pos < dat.size()) {
    if (dat[pos] == 'e' || dat[pos] == 'E') {
      crits.push_back(LegacyGroupCrit(LG_EXT, 0));
      pos++;
      continue;
    }
    size_t start = pos;
    while (pos < dat.size() && isdigit((unsigned char)dat[pos]))
      pos++;
    uint64 num =
        (uint64)strtoull(dat.substr(start, pos - start).c_str(), NULL, 10);
    if (pos >= dat.size()) {
      crits.push_back(LegacyGroupCrit(num == 1 ? LG_NONE : LG_NUMBER, num));
      break;
    }
    char unit = (char)tolower((unsigned char)dat[pos]);
    pos++;
    if (unit == 'f') {
      crits.push_back(LegacyGroupCrit(num == 1 ? LG_NONE : LG_NUMBER, num));
    } else {
      if (pos < dat.size() && (dat[pos] == 'b' || dat[pos] == 'B'))
        pos++;
      uint64 mult = 1;
      if (unit == 'k')
        mult = kb;
      else if (unit == 'm')
        mult = mb;
      else if (unit == 'g')
        mult = 1024ull * mb;
      else if (unit == 't')
        mult = 1024ull * 1024ull * mb;
      uint64 sz = (num > UINT64_MAX / mult) ? UINT64_MAX : (num * mult);
      crits.push_back(LegacyGroupCrit(LG_SIZE, sz));
    }
  }
  if (crits.empty())
    crits.push_back(LegacyGroupCrit(LG_ALL, 0));
  return crits;
}

static size_t legacy_split_len(const LegacyGroupCrit &c, const FileRec *files,
                               size_t count) {
  switch (c.kind) {
  case LG_NONE:
    return 1;
  case LG_ALL:
    return count;
  case LG_EXT: {
    if (count == 0)
      return 0;
    std::string e0 = arc_ext_lc(files[0].name);
    size_t n = 1;
    while (n < count && arc_ext_lc(files[n].name) == e0)
      n++;
    return n;
  }
  case LG_SIZE:
  case LG_BSIZE: {
    uint64 limit = c.param;
    if (c.kind == LG_BSIZE && limit <= 8ull * mb)
      limit *= 4ull;
    uint64 tot = 0;
    size_t n = 0;
    while (n < count) {
      if (tot + files[n].size >= limit)
        break;
      tot += files[n].size;
      n++;
    }
    if (c.kind == LG_SIZE)
      return std::min(count, n + 1);
    return std::max<size_t>(1, n);
  }
  case LG_NUMBER:
    return std::max<size_t>(1, (size_t)std::min<uint64>(count, c.param));
  }
  return count;
}

struct LegacySlice {
  size_t start;
  size_t count;
};

static void legacy_split_by(const std::vector<LegacyGroupCrit> &crits,
                            const FileRec *files, size_t count,
                            std::vector<LegacySlice> &out) {
  out.clear();
  size_t pos = 0;
  while (pos < count) {
    size_t n = count - pos;
    for (size_t ci = 0; ci < crits.size(); ci++) {
      size_t cn = legacy_split_len(crits[ci], files + pos, count - pos);
      if (cn < n)
        n = cn;
    }
    if (n < 1)
      n = 1;
    if (n > count - pos)
      n = count - pos;
    LegacySlice sl;
    sl.start = pos;
    sl.count = n;
    out.push_back(sl);
    pos += n;
  }
}

static std::string legacy_default_type(
    const FileRec &f, const std::vector<int> &group_types,
    const std::vector<std::pair<std::string, std::string>> &auto_groups,
    const std::vector<std::string> &detectable_types) {
  int g = f.arc_group;
  int ti = (g >= 0 && g < (int)group_types.size()) ? group_types[(size_t)g] : 0;
  std::string t = (ti >= 0 && ti < (int)auto_groups.size())
                      ? arc_ascii_tolower_str(auto_groups[(size_t)ti].first)
                      : std::string();
  if (t.empty())
    return "$binary";
  for (size_t i = 0; i < detectable_types.size(); i++) {
    if (t == detectable_types[i])
      return "$binary";
  }
  return t;
}

static bool legacy_probe_mm(FILE *fp, uint64 filesize, int detect_level) {
  return detect_file_mm(fp, filesize, detect_level);
}

static void legacy_check_positions(const FileRec &f,
                                   const std::string &default_type,
                                   int detect_level, uint64 blocksize,
                                   const std::vector<uint64> &positions,
                                   std::vector<std::string> &out_types) {
  out_types.clear();
  if (f.is_symlink || f.path.empty()) {
    out_types.push_back("default");
    return;
  }
  FILE *fp = fopen(f.path.c_str(), "rb");
  if (!fp) {
    out_types.push_back("default");
    return;
  }
  bool is_mm = (default_type == "$bmp" || default_type == "$wav");
  if (is_mm && legacy_probe_mm(fp, f.size, detect_level)) {
    fclose(fp);
    out_types.push_back(default_type);
    return;
  }
  std::vector<char> buf((size_t)(blocksize > 0 ? blocksize : 1));
  for (size_t i = 0; i < positions.size(); i++) {
    size_t got = 0;
    if (blocksize == 0 ||
        !read_file_chunk(fp, positions[i], blocksize, buf, got) || got == 0) {
      out_types.push_back("default");
      continue;
    }
    if (is_mm && detect_mm_header(detect_level, &buf[0], (int)got) != 0) {
      out_types.push_back(default_type);
      continue;
    }
    char typ[128];
    typ[0] = '\0';
    detect_datatype((BYTE *)&buf[0], (int)got, typ);
    out_types.push_back(typ[0] ? typ : "default");
  }
  fclose(fp);
}

static int legacy_choose_type_idx(
    const std::vector<std::string> &dataTypes, const std::string &default_type,
    const std::vector<std::pair<std::string, std::string>> &auto_groups) {
  std::string best = "default";
  if (!dataTypes.empty()) {
    int total = (int)dataTypes.size();
    int lenx = 0;
    std::string x;
    bool all_eq = true;
    for (int i = 0; i < total; i++) {
      if (dataTypes[i] == "default")
        continue;
      if (lenx == 0)
        x = dataTypes[i];
      else if (dataTypes[i] != x)
        all_eq = false;
      lenx++;
    }
    if (lenx > 0 && all_eq &&
        (lenx == total || (total >= aCHUNKS && lenx == total - 1) ||
         lenx * 12 >= total * 11))
      best = x;
  }
  if (best == "default")
    best = default_type;
  std::vector<std::string> words;
  LegacyArcGroups::split_words_lc(best, words);
  for (size_t w = 0; w < words.size(); w++) {
    for (size_t ct = 0; ct < auto_groups.size(); ct++) {
      if (words[w] == arc_ascii_tolower_str(auto_groups[ct].first))
        return (int)ct;
    }
  }
  return 0;
}

struct LegacyTypeChunk {
  int method_idx;
  size_t start;
  size_t count;
};

static void legacy_single_file_type(
    const FileRec *normal_files, size_t idx,
    const std::vector<int> &group_types,
    const std::vector<std::pair<std::string, std::string>> &auto_groups,
    const std::vector<std::string> &detectable_types, int detect_level,
    std::vector<LegacyTypeChunk> &out) {
  const FileRec &f = normal_files[idx];
  uint64 filesize = f.size;
  uint64 chunks = filesize / (uint64)aCHUNK_SIZE + 1ull;
  uint64 n = (chunks < (uint64)aCHUNKS)
                 ? chunks
                 : (uint64)lround(sqrt((double)aCHUNKS * (double)chunks));
  if (n < 1)
    n = 1;
  uint64 blocksize = filesize / n;
  if ((uint64)aCHUNK_SIZE < blocksize)
    blocksize = (uint64)aCHUNK_SIZE;
  uint64 step = (blocksize > 0 && filesize > n * blocksize)
                    ? (filesize - n * blocksize) / n
                    : 0;
  std::vector<uint64> positions;
  if (blocksize == 0) {
    positions.push_back(0);
  } else {
    positions.reserve((size_t)n);
    for (uint64 k = 0; k < n; k++)
      positions.push_back(k * (blocksize + step));
  }
  std::string dt =
      legacy_default_type(f, group_types, auto_groups, detectable_types);
  std::vector<std::string> dataTypes;
  legacy_check_positions(f, dt, detect_level, blocksize, positions, dataTypes);
  LegacyTypeChunk ch;
  ch.method_idx = legacy_choose_type_idx(dataTypes, dt, auto_groups);
  ch.start = idx;
  ch.count = 1;
  out.push_back(ch);
}

static void legacy_group_type(
    const FileRec *normal_files, size_t start, size_t count,
    const std::vector<int> &group_types,
    const std::vector<std::pair<std::string, std::string>> &auto_groups,
    const std::vector<std::string> &detectable_types, int detect_level,
    std::vector<LegacyTypeChunk> &out) {
  if (count == 0)
    return;
  if (count == 1) {
    legacy_single_file_type(normal_files, start, group_types, auto_groups,
                            detectable_types, detect_level, out);
    return;
  }
  std::string dt = legacy_default_type(normal_files[start], group_types,
                                       auto_groups, detectable_types);
  std::vector<LegacySlice> fileGroups;
  std::vector<size_t> filesToTry;
  if (count <= (size_t)aCHUNKS) {
    for (size_t k = 0; k < count; k++) {
      LegacySlice sl = {start + k, 1};
      fileGroups.push_back(sl);
      filesToTry.push_back(start + k);
    }
  } else {
    uint64 totallen = 0;
    for (size_t k = 0; k < count; k++)
      totallen += normal_files[start + k].size;
    std::vector<LegacyGroupCrit> sz_crit(
        1, LegacyGroupCrit(LG_SIZE, totallen / (uint64)aCHUNKS));
    legacy_split_by(sz_crit, normal_files + start, count, fileGroups);
    for (size_t gi = 0; gi < fileGroups.size(); gi++) {
      fileGroups[gi].start += start;
      size_t best_idx = fileGroups[gi].start;
      for (size_t j = 1; j < fileGroups[gi].count; j++) {
        size_t cand = fileGroups[gi].start + j;
        /* GHC Data.List.maximumBy keeps the LAST maximum on a tie (>=). */
        if (normal_files[cand].size >= normal_files[best_idx].size)
          best_idx = cand;
      }
      filesToTry.push_back(best_idx);
    }
  }
  std::vector<std::string> dataTypes;
  std::vector<uint64> zero_pos(1, 0);
  for (size_t ti = 0; ti < filesToTry.size(); ti++) {
    std::vector<std::string> one;
    legacy_check_positions(normal_files[filesToTry[ti]], dt, detect_level,
                           (uint64)aCHUNK_SIZE, zero_pos, one);
    if (one.empty())
      dataTypes.push_back("default");
    else
      dataTypes.insert(dataTypes.end(), one.begin(), one.end());
  }
  int chosen_idx = legacy_choose_type_idx(dataTypes, dt, auto_groups);
  bool all_same = true;
  for (size_t i = 1; i < dataTypes.size(); i++) {
    if (dataTypes[i] != dataTypes[0]) {
      all_same = false;
      break;
    }
  }
  if (!all_same) {
    for (size_t gi = 0; gi < fileGroups.size(); gi++) {
      legacy_group_type(normal_files, fileGroups[gi].start,
                        fileGroups[gi].count, group_types, auto_groups,
                        detectable_types, detect_level, out);
    }
    return;
  }
  LegacyTypeChunk ch;
  ch.method_idx = chosen_idx;
  ch.start = start;
  ch.count = count;
  out.push_back(ch);
}

static std::vector<std::string> legacy_split_plus(const std::string &mth) {
  std::vector<std::string> stages;
  size_t p = 0;
  while (p <= mth.size()) {
    size_t plus = mth.find('+', p);
    std::string st =
        (plus == std::string::npos) ? mth.substr(p) : mth.substr(p, plus - p);
    if (!st.empty())
      stages.push_back(st);
    if (plus == std::string::npos)
      break;
    p = plus + 1;
  }
  return stages;
}

static bool legacy_is_very_fast_method(const std::string &mth) {
  std::vector<std::string> stages = legacy_split_plus(mth);
  if (stages.size() != 1)
    return false;
  return CompressionService((char *)stages[0].c_str(), (char *)"VeryFast?") > 0;
}

struct LegacyStageMethodGroup {
  int method_idx;
  std::string method;
  std::vector<std::string> stages;
  std::vector<FileRec> files;
};

struct LegacyStageMethodIdxCmp {
  const std::vector<LegacyStageMethodGroup> *raw;
  explicit LegacyStageMethodIdxCmp(
      const std::vector<LegacyStageMethodGroup> *r)
      : raw(r) {}
  bool operator()(size_t ia, size_t ib) const {
    const LegacyStageMethodGroup &a = (*raw)[ia];
    const LegacyStageMethodGroup &b = (*raw)[ib];
    if (a.stages != b.stages)
      return std::lexicographical_compare(a.stages.begin(), a.stages.end(),
                                          b.stages.begin(), b.stages.end());
    return a.method_idx < b.method_idx;
  }
};

static void legacy_split_file_types_and_merge(
    const std::vector<FileRec> &normal_files, const LegacyArcGroups &groups,
    const std::vector<std::pair<std::string, std::string>> &auto_groups,
    int detect_level, std::vector<LegacyStageMethodGroup> &out_merged) {
  out_merged.clear();
  if (normal_files.empty())
    return;

  std::vector<int> group_types;
  groups.build_group_types(auto_groups, group_types);

  char det_buf[1024];
  det_buf[0] = '\0';
  detect_datatype(NULL, 0, det_buf);
  std::vector<std::string> detectable_types;
  LegacyArcGroups::split_words_lc(det_buf, detectable_types);

  bool has_detectable = false;
  for (size_t i = 0; i < auto_groups.size() && !has_detectable; i++) {
    std::string ct = arc_ascii_tolower_str(auto_groups[i].first);
    for (size_t j = 0; j < detectable_types.size(); j++) {
      if (ct == detectable_types[j]) {
        has_detectable = true;
        break;
      }
    }
  }

  std::vector<LegacyTypeChunk> chunks;
  if (detect_level <= 1 || !has_detectable) {
    for (size_t i = 0; i < normal_files.size(); i++) {
      int g = normal_files[i].arc_group;
      int ti =
          (g >= 0 && g < (int)group_types.size()) ? group_types[(size_t)g] : 0;
      LegacyTypeChunk ch = {ti, i, 1};
      chunks.push_back(ch);
    }
  } else {
    std::vector<LegacyGroupCrit> seg_crits;
    seg_crits.push_back(LegacyGroupCrit(LG_EXT, 0));
    seg_crits.push_back(LegacyGroupCrit(LG_BSIZE, 2ull * mb));
    std::vector<LegacySlice> segs;
    legacy_split_by(seg_crits, &normal_files[0], normal_files.size(), segs);
    for (size_t si = 0; si < segs.size(); si++) {
      if (segs[si].count == 1) {
        legacy_single_file_type(&normal_files[0], segs[si].start, group_types,
                                auto_groups, detectable_types, detect_level,
                                chunks);
      } else {
        legacy_group_type(&normal_files[0], segs[si].start, segs[si].count,
                          group_types, auto_groups, detectable_types,
                          detect_level, chunks);
      }
    }
  }

  std::vector<LegacyStageMethodGroup> raw(chunks.size());
  for (size_t ci = 0; ci < chunks.size(); ci++) {
    int mi = chunks[ci].method_idx;
    if (mi < 0 || mi >= (int)auto_groups.size())
      mi = 0;
    raw[ci].method_idx = mi;
    raw[ci].method = auto_groups.empty() ? std::string("storing")
                                         : auto_groups[(size_t)mi].second;
    raw[ci].stages = legacy_split_plus(raw[ci].method);
    raw[ci].files.assign(normal_files.begin() + chunks[ci].start,
                         normal_files.begin() + chunks[ci].start +
                             chunks[ci].count);
  }
  std::vector<size_t> raw_order = make_identity_order(raw.size());
  std::stable_sort(raw_order.begin(), raw_order.end(),
                   LegacyStageMethodIdxCmp(&raw));
  for (size_t oi = 0; oi < raw_order.size(); oi++) {
    LegacyStageMethodGroup &g = raw[raw_order[oi]];
    if (!out_merged.empty() && out_merged.back().stages == g.stages) {
      out_merged.back().files.insert(out_merged.back().files.end(),
                                     g.files.begin(), g.files.end());
    } else {
      out_merged.push_back(LegacyStageMethodGroup());
      out_merged.back().method_idx = g.method_idx;
      out_merged.back().method = std::move(g.method);
      out_merged.back().stages = std::move(g.stages);
      out_merged.back().files.swap(g.files);
    }
  }
}

struct BlockTask {
  int start;
  int count;
  std::string method;
  std::string dtype;
};

static void legacy_split_one_type(
    const std::string &method, const std::vector<FileRec> &grp_files,
    const std::vector<LegacyGroupCrit> &base_crits,
    std::vector<FileRec> &out_files, std::vector<BlockTask> &out_tasks) {
  if (grp_files.empty())
    return;
  if (method == aNO_COMPRESSION) {
    BlockTask t;
    t.start = (int)out_files.size();
    t.count = (int)grp_files.size();
    t.method = method;
    out_files.insert(out_files.end(), grp_files.begin(), grp_files.end());
    out_tasks.push_back(t);
    return;
  }
  std::vector<std::string> stages = legacy_split_plus(method);
  std::vector<LegacyGroupCrit> crits = base_crits;
  if (!stages.empty()) {
    const std::string &first = stages[0];
    bool nonsolid =
        CompressionService((char *)first.c_str(), (char *)"nosolid?") > 0;
    bool is_dict = (first == "dict" || first.compare(0, 5, "dict:") == 0);
    MemSize bs = GetBlockSize((char *)first.c_str());
    if (nonsolid) {
      crits.assign(1, LegacyGroupCrit(LG_NONE, 0));
    } else if (is_dict && bs > 0) {
      crits.insert(crits.begin(), LegacyGroupCrit(LG_BSIZE, (uint64)bs));
    } else if (stages.size() == 1 && bs > 0) {
      crits.insert(crits.begin(), LegacyGroupCrit(LG_BSIZE, (uint64)bs));
    }
  }
  std::vector<LegacySlice> slices;
  legacy_split_by(crits, &grp_files[0], grp_files.size(), slices);
  for (size_t si = 0; si < slices.size(); si++) {
    BlockTask t;
    t.start = (int)out_files.size();
    t.count = (int)slices[si].count;
    t.method = method;
    out_files.insert(out_files.end(), grp_files.begin() + slices[si].start,
                     grp_files.begin() + slices[si].start + slices[si].count);
    out_tasks.push_back(t);
  }
}

static std::string normalize_stored(const char *path) {
  std::string cleaned = clean_option_path(path);
  std::vector<std::string> parts;
  bool saw_dot = false;
  bool popped = false;
  size_t i = 0, n = cleaned.size();
  while (i < n) {
    while (i < n && (cleaned[i] == '/' || cleaned[i] == '\\'))
      i++;
    size_t start = i;
    while (i < n && cleaned[i] != '/' && cleaned[i] != '\\')
      i++;
    if (i == start)
      break;
    std::string seg = cleaned.substr(start, i - start);
    if (seg == ".") {
      saw_dot = true;
      continue;
    }
    if (seg == "..") {
      if (!parts.empty())
        parts.pop_back();
      popped = true;
      continue;
    }
    parts.push_back(seg);
  }
  if (parts.empty())
    return (saw_dot && !popped) ? std::string(".") : std::string();
  std::string s;
  for (size_t k = 0; k < parts.size(); k++) {
    if (k > 0)
      s += '/';
    s += parts[k];
  }
  return s;
}

static std::string join_stored(const std::string &dir, const char *name) {
  if (dir.empty() || dir == ".")
    return name;
  return dir + "/" + name;
}

static bool glob_match(const char *pat, const char *s) {
  return arc_match_simple(pat, s);
}

static bool excluded(const std::string &stored,
                     const std::vector<std::string> &ex) {
  if (ex.empty())
    return false;
  const char *base = strrchr(stored.c_str(), '/');
  base = base ? base + 1 : stored.c_str();
  for (size_t i = 0; i < ex.size(); i++) {
    const std::string &pat = ex[i];
    if (glob_match(pat.c_str(), stored.c_str()) ||
        glob_match(pat.c_str(), base))
      return true;
    std::string prefix = pat;
    while (!prefix.empty() && prefix[prefix.size() - 1] == '/')
      prefix.resize(prefix.size() - 1);
    if (!prefix.empty() &&
        (stored == prefix ||
         start_with((char *)stored.c_str(), (char *)(prefix + "/").c_str())))
      return true;
  }
  return false;
}

static bool included(const std::string &stored,
                     const std::vector<std::string> &inc) {
  if (inc.empty())
    return true;
  const char *base = strrchr(stored.c_str(), '/');
  base = base ? base + 1 : stored.c_str();
  for (size_t i = 0; i < inc.size(); i++) {
    const std::string &pat = inc[i];
    if (glob_match(pat.c_str(), stored.c_str()) ||
        glob_match(pat.c_str(), base))
      return true;
    std::string prefix = pat;
    while (!prefix.empty() && prefix[prefix.size() - 1] == '/')
      prefix.resize(prefix.size() - 1);
    if (!prefix.empty() &&
        (stored == prefix ||
         start_with((char *)stored.c_str(), (char *)(prefix + "/").c_str())))
      return true;
  }
  return false;
}

static void read_listfile(const char *list, std::vector<std::string> &paths,
                          const std::string &diskpath = "") {
  std::string lpath = clean_option_path(list);
  FILE *f = fopen(lpath.c_str(), "r");
  if (!f && !diskpath.empty()) {
    std::string joined = join_fspath(diskpath, lpath);
    f = fopen(joined.c_str(), "r");
  }
  CHECK(f, (s, "ERROR: can't open listfile %s", list));
  char line[MY_FILENAME_MAX * 4];
  while (fgets(line, sizeof(line), f)) {
    char *p = line;
    while (*p == ' ' || *p == '\t')
      p++;
    char *e = p + strlen(p);
    while (e > p &&
           (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t'))
      *--e = 0;
    if (!*p || *p == '#')
      continue;
#ifndef _WIN32
    for (char *c = p; *c; c++) {
      if (*c == '\\')
        *c = '/';
    }
#endif
    paths.push_back(clean_option_path(p));
  }
  fclose(f);
}

static void add_pattern_arg(const char *arg, std::vector<std::string> &list,
                            const std::string &diskpath = "") {
  if (!arg || !*arg)
    return;
  if (arg[0] == '@')
    read_listfile(arg + 1, list, diskpath);
  else
    list.push_back(clean_option_path(arg));
}

static std::string find_unarc_binary(const char *argv0) {
  std::string exe_dir = ArcIni::get_executable_dir(argv0);
#ifdef _WIN32
  std::string p = exe_dir + "unarc.exe";
  if (access(p.c_str(), 0) == 0)
    return p;
  if (access("build/win64/unarc.exe", 0) == 0)
    return "build/win64/unarc.exe";
  if (access("../build/win64/unarc.exe", 0) == 0)
    return "../build/win64/unarc.exe";
  if (access("./unarc.exe", 0) == 0)
    return "./unarc.exe";
  return "unarc.exe";
#else
  std::string p = exe_dir + "unarc";
  if (access(p.c_str(), X_OK) == 0)
    return p;
  if (access("build/linux/unarc", X_OK) == 0)
    return "build/linux/unarc";
  if (access("../build/linux/unarc", X_OK) == 0)
    return "../build/linux/unarc";
  if (access("./unarc", X_OK) == 0)
    return "./unarc";
  return "unarc";
#endif
}

static bool parse_sfx_alias(const std::string &spec, std::string &plat_dir,
                            std::string &stub_name, bool &explicit_foreign_plat,
                            bool &target_is_exe) {
#ifdef _WIN32
  plat_dir = "win64";
  target_is_exe = true;
#elif defined(__aarch64__)
  plat_dir = "linux-arm64";
  target_is_exe = false;
#elif defined(__riscv)
  plat_dir = "linux-riscv64";
  target_is_exe = false;
#else
  plat_dir = "linux";
  target_is_exe = false;
#endif
  explicit_foreign_plat = false;
  std::string variant = "arc";

  if (!spec.empty()) {
    std::vector<std::string> toks;
    std::string cur;
    for (size_t i = 0; i <= spec.size(); i++) {
      char c = (i < spec.size()) ? spec[i] : '-';
      if (c == '-' || c == '_') {
        if (!cur.empty()) {
          for (size_t j = 0; j < cur.size(); j++)
            cur[j] = (char)tolower((unsigned char)cur[j]);
          toks.push_back(cur);
          cur.clear();
        }
      } else {
        cur.push_back(c);
      }
    }
    bool has_plat = false;
    bool has_var = false;
    for (size_t i = 0; i < toks.size(); i++) {
      const std::string &t = toks[i];
      if (t == "win" || t == "win64" || t == "win32" || t == "windows") {
        plat_dir = "win64";
        target_is_exe = true;
        has_plat = true;
#ifndef _WIN32
        explicit_foreign_plat = true;
#endif
      } else if (t == "linux" || t == "linux64" || t == "x64" || t == "amd64") {
        plat_dir = "linux";
        target_is_exe = false;
        has_plat = true;
#ifdef _WIN32
        explicit_foreign_plat = true;
#endif
      } else if (t == "arm64" || t == "aarch64") {
        plat_dir = "linux-arm64";
        target_is_exe = false;
        has_plat = true;
#ifndef __aarch64__
        explicit_foreign_plat = true;
#endif
      } else if (t == "riscv64" || t == "rv64") {
        plat_dir = "linux-riscv64";
        target_is_exe = false;
        has_plat = true;
#ifndef __riscv
        explicit_foreign_plat = true;
#endif
      } else if (t == "std" || t == "default" || t == "full" || t == "cli") {
        variant = "arc";
        has_var = true;
      } else if (t == "mini" || t == "tiny") {
        variant = "arc-mini";
        has_var = true;
      } else if (t == "gui") {
        variant = "arc-gui";
        has_var = true;
      } else if (t == "inst" || t == "installer") {
        variant = "arc-inst";
        has_var = true;
      } else {
        return false;
      }
    }
    if (!has_plat && !has_var)
      return false;
  }

  stub_name = variant + (target_is_exe ? ".sfx.exe" : ".sfx");
  return true;
}

static bool sfx_spec_prefers_exe(const std::string &spec) {
  std::string p, s;
  bool foreign = false, is_exe = false;
  if (parse_sfx_alias(spec, p, s, foreign, is_exe))
    return is_exe;
  if (spec.size() >= 4 &&
      strcasecmp(spec.c_str() + spec.size() - 4, ".exe") == 0)
    return true;
#ifdef _WIN32
  return true;
#else
  return false;
#endif
}

static bool sfx_is_regular_file(const std::string &path) {
  if (path.empty())
    return false;
  struct stat st;
  if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
    return false;
#ifdef _WIN32
  return access(path.c_str(), 0) == 0;
#else
  return access(path.c_str(), R_OK) == 0;
#endif
}

static std::string find_sfx_stub(const char *argv0, const std::string &custom) {
  std::string plat_dir, stub_name;
  bool foreign_plat = false, is_exe = false;
  if (!custom.empty()) {
    if (!parse_sfx_alias(custom, plat_dir, stub_name, foreign_plat, is_exe)) {
      if (sfx_is_regular_file(custom))
        return custom;
      err_msg(
          "WARNING: specified SFX stub '%s' not found, searching defaults...\n",
          custom.c_str());
      parse_sfx_alias("", plat_dir, stub_name, foreign_plat, is_exe);
    }
  } else {
    parse_sfx_alias("", plat_dir, stub_name, foreign_plat, is_exe);
  }

  std::vector<std::string> exe_dirs;
#ifdef _WIN32
  wchar_t self_exe[32768];
  DWORD len = GetModuleFileNameW(
      NULL, self_exe, (DWORD)(sizeof(self_exe) / sizeof(self_exe[0])) - 1);
  if (len > 0 && len < (DWORD)(sizeof(self_exe) / sizeof(self_exe[0]))) {
    self_exe[len] = L'\0';
    std::string s = win_wide_to_utf8(self_exe);
    size_t slash = s.find_last_of("\\/");
    if (slash != std::string::npos)
      exe_dirs.push_back(s.substr(0, slash + 1));
  }
#else
  char self_exe[PATH_MAX];
  ssize_t len = readlink("/proc/self/exe", self_exe, sizeof(self_exe) - 1);
  if (len > 0) {
    self_exe[len] = '\0';
    std::string s(self_exe);
    size_t slash = s.rfind('/');
    if (slash != std::string::npos)
      exe_dirs.push_back(s.substr(0, slash + 1));
  }
#endif
  if (argv0) {
    std::string s = argv0;
    size_t slash = s.find_last_of("\\/");
    if (slash != std::string::npos) {
      std::string d = s.substr(0, slash + 1);
      if (exe_dirs.empty() || exe_dirs[0] != d)
        exe_dirs.push_back(d);
    }
  }

  std::vector<std::string> candidates;
  if (!foreign_plat) {
    for (size_t i = 0; i < exe_dirs.size(); i++)
      candidates.push_back(exe_dirs[i] + stub_name);
    candidates.push_back("./" + stub_name);
  }
  for (size_t i = 0; i < exe_dirs.size(); i++) {
    candidates.push_back(exe_dirs[i] + "../" + plat_dir + "/" + stub_name);
    candidates.push_back(exe_dirs[i] + plat_dir + "/" + stub_name);
    candidates.push_back(exe_dirs[i] + "../../build/" + plat_dir + "/" +
                         stub_name);
    candidates.push_back(exe_dirs[i] + "../build/" + plat_dir + "/" +
                         stub_name);
  }
  candidates.push_back("build/" + plat_dir + "/" + stub_name);
  candidates.push_back("../build/" + plat_dir + "/" + stub_name);
#ifndef _WIN32
  candidates.push_back("/usr/local/lib/freearc/" + plat_dir + "/" + stub_name);
  candidates.push_back("/usr/lib/freearc/" + plat_dir + "/" + stub_name);
  if (!foreign_plat) {
    candidates.push_back("/usr/local/lib/freearc/" + stub_name);
    candidates.push_back("/usr/lib/freearc/" + stub_name);
    candidates.push_back("/usr/local/lib/arc/" + stub_name);
    candidates.push_back("/usr/lib/arc/" + stub_name);
  }
#endif
  for (size_t i = 0; i < candidates.size(); i++) {
    if (sfx_is_regular_file(candidates[i]))
      return candidates[i];
  }
  if (foreign_plat && is_exe) {
    for (size_t i = 0; i < exe_dirs.size(); i++) {
      std::string c = exe_dirs[i] + stub_name;
      if (sfx_is_regular_file(c))
        return c;
    }
    if (sfx_is_regular_file("./" + stub_name))
      return "./" + stub_name;
  }
  return "";
}

static void sfx_infer_target_info(const std::string &stub_path,
                                  const std::string &sfx_spec,
                                  std::string &plat_dir, bool &target_is_exe,
                                  bool &foreign_plat, bool &use_bcj_x86) {
  std::string stub_name;
  bool parsed = parse_sfx_alias(sfx_spec, plat_dir, stub_name, foreign_plat,
                                target_is_exe);
  use_bcj_x86 = (plat_dir == "win64" || plat_dir == "linux");

  if (!parsed || sfx_spec.find('/') != std::string::npos ||
      sfx_spec.find('\\') != std::string::npos) {
    FILE *fp = fopen(stub_path.c_str(), "rb");
    if (fp) {
      uint8_t hdr[24];
      size_t n = fread(hdr, 1, sizeof(hdr), fp);
      fclose(fp);
      if (n >= 2 && hdr[0] == 'M' && hdr[1] == 'Z') {
        plat_dir = "win64";
        target_is_exe = true;
        use_bcj_x86 = true;
#ifndef _WIN32
        foreign_plat = true;
#else
        foreign_plat = false;
#endif
        return;
      }
      if (n >= 20 && hdr[0] == 0x7f && hdr[1] == 'E' && hdr[2] == 'L' &&
          hdr[3] == 'F') {
        uint16_t em = (uint16_t)hdr[18] | ((uint16_t)hdr[19] << 8);
        target_is_exe = false;
        if (em == 0x003Eu || em == 0x0003u) {
          plat_dir = "linux";
          use_bcj_x86 = true;
#if defined(_WIN32) || defined(__aarch64__) || defined(__riscv)
          foreign_plat = true;
#else
          foreign_plat = false;
#endif
        } else if (em == 0x00B7u) {
          plat_dir = "linux-arm64";
          use_bcj_x86 = false;
#ifndef __aarch64__
          foreign_plat = true;
#else
          foreign_plat = false;
#endif
        } else if (em == 0x00F3u) {
          plat_dir = "linux-riscv64";
          use_bcj_x86 = false;
#ifndef __riscv
          foreign_plat = true;
#else
          foreign_plat = false;
#endif
        }
        return;
      }
    }
    if (stub_path.size() >= 4 &&
        strcasecmp(stub_path.c_str() + stub_path.size() - 4, ".exe") == 0) {
      plat_dir = "win64";
      target_is_exe = true;
      use_bcj_x86 = true;
    }
  }
}

static void sfx_push_unique_dir(std::vector<std::string> &dirs,
                                const std::string &d) {
  if (d.empty())
    return;
  std::string norm = d;
  while (norm.size() > 1 &&
         (norm[norm.size() - 1] == '/' || norm[norm.size() - 1] == '\\'))
    norm.erase(norm.size() - 1);
  for (size_t i = 0; i < dirs.size(); i++) {
    if (dirs[i] == norm)
      return;
  }
  dirs.push_back(norm);
}

static std::vector<std::string>
sfx_build_target_cls_dirs(const char *argv0, const std::string &stub_path,
                          const std::string &plat_dir, bool target_is_exe,
                          bool foreign_plat) {
  std::vector<std::string> dirs;
  size_t ssep = stub_path.find_last_of("\\/");
  if (ssep != std::string::npos) {
    std::string stub_dir = stub_path.substr(0, ssep);
    sfx_push_unique_dir(dirs, stub_dir);
    sfx_push_unique_dir(dirs, stub_dir + "/cls");
    sfx_push_unique_dir(dirs, stub_dir + "/../../cls/build/" + plat_dir);
  }

  std::vector<std::string> exe_dirs;
  std::string self_dir = ArcIni::get_executable_dir(argv0);
  if (!self_dir.empty())
    exe_dirs.push_back(self_dir);
  if (argv0) {
    std::string a(argv0);
    size_t pos = a.find_last_of("\\/");
    if (pos != std::string::npos)
      sfx_push_unique_dir(exe_dirs, a.substr(0, pos));
  }

  for (size_t i = 0; i < exe_dirs.size(); i++) {
    const std::string &ed = exe_dirs[i];
    if (!foreign_plat) {
      sfx_push_unique_dir(dirs, ed);
      sfx_push_unique_dir(dirs, ed + "/cls");
    }
    sfx_push_unique_dir(dirs, ed + "/../" + plat_dir);
    sfx_push_unique_dir(dirs, ed + "/" + plat_dir);
    sfx_push_unique_dir(dirs, ed + "/../../cls/build/" + plat_dir);
    sfx_push_unique_dir(dirs, ed + "/../cls/build/" + plat_dir);
    sfx_push_unique_dir(dirs, ed + "/cls/build/" + plat_dir);
  }

  sfx_push_unique_dir(dirs, "cls/build/" + plat_dir);
  sfx_push_unique_dir(dirs, "../cls/build/" + plat_dir);
  sfx_push_unique_dir(dirs, "build/" + plat_dir);
  sfx_push_unique_dir(dirs, "../build/" + plat_dir);
  if (!foreign_plat)
    sfx_push_unique_dir(dirs, ".");
#ifndef _WIN32
  if (!target_is_exe) {
    sfx_push_unique_dir(dirs, "/usr/local/lib/freearc/" + plat_dir);
    sfx_push_unique_dir(dirs, "/usr/lib/freearc/" + plat_dir);
    if (!foreign_plat) {
      sfx_push_unique_dir(dirs, "/usr/local/lib/freearc");
      sfx_push_unique_dir(dirs, "/usr/lib/freearc");
    }
  }
#else
  (void)target_is_exe;
#endif
  return dirs;
}

static bool sfx_is_builtin_codec(const std::string &low) {
  if (low == "storing" || low == "lzma" || low == "ppmd" || low == "grzip" ||
      low == "tornado" || low == "tor" || low == "tta" || low == "rep" ||
      low == "delta" || low == "dict" || low == "lzp" || low == "mm" ||
      low == "exe" || low == "bcj" || low == "bcj_x86" || low == "4x4" ||
      low == "srep" || low == "tempfile" || low == "crc")
    return true;
  if (low.compare(0, 4, "aes-") == 0 || low.compare(0, 8, "serpent-") == 0 ||
      low.compare(0, 9, "blowfish-") == 0 || low.compare(0, 8, "twofish-") == 0)
    return true;
  return false;
}

static void sfx_push_unique_str(std::vector<std::string> &v,
                                const std::string &s) {
  for (size_t i = 0; i < v.size(); i++) {
    if (v[i] == s)
      return;
  }
  v.push_back(s);
}

static void sfx_collect_cls_from_stage(const std::string &stage_in,
                                       std::vector<std::string> &out) {
  size_t s = 0, e = stage_in.size();
  while (s < e && isspace((unsigned char)stage_in[s]))
    s++;
  while (e > s && isspace((unsigned char)stage_in[e - 1]))
    e--;
  if (s >= e)
    return;
  std::string stage = stage_in.substr(s, e - s);
  if (stage[0] == '$') {
    size_t eq = stage.find('=');
    if (eq == std::string::npos)
      return;
    stage = stage.substr(eq + 1);
  }
  std::vector<std::string> toks;
  size_t pos = 0;
  while (pos <= stage.size()) {
    size_t col = stage.find(':', pos);
    std::string t = (col == std::string::npos) ? stage.substr(pos)
                                               : stage.substr(pos, col - pos);
    toks.push_back(t);
    if (col == std::string::npos)
      break;
    pos = col + 1;
  }
  if (toks.empty() || toks[0].empty())
    return;
  std::string head = toks[0];
  for (size_t i = 0; i < head.size(); i++)
    head[i] = (char)tolower((unsigned char)head[i]);

  if (head == "4x4") {
    size_t idx = 1;
    while (idx < toks.size()) {
      const std::string &p = toks[idx];
      bool is_opt =
          !p.empty() && (isdigit((unsigned char)p[0]) ||
                         (p.size() > 1 && isdigit((unsigned char)p[1])));
      if (!is_opt)
        break;
      idx++;
    }
    if (idx < toks.size()) {
      std::string sub;
      for (size_t j = idx; j < toks.size(); j++) {
        if (j > idx)
          sub += ':';
        sub += toks[j];
      }
      sfx_collect_cls_from_stage(sub, out);
    }
    return;
  }

  if (sfx_is_builtin_codec(head) || g_ini.has_external_compressor(head))
    return;
  sfx_push_unique_str(out, head);
}

static void sfx_collect_cls_from_chain(const std::string &chain,
                                       std::vector<std::string> &out) {
  size_t pos = 0;
  while (pos <= chain.size()) {
    size_t sep = chain.find_first_of("+/", pos);
    std::string part = (sep == std::string::npos)
                           ? chain.substr(pos)
                           : chain.substr(pos, sep - pos);
    sfx_collect_cls_from_stage(part, out);
    if (sep == std::string::npos)
      break;
    pos = sep + 1;
  }
}

static std::string sfx_find_file_in_dirs(const std::vector<std::string> &dirs,
                                         const std::string &fname,
                                         bool case_insensitive) {
  for (size_t i = 0; i < dirs.size(); i++) {
    std::string cand = dirs[i] + STR_PATH_DELIMITER + fname;
    if (sfx_is_regular_file(cand))
      return cand;
#ifndef _WIN32
    if (case_insensitive) {
      DIR *dp = opendir(dirs[i].c_str());
      if (dp) {
        struct dirent *ent;
        while ((ent = readdir(dp)) != NULL) {
          if (strcasecmp(ent->d_name, fname.c_str()) == 0) {
            std::string c2 = dirs[i] + "/" + ent->d_name;
            if (sfx_is_regular_file(c2)) {
              closedir(dp);
              return c2;
            }
          }
        }
        closedir(dp);
      }
    }
#else
    (void)case_insensitive;
#endif
  }
  return "";
}

static bool sfx_prepare_cls_container(const char *argv0,
                                      const std::string &stub_path,
                                      const std::string &sfx_spec,
                                      const std::vector<std::string> &methods,
                                      std::vector<uint8_t> &out_container,
                                      int &out_file_count,
                                      uint64_t &out_orig_bytes) {
  out_container.clear();
  out_file_count = 0;
  out_orig_bytes = 0;

  std::string plat_dir;
  bool target_is_exe = false, foreign_plat = false, use_bcj_x86 = false;
  sfx_infer_target_info(stub_path, sfx_spec, plat_dir, target_is_exe,
                        foreign_plat, use_bcj_x86);
  std::vector<std::string> cls_dirs = sfx_build_target_cls_dirs(
      argv0, stub_path, plat_dir, target_is_exe, foreign_plat);
  const char *cls_ext = target_is_exe ? ".dll" : ".so";

  std::vector<std::string> codec_names;
  for (size_t i = 0; i < methods.size(); i++)
    sfx_collect_cls_from_chain(methods[i], codec_names);

  std::vector<SfxEmbedFile> files_to_pack;
  std::vector<std::string> added_basenames;

  auto push_embed_file = [&](const std::string &base, const std::string &disk,
                             bool is_exec) {
    std::string key = base;
    for (size_t k = 0; k < key.size(); k++)
      key[k] = (char)tolower((unsigned char)key[k]);
    for (size_t k = 0; k < added_basenames.size(); k++) {
      if (added_basenames[k] == key)
        return;
    }
    added_basenames.push_back(key);
    SfxEmbedFile ef;
    ef.basename = base;
    ef.disk_path = disk;
    ef.executable = is_exec;
    files_to_pack.push_back(ef);
  };

  for (size_t i = 0; i < codec_names.size(); i++) {
    std::string fname = "cls-" + codec_names[i] + cls_ext;
    std::string found = sfx_find_file_in_dirs(cls_dirs, fname, target_is_exe);
    CHECK(!found.empty(),
          (s, "ERROR: --embed-cls cannot find '%s' for target '%s'",
           fname.c_str(), plat_dir.c_str()));
    push_embed_file(fname, found, !target_is_exe);
  }

  if (!g_opt_embed_cls_spec.empty()) {
    size_t pos = 0;
    while (pos <= g_opt_embed_cls_spec.size()) {
      size_t comma = g_opt_embed_cls_spec.find(',', pos);
      std::string raw = (comma == std::string::npos)
                            ? g_opt_embed_cls_spec.substr(pos)
                            : g_opt_embed_cls_spec.substr(pos, comma - pos);
      size_t s0 = 0, e0 = raw.size();
      while (s0 < e0 && isspace((unsigned char)raw[s0]))
        s0++;
      while (e0 > s0 && isspace((unsigned char)raw[e0 - 1]))
        e0--;
      if (s0 < e0) {
        std::string item = raw.substr(s0, e0 - s0);
        std::string found;
        std::string base;
        bool is_exec = false;
        if (sfx_is_regular_file(item)) {
          found = item;
          size_t sl = item.find_last_of("\\/");
          base = (sl == std::string::npos) ? item : item.substr(sl + 1);
          is_exec = !target_is_exe &&
                    (base.size() >= 3 &&
                     strcasecmp(base.c_str() + base.size() - 3, ".so") == 0);
        } else {
          found = sfx_find_file_in_dirs(cls_dirs, item, target_is_exe);
          if (!found.empty()) {
            size_t sl = found.find_last_of("\\/");
            base = (sl == std::string::npos) ? found : found.substr(sl + 1);
            is_exec = !target_is_exe &&
                      (base.size() >= 3 &&
                       strcasecmp(base.c_str() + base.size() - 3, ".so") == 0);
          } else {
            std::string cname = item;
            for (size_t k = 0; k < cname.size(); k++)
              cname[k] = (char)tolower((unsigned char)cname[k]);
            if (cname.compare(0, 4, "cls-") == 0)
              cname = cname.substr(4);
            std::string try_cls = "cls-" + cname + cls_ext;
            found = sfx_find_file_in_dirs(cls_dirs, try_cls, target_is_exe);
            if (!found.empty()) {
              base = try_cls;
              is_exec = !target_is_exe;
            }
          }
        }
        CHECK(!found.empty(),
              (s,
               "ERROR: --embed-cls extra item '%s' not found for target '%s'",
               item.c_str(), plat_dir.c_str()));
        push_embed_file(base, found, is_exec);
      }
      if (comma == std::string::npos)
        break;
      pos = comma + 1;
    }
  }

  if (files_to_pack.empty())
    return true;

  std::string err;
  CHECK(sfx_build_embedded_cls_blob(files_to_pack, use_bcj_x86, out_container,
                                    out_orig_bytes, err),
        (s, "%s", err.c_str()));
  out_file_count = (int)files_to_pack.size();
  return true;
}

static std::string normalize_abs_path(const char *fspath,
                                      const std::string &fallback,
                                      bool strip_root) {
  std::string abs;
#ifdef _WIN32
  wchar_t wfull[32768];
  std::wstring w = win_utf8_to_wide(fspath ? fspath : fallback.c_str());
  if (!w.empty() &&
      GetFullPathNameW(w.c_str(), (DWORD)(sizeof(wfull) / sizeof(wfull[0])),
                       wfull, NULL)) {
    abs = win_wide_to_utf8(wfull);
  } else {
    abs = fspath ? fspath : fallback;
  }
  for (size_t i = 0; i < abs.size(); i++)
    if (abs[i] == '\\')
      abs[i] = '/';
  if (strip_root) {
    if (abs.size() >= 2 && isalpha((unsigned char)abs[0]) && abs[1] == ':')
      abs.erase(0, 2);
    while (!abs.empty() && abs[0] == '/')
      abs.erase(0, 1);
  }
#else
  const char *src = (fspath && *fspath) ? fspath : fallback.c_str();
  if (src[0] == '/') {
    abs = src;
  } else {
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)))
      abs = std::string(cwd) + "/" + src;
    else
      abs = src;
  }
  std::vector<std::string> parts;
  size_t p = 0;
  while (p < abs.size()) {
    size_t sl = abs.find('/', p);
    std::string seg =
        (sl == std::string::npos) ? abs.substr(p) : abs.substr(p, sl - p);
    if (!seg.empty() && seg != ".") {
      if (seg == "..") {
        if (!parts.empty())
          parts.pop_back();
      } else {
        parts.push_back(seg);
      }
    }
    if (sl == std::string::npos)
      break;
    p = sl + 1;
  }
  abs.clear();
  if (!strip_root)
    abs = "/";
  for (size_t i = 0; i < parts.size(); i++) {
    if (i > 0)
      abs += "/";
    abs += parts[i];
  }
#endif
  return abs;
}

static std::string apply_ep_ex(const char *fspath, const std::string &stored,
                               int ep) {
  if (ep == 1) {
    size_t s = stored.rfind('/');
    return s == std::string::npos ? stored : stored.substr(s + 1);
  }
  if (ep == 2) {
    size_t s = stored.find('/');
    return s == std::string::npos ? std::string() : stored.substr(s + 1);
  }
  if (ep == 3)
    return normalize_abs_path(fspath, stored, true);
  if (ep == 4)
    return normalize_abs_path(fspath, stored, true);
  return stored;
}

static std::string apply_ep(const std::string &stored, int ep) {
  return apply_ep_ex(NULL, stored, ep);
}

static std::string load_comment(const char *z) {
  FILE *f = fopen(z, "rb");
  if (!f)
    return z;
  std::string s;
  char buf[4096];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0)
    s.append(buf, n);
  fclose(f);
  while (!s.empty() && (s[s.size() - 1] == '\n' || s[s.size() - 1] == '\r'))
    s.resize(s.size() - 1);
  return s;
}

static std::string ensure_arc_ext(const char *name, int noarcext,
                                  bool is_sfx = false,
                                  bool sfx_prefer_exe = false) {
  std::string s = name;
  if (noarcext)
    return s;
  size_t n = s.size();
  if (n >= 4 && strcasecmp(s.c_str() + n - 4, ".arc") == 0)
    return s;
  if (n >= 4 && strcasecmp(s.c_str() + n - 4, ".sfx") == 0)
    return s;
  if (n >= 4 && strcasecmp(s.c_str() + n - 4, ".run") == 0)
    return s;
  if (is_sfx) {
    if (n >= 4 && strcasecmp(s.c_str() + n - 4, ".exe") == 0)
      return s;
    s += sfx_prefer_exe ? ".exe" : ".sfx";
    return s;
  }
  s += ".arc";
  return s;
}

static bool same_file(const struct stat &a, const struct stat &b) {
  if (a.st_ino != 0 && b.st_ino != 0)
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
  return false;
}

static bool is_same_file_path(const char *path1, const char *path2) {
  if (!path1 || !path2)
    return false;
#ifdef _WIN32
  wchar_t f1[32768], f2[32768];
  std::wstring w1 = win_utf8_to_wide(path1);
  std::wstring w2 = win_utf8_to_wide(path2);
  if (!w1.empty() && !w2.empty() &&
      GetFullPathNameW(w1.c_str(), (DWORD)(sizeof(f1) / sizeof(f1[0])), f1,
                       NULL) &&
      GetFullPathNameW(w2.c_str(), (DWORD)(sizeof(f2) / sizeof(f2[0])), f2,
                       NULL))
    return _wcsicmp(f1, f2) == 0;
  return _wcsicmp(w1.c_str(), w2.c_str()) == 0;
#else
  struct stat st1, st2;
  if (lstat(path1, &st1) == 0 && lstat(path2, &st2) == 0)
    return same_file(st1, st2);
  return strcmp(path1, path2) == 0;
#endif
}

static void add_entry(std::vector<FileRec> &files, std::set<std::string> &seen,
                      const char *fspath, const std::string &stored,
                      const struct stat &st, uint8 isdir, int ep,
                      const std::vector<std::string> &ex,
                      const std::vector<std::string> &inc,
                      const std::string &ap) {
  std::string name = apply_ep_ex(fspath, stored, ep);
  if (name.empty())
    return;
  if (!ap.empty())
    name = join_stored(ap, name.c_str());
  if (!is_safe_archive_relpath(name.c_str()))
    return;
  if (excluded(name, ex))
    return;
  if (!isdir && !included(name, inc))
    return;
  if (!isdir) {
    uint64 fsz = (uint64)st.st_size;
    if (g_has_size_more && !(fsz > g_opt_size_more))
      return;
    if (g_has_size_less && !(fsz < g_opt_size_less))
      return;
  }
  if (!seen.insert(name).second)
    return;
  FileRec f;
  f.path = fspath;
  split_path(name.c_str(), f.dir, f.name);
  if (f.name.empty())
    return;
  f.size = isdir ? 0 : (uint64)st.st_size;
  f.mtime = (uint32)st.st_mtime;
  f.isdir = isdir;
  f.crc = 0;
  f.mode = (uint32)st.st_mode;
  f.is_symlink = false;
  f.symlink_target.clear();
  f.datatype.clear();
  files.push_back(f);
}

static void add_symlink_entry(std::vector<FileRec> &files,
                              std::set<std::string> &seen, const char *fspath,
                              const std::string &stored, const struct stat &st,
                              const char *target, int ep,
                              const std::vector<std::string> &ex,
                              const std::vector<std::string> &inc,
                              const std::string &ap) {
  std::string name = apply_ep_ex(fspath, stored, ep);
  if (name.empty())
    return;
  if (!ap.empty())
    name = join_stored(ap, name.c_str());
  if (!is_safe_archive_relpath(name.c_str()))
    return;
  if (excluded(name, ex))
    return;
  if (!included(name, inc))
    return;
  if (g_has_size_more)
    return;
  if (g_has_size_less && !(0ull < g_opt_size_less))
    return;
  if (!seen.insert(name).second)
    return;
  FileRec f;
  f.path = fspath;
  split_path(name.c_str(), f.dir, f.name);
  if (f.name.empty())
    return;
  f.size = 0;
  f.mtime = (uint32)st.st_mtime;
  f.isdir = 0;
  f.crc = 0;
  f.mode = (uint32)st.st_mode;
  f.is_symlink = true;
  f.symlink_target = target ? target : "";
  f.datatype.clear();
  files.push_back(f);
}

struct LegacyWalkDirNode {
  std::string fs;
  std::string st;
};

static void legacy_walk_dir_children(
    std::vector<FileRec> &files, std::set<std::string> &seen,
    const std::string &dir_fs, const std::string &dir_st,
    const struct stat *skip_arc, int ep, const std::vector<std::string> &ex,
    const std::vector<std::string> &inc, const std::string &ap,
    const char *skip_arc_path, bool include_dirs = true) {
  DIR *d = opendir(dir_fs.c_str());
  if (!d) {
    msg("WARNING: skip directory %s (%s)\n", dir_fs.c_str(), strerror(errno));
    return;
  }
  std::vector<std::string> names;
  while (struct dirent *e = readdir(d)) {
    if (strequ(e->d_name, ".") || strequ(e->d_name, ".."))
      continue;
    names.push_back(e->d_name);
  }
  closedir(d);
  std::sort(names.begin(), names.end(), arc_walk_name_less);
  std::vector<LegacyWalkDirNode> subdirs;
  for (size_t i = 0; i < names.size(); i++) {
    std::string child_fs = dir_fs + "/" + names[i];
    std::string child_st = join_stored(dir_st, names[i].c_str());
    struct stat cst;
    if (lstat(child_fs.c_str(), &cst) != 0) {
      msg("WARNING: skip %s (%s)\n", child_fs.c_str(), strerror(errno));
      continue;
    }
    if (skip_arc && S_ISREG(cst.st_mode) && same_file(cst, *skip_arc))
      continue;
    if (skip_arc_path && S_ISREG(cst.st_mode) &&
        is_same_file_path(child_fs.c_str(), skip_arc_path))
      continue;
#ifndef _WIN32
    if (S_ISLNK(cst.st_mode)) {
      char target[PATH_MAX];
      ssize_t len = readlink(child_fs.c_str(), target, sizeof(target) - 1);
      if (len >= 0) {
        target[len] = '\0';
        add_symlink_entry(files, seen, child_fs.c_str(), child_st, cst, target,
                          ep, ex, inc, ap);
      } else {
        msg("WARNING: cannot readlink %s (%s)\n", child_fs.c_str(),
            strerror(errno));
      }
      continue;
    }
#endif
    if (S_ISREG(cst.st_mode)) {
      add_entry(files, seen, child_fs.c_str(), child_st, cst, 0, ep, ex, inc,
                ap);
    } else if (S_ISDIR(cst.st_mode)) {
      std::string ep_st = apply_ep(child_st, ep);
      if (!ap.empty() && !ep_st.empty())
        ep_st = join_stored(ap, ep_st.c_str());
      if (excluded(child_st, ex) || excluded(ep_st, ex))
        continue;
      if (include_dirs)
        add_entry(files, seen, child_fs.c_str(), child_st, cst, 1, ep, ex, inc,
                  ap);
      LegacyWalkDirNode sub = {child_fs, child_st};
      subdirs.push_back(sub);
    } else {
      msg("WARNING: skip non-regular %s\n", child_fs.c_str());
    }
  }
  for (size_t i = 0; i < subdirs.size(); i++) {
    legacy_walk_dir_children(files, seen, subdirs[i].fs, subdirs[i].st,
                             skip_arc, ep, ex, inc, ap, skip_arc_path,
                             include_dirs);
  }
}

static void walk_path(std::vector<FileRec> &files, std::set<std::string> &seen,
                      const char *fspath, const std::string &stored,
                      const struct stat *skip_arc, int recurse, int ep,
                      const std::vector<std::string> &ex,
                      const std::vector<std::string> &inc,
                      const std::string &ap, const char *skip_arc_path = NULL,
                      bool include_dirs = true) {
  struct stat st;
  if (lstat(fspath, &st) != 0) {
    msg("WARNING: skip %s (%s)\n", fspath, strerror(errno));
    return;
  }
  if (skip_arc && S_ISREG(st.st_mode) && same_file(st, *skip_arc))
    return;
  if (skip_arc_path && S_ISREG(st.st_mode) &&
      is_same_file_path(fspath, skip_arc_path))
    return;
#ifndef _WIN32
  if (S_ISLNK(st.st_mode)) {
    char target[PATH_MAX];
    ssize_t len = readlink(fspath, target, sizeof(target) - 1);
    if (len >= 0) {
      target[len] = '\0';
      add_symlink_entry(files, seen, fspath, stored, st, target, ep, ex, inc,
                        ap);
    } else {
      msg("WARNING: cannot readlink %s (%s)\n", fspath, strerror(errno));
    }
    return;
  }
#endif
  if (S_ISREG(st.st_mode)) {
    add_entry(files, seen, fspath, stored, st, 0, ep, ex, inc, ap);
    return;
  }
  if (!S_ISDIR(st.st_mode)) {
    msg("WARNING: skip non-regular %s\n", fspath);
    return;
  }

  std::string ep_stored = apply_ep(stored, ep);
  if (!ap.empty() && !ep_stored.empty())
    ep_stored = join_stored(ap, ep_stored.c_str());
  if (excluded(stored, ex) || excluded(ep_stored, ex))
    return;

  if (include_dirs)
    add_entry(files, seen, fspath, stored, st, 1, ep, ex, inc, ap);
  if (!recurse)
    return;
  if (!g_opt_nobitexact) {
    legacy_walk_dir_children(files, seen, fspath, stored, skip_arc, ep, ex, inc,
                             ap, skip_arc_path, include_dirs);
    return;
  }
  DIR *d = opendir(fspath);
  if (!d) {
    msg("WARNING: skip directory %s (%s)\n", fspath, strerror(errno));
    return;
  }
  while (struct dirent *e = readdir(d)) {
    if (strequ(e->d_name, ".") || strequ(e->d_name, ".."))
      continue;
    std::string child_fs = std::string(fspath) + "/" + e->d_name;
    walk_path(files, seen, child_fs.c_str(), join_stored(stored, e->d_name),
              skip_arc, recurse, ep, ex, inc, ap, skip_arc_path, include_dirs);
  }
  closedir(d);
}

static void walk_input(std::vector<FileRec> &files, std::set<std::string> &seen,
                       const std::string &raw_input,
                       const std::string &diskpath, const struct stat *skip_arc,
                       int recurse, int ep, const std::vector<std::string> &ex,
                       const std::vector<std::string> &inc,
                       const std::string &ap, const char *skip_arc_path,
                       bool include_dirs = true) {
  std::string fspath = is_absolute_path(raw_input)
                           ? raw_input
                           : join_fspath(diskpath, raw_input);
  std::string stored = normalize_stored(raw_input.c_str());
  if (stored.empty()) {
    msg("WARNING: skip %s\n", raw_input.c_str());
    return;
  }

  // Check if raw_input contains wildcard characters
  if (raw_input.find('*') != std::string::npos ||
      raw_input.find('?') != std::string::npos) {
    size_t slash = raw_input.find_last_of("/\\");
    std::string rel_dir =
        (slash != std::string::npos) ? raw_input.substr(0, slash) : "";
    std::string pattern =
        (slash != std::string::npos) ? raw_input.substr(slash + 1) : raw_input;

    std::string fs_dir =
        is_absolute_path(rel_dir) ? rel_dir : join_fspath(diskpath, rel_dir);
    if (fs_dir.empty())
      fs_dir = ".";

    DIR *d = opendir(fs_dir.c_str());
    if (!d) {
      msg("WARNING: cannot open directory %s (%s)\n", fs_dir.c_str(),
          strerror(errno));
      return;
    }
    std::vector<std::string> matches;
    while (struct dirent *e = readdir(d)) {
      if (strequ(e->d_name, ".") || strequ(e->d_name, ".."))
        continue;
      if (glob_match(pattern.c_str(), e->d_name)) {
        if (!g_opt_nobitexact) {
          matches.push_back(e->d_name);
        } else {
          std::string child_raw =
              rel_dir.empty() ? e->d_name : (rel_dir + "/" + e->d_name);
          std::string child_fs = fs_dir + "/" + e->d_name;
          std::string child_stored = normalize_stored(child_raw.c_str());
          walk_path(files, seen, child_fs.c_str(), child_stored, skip_arc,
                    recurse, ep, ex, inc, ap, skip_arc_path, include_dirs);
        }
      }
    }
    closedir(d);
    if (!g_opt_nobitexact) {
      std::sort(matches.begin(), matches.end(), arc_walk_name_less);
      for (size_t i = 0; i < matches.size(); i++) {
        std::string child_raw =
            rel_dir.empty() ? matches[i] : (rel_dir + "/" + matches[i]);
        std::string child_fs = fs_dir + "/" + matches[i];
        std::string child_stored = normalize_stored(child_raw.c_str());
        walk_path(files, seen, child_fs.c_str(), child_stored, skip_arc,
                  recurse, ep, ex, inc, ap, skip_arc_path, include_dirs);
      }
    }
    return;
  }

  walk_path(files, seen, fspath.c_str(), stored, skip_arc, recurse, ep, ex, inc,
            ap, skip_arc_path, include_dirs);
}

struct LegacyInputItem {
  bool is_dir;
  std::string key_dir;
  std::string key_base;
  std::string raw;
  std::string fspath;
  std::string stored;
};

struct LegacyInputIdxLess {
  const std::vector<LegacyInputItem> *items;
  explicit LegacyInputIdxLess(const std::vector<LegacyInputItem> *it)
      : items(it) {}
  bool operator()(size_t ia, size_t ib) const {
    const LegacyInputItem &a = (*items)[ia];
    const LegacyInputItem &b = (*items)[ib];
    if (arc_walk_name_less(a.key_dir, b.key_dir))
      return true;
    if (arc_walk_name_less(b.key_dir, a.key_dir))
      return false;
    if (!a.is_dir && !b.is_dir)
      return arc_walk_name_less(a.key_base, b.key_base);
    return false;
  }
};

/* Matches Haskell FileInfo.hs find_filter_and_process_files: directory roots
 * themselves are emitted in CLI arg order first, then inputs/subtrees are
 * grouped by parent directory and walked in case-insensitive alphabetical
 * order. */
static void
collect_inputs(std::vector<FileRec> &files, std::set<std::string> &seen,
               const std::vector<std::string> &inputs,
               const std::string &diskpath, const struct stat *skip_arc,
               int recurse, int ep, const std::vector<std::string> &ex,
               const std::vector<std::string> &inc, const std::string &ap,
               const char *skip_arc_path, bool include_dirs = true) {
  if (g_opt_nobitexact) {
    for (size_t i = 0; i < inputs.size(); i++) {
      walk_input(files, seen, inputs[i], diskpath, skip_arc, recurse, ep, ex,
                 inc, ap, skip_arc_path, include_dirs);
    }
    return;
  }
  std::vector<LegacyInputItem> items;
  items.reserve(inputs.size());
  for (size_t i = 0; i < inputs.size(); i++) {
    const std::string &raw = inputs[i];
    bool has_wild = (raw.find('*') != std::string::npos ||
                     raw.find('?') != std::string::npos);
    std::string fspath =
        is_absolute_path(raw) ? raw : join_fspath(diskpath, raw);
    std::string stored = normalize_stored(raw.c_str());
    struct stat st;
    if (!has_wild && !stored.empty() && lstat(fspath.c_str(), &st) == 0 &&
        S_ISDIR(st.st_mode)) {
      walk_path(files, seen, fspath.c_str(), stored, skip_arc, 0, ep, ex, inc,
                ap, skip_arc_path, include_dirs);
      LegacyInputItem it;
      it.is_dir = true;
      it.key_dir = stored;
      it.raw = raw;
      it.fspath = fspath;
      it.stored = stored;
      items.push_back(it);
    } else {
      LegacyInputItem it;
      it.is_dir = false;
      std::string norm = stored;
      size_t sl = norm.find_last_of('/');
      if (sl != std::string::npos) {
        it.key_dir = norm.substr(0, sl);
        it.key_base = norm.substr(sl + 1);
      } else {
        it.key_base = norm;
      }
      it.raw = raw;
      items.push_back(it);
    }
  }
  std::vector<size_t> item_order = make_identity_order(items.size());
  std::stable_sort(item_order.begin(), item_order.end(),
                   LegacyInputIdxLess(&items));
  for (size_t oi = 0; oi < item_order.size(); oi++) {
    const LegacyInputItem &it = items[item_order[oi]];
    if (it.is_dir) {
      if (recurse) {
        std::string ep_st = apply_ep(it.stored, ep);
        if (!ap.empty() && !ep_st.empty())
          ep_st = join_stored(ap, ep_st.c_str());
        if (!excluded(it.stored, ex) && !excluded(ep_st, ex)) {
          legacy_walk_dir_children(files, seen, it.fspath, it.stored, skip_arc,
                                   ep, ex, inc, ap, skip_arc_path,
                                   include_dirs);
        }
      }
    } else {
      walk_input(files, seen, it.raw, diskpath, skip_arc, recurse, ep, ex, inc,
                 ap, skip_arc_path, include_dirs);
    }
  }
}

static BlockInfo write_control_block(VolumeWriter *out, int type,
                                     const char *compress_method,
                                     const char *store_method,
                                     ByteWriter &content) {
  BlockInfo b;
  memset(&b, 0, sizeof(b));
  b.type = type;
  strncopy(b.compressor, (char *)store_method, MAX_METHOD_STRLEN);
  b.pos = out->tell();
  b.origsize = (FILESIZE)content.size();
  CHECK(content.size() <= (size_t)UINT_MAX,
        (s, "ERROR: control block exceeds 4 GiB limit"));
  b.crc = content.size() ? CalcCRC(content.data(), (uint)content.size()) : 0;

  MemInFileOut ctx;
  ctx.in = (const char *)content.data();
  ctx.in_left = (int)content.size();
  ctx.out = out;
  ctx.written = 0;
  int rc = MultiCompress((char *)compress_method, mem_callback, &ctx);
  CHECK(rc >= 0, (s, "ERROR: compression failed (%d) method \"%s\"", rc,
                  store_method));
  b.compsize = (FILESIZE)ctx.written;

  ByteWriter d;
  d.write_u32(aSIGNATURE);
  d.writeInteger((uint64)type);
  d.writeString(b.compressor);
  d.writeInteger((uint64)b.origsize);
  d.writeInteger((uint64)b.compsize);
  d.write_u32(b.crc);
  uint dcrc = CalcCRC(d.data(), (uint)d.size());
  d.write_u32(dcrc);
  CHECK(out->write(d.data(), d.size()), (s, "ERROR: archive write failed"));
  return b;
}

static BlockInfo write_control_block(VolumeWriter *out, int type,
                                     const char *method, ByteWriter &content) {
  return write_control_block(out, type, method, method, content);
}

struct DataBlockRec {
  BlockInfo info;
  int start;
  int count;
};

static void write_dir_block(ByteWriter &w, std::vector<DataBlockRec> &blocks,
                            std::vector<FileRec> &files, FILESIZE dir_pos) {
  int nfiles = (int)files.size();
  int nblocks = (int)blocks.size();
  w.writeInteger((uint64)nblocks);
  for (int i = 0; i < nblocks; i++)
    w.writeInteger((uint64)blocks[i].count);
  for (int i = 0; i < nblocks; i++)
    w.writeString(blocks[i].info.compressor);
  for (int i = 0; i < nblocks; i++)
    w.writeInteger((uint64)(dir_pos - blocks[i].info.pos));
  for (int i = 0; i < nblocks; i++)
    w.writeInteger((uint64)blocks[i].info.compsize);

  std::vector<std::string> dirs;
  std::vector<int> dir_numbers;
  std::unordered_map<std::string, int> dir_map;
  dirs.reserve((size_t)nfiles);
  dir_numbers.reserve((size_t)nfiles);
  for (int i = 0; i < nfiles; i++) {
    std::unordered_map<std::string, int>::iterator it = dir_map.find(files[i].dir);
    int found;
    if (it != dir_map.end()) {
      found = it->second;
    } else {
      found = (int)dirs.size();
      dir_map.insert(std::make_pair(files[i].dir, found));
      dirs.push_back(files[i].dir);
    }
    dir_numbers.push_back(found);
  }

  w.writeInteger((uint64)dirs.size());
  for (size_t i = 0; i < dirs.size(); i++)
    w.writeString(dirs[i].c_str());

  for (int i = 0; i < nfiles; i++)
    w.writeString(files[i].name.c_str());
  for (int i = 0; i < nfiles; i++)
    w.writeInteger((uint64)dir_numbers[i]);
  for (int i = 0; i < nfiles; i++)
    w.writeInteger(files[i].size);
  for (int i = 0; i < nfiles; i++)
    w.write_u32(files[i].mtime);
  for (int i = 0; i < nfiles; i++)
    w.write_u8(files[i].isdir);
  for (int i = 0; i < nfiles; i++)
    w.write_u32(files[i].crc);

  bool need_posix = false;
  bool any_symlink = false;
  for (int i = 0; i < nfiles; i++) {
    uint32 def = files[i].isdir ? 0755u : 0644u;
    if ((files[i].mode & 07777) != def)
      need_posix = true;
    if (files[i].is_symlink)
      any_symlink = true;
  }
  if (need_posix) {
    w.writeInteger(1);
    w.writeInteger((uint64)nfiles);
    for (int i = 0; i < nfiles; i++)
      w.write_u32(files[i].mode);
  }
  if (any_symlink) {
    w.writeInteger(2);
    w.writeInteger((uint64)nfiles);
    for (int i = 0; i < nfiles; i++)
      w.writeString(files[i].is_symlink ? files[i].symlink_target.c_str() : "");
  }
  w.writeInteger(0);
}

static void write_footer(ByteWriter &w, BlockInfo *blocks, int nblocks,
                         FILESIZE footer_pos, const std::string &comment,
                         const std::string &rr_settings = std::string()) {
  w.writeInteger((uint64)nblocks);
  for (int i = 0; i < nblocks; i++) {
    BlockInfo &b = blocks[i];
    w.writeInteger((uint64)b.type);
    w.writeString(b.compressor);
    w.writeInteger((uint64)(footer_pos - b.pos));
    w.writeInteger((uint64)b.origsize);
    w.writeInteger((uint64)b.compsize);
    w.write_u32(b.crc);
  }
  w.write_u8((uint8)(g_opt_locked_write ? 1 : 0));
  w.writeInteger(0);
  w.writeString(rr_settings.c_str());
  w.writeInteger((uint64)comment.size());
  if (!comment.empty())
    w.write_raw(comment.data(), comment.size());
}

struct MemInVecOut {
  const char *in;
  int in_left;
  std::vector<uint8_t> *out;
};

static int mem_to_vec_callback(const char *what, void *buf, int size,
                               void *auxdata) {
  MemInVecOut *ctx = (MemInVecOut *)auxdata;
  if (strequ(what, "read")) {
    int n = (size < ctx->in_left) ? size : ctx->in_left;
    if (n > 0) {
      memcpy(buf, ctx->in, (size_t)n);
      ctx->in += n;
      ctx->in_left -= n;
    }
    return n;
  }
  if (strequ(what, "write")) {
    if (size > 0) {
      const uint8_t *p = (const uint8_t *)buf;
      ctx->out->insert(ctx->out->end(), p, p + size);
    }
    return size;
  }
  return FREEARC_OK;
}

static void serialize_control_block_to_mem(int type,
                                           const char *compress_method,
                                           const char *store_method,
                                           ByteWriter &content,
                                           std::vector<uint8_t> &wire_out) {
  wire_out.clear();
  CHECK(content.size() <= (size_t)UINT_MAX,
        (s, "ERROR: control block exceeds 4 GiB limit"));
  uint32 crc = content.size() ? CalcCRC(content.data(), (uint)content.size()) : 0;
  MemInVecOut ctx;
  ctx.in = (const char *)content.data();
  ctx.in_left = (int)content.size();
  ctx.out = &wire_out;
  int rc = MultiCompress((char *)compress_method, mem_to_vec_callback, &ctx);
  CHECK(rc >= 0, (s, "ERROR: compression failed (%d) method \"%s\"", rc,
                  store_method));
  FILESIZE compsize = (FILESIZE)wire_out.size();

  ByteWriter d;
  d.write_u32(aSIGNATURE);
  d.writeInteger((uint64)type);
  d.writeString(store_method);
  d.writeInteger((uint64)content.size());
  d.writeInteger((uint64)compsize);
  d.write_u32(crc);
  uint dcrc = CalcCRC(d.data(), (uint)d.size());
  d.write_u32(dcrc);
  const uint8_t *dp = (const uint8_t *)d.data();
  wire_out.insert(wire_out.end(), dp, dp + d.size());
}

static bool vol_rr_read_cb(void *ctx, uint64_t offset, uint8_t *buf,
                           size_t len) {
  return ((VolumeWriter *)ctx)->read_written_range(offset, buf, len);
}

static bool vol_rr_emit_cb(void *ctx, const uint8_t *buf, size_t len) {
  return ((VolumeWriter *)ctx)->write(buf, len);
}

static void write_recovery_and_footer(
    VolumeWriter &out, const BlockInfo &header_block, const BlockInfo &dir_block,
    const char *footer_compress_m, const char *footer_store_m,
    const std::string &comment, const std::string &rr_spec) {
  if (rr_spec.empty()) {
    FILESIZE footer_pos = out.tell();
    BlockInfo control[2];
    control[0] = header_block;
    control[1] = dir_block;
    ByteWriter footer;
    write_footer(footer, control, 2, footer_pos, comment);
    write_control_block(&out, FOOTER_BLOCK, footer_compress_m, footer_store_m,
                        footer);
    return;
  }

  uint64_t rec_pos = (uint64_t)out.tell();
  RecoveryPlan plan;
  std::vector<uint8_t> footer_wire;
  uint64_t tail_est = 512;
  bool converged = false;
  for (int iter = 0; iter < 8; iter++) {
    CHECK(recovery_make_plan(rec_pos, tail_est, rr_spec, plan),
          (s, "ERROR: invalid recovery record specification '%s'",
           rr_spec.c_str()));

    BlockInfo rec_block;
    memset(&rec_block, 0, sizeof(rec_block));
    rec_block.type = RECOVERY_BLOCK;
    strncopy(rec_block.compressor, (char *)"storing", MAX_METHOD_STRLEN);
    rec_block.pos = (FILESIZE)rec_pos;
    rec_block.origsize = (FILESIZE)plan.rec_len;
    rec_block.compsize = (FILESIZE)plan.rec_len;
    rec_block.crc = 0;

    FILESIZE footer_pos =
        (FILESIZE)(rec_pos + plan.rec_len + plan.rec_descr_len);
    BlockInfo control[3];
    control[0] = header_block;
    control[1] = dir_block;
    control[2] = rec_block;
    ByteWriter footer;
    write_footer(footer, control, 3, footer_pos, comment, rr_spec);
    serialize_control_block_to_mem(FOOTER_BLOCK, footer_compress_m,
                                   footer_store_m, footer, footer_wire);

    RecoveryPlan plan2;
    CHECK(recovery_make_plan(rec_pos, footer_wire.size(), rr_spec, plan2),
          (s, "ERROR: invalid recovery record specification '%s'",
           rr_spec.c_str()));
    if (plan2.rec_len == plan.rec_len &&
        plan2.rec_descr_len == plan.rec_descr_len) {
      plan = plan2;
      converged = true;
      break;
    }
    tail_est = footer_wire.size();
    plan = plan2;
  }
  CHECK(converged,
        (s, "ERROR: recovery footer plan failed to converge"));

  uint32_t payload_crc = 0;
  std::string rr_err;
  CHECK(recovery_build_payload(plan, vol_rr_read_cb, &out,
                               footer_wire.empty() ? NULL : &footer_wire[0],
                               vol_rr_emit_cb, &out, payload_crc, rr_err),
        (s, "ERROR: %s", rr_err.c_str()));

  std::vector<uint8_t> rec_descr;
  recovery_encode_local_descr(plan.rec_len, payload_crc, rec_descr);
  CHECK(out.write(&rec_descr[0], rec_descr.size()),
        (s, "ERROR: archive write failed (recovery descriptor)"));
  CHECK(out.write(&footer_wire[0], footer_wire.size()),
        (s, "ERROR: archive write failed (footer block)"));

  if (!g_quiet) {
    msg("Added Reed-Solomon recovery record: %llu bytes (%u parity x %llu "
        "stripe(s) x %u B sectors, spec=%s)\n",
        (unsigned long long)plan.rec_len, (unsigned)plan.parity,
        (unsigned long long)plan.stripes, (unsigned)plan.sector_size,
        rr_spec.c_str());
  }
}

static std::string format_human_bytes(uint64 bytes) {
  char buf[64];
  const double kib = 1024.0;
  const double mib = kib * 1024.0;
  const double gib = mib * 1024.0;
  if ((double)bytes >= gib)
    snprintf(buf, sizeof(buf), "%.1f GiB", (double)bytes / gib);
  else if ((double)bytes >= mib)
    snprintf(buf, sizeof(buf), "%.1f MiB", (double)bytes / mib);
  else if ((double)bytes >= kib)
    snprintf(buf, sizeof(buf), "%.1f KiB", (double)bytes / kib);
  else
    snprintf(buf, sizeof(buf), "%llu B", (unsigned long long)bytes);
  return buf;
}

static std::string get_default_system_temp_dir() {
#ifdef _WIN32
  wchar_t tmp_dir[MAX_PATH];
  DWORD len = GetTempPathW(MAX_PATH, tmp_dir);
  if (len > 0 && len < MAX_PATH)
    return win_wide_to_utf8(tmp_dir);
  return ".";
#else
  const char *env = getenv("TMPDIR");
  if (env && env[0])
    return env;
  return "/tmp";
#endif
}

static std::string get_parent_dir_for_probe(const std::string &path) {
  size_t slash = path.find_last_of("/\\");
  if (slash == std::string::npos)
    return ".";
  if (slash == 0)
    return path.substr(0, 1);
#ifdef _WIN32
  if (slash == 2 && path.size() >= 3 && path[1] == ':')
    return path.substr(0, 3);
#endif
  return path.substr(0, slash);
}

static bool get_dir_free_space(const std::string &dir, uint64 &free_bytes) {
  free_bytes = 0;
  if (dir.empty())
    return false;
#ifdef _WIN32
  std::wstring wdir = win_utf8_to_wide(dir.c_str());
  if (wdir.empty())
    return false;
  ULARGE_INTEGER avail;
  if (!GetDiskFreeSpaceExW(wdir.c_str(), &avail, NULL, NULL))
    return false;
  free_bytes = (uint64)avail.QuadPart;
  return true;
#else
  struct statvfs vfs;
  if (statvfs(dir.c_str(), &vfs) != 0)
    return false;
  free_bytes = (uint64)vfs.f_bavail * (uint64)vfs.f_frsize;
  return true;
#endif
}

static bool dirs_on_same_volume(const std::string &a, const std::string &b) {
#ifdef _WIN32
  std::wstring wa = win_utf8_to_wide(a.c_str());
  std::wstring wb = win_utf8_to_wide(b.c_str());
  if (wa.empty() || wb.empty())
    return false;
  wchar_t vol_a[MAX_PATH], vol_b[MAX_PATH];
  if (!GetVolumePathNameW(wa.c_str(), vol_a, MAX_PATH) ||
      !GetVolumePathNameW(wb.c_str(), vol_b, MAX_PATH))
    return false;
  return _wcsicmp(vol_a, vol_b) == 0;
#else
  struct stat sa, sb;
  if (stat(a.c_str(), &sa) != 0 || stat(b.c_str(), &sb) != 0)
    return false;
  return sa.st_dev == sb.st_dev;
#endif
}

static void choose_block_temp_dir(const std::string &archive_path,
                                  const std::vector<BlockTask> &tasks,
                                  const FileRec *files,
                                  bool first_streams_direct) {
  uint64 buffered_upper_bound = 0;
  size_t first_idx = first_streams_direct ? 1 : 0;
  for (size_t i = first_idx; i < tasks.size(); i++) {
    for (int k = 0; k < tasks[i].count; k++)
      buffered_upper_bound += files[tasks[i].start + k].size;
  }

  g_effective_block_temp_dir = g_work_dir;

  // Buffers <= 16 MiB stay in RAM inside TempBlockWriter.
  const uint64 kMemCap = 16ull * 1024ull * 1024ull;
  if (buffered_upper_bound <= kMemCap)
    return;

  if (!g_work_dir.empty()) {
    uint64 free_bytes = 0;
    if (get_dir_free_space(g_work_dir, free_bytes) &&
        free_bytes < buffered_upper_bound) {
      msg("WARNING: temp dir \"%s\" has only %s free (up to %s may be needed "
          "for parallel block buffering).\n",
          g_work_dir.c_str(), format_human_bytes(free_bytes).c_str(),
          format_human_bytes(buffered_upper_bound).c_str());
    }
    return;
  }

  std::string sys_tmp = get_default_system_temp_dir();
  std::string arc_dir = get_parent_dir_for_probe(archive_path);
  uint64 tmp_free = 0, arc_free = 0;
  bool tmp_ok = get_dir_free_space(sys_tmp, tmp_free);
  bool arc_ok = get_dir_free_space(arc_dir, arc_free);

  if (tmp_ok && tmp_free < buffered_upper_bound) {
    bool same_vol = dirs_on_same_volume(sys_tmp, arc_dir);
    if (arc_ok && !same_vol && arc_free > tmp_free) {
      g_effective_block_temp_dir = arc_dir;
      msg("WARNING: temp dir \"%s\" has only %s free (up to %s may be needed "
          "for parallel block buffering); falling back to archive directory "
          "\"%s\" (%s free). Use -w <dir> to override.\n",
          sys_tmp.c_str(), format_human_bytes(tmp_free).c_str(),
          format_human_bytes(buffered_upper_bound).c_str(), arc_dir.c_str(),
          format_human_bytes(arc_free).c_str());
    } else {
      msg("WARNING: temp dir \"%s\" has only %s free (up to %s may be needed "
          "for parallel block buffering). Use -w <dir> to specify a temp "
          "directory with more free space.\n",
          sys_tmp.c_str(), format_human_bytes(tmp_free).c_str(),
          format_human_bytes(buffered_upper_bound).c_str());
    }
  }
}

#ifdef _WIN32
static FILE *open_temp_block_win(const wchar_t *dir, std::string &out_path) {
  wchar_t tmp_file[MAX_PATH];
  if (!GetTempFileNameW(dir, L"arc", 0, tmp_file))
    return NULL;
  HANDLE h =
      CreateFileW(tmp_file, GENERIC_READ | GENERIC_WRITE,
                  FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                  FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
  if (h == INVALID_HANDLE_VALUE) {
    DeleteFileW(tmp_file);
    return NULL;
  }
  int fd = _open_osfhandle((intptr_t)h, _O_RDWR | _O_BINARY);
  if (fd < 0) {
    CloseHandle(h);
    return NULL;
  }
  FILE *fp = _fdopen(fd, "w+b");
  if (!fp) {
    _close(fd);
    return NULL;
  }
  out_path = win_wide_to_utf8(tmp_file);
  return fp;
}
#else
static FILE *open_temp_block_posix(const char *dir, std::string &out_path) {
  if (!dir || !dir[0])
    return NULL;
  char temp_template[MY_FILENAME_MAX];
  int n = snprintf(temp_template, sizeof(temp_template), "%s/arc_block_XXXXXX",
                   dir);
  if (n <= 0 || (size_t)n >= sizeof(temp_template))
    return NULL;
  int fd = mkstemp(temp_template);
  if (fd < 0)
    return NULL;
  FILE *fp = fdopen(fd, "w+b");
  if (!fp) {
    close(fd);
    unlink(temp_template);
    return NULL;
  }
  // Unlink immediately so the kernel reclaims the file on exit, crash, or kill.
  unlink(temp_template);
  out_path = temp_template;
  return fp;
}
#endif

class TempBlockWriter : public IArchiveWriter {
public:
  std::vector<char> mem_buf;
  FILE *temp_file;
  std::string temp_path;
  uint64 written;

  TempBlockWriter() : temp_file(NULL), written(0) {}
  virtual ~TempBlockWriter() {
    if (temp_file) {
      fclose(temp_file);
      temp_file = NULL;
    }
    temp_path.clear();
  }

  virtual bool write(const void *buf, size_t n) {
    if (n == 0)
      return true;
    const char *p = (const char *)buf;
    if (!temp_file && written + n <= 16 * 1024 * 1024) {
      size_t old_size = mem_buf.size();
      mem_buf.resize(old_size + n);
      memcpy(&mem_buf[old_size], p, n);
      written += n;
      return true;
    }
    if (!temp_file) {
#ifdef _WIN32
      wchar_t tmp_dir[MAX_PATH];
      const std::string &pref = g_effective_block_temp_dir.empty()
                                    ? g_work_dir
                                    : g_effective_block_temp_dir;
      if (!pref.empty()) {
        std::wstring wwork = win_utf8_to_wide(pref.c_str());
        wcsncpy(tmp_dir, wwork.c_str(), MAX_PATH - 1);
        tmp_dir[MAX_PATH - 1] = L'\0';
        temp_file = open_temp_block_win(tmp_dir, temp_path);
      }
      if (!temp_file) {
        DWORD len = GetTempPathW(MAX_PATH, tmp_dir);
        if (len > 0 && len < MAX_PATH)
          temp_file = open_temp_block_win(tmp_dir, temp_path);
      }
#else
      const std::string &pref = g_effective_block_temp_dir.empty()
                                    ? g_work_dir
                                    : g_effective_block_temp_dir;
      if (!pref.empty())
        temp_file = open_temp_block_posix(pref.c_str(), temp_path);
      if (!temp_file) {
        std::string sys_tmp = get_default_system_temp_dir();
        temp_file = open_temp_block_posix(sys_tmp.c_str(), temp_path);
      }
      if (!temp_file)
        temp_file = open_temp_block_posix("/tmp", temp_path);
#endif
      if (!temp_file) {
        msg("ERROR: failed to create temporary block file\n");
        return false;
      }
      if (!mem_buf.empty()) {
        size_t sz = mem_buf.size();
        if (fwrite(&mem_buf[0], 1, sz, temp_file) != sz) {
          msg("ERROR: failed to write %llu bytes to temporary file %s (disk "
              "full?)\n",
              (unsigned long long)sz, temp_path.c_str());
          fclose(temp_file);
          temp_file = NULL;
          temp_path.clear();
          return false;
        }
        mem_buf.clear();
        std::vector<char>().swap(mem_buf);
      }
    }
    const size_t CHUNK = 16 * 1024 * 1024;
    size_t to_write = n;
    const char *ptr = p;
    while (to_write > 0) {
      size_t cur = to_write < CHUNK ? to_write : CHUNK;
      size_t written_now = fwrite(ptr, 1, cur, temp_file);
      if (written_now != cur) {
        msg("ERROR: failed to write %llu bytes to temporary file %s (disk "
            "full?)\n",
            (unsigned long long)cur, temp_path.c_str());
        fclose(temp_file);
        temp_file = NULL;
        temp_path.clear();
        return false;
      }
      ptr += cur;
      to_write -= cur;
    }
    written += n;
    return true;
  }

  virtual FILESIZE tell() const { return (FILESIZE)written; }

  bool copy_to(VolumeWriter *out) {
    if (!mem_buf.empty()) {
      bool ok = out->write(&mem_buf[0], mem_buf.size());
      mem_buf.clear();
      std::vector<char>().swap(mem_buf);
      return ok;
    }
    if (temp_file) {
      fflush(temp_file);
      fseek(temp_file, 0, SEEK_SET);
      const size_t COPY_BUF = 1024 * 1024;
      std::vector<char> buf(COPY_BUF);
      size_t nr;
      while ((nr = fread(&buf[0], 1, COPY_BUF, temp_file)) > 0) {
        if (!out->write(&buf[0], nr)) {
          fclose(temp_file);
          temp_file = NULL;
          temp_path.clear();
          return false;
        }
      }
      bool read_ok = !ferror(temp_file);
      fclose(temp_file);
      temp_file = NULL;
      temp_path.clear();
      return read_ok;
    }
    return true;
  }
};

static BlockInfo compress_range(IArchiveWriter *out, const char *method,
                                const char *password, const char *algorithm,
                                FileRec *files, int start, int count,
                                bool allow_io_pipeline = true) {
  uint64 orig = 0;
  for (int i = 0; i < count; i++)
    orig += files[start + i].size;
  std::string prepared = canonize_method_chain(
      method ? method : aNO_COMPRESSION, haskell_dict_limit((FILESIZE)orig));
  char compress_m[MAX_METHOD_STRLEN], store_m[MAX_METHOD_STRLEN];
  compress_m[0] = 0;
  store_m[0] = 0;
  struct CmpBufWiper {
    char *p;
    size_t n;
    ~CmpBufWiper() {
      volatile char *vp = (volatile char *)p;
      for (size_t k = 0; k < n; k++) vp[k] = 0;
    }
  } _cm_wiper = {compress_m, sizeof(compress_m)}, _sm_wiper = {store_m, sizeof(store_m)};
  if (g_has_data_secret)
    wrap_encryption_bytes(prepared.c_str(), g_data_secret.data(),
                          g_data_secret.size(), algorithm, compress_m, store_m);
  else
    wrap_encryption(prepared.c_str(), password, algorithm, compress_m, store_m);
  BlockInfo b;
  memset(&b, 0, sizeof(b));
  b.type = DATA_BLOCK;
  strncopy(b.compressor, (char *)purify_stored_method(store_m).c_str(),
           MAX_METHOD_STRLEN);
  b.pos = out->tell();
  b.origsize = (FILESIZE)orig;

  if (orig == 0) {
    for (int i = 0; i < count; i++)
      files[start + i].crc = 0;
    b.compsize = 0;
    b.crc = 0;
    return b;
  }

  // Single-threaded explicitly (-mt1), tiny volume (<64KB), or pipeline
  // disabled (parallel worker)
  if (!allow_io_pipeline || GetCompressionThreads() <= 1 || orig < 65536) {
    SolidInFileOut sctx;
    memset(&sctx, 0, sizeof(sctx));
    sctx.files = files;
    sctx.nfiles = start + count;
    sctx.idx = start;
    sctx.end = start + count;
    sctx.cur = NULL;
    sctx.out = out;
    sctx.written = 0;
    int rc = MultiCompress(compress_m, solid_callback, &sctx);
    if (sctx.cur)
      fclose(sctx.cur);
    CHECK(rc >= 0, (s, "ERROR: data compression failed (%d) method \"%s\"", rc,
                    store_m));
    b.compsize = (FILESIZE)sctx.written;
    b.crc = 0;
    return b;
  }

  // --- Pipeline Asynchrone I/O (§2.3) ---
  const size_t QUEUE_DEPTH = 4;
  const size_t CHUNK_SIZE = 1024 * 1024; // 1 MB

  ArcChunkQueue in_queue(QUEUE_DEPTH);
  ArcChunkQueue free_in_chunks(QUEUE_DEPTH);
  for (size_t i = 0; i < QUEUE_DEPTH; i++) {
    free_in_chunks.push(new ArcChunk(CHUNK_SIZE));
  }

  ArcChunkQueue out_queue(QUEUE_DEPTH);
  ArcChunkQueue free_out_chunks(QUEUE_DEPTH);
  for (size_t i = 0; i < QUEUE_DEPTH; i++) {
    free_out_chunks.push(new ArcChunk(CHUNK_SIZE));
  }

  PipeReaderContext reader_ctx;
  reader_ctx.files = files;
  reader_ctx.idx = start;
  reader_ctx.end = start + count;
  reader_ctx.in_queue = &in_queue;
  reader_ctx.free_in_chunks = &free_in_chunks;
  reader_ctx.error_code = 0;
  reader_ctx.done = false;

  PipeWriterContext writer_ctx;
  writer_ctx.out = out;
  writer_ctx.out_queue = &out_queue;
  writer_ctx.free_out_chunks = &free_out_chunks;
  writer_ctx.written = 0;
  writer_ctx.error_code = 0;
  writer_ctx.done = false;

  PipelinedCallbackState cb_state;
  cb_state.reader_ctx = &reader_ctx;
  cb_state.writer_ctx = &writer_ctx;
  cb_state.cur_in_chunk = NULL;
  cb_state.in_eof = false;

  ArcThread reader_th =
      arc_spawn_thread((ArcThreadFunc)pipe_reader_func, &reader_ctx);
  ArcThread writer_th =
      arc_spawn_thread((ArcThreadFunc)pipe_writer_func, &writer_ctx);
  if (!reader_th || !writer_th) {
    in_queue.stop();
    free_in_chunks.stop();
    out_queue.stop();
    free_out_chunks.stop();
    if (reader_th) arc_wait_thread(reader_th);
    if (writer_th) arc_wait_thread(writer_th);
    CHECK(false, (s, "ERROR: failed to spawn compression I/O pipeline threads"));
  }

  int rc = MultiCompress(compress_m, pipelined_solid_callback, &cb_state);

  // Signal completion to Reader and Writer
  in_queue.stop();
  free_in_chunks.stop();

  ArcChunk *out_eof = new ArcChunk();
  out_eof->is_eof = true;
  out_eof->size = 0;
  out_queue.push(out_eof);

  arc_wait_thread(reader_th);
  arc_wait_thread(writer_th);

  out_queue.stop();
  free_out_chunks.stop();

  if (cb_state.cur_in_chunk) {
    delete cb_state.cur_in_chunk;
    cb_state.cur_in_chunk = NULL;
  }
  free_in_chunks.clear_and_delete();
  free_out_chunks.clear_and_delete();
  in_queue.clear_and_delete();
  out_queue.clear_and_delete();

  CHECK(reader_ctx.error_code == 0,
        (s, "ERROR: data read failed (%d)", reader_ctx.error_code));
  CHECK(writer_ctx.error_code == 0,
        (s, "ERROR: data write failed (%d)", writer_ctx.error_code));
  CHECK(rc >= 0, (s, "ERROR: data compression failed (%d) method \"%s\"", rc,
                  store_m));

  b.compsize = (FILESIZE)writer_ctx.written;
  b.crc = 0;
  return b;
}

struct BlockCompressJob {
  int block_idx;
  int start;
  int count;
  std::string method;
  TempBlockWriter writer;
  BlockInfo info;
  int errcode;
  bool done;

  BlockCompressJob()
      : block_idx(0), start(0), count(0), errcode(0), done(false) {
    memset(&info, 0, sizeof(info));
  }
};

struct MultiBlockPoolContext {
  std::vector<BlockCompressJob *> *jobs;
  size_t next_job;
  size_t total_jobs;
  ArcMutex mutex;
  const char *method;
  const char *password;
  const char *algorithm;
  FileRec *files;
  volatile int global_error;
};

static ARC_THREAD_CALL block_worker_func(void *arg) {
  MultiBlockPoolContext *ctx = (MultiBlockPoolContext *)arg;
  while (true) {
    size_t idx;
    ctx->mutex.lock();
    if (ctx->global_error != 0 || ctx->next_job >= ctx->total_jobs) {
      ctx->mutex.unlock();
      break;
    }
    idx = ctx->next_job++;
    ctx->mutex.unlock();

    BlockCompressJob *job = (*ctx->jobs)[idx];
    const char *job_method =
        job->method.empty() ? ctx->method : job->method.c_str();
    job->info =
        compress_range(&job->writer, job_method, ctx->password, ctx->algorithm,
                       ctx->files, job->start, job->count, false);
    job->done = true;
  }
  return ARC_THREAD_RET_VAL;
}

/* PERF: parallel scheduler for the independent method groups of auto profiles
 * (-m1..-m5[x]).
 *
 * Each auto-profile group (text, binaries, media, ...) is compressed as its own
 * solid block with its own method chain, so the groups are independent and can
 * run concurrently. The archive stays bit-identical to sequential compression
 * because:
 *   - every group is compressed by exactly the same compress_range() call (same
 * method string, same thread count, same I/O pipeline) as in the sequential
 * path;
 *   - blocks are written to the archive in the original task order; block 0
 * streams directly into the archive, later blocks are buffered (memory, then
 * temp file) and appended in order;
 *   - codecs with process-global encoder state that carries across streams
 * (DICT keeps character statistics between calls) are never run concurrently
 * and keep their original relative order (ordered gate);
 *   - the 4x4 "compress_all_at_once" switch is thread-local (see
 * Compression.h). Concurrency is bounded by the -mt thread budget (number of
 * concurrent groups <= threads) and by a memory budget (-lc if given, else 3/4
 * of physical RAM): a group is only started while the estimated memory of the
 * running groups plus its own fits, or when nothing else is running. Groups are
 * admitted strictly in task order, which makes the gate deadlock-free. */
struct GroupCompressJob {
  int start;
  int count;
  std::string method;
  IArchiveWriter
      *direct_out; // non-NULL only for the first job: streams into the archive
  TempBlockWriter writer;
  BlockInfo info;
  int ordered_seq; // >= 0 for jobs that must not overlap and keep their order
  uint64 mem;      // estimated compression memory
  bool started;
  bool done;
  GroupCompressJob()
      : start(0), count(0), direct_out(NULL), ordered_seq(-1), mem(0),
        started(false), done(false) {}
};

struct GroupPoolContext {
  std::vector<GroupCompressJob *> *jobs;
  size_t next_job;
  int next_ordered_seq;
  int running;
  uint64 mem_in_use;
  uint64 mem_budget;
  ArcMutex mutex;
  ArcCond cond;
  const char *password;
  const char *algorithm;
  FileRec *files;
};

static bool method_has_global_stream_state(const std::string &mth) {
  return mth.find("dict") != std::string::npos ||
         mth.find("tta") != std::string::npos ||
         mth.find("mm") != std::string::npos;
}

static uint64 estimate_chain_compression_mem(const std::string &mth,
                                             uint64 orig) {
  std::string prepared =
      canonize_method_chain(mth, haskell_dict_limit((FILESIZE)orig));
  uint64 total = 0;
  size_t pos = 0;
  while (pos <= prepared.size()) {
    size_t plus = prepared.find('+', pos);
    std::string stage = prepared.substr(
        pos, plus == std::string::npos ? std::string::npos : plus - pos);
    if (!stage.empty()) {
      char buf[MAX_METHOD_STRLEN];
      strncopy(buf, (char *)stage.c_str(), MAX_METHOD_STRLEN);
      uint64 m = GetCompressionMem64(buf);
      if (m > 0)
        total += m;
    }
    if (plus == std::string::npos)
      break;
    pos = plus + 1;
  }
  return total;
}

static bool group_job_admissible(GroupPoolContext *ctx, GroupCompressJob *job) {
  if (job->ordered_seq >= 0 && job->ordered_seq != ctx->next_ordered_seq)
    return false;
  if (ctx->running > 0 && ctx->mem_in_use + job->mem > ctx->mem_budget)
    return false;
  return true;
}

/* PERF: pick the next group to start (caller holds ctx->mutex).
 * Groups are still admitted in task order, with one exception: a group that is
 * only waiting for its turn in the ordered gate (DICT/TTA/MM chains, see
 * method_has_global_stream_state) no longer blocks the independent groups
 * queued behind it. Before, e.g. in -m5, the $bmp group (mm+...) waited for the
 * $text group (dict+...) and, being next in line, held back the main LZMA group
 * until the whole text chain had finished, so the two longest groups ran one
 * after the other. Ordered groups keep their relative order and never overlap
 * (the gate is unchanged), a group blocked by the memory budget still blocks
 * everything behind it, and every group produces the same bytes whatever its
 * start time (blocks are appended to the archive in task order by
 * compress_groups_parallel), so the archive is unchanged. */
static GroupCompressJob *pick_group_job(GroupPoolContext *ctx) {
  std::vector<GroupCompressJob *> &jobs = *ctx->jobs;
  while (ctx->next_job < jobs.size() && jobs[ctx->next_job]->started)
    ctx->next_job++;
  for (size_t i = ctx->next_job; i < jobs.size(); i++) {
    GroupCompressJob *job = jobs[i];
    if (job->started)
      continue;
    if (group_job_admissible(ctx, job))
      return job;
    bool gated =
        job->ordered_seq >= 0 && job->ordered_seq != ctx->next_ordered_seq;
    if (!gated)
      return NULL; /* blocked by the memory budget: keep strict order behind it
                    */
  }
  return NULL;
}

static ARC_THREAD_CALL group_worker_func(void *arg) {
  GroupPoolContext *ctx = (GroupPoolContext *)arg;
  std::vector<GroupCompressJob *> &jobs = *ctx->jobs;
  ctx->mutex.lock();
  for (;;) {
    GroupCompressJob *job = NULL;
    for (;;) {
      job = pick_group_job(ctx);
      if (job || ctx->next_job >= jobs.size())
        break;
      ctx->cond.wait(ctx->mutex);
    }
    if (!job)
      break;
    job->started = true;
    ctx->running++;
    ctx->mem_in_use += job->mem;
    ctx->mutex.unlock();

    IArchiveWriter *dst = job->direct_out ? job->direct_out : &job->writer;
    job->info =
        compress_range(dst, job->method.c_str(), ctx->password, ctx->algorithm,
                       ctx->files, job->start, job->count, false);

    ctx->mutex.lock();
    ctx->running--;
    ctx->mem_in_use -= job->mem;
    if (job->ordered_seq >= 0)
      ctx->next_ordered_seq++;
    job->done = true;
    ctx->cond.broadcast();
  }
  ctx->mutex.unlock();
  return ARC_THREAD_RET_VAL;
}

static void compress_groups_parallel(VolumeWriter &out,
                                     std::vector<BlockTask> &tasks,
                                     const std::string &default_method,
                                     const char *password,
                                     const char *algorithm, FileRec *files,
                                     int threads, uint64 limit_comp_mem,
                                     std::vector<DataBlockRec> &data_blocks) {
  std::vector<GroupCompressJob *> jobs;
  int ordered = 0;
  for (size_t i = 0; i < tasks.size(); i++) {
    GroupCompressJob *job = new GroupCompressJob();
    job->start = tasks[i].start;
    job->count = tasks[i].count;
    job->method = tasks[i].method.empty() ? default_method : tasks[i].method;
    job->direct_out = (i == 0) ? (IArchiveWriter *)&out : NULL;
    if (method_has_global_stream_state(job->method))
      job->ordered_seq = ordered++;
    uint64 orig = 0;
    for (int k = 0; k < job->count; k++)
      orig += files[job->start + k].size;
    job->mem = estimate_chain_compression_mem(job->method, orig);
    jobs.push_back(job);
  }

  GroupPoolContext ctx;
  ctx.jobs = &jobs;
  ctx.next_job = 0;
  ctx.next_ordered_seq = 0;
  ctx.running = 0;
  ctx.mem_in_use = 0;
  ctx.mem_budget = default_parallel_mem_budget(limit_comp_mem);
  ctx.password = password;
  ctx.algorithm = algorithm;
  ctx.files = files;

  int num_workers = (int)std::min((size_t)threads, jobs.size());
  std::vector<ArcThread> workers;
  for (int w = 0; w < num_workers; w++) {
    ArcThread th = arc_spawn_thread((ArcThreadFunc)group_worker_func, &ctx);
    if (th) workers.push_back(th);
  }
  if (workers.empty())
    group_worker_func(&ctx);

  // Append finished blocks in task order as soon as each one (and all before
  // it) is done, which releases buffered output early while later groups are
  // still running.
  for (size_t i = 0; i < jobs.size(); i++) {
    GroupCompressJob *job = jobs[i];
    ctx.mutex.lock();
    while (!job->done)
      ctx.cond.wait(ctx.mutex);
    ctx.mutex.unlock();
    DataBlockRec rec;
    rec.start = job->start;
    rec.count = job->count;
    rec.info = job->info;
    if (!job->direct_out) {
      FILESIZE block_start_pos = out.tell();
      CHECK(job->writer.copy_to(&out),
            (s, "ERROR: writing block %d to archive failed", (int)i));
      rec.info.pos = block_start_pos;
    }
    data_blocks.push_back(rec);
  }
  for (size_t w = 0; w < workers.size(); w++)
    arc_wait_thread(workers[w]);
  for (size_t i = 0; i < jobs.size(); i++)
    delete jobs[i];
}

/* --- -nobitexact: balanced 4x4 chunking of LZMA streams ---
 *
 * 4x4 cuts its input into independent chunks of the inner dictionary size (96
 * MB for the -nobitexact LZMA profiles) and compresses them in parallel. Each
 * LZMA chunk is inherently sequential (about two cores: optimal parser + match
 * finder thread), so the wall time of a solid block is the time of its biggest
 * chunk. A 266 MB binary group gives 96+96+74 MB: three jobs on a 16-thread
 * machine, and the block lasts as long as one full 96 MB LZMA job.
 *
 * Knowing the size of the block, the chunk size is chosen so that:
 *  - the number of chunks never drops below the default one (ceil(size/dict));
 *  - when that leaves cores idle (fewer chunks than threads/2), extra chunks
 * are allowed as long as every chunk keeps at least 3/5 of the dictionary
 * (bounded ratio cost, measured < 0.1%);
 *  - the chunks have equal sizes (no long 96 MB job next to a short tail
 * chunk). Blocks that already give enough chunks, chunks with an explicit size
 * (4x4:b...) and other codecs are left untouched. Every chunk stays a standard
 * independent 4x4 LZMA chunk.
 */
static std::string nbx_balance_4x4_lzma(const std::string &chain, uint64 insize,
                                        int threads) {
  if (threads < 4)
    return chain;
  std::string out;
  size_t p = 0;
  while (p <= chain.size()) {
    size_t plus = chain.find('+', p);
    std::string stage = chain.substr(
        p, plus == std::string::npos ? std::string::npos : plus - p);
    if (stage.compare(0, 4, "4x4:") == 0) {
      // 4x4 parameters come first; the inner method starts at the first
      // non-numeric token
      size_t q = 4;
      bool explicit_block = false;
      int parsed_t = 0;
      while (q < stage.size()) {
        size_t colon = stage.find(':', q);
        std::string tok = stage.substr(
            q, colon == std::string::npos ? std::string::npos : colon - q);
        bool param = !tok.empty() &&
                     (isdigit((unsigned char)tok[0]) ||
                      (tok.size() > 1 && isdigit((unsigned char)tok[1])));
        if (!param)
          break;
        if (tok[0] == 't' && tok.size() > 1 && isdigit((unsigned char)tok[1])) {
          parsed_t = atoi(tok.c_str() + 1);
        } else if (isdigit((unsigned char)tok[0])) {
          char *end = NULL;
          long v = strtol(tok.c_str(), &end, 10);
          if (end && *end == '\0' && v > 0)
            parsed_t = (int)v;
          else
            explicit_block = true; // bare <size>
        } else if (tok[0] == 'b') {
          explicit_block = true; // b<size>
        }
        if (colon == std::string::npos) {
          q = stage.size();
          break;
        }
        q = colon + 1;
      }
      std::string inner = stage.substr(q);
      if (!explicit_block && inner.compare(0, 4, "lzma") == 0 && insize > 0) {
        char buf[MAX_METHOD_STRLEN];
        strncopy(buf, (char *)inner.c_str(), MAX_METHOD_STRLEN);
        uint64 dict = (uint64)GetDictionary(buf);
        if (dict >= 4 * mb) {
          std::string prefix_part = chain.substr(0, p);
          bool has_shrink = (prefix_part.find("rep:") != std::string::npos ||
                             prefix_part.find("dict:") != std::string::npos ||
                             prefix_part.find("lzp:") != std::string::npos);
          bool has_sparse_rep =
              (prefix_part.find(":l128:") != std::string::npos ||
               prefix_part.find(":l64:") != std::string::npos ||
               prefix_part.find(":l24:") != std::string::npos ||
               prefix_part.find(":128:") != std::string::npos ||
               prefix_part.find(":24:") != std::string::npos);
          uint64 est_in = insize;
          if (has_shrink && insize >= 64 * mb) {
            est_in = has_sparse_rep ? std::max<uint64>(1, (insize * 9) / 10)
                                    : std::max<uint64>(1, (insize * 17) / 20);
          }
          uint64 n0 = (est_in + dict - 1) / dict;
          uint64 slots =
              (uint64)(parsed_t > 0 ? parsed_t : std::max(1, threads));
          uint64 min_dict = std::max<uint64>(
              32 * mb, (((dict * 3 + 4) / 5 + mb - 1) / mb) * mb);
          uint64 chunk = 0;
          if (est_in <= dict && est_in < 24 * mb) {
            // Truly tiny block (< 24 MiB): drop 4x4 worker cap to :t1
            // so C_LZMA uses its 2-thread match finder + parser instead.
            if (parsed_t > 1) {
              char old_t[32];
              snprintf(old_t, sizeof(old_t), ":t%d", parsed_t);
              size_t tpos = stage.find(old_t);
              if (tpos != std::string::npos)
                stage.replace(tpos, strlen(old_t), ":t1");
            }
          } else if (n0 < slots) {
            // Only split blocks that produce fewer than `slots` chunks AND
            // strictly increase chunk parallelism while preserving at least
            // 3/5 of the dictionary (>= 32 MiB) and avoiding tiny tail splits.
            uint64 cand = (est_in + slots - 1) / slots;
            cand = ((cand + mb - 1) / mb) * mb;
            if (cand < min_dict)
              cand = min_dict;
            if (cand < dict) {
              uint64 n_new = (est_in + cand - 1) / cand;
              if (n_new > n0 && est_in >= cand + cand / 2)
                chunk = cand;
            }
            uint64 eff_sz = (chunk > 0) ? chunk : dict;
            int active_w = (int)std::max<uint64>(
                1, std::min<uint64>(slots, (est_in + eff_sz - 1) / eff_sz));
            if (parsed_t > active_w) {
              char old_t[32], new_t[32];
              snprintf(old_t, sizeof(old_t), ":t%d", parsed_t);
              snprintf(new_t, sizeof(new_t), ":t%d", active_w);
              size_t tpos = stage.find(old_t);
              if (tpos != std::string::npos) {
                stage.replace(tpos, strlen(old_t), new_t);
                q = (size_t)((std::ptrdiff_t)q + (std::ptrdiff_t)strlen(new_t) -
                             (std::ptrdiff_t)strlen(old_t));
              }
            }
          } else if (n0 > slots && (n0 % slots) != 0) {
            // Partial last wave: a 4-worker run of 5 dict-sized chunks is one
            // full wave plus a single leftover chunk. Grow every chunk just
            // enough to land on a whole number of waves, without shrinking
            // the LZMA dictionary (longer streams, same window).
            uint64 rem = n0 % slots;
            uint64 target_n = n0 - rem;
            if (target_n >= slots) {
              uint64 cand = (est_in + target_n - 1) / target_n;
              cand = ((cand + mb - 1) / mb) * mb;
              if (cand > dict && cand <= dict + dict / 2) {
                uint64 n_new = (est_in + cand - 1) / cand;
                uint64 waves_old = (n0 + slots - 1) / slots;
                uint64 waves_new = (n_new + slots - 1) / slots;
                if (n_new < n0 && (n_new % slots) == 0 && waves_new < waves_old)
                  chunk = cand;
              }
            }
          }
          if (chunk > 0 && chunk < dict) {
            char lim_inner[MAX_METHOD_STRLEN];
            std::string next_inner = inner;
            if (LimitDictionary((char *)inner.c_str(), (MemSize)chunk,
                                lim_inner) == FREEARC_OK)
              next_inner = lim_inner;
            char b[64];
            snprintf(b, sizeof(b),
                     "4x4:b%llum:", (unsigned long long)(chunk / mb));
            stage = std::string(b) + stage.substr(4, q - 4) + next_inner;
          } else if (chunk > dict) {
            char b[64];
            snprintf(b, sizeof(b),
                     "4x4:b%llum:", (unsigned long long)(chunk / mb));
            stage = std::string(b) + stage.substr(4, q - 4) + inner;
          }
        }
      }
    }
    if (!out.empty() || p > 0)
      out += '+';
    out += stage;
    if (plus == std::string::npos)
      break;
    p = plus + 1;
  }
  return out;
}

/* --- -nobitexact: concurrent compression of independent solid blocks ---
 *
 * In the default (bit-exact) mode, auto profiles (-m1..-m5, -mx) compress their
 * solid blocks (one per data-type group: default, $text, $obj, $wav, $bmp, ...)
 * strictly one after another. The groups use very different codecs: e.g. with
 * -m5 the $text group runs a single-threaded dict+lzp+ppmd chain while the
 * binary group runs 4x4:lzma. Running them back to back leaves most cores idle
 * for a large part of the run.
 *
 * Here all blocks are compressed concurrently. Each compressed stream is
 * byte-identical to the one produced sequentially, only the wall time changes.
 * The first block streams straight into the archive; the other blocks are
 * buffered (TempBlockWriter) and appended in archive order.
 *
 * Safety rules:
 *  - a memory budget (3/4 of physical RAM) caps the sum of the estimated
 * compression memory of the running blocks (a block that alone exceeds the
 * budget still runs, but alone);
 *  - codecs that keep process-global state (MM/TTA, and bit-exact DICT
 *    char_counts accumulation) never run in two blocks at once.
 */
enum {
  CB_TAG_DICT = 2 // Bit-exact DICT accumulates char_counts across chunks/blocks
};

static unsigned concurrent_block_tags(const std::string &chain) {
  if (g_opt_nobitexact)
    return 0; // MM, TTA, and -nobitexact DICT are all reentrant/stateless
  unsigned tags = 0;
  std::string tok;
  for (size_t i = 0; i <= chain.size(); i++) {
    char c = i < chain.size() ? chain[i] : '+';
    if (c == '+' || c == ':') {
      if (tok == "dict")
        tags |= CB_TAG_DICT;
      tok.clear();
    } else {
      tok += c;
    }
  }
  return tags;
}

static uint64 default_parallel_mem_budget(uint64 limit_comp_mem) {
  if (limit_comp_mem > 0)
    return limit_comp_mem;
  uint64 phys = GetPhysicalMemory();
  uint64 avail = GetAvailablePhysicalMemory();
  uint64 base = phys;
  if (avail > 0 && (phys == 0 || avail < phys)) {
    uint64 min_floor = phys / 3;
    base = (avail > min_floor) ? avail : min_floor;
  }
  return base ? (base / 4 * 3) : (uint64)1 << 31;
}

static uint64 concurrent_block_mem(const std::string &chain) {
  // Sum of the compression memory of every stage (stages of a chain run
  // concurrently)
  uint64 total = 0;
  size_t p = 0;
  while (p <= chain.size()) {
    size_t plus = chain.find('+', p);
    std::string part = chain.substr(
        p, plus == std::string::npos ? std::string::npos : plus - p);
    if (!part.empty()) {
      char buf[MAX_METHOD_STRLEN];
      strncopy(buf, (char *)part.c_str(), MAX_METHOD_STRLEN);
      uint64 stage_mem = GetCompressionMem64(buf);
      // In -nobitexact, 4-way tagged REP hashing doubles the hash table (+1x
      // hash memory over GetCompressionMem64, capped at +512 MiB).
      if (g_opt_nobitexact && part.compare(0, 4, "rep:") == 0) {
        MemSize dict = GetDictionary(buf);
        if (dict >= 256u * mb && stage_mem > dict)
          stage_mem += std::min<uint64>(stage_mem - dict, 512ull * mb);
      }
      total += stage_mem;
    }
    if (plus == std::string::npos)
      break;
    p = plus + 1;
  }
  return total;
}

static int concurrent_block_threads(const std::string &chain, int total_threads,
                                    uint64 weight = 0) {
  int max_t = 1;
  bool has_serial_feeder = false;
  bool is_light_inner = false;
  bool has_slow_lzma = false;
  size_t p = 0;
  while (p <= chain.size()) {
    size_t plus = chain.find('+', p);
    std::string part = chain.substr(
        p, plus == std::string::npos ? std::string::npos : plus - p);
    if (part.compare(0, 4, "rep:") == 0 || part == "rep" ||
        part.compare(0, 5, "dict:") == 0 || part == "dict" ||
        part.compare(0, 4, "lzp:") == 0 || part == "lzp") {
      has_serial_feeder = true;
    } else if (part.compare(0, 4, "4x4:") == 0) {
      int t = total_threads;
      int parsed_t = 0;
      uint64 block_sz = 0;
      size_t q = 4;
      while (q < part.size()) {
        size_t colon = part.find(':', q);
        std::string tok = part.substr(
            q, colon == std::string::npos ? std::string::npos : colon - q);
        if (tok.empty())
          break;
        bool param = (isdigit((unsigned char)tok[0]) ||
                      (tok.size() > 1 && isdigit((unsigned char)tok[1])));
        if (!param)
          break;
        if (tok[0] == 't' && tok.size() > 1 && isdigit((unsigned char)tok[1])) {
          int v = atoi(tok.c_str() + 1);
          if (v > 0) {
            parsed_t = std::min(total_threads, v);
            t = parsed_t;
          }
        } else if (tok[0] == 'b' && tok.size() > 1 &&
                   isdigit((unsigned char)tok[1])) {
          char bbuf[64];
          snprintf(bbuf, sizeof(bbuf), "%s", tok.c_str() + 1);
          int err = 0;
          MemSize bs = parseMem(bbuf, &err);
          if (!err && bs > 0)
            block_sz = bs;
        } else if (isdigit((unsigned char)tok[0])) {
          char *end = NULL;
          long v = strtol(tok.c_str(), &end, 10);
          if (end && *end == '\0' && v > 0) {
            parsed_t = std::min(total_threads, (int)v);
            t = parsed_t;
          } else {
            char bbuf[64];
            snprintf(bbuf, sizeof(bbuf), "%s", tok.c_str());
            int err = 0;
            MemSize bs = parseMem(bbuf, &err);
            if (!err && bs > 0)
              block_sz = bs;
          }
        }
        if (colon == std::string::npos)
          break;
        q = colon + 1;
      }
      std::string inner = (q < part.size()) ? part.substr(q) : std::string();
      if (block_sz == 0 && !inner.empty()) {
        char ibuf[MAX_METHOD_STRLEN];
        strncopy(ibuf, (char *)inner.c_str(), MAX_METHOD_STRLEN);
        block_sz = (uint64)GetDictionary(ibuf);
      }
      if (weight > 0 && block_sz > 0) {
        uint64 chunks = (weight + block_sz - 1) / block_sz;
        if (chunks < (uint64)t)
          t = std::max(1, (int)chunks);
      }
      if (inner.compare(0, 4, "tor:") == 0 || inner == "tor") {
        is_light_inner = true;
      } else if (inner.compare(0, 4, "lzma") == 0) {
        bool fast_lzma = (inner.find(":fast") != std::string::npos);
        if (!fast_lzma) {
          has_slow_lzma = true;
          if (total_threads > 1 &&
              (parsed_t > 0 ? parsed_t : total_threads) * 2 <= total_threads) {
            t = std::min(total_threads, t * 2);
          }
        }
      }
      max_t = std::max(max_t, t);
    } else if (part.compare(0, 4, "lzma") == 0 && total_threads > 1) {
      max_t = std::max(max_t, 2);
    } else if (part.compare(0, 5, "grzip") == 0 && total_threads > 1) {
      max_t = std::max(max_t, total_threads);
    }
    if (plus == std::string::npos)
      break;
    p = plus + 1;
  }
  if (has_serial_feeder && is_light_inner) {
    // e.g. rep:256m:l24:s12+4x4:tor:8m:c3 or rep+4x4:tor:3:8mb:
    // throughput is feeder-bound (~1-2 cores), so allow concurrent heavy
    // blocks.
    max_t = std::min(max_t, std::max(2, total_threads / 3));
  } else if (has_serial_feeder && !has_slow_lzma && max_t >= total_threads) {
    // e.g. rep+grzip, rep+dict+lzp+4x4:ppmd, or rep+4x4:lzma:fast:
    // overlap up to two streams while staying CPU-saturated.
    max_t = std::max(2, (total_threads * 2) / 3);
  }
  return std::max(1, max_t);
}

struct ConcurrentBlockJob {
  int start;
  int count;
  std::string method;
  uint64 weight; // input bytes, used to start the biggest blocks first
  uint64 mem;
  int cpu_threads;
  unsigned tags;
  IArchiveWriter *writer;
  TempBlockWriter temp;
  BlockInfo info;
  bool started;
  bool done;
};

struct ConcurrentBlockCtx {
  std::vector<ConcurrentBlockJob *> order; // jobs sorted by decreasing weight
  ArcMutex mutex;
  ArcCond cond;
  uint64 mem_budget;
  uint64 mem_in_use;
  int thread_budget;
  int threads_in_use;
  unsigned tags_in_use;
  int running;
  size_t remaining;
  const char *password;
  const char *algorithm;
  FileRec *files;
};

static ARC_THREAD_CALL concurrent_block_worker(void *arg) {
  ConcurrentBlockCtx *ctx = (ConcurrentBlockCtx *)arg;
  ctx->mutex.lock();
  for (;;) {
    if (ctx->remaining == 0)
      break;
    ConcurrentBlockJob *job = NULL;
    for (size_t i = 0; i < ctx->order.size(); i++) {
      ConcurrentBlockJob *j = ctx->order[i];
      if (j->started)
        continue;
      if (j->tags & ctx->tags_in_use)
        continue;
      if (ctx->running > 0 &&
          (ctx->mem_in_use + j->mem > ctx->mem_budget ||
           ctx->threads_in_use + j->cpu_threads > ctx->thread_budget))
        continue;
      job = j;
      break;
    }
    if (!job) {
      ctx->cond.wait(ctx->mutex);
      continue;
    }
    job->started = true;
    ctx->remaining--;
    ctx->running++;
    ctx->mem_in_use += job->mem;
    ctx->threads_in_use += job->cpu_threads;
    ctx->tags_in_use |= job->tags;
    ctx->mutex.unlock();

    job->info = compress_range(job->writer, job->method.c_str(), ctx->password,
                               ctx->algorithm, ctx->files, job->start,
                               job->count, true);

    ctx->mutex.lock();
    ctx->running--;
    ctx->mem_in_use -= job->mem;
    ctx->threads_in_use -= job->cpu_threads;
    ctx->tags_in_use &= ~job->tags;
    job->done = true;
    ctx->cond.broadcast();
  }
  ctx->mutex.unlock();
  return ARC_THREAD_RET_VAL;
}

static bool concurrent_job_heavier(const ConcurrentBlockJob *a,
                                   const ConcurrentBlockJob *b) {
  return a->weight > b->weight;
}

static void compress_blocks_concurrently(
    VolumeWriter *out, const std::vector<BlockTask> &tasks,
    const std::string &default_method, const char *password,
    const char *algorithm, FileRec *files, int threads, uint64 limit_comp_mem,
    bool cap_workers_half, std::vector<DataBlockRec> &data_blocks) {
  std::vector<ConcurrentBlockJob *> jobs;
  for (size_t i = 0; i < tasks.size(); i++) {
    ConcurrentBlockJob *job = new ConcurrentBlockJob();
    job->start = tasks[i].start;
    job->count = tasks[i].count;
    job->method = tasks[i].method.empty() ? default_method : tasks[i].method;
    job->weight = 0;
    for (int k = 0; k < job->count; k++)
      job->weight += files[job->start + k].size;
    std::string est_method =
        (job->weight > 0)
            ? canonize_method_chain(job->method,
                                    haskell_dict_limit((FILESIZE)job->weight))
            : job->method;
    job->mem = concurrent_block_mem(est_method);
    job->cpu_threads =
        concurrent_block_threads(job->method, threads, job->weight);
    job->tags = concurrent_block_tags(job->method);
    job->writer =
        (i == 0) ? (IArchiveWriter *)out : (IArchiveWriter *)&job->temp;
    job->started = false;
    job->done = false;
    memset(&job->info, 0, sizeof(job->info));
    jobs.push_back(job);
  }

  ConcurrentBlockCtx ctx;
  ctx.order = jobs;
  std::stable_sort(ctx.order.begin(), ctx.order.end(), concurrent_job_heavier);
  ctx.mem_budget = default_parallel_mem_budget(limit_comp_mem);
  ctx.mem_in_use = 0;
  ctx.thread_budget = std::max(threads + std::max(4, threads / 2), 4);
  ctx.threads_in_use = 0;
  ctx.tags_in_use = 0;
  ctx.running = 0;
  ctx.remaining = jobs.size();
  ctx.password = password;
  ctx.algorithm = algorithm;
  ctx.files = files;

  (void)cap_workers_half;
  int worker_cap = std::max(threads, 1);
  int num_workers = (int)std::min((size_t)worker_cap, jobs.size());
  std::vector<ArcThread> workers;
  for (int w = 0; w < num_workers; w++) {
    ArcThread th = arc_spawn_thread((ArcThreadFunc)concurrent_block_worker, &ctx);
    if (th) workers.push_back(th);
  }
  if (workers.empty())
    concurrent_block_worker(&ctx);

  for (size_t i = 0; i < jobs.size(); i++) {
    ConcurrentBlockJob *job = jobs[i];
    ctx.mutex.lock();
    while (!job->done)
      ctx.cond.wait(ctx.mutex);
    ctx.mutex.unlock();

    DataBlockRec rec;
    rec.start = job->start;
    rec.count = job->count;
    rec.info = job->info;
    if (i > 0) {
      FILESIZE block_start_pos = out->tell();
      CHECK(job->temp.copy_to(out),
            (s, "ERROR: writing block %d to archive failed", (int)i));
      rec.info.pos = block_start_pos;
    }
    data_blocks.push_back(rec);
  }
  for (size_t w = 0; w < workers.size(); w++)
    arc_wait_thread(workers[w]);
  for (size_t i = 0; i < jobs.size(); i++)
    delete jobs[i];
}

struct MdlProbeCtx {
  const BYTE *in;
  size_t len;
  size_t pos;
  uint64 out_bytes;
};

static int mdl_probe_cb(const char *what, void *data, int size, void *aux) {
  MdlProbeCtx *c = (MdlProbeCtx *)aux;
  if (strequ(what, "read")) {
    size_t avail = c->pos < c->len ? (c->len - c->pos) : 0;
    size_t n = (size_t)size < avail ? (size_t)size : avail;
    if (n > 0)
      memcpy(data, c->in + c->pos, n);
    c->pos += n;
    return (int)n;
  }
  if (strequ(what, "write")) {
    c->out_bytes += (uint64)size;
    return size;
  }
  return 0;
}

static uint64 mdl_probe_bytes(const BYTE *buf, size_t len, const char *m) {
  if (!buf || len == 0 || !m)
    return (uint64)-1;
  std::string prep =
      canonize_method_chain(m, haskell_dict_limit((FILESIZE)len));
  MdlProbeCtx c = {buf, len, 0, 0};
  int rc = MultiCompress((char *)prep.c_str(), mdl_probe_cb, &c);
  return rc >= 0 ? c.out_bytes : (uint64)-1;
}

static bool nbx_is_extra_routed_type(const std::string &dt) {
  return dt == "$incomp" || (dt.size() > 4 && dt.compare(0, 4, "$mm:") == 0);
}

static bool nbx_group_earns_split(const std::vector<BYTE> &sample,
                                  const std::string &dt) {
  if (sample.size() < 64u * 1024u)
    return false;
  const BYTE *p = &sample[0];
  size_t n = sample.size();
  const char *lz = "lzma:4m:fast:32:mc16";
  if (dt == "$incomp") {
    uint64 s_tor = mdl_probe_bytes(p, n, "tor:8m:c3");
    uint64 s_lz = mdl_probe_bytes(p, n, lz);
    return s_tor != (uint64)-1 && s_lz != (uint64)-1 &&
           s_lz * 1000ull >= (uint64)n * 975ull && s_tor <= s_lz;
  }
  if (dt.compare(0, 4, "$mm:") == 0) {
    std::string spec = dt.substr(1);
    uint64 g = mdl_probe_bytes(p, n, (spec + "+grzip:m1:l2048:a").c_str());
    uint64 l = mdl_probe_bytes(p, n, (spec + "+" + lz).c_str());
    uint64 specialized =
        (l != (uint64)-1 && (g == (uint64)-1 || l < g)) ? l : g;
    uint64 parent = mdl_probe_bytes(p, n, lz);
    return specialized != (uint64)-1 && parent != (uint64)-1 &&
           specialized * 1000ull < parent * 980ull;
  }
  return false;
}

/* Fold back small or unverified $incomp / $mm:* groups into default so normal
 * multi-file archives never fragment solid blocks without a measured win. */
static void nbx_fold_small_groups(std::vector<FileRec> &files) {
  std::map<std::string, uint64> sz;
  uint64 default_bytes = 0;
  for (size_t i = 0; i < files.size(); i++) {
    if (nbx_is_extra_routed_type(files[i].datatype))
      sz[files[i].datatype] += files[i].size;
    else if (files[i].datatype.empty() || files[i].datatype == "default")
      default_bytes += files[i].size;
  }
  if (sz.empty())
    return;
  std::map<std::string, bool> keep;
  for (std::map<std::string, uint64>::iterator it = sz.begin(); it != sz.end();
       ++it) {
    const std::string &dt = it->first;
    uint64 bytes = it->second;
    if (bytes < 4ull * mb && !(default_bytes == 0 && bytes >= 512ull * kb)) {
      keep[dt] = false;
      continue;
    }
    std::vector<BYTE> sample;
    sample.reserve(512u * 1024u);
    for (size_t i = 0; i < files.size() && sample.size() < 512u * 1024u; i++) {
      if (files[i].datatype != dt || files[i].isdir || files[i].is_symlink ||
          files[i].path.empty())
        continue;
      FILE *fp = fopen(files[i].path.c_str(), "rb");
      if (!fp)
        continue;
      size_t want = 512u * 1024u - sample.size();
      if (files[i].size > (uint64)want && want >= 131072u) {
        // Sample 4 evenly spread interior windows so a small compressible header
        // at offset 0 does not skew the MDL probe for large containers.
        const int kSlices = 4;
        size_t slice = want / kSlices;
        uint64 span = files[i].size - (uint64)slice;
        for (int s = 0; s < kSlices; s++) {
          uint64 off = (span * (uint64)(2 * s + 1)) / (uint64)(2 * kSlices);
          if (fseeko(fp, (off_t)off, SEEK_SET) != 0)
            break;
          size_t old = sample.size();
          sample.resize(old + slice);
          size_t got = fread(&sample[old], 1, slice, fp);
          sample.resize(old + got);
        }
      } else {
        size_t old = sample.size();
        sample.resize(old + want);
        size_t got = fread(&sample[old], 1, want, fp);
        sample.resize(old + got);
      }
      fclose(fp);
    }
    keep[dt] = nbx_group_earns_split(sample, dt);
  }
  for (size_t i = 0; i < files.size(); i++) {
    if (!nbx_is_extra_routed_type(files[i].datatype))
      continue;
    std::map<std::string, bool>::iterator it = keep.find(files[i].datatype);
    if (it == keep.end() || !it->second)
      files[i].datatype = "default";
  }
}

/* Strip delta+ when appending mm:<spec>+ to the level's default tail since
 * mm byte-shuffling already absorbs fixed strides. */
static std::string nbx_mm_plus_lz(const std::string &mm_hdr,
                                  const std::string &def) {
  std::string tail = def;
  size_t d = tail.find("delta+");
  if (d != std::string::npos)
    tail.erase(d, 6);
  if (!tail.empty() && tail[0] == '+')
    tail.erase(tail.begin());
  return mm_hdr + tail;
}

static void nbx_arbitrate_mm_raw(std::string &mth,
                                 const std::vector<BYTE> &sample,
                                 const std::string &lz_fallback) {
  if (sample.size() < 256u * 1024u || mth.compare(0, 3, "mm:") != 0)
    return;
  size_t plus = mth.find('+');
  std::string spec = (plus == std::string::npos) ? mth : mth.substr(0, plus);
  size_t n = sample.size() < 512u * 1024u ? sample.size() : 512u * 1024u;
  const BYTE *p = &sample[0];
  char pgr[96], plz[96];
  snprintf(pgr, sizeof(pgr), "%s+grzip:m1:l2048:a", spec.c_str());
  snprintf(plz, sizeof(plz), "%s+lzma:4m:fast:32:mc16", spec.c_str());
  uint64 s_mm = mdl_probe_bytes(p, n, pgr);
  uint64 s_mmlz = mdl_probe_bytes(p, n, plz);
  uint64 s_lz = mdl_probe_bytes(p, n, "lzma:4m:fast:32:mc16");
  if (s_mm == (uint64)-1 || s_lz == (uint64)-1 || lz_fallback.empty())
    return;
  if (s_mmlz != (uint64)-1 && s_mmlz * 1000ull < s_mm * 980ull &&
      s_mmlz * 1000ull < s_lz * 980ull) {
    mth = nbx_mm_plus_lz(spec + "+", lz_fallback);
    return;
  }
  if (s_lz * 1000ull < s_mm * 997ull)
    mth = lz_fallback;
}

static bool cls_files_identical(const std::string &a, const std::string &b) {
  FILE *fa = fopen(a.c_str(), "rb");
  if (!fa)
    return false;
  FILE *fb = fopen(b.c_str(), "rb");
  if (!fb) {
    fclose(fa);
    return false;
  }
  unsigned char ba[65536], bb[65536];
  bool eq = true;
  for (;;) {
    size_t na = fread(ba, 1, sizeof(ba), fa);
    size_t nb = fread(bb, 1, sizeof(bb), fb);
    if (na != nb || (na > 0 && memcmp(ba, bb, na) != 0)) {
      eq = false;
      break;
    }
    if (na == 0)
      break;
  }
  fclose(fa);
  fclose(fb);
  return eq;
}

static void copy_used_cls_beside_archive(const std::string &arcname,
                                         const std::vector<std::string> &methods,
                                         const char *argv0,
                                         const std::string &sfx_stub,
                                         const std::string &sfx_spec) {
  std::vector<std::string> codec_names;
  for (size_t i = 0; i < methods.size(); i++)
    sfx_collect_cls_from_chain(methods[i], codec_names);
  if (codec_names.empty())
    return;

  std::string plat_dir;
  bool target_is_exe = false, foreign_plat = false, use_bcj_x86 = false;
  std::vector<std::string> foreign_cls_dirs;
  const char *foreign_ext = "";
  if (!sfx_stub.empty()) {
    sfx_infer_target_info(sfx_stub, sfx_spec, plat_dir, target_is_exe,
                          foreign_plat, use_bcj_x86);
    if (foreign_plat) {
      foreign_cls_dirs = sfx_build_target_cls_dirs(
          argv0, sfx_stub, plat_dir, target_is_exe, true);
      foreign_ext = target_is_exe ? ".dll" : ".so";
    }
  }

  size_t sl = arcname.find_last_of("/\\");
  std::string dst_dir = (sl == std::string::npos) ? "." : arcname.substr(0, sl);
  if (dst_dir.empty())
    dst_dir = "/";
  for (size_t i = 0; i < codec_names.size(); i++) {
    std::string src;
    if (foreign_plat) {
      std::string fname = "cls-" + codec_names[i] + foreign_ext;
      src = sfx_find_file_in_dirs(foreign_cls_dirs, fname, target_is_exe);
      if (src.empty()) {
        err_msg("WARNING: --copy-cls cannot find '%s' for target '%s'\n",
                fname.c_str(), plat_dir.c_str());
        continue;
      }
    } else {
      char spath[4096];
      if (GetClsPluginPath(codec_names[i].c_str(), spath, (int)sizeof(spath)) <=
          0)
        continue;
      src = spath;
    }
    size_t bpos = src.find_last_of("/\\");
    std::string base = (bpos == std::string::npos) ? src : src.substr(bpos + 1);
#ifdef _WIN32
    std::string dst =
        (dst_dir.size() == 1 && (dst_dir[0] == '\\' || dst_dir[0] == '/'))
            ? (dst_dir + base)
            : (dst_dir + "\\" + base);
    if (strcasecmp(src.c_str(), dst.c_str()) == 0)
      continue;
#else
    std::string dst = (dst_dir == "/") ? ("/" + base) : (dst_dir + "/" + base);
    char rsrc[PATH_MAX], rdst[PATH_MAX];
    if (realpath(src.c_str(), rsrc) && realpath(dst.c_str(), rdst) &&
        strcmp(rsrc, rdst) == 0)
      continue;
#endif
    if (cls_files_identical(src, dst))
      continue;
    FILE *fi = fopen(src.c_str(), "rb");
    if (!fi) {
      err_msg("WARNING: --copy-cls cannot read '%s'\n", src.c_str());
      continue;
    }
    FILE *fo = VolumeWriter::fopen_exclusive_write(dst.c_str(), true);
    if (!fo) {
      fclose(fi);
      err_msg("WARNING: --copy-cls cannot write '%s' (%s)\n", dst.c_str(),
              strerror(errno));
      continue;
    }
    unsigned char buf[65536];
    size_t nr;
    bool ok = true;
    while ((nr = fread(buf, 1, sizeof(buf), fi)) > 0) {
      if (fwrite(buf, 1, nr, fo) != nr) {
        ok = false;
        break;
      }
    }
    if (ferror(fi) || ferror(fo))
      ok = false;
    fclose(fi);
    if (fclose(fo) != 0)
      ok = false;
    if (!ok) {
      remove(dst.c_str());
      err_msg("WARNING: --copy-cls failed copying '%s' -> '%s'\n", base.c_str(),
              dst.c_str());
      continue;
    }
#ifndef _WIN32
    struct stat st;
    if (stat(src.c_str(), &st) == 0)
      chmod(dst.c_str(), st.st_mode & 0777);
#endif
    msg("CLS: copied %s -> %s\n", base.c_str(), dst.c_str());
  }
}

struct VerbatimBlockSource {
  std::string src_arcname;
  std::string compressor;
  FILESIZE pos;
  FILESIZE compsize;
  FILESIZE origsize;
  uint32 crc;
  std::vector<FileRec> files;
};

static bool write_archive(
    const std::string &arcname, uint64 vol_size, std::vector<FileRec> &files,
    int solid, const char *method, const char *password,
    const char *hp_password, const char *algorithm, const std::string &comment,
    std::vector<std::string> &out_vol_names, uint64 &out_total_written,
    const std::string &sfx_stub = "", uint64 solid_block_size = 0,
    int solid_block_files = 0,
    const std::vector<std::string> &extra_filters = std::vector<std::string>(),
    bool sort_files = true, uint64 limit_decomp_mem = 0,
    uint64 limit_comp_mem = 0, uint64 vol_rest_size = 0,
    const std::string &rr_spec = std::string(),
    const std::vector<VerbatimBlockSource> *verbatim_blocks = NULL) {
  bool use_auto =
      method && (is_auto_method_name(method) || strchr(method, '/'));
  if (fpm_host_has_plugins()) {
    fpm_host_set_quiet(g_quiet);
    int lrc = fpm_host_load_all();
    CHECK(lrc == 0, (s, "ERROR: failed to initialize FPM plugin(s) (%d)", lrc));
  }
  bool nbx_hi_auto = g_opt_nobitexact && use_auto && !strchr(method, '/') &&
                     is_standard_or_x_auto(method) &&
                     auto_method_level(method) >= 6;
  // Keep file_sort_smart + SimHash LSH across all -nobitexact levels unless
  // explicit -ds is given: gerpn scattered C/docs across 4x4 chunks (+800 KB).
  bool nbx_hi_sort = false;

  std::vector<std::pair<std::string, std::string>> auto_groups;
  std::string default_method = method ? method : aNO_COMPRESSION;
  std::vector<BlockTask> tasks;

  if (g_opt_nobitexact) {
    if (sort_files) {
      if (g_sort_explicit)
        sort_files_bitexact(files, g_sort_order);
      else if (nbx_hi_sort)
        sort_files_bitexact(files, "gerpn", true);
      else {
        std::vector<size_t> order = make_identity_order(files.size());
        std::sort(order.begin(), order.end(),
                  FileRecIdxCmp(&files, file_sort_smart));
        apply_index_order(files, order);
      }
    }

    for (size_t i = 0; i < files.size(); i++) {
      std::string disp = join_stored(files[i].dir, files[i].name.c_str());
      if (files[i].is_symlink)
        msg("Adding symlink %s -> %s\n", disp.c_str(),
            files[i].symlink_target.c_str());
      else if (files[i].isdir)
        msg("Adding %s/\n", disp.c_str());
      else
        msg("Compressing %s (%llu bytes)\n", disp.c_str(),
            (unsigned long long)files[i].size);
    }

    if (use_auto) {
      if (strchr(method, '/')) {
        auto_groups = parse_slash_auto_groups(method);
        CHECK(!auto_groups.empty(), (s, "ERROR: empty compression method specification '%s'", method));
      } else
        auto_groups =
            expand_auto_groups(method, GetCompressionThreads(),
                               default_parallel_mem_budget(limit_comp_mem));
      if (!extra_filters.empty()) {
        for (size_t gi = 0; gi < auto_groups.size(); gi++)
          auto_groups[gi].second =
              apply_extra_filters(auto_groups[gi].second, extra_filters);
      }
      apply_mc_and_dict_to_groups(auto_groups);
      if (limit_decomp_mem > 0 || limit_comp_mem > 0) {
        for (size_t gi = 0; gi < auto_groups.size(); gi++)
          auto_groups[gi].second = apply_mem_limits(
              auto_groups[gi].second, limit_decomp_mem, limit_comp_mem);
      }
      default_method = auto_default_method(auto_groups);
      LegacyArcGroups legacy_groups(g_opt_groups_file, g_self_argv0);
      bool has_slash_groups = (strchr(method, '/') != NULL);
      if (legacy_groups.loaded_from_file || has_slash_groups) {
        std::vector<std::string> gnames;
        std::vector<bool> gexplicit;
        legacy_groups.build_group_names(auto_groups, gnames, gexplicit);
        for (size_t i = 0; i < files.size(); i++) {
          if (files[i].isdir || files[i].is_symlink || files[i].size == 0 ||
              files[i].path.empty())
            continue;
          if (!legacy_groups.loaded_from_file) {
            std::string nbx_dt =
                group_type_from_name(files[i].name, nbx_hi_auto);
            if (nbx_dt == "$code" || nbx_dt == "$dna" ||
                nbx_dt == "$compressed_img") {
              bool in_auto = false;
              for (size_t ag = 0; ag < auto_groups.size(); ag++) {
                if (auto_groups[ag].first == nbx_dt) {
                  in_auto = true;
                  break;
                }
              }
              if (in_auto) {
                files[i].datatype = nbx_dt;
                continue;
              }
            }
          }
          int gi = legacy_groups.find_group(files[i]);
          if (gi < 0 || (size_t)gi >= gnames.size())
            continue;
          const std::string &gn = gnames[gi];
          if (gn.empty() || gn == "$default")
            continue;
          /* Apply when rule comes from a user arc.groups/--groups file, or
             when an explicit -m$group=.../ route names this group. */
          if (legacy_groups.loaded_from_file || gexplicit[gi])
            files[i].datatype = gn;
        }
      }
      int cur_auto_lvl = auto_method_level(method);
      int detect_lvl =
          (g_opt_autodetect >= 0) ? g_opt_autodetect : cur_auto_lvl;
      bool nbx_extra_eligible =
          (g_opt_nobitexact && !has_slash_groups &&
           !legacy_groups.loaded_from_file && extra_filters.empty() &&
           limit_decomp_mem == 0 && limit_comp_mem == 0 &&
           is_standard_or_x_auto(method) && cur_auto_lvl >= 5);
      if (cur_auto_lvl <= 1 && g_opt_autodetect < 0) {
        for (size_t i = 0; i < files.size(); i++) {
          if (files[i].datatype.empty()) {
            std::string dt = (files[i].isdir || files[i].is_symlink ||
                              files[i].size == 0 || files[i].path.empty())
                                 ? std::string("default")
                                 : group_type_from_name(files[i].name, false);
            if (dt == "$compressed" && file_ext_lc(files[i].name) == "pdf")
              dt = "default";
            files[i].datatype = dt;
          }
        }
      } else if (detect_lvl > 0 && auto_has_detectable_types(auto_groups)) {
        if (cur_auto_lvl == 2 && g_opt_autodetect < 0) {
          for (size_t i = 0; i < files.size(); i++) {
            if (files[i].datatype.empty() && !files[i].isdir &&
                !files[i].is_symlink && files[i].size > 0 &&
                !files[i].path.empty()) {
              std::string dt = group_type_from_name(files[i].name, false);
              std::string ext = file_ext_lc(files[i].name);
              if (dt == "$text" || dt == "$wav" || dt == "$bmp" ||
                  (dt == "$compressed" && ext != "pdf" && ext != "pak"))
                files[i].datatype = dt;
            }
          }
        }
        detect_file_types(files, detect_lvl, nbx_hi_auto, nbx_extra_eligible);
      }
      if (nbx_extra_eligible) {
        nbx_fold_small_groups(files);
      }
      int code_gi = -1;
      for (size_t gi = 0; gi < auto_groups.size(); gi++) {
        if (auto_groups[gi].first == "$code") {
          code_gi = (int)gi;
          break;
        }
      }
      uint64 code_bytes = 0;
      for (size_t i = 0; i < files.size(); i++) {
        if (files[i].datatype == "$code")
          code_bytes += files[i].size;
      }
      std::string text_method = auto_method_for_type(auto_groups, "$text");
      bool text_uses_ppmd = text_method.find("ppmd") != std::string::npos;
      if (text_uses_ppmd && (code_gi < 0 || (!has_slash_groups &&
                                             !legacy_groups.loaded_from_file &&
                                             code_bytes < 64ull * mb))) {
        // Below 64 MB (small/sparse source sets), merging into $text PPMd
        // shares cross-file words better. At >= 64 MB, dedicated $code
        // (rep:256m+lzma:192m:pb0:lc4 without dict) wins hugely & decodes ~15x
        // faster. Fast levels without PPMd (e.g. -m2/-m3 grzip) route $code
        // through default_method instead.
        for (size_t i = 0; i < files.size(); i++) {
          if (files[i].datatype == "$code")
            files[i].datatype = "$text";
        }
      }
      if (sort_files) {
        if (g_sort_explicit)
          sort_files_bitexact(files, g_sort_order);
        else if (nbx_hi_sort || cur_auto_lvl <= 3)
          sort_files_bitexact(files, "gerpn", true);
        else {
          std::vector<size_t> order = make_identity_order(files.size());
          std::sort(order.begin(), order.end(),
                    FileRecIdxCmp(&files, file_sort_smart));
          apply_index_order(files, order);
        }
      }
      std::map<std::string, std::vector<FileRec>> by_method;
      std::vector<std::string> method_order;
      for (size_t i = 0; i < files.size(); i++) {
        std::string mth = auto_method_for_type(auto_groups, files[i].datatype);
        std::string bkey = (nbx_hi_auto && files[i].datatype == "$obj")
                               ? (std::string("OBJ|") + mth)
                               : mth;
        if (by_method.find(bkey) == by_method.end())
          method_order.push_back(bkey);
        by_method[bkey].push_back(files[i]);
      }
      std::sort(method_order.begin(), method_order.end());
      // Place a large fast-finishing group (e.g. rep/tor without
      // lzma/ppmd/grzip) or otherwise the largest input group at
      // method_order[0] so jobs[0] writes directly to out and finishes quickly,
      // unblocking overlapping copy_to for subsequent jobs.
      if (method_order.size() > 1) {
        size_t best_idx = 0, fast_idx = 0;
        uint64 best_bytes = 0, fast_bytes = 0;
        for (size_t i = 0; i < method_order.size(); i++) {
          const std::vector<FileRec> &grp = by_method[method_order[i]];
          uint64 sum = 0;
          for (size_t k = 0; k < grp.size(); k++)
            sum += grp[k].size;
          if (sum > best_bytes) {
            best_bytes = sum;
            best_idx = i;
          }
          const std::string &bk = method_order[i];
          bool is_fast_big =
              (bk.find("lzma") == std::string::npos &&
               bk.find("ppmd") == std::string::npos &&
               bk.find("grzip") == std::string::npos &&
               bk.find("mm") == std::string::npos &&
               bk.find("tta") == std::string::npos && sum >= 64ull * mb);
          if (is_fast_big && sum > fast_bytes) {
            fast_bytes = sum;
            fast_idx = i;
          }
        }
        size_t pick = (fast_bytes > 0) ? fast_idx : best_idx;
        if (pick > 0)
          std::swap(method_order[0], method_order[pick]);
      }
      std::vector<FileRec> reordered;
      reordered.reserve(files.size());
      for (size_t i = 0; i < method_order.size(); i++) {
        std::vector<FileRec> &grp = by_method[method_order[i]];
        if (sort_files && !nbx_hi_sort && !g_sort_explicit && detect_lvl > 3)
          cluster_simhash_group(grp);
        reordered.insert(reordered.end(), grp.begin(), grp.end());
      }
      files.swap(reordered);
    } else if (!use_auto && (!g_mc_changes.empty() || g_opt_dict_size > 0 ||
                             g_opt_mc > 0)) {
      default_method = apply_mc_and_dict_to_chain(default_method, "");
      if (limit_decomp_mem > 0 || limit_comp_mem > 0)
        default_method =
            apply_mem_limits(default_method, limit_decomp_mem, limit_comp_mem);
    }

    if (use_auto && !files.empty()) {
      int i = 0;
      while (i < (int)files.size()) {
        std::string mth = auto_method_for_type(auto_groups, files[i].datatype);
        bool is_obj_i = nbx_hi_auto && files[i].datatype == "$obj";
        bool same_dt = true;
        int j = i + 1;
        while (j < (int)files.size()) {
          std::string jm = auto_method_for_type(auto_groups, files[j].datatype);
          bool is_obj_j = nbx_hi_auto && files[j].datatype == "$obj";
          if (jm != mth || is_obj_j != is_obj_i)
            break;
          if (files[j].datatype != files[i].datatype)
            same_dt = false;
          j++;
        }
        if (solid == 0 || solid_block_files == 1) {
          for (int k = i; k < j; k++) {
            BlockTask t;
            t.start = k;
            t.count = 1;
            t.method = mth;
            t.dtype = files[k].datatype;
            tasks.push_back(t);
          }
        } else if (solid_block_files > 1) {
          for (int k = i; k < j; k += solid_block_files) {
            BlockTask t;
            t.start = k;
            t.count = std::min(solid_block_files, j - k);
            t.method = mth;
            t.dtype = same_dt ? files[k].datatype : std::string();
            tasks.push_back(t);
          }
        } else if (solid_block_size > 0) {
          int cur_start = i;
          uint64 cur_size = 0;
          for (int k = i; k < j; k++) {
            cur_size += files[k].size;
            if (cur_size >= solid_block_size && k > cur_start) {
              BlockTask t;
              t.start = cur_start;
              t.count = k - cur_start + 1;
              t.method = mth;
              t.dtype = same_dt ? files[cur_start].datatype : std::string();
              tasks.push_back(t);
              cur_start = k + 1;
              cur_size = 0;
            }
          }
          if (cur_start < j) {
            BlockTask t;
            t.start = cur_start;
            t.count = j - cur_start;
            t.method = mth;
            t.dtype = same_dt ? files[cur_start].datatype : std::string();
            tasks.push_back(t);
          }
        } else {
          BlockTask t;
          t.start = i;
          t.count = j - i;
          t.method = mth;
          t.dtype = same_dt ? files[i].datatype : std::string();
          tasks.push_back(t);
        }
        i = j;
      }
    } else if (solid == 1 && solid_block_size == 0 && solid_block_files == 0) {
      if (!files.empty()) {
        BlockTask t;
        t.start = 0;
        t.count = (int)files.size();
        t.method = default_method;
        tasks.push_back(t);
      }
    } else if (solid == 0 || solid_block_files == 1) {
      for (int i = 0; i < (int)files.size(); i++) {
        BlockTask t;
        t.start = i;
        t.count = 1;
        t.method = default_method;
        tasks.push_back(t);
      }
    } else if (solid_block_files > 1) {
      for (int i = 0; i < (int)files.size(); i += solid_block_files) {
        BlockTask t;
        t.start = i;
        t.count = std::min(solid_block_files, (int)files.size() - i);
        t.method = default_method;
        tasks.push_back(t);
      }
    } else if (solid_block_size > 0) {
      int cur_start = 0;
      uint64 cur_size = 0;
      for (int i = 0; i < (int)files.size(); i++) {
        cur_size += files[i].size;
        if (cur_size >= solid_block_size && i > cur_start) {
          BlockTask t;
          t.start = cur_start;
          t.count = i - cur_start + 1;
          t.method = default_method;
          tasks.push_back(t);
          cur_start = i + 1;
          cur_size = 0;
        }
      }
      if (cur_start < (int)files.size()) {
        BlockTask t;
        t.start = cur_start;
        t.count = (int)files.size() - cur_start;
        t.method = default_method;
        tasks.push_back(t);
      }
    } else {
      if (!files.empty()) {
        BlockTask t;
        t.start = 0;
        t.count = (int)files.size();
        t.method = default_method;
        tasks.push_back(t);
      }
    }

    {
      std::vector<BlockTask> expanded;
      expanded.reserve(tasks.size());
      for (size_t i = 0; i < tasks.size(); i++) {
        const std::string &mth =
            tasks[i].method.empty() ? default_method : tasks[i].method;
        bool keep_bmp_solid = (nbx_hi_auto && tasks[i].dtype == "$bmp" &&
                               mth.compare(0, 3, "mm+") == 0);
        if (tasks[i].count > 1 && !keep_bmp_solid && method_is_nonsolid(mth)) {
          for (int k = 0; k < tasks[i].count; k++) {
            BlockTask t;
            t.start = tasks[i].start + k;
            t.count = 1;
            t.method = mth;
            expanded.push_back(t);
          }
        } else {
          expanded.push_back(tasks[i]);
        }
      }
      tasks.swap(expanded);
    }
  } else {
    if (use_auto) {
      if (strchr(method, '/')) {
        auto_groups = parse_slash_auto_groups(method);
        CHECK(!auto_groups.empty(), (s, "ERROR: empty compression method specification '%s'", method));
        for (size_t gi = 0; gi < auto_groups.size(); gi++) {
          if (auto_groups[gi].first.empty() && gi > 0) {
            std::pair<std::string, std::string> def = auto_groups[gi];
            auto_groups.erase(auto_groups.begin() + gi);
            auto_groups.insert(auto_groups.begin(), def);
            break;
          }
        }
      } else {
        auto_groups = expand_auto_groups(method, GetCompressionThreads());
      }
      if (!extra_filters.empty()) {
        for (size_t gi = 0; gi < auto_groups.size(); gi++)
          auto_groups[gi].second =
              apply_extra_filters(auto_groups[gi].second, extra_filters);
      }
      apply_mc_and_dict_to_groups(auto_groups);
      if (limit_decomp_mem > 0 || limit_comp_mem > 0) {
        for (size_t gi = 0; gi < auto_groups.size(); gi++)
          auto_groups[gi].second = apply_mem_limits(
              auto_groups[gi].second, limit_decomp_mem, limit_comp_mem);
      }
      default_method = auto_default_method(auto_groups);
    } else if (!extra_filters.empty() || limit_decomp_mem > 0 ||
               limit_comp_mem > 0 || !g_mc_changes.empty() ||
               g_opt_dict_size > 0 || g_opt_mc > 0) {
      if (!extra_filters.empty() && default_method != aNO_COMPRESSION)
        default_method = apply_extra_filters(default_method, extra_filters);
      default_method = apply_mc_and_dict_to_chain(default_method, "");
      if (limit_decomp_mem > 0 || limit_comp_mem > 0)
        default_method =
            apply_mem_limits(default_method, limit_decomp_mem, limit_comp_mem);
    }

    std::vector<LegacyGroupCrit> solid_crits =
        legacy_parse_solid_crits(g_has_solid_raw, g_opt_solid_raw, solid,
                                 solid_block_size, solid_block_files);
    bool is_store_mode =
        (!method || strequ(method, "0") || strequ(method, aNO_COMPRESSION) ||
         strequ(method, "copy"));
    bool solid_is_none =
        (solid_crits.size() == 1 && solid_crits[0].kind == LG_NONE);
    bool is_very_fast = legacy_is_very_fast_method(default_method);
    std::string eff_order = g_sort_order;
    if (!sort_files ||
        (!g_sort_explicit && (is_store_mode || solid_is_none || is_very_fast)))
      eff_order = "";

    LegacyArcGroups legacy_groups(g_opt_groups_file, g_self_argv0);
    legacy_sort_files(files, legacy_groups, eff_order);

    for (size_t i = 0; i < files.size(); i++) {
      std::string disp = join_stored(files[i].dir, files[i].name.c_str());
      if (files[i].is_symlink)
        msg("Adding symlink %s -> %s\n", disp.c_str(),
            files[i].symlink_target.c_str());
      else if (files[i].isdir)
        msg("Adding %s/\n", disp.c_str());
      else
        msg("Compressing %s (%llu bytes)\n", disp.c_str(),
            (unsigned long long)files[i].size);
    }

    std::vector<FileRec> dirs, normal;
    dirs.reserve(files.size());
    normal.reserve(files.size());
    for (size_t i = 0; i < files.size(); i++) {
      if (files[i].isdir)
        dirs.push_back(files[i]);
      else
        normal.push_back(files[i]);
    }

    std::vector<FileRec> new_files;
    new_files.reserve(files.size());
    if (!dirs.empty()) {
      std::vector<LegacyGroupCrit> dir_crits(
          1, LegacyGroupCrit(LG_NUMBER, 100000ull));
      std::vector<LegacySlice> dir_slices;
      legacy_split_by(dir_crits, &dirs[0], dirs.size(), dir_slices);
      for (size_t di = 0; di < dir_slices.size(); di++) {
        BlockTask dt;
        dt.start = (int)new_files.size();
        dt.count = (int)dir_slices[di].count;
        dt.method = aNO_COMPRESSION;
        new_files.insert(new_files.end(), dirs.begin() + dir_slices[di].start,
                         dirs.begin() + dir_slices[di].start +
                             dir_slices[di].count);
        tasks.push_back(dt);
      }
    }

    if (g_opt_auto_cls && !normal.empty() && default_method != aNO_COMPRESSION) {
      RefreshClsCompressors();
      static const char *const kAutoClsOrder[] = {
          "cso", "minecraftw", "hatanaka", "pco", "ecm", "pcap",
          "dds", "ktx2", "mesh", "wwise", "wavpack", "brunsli", "ppa", "paia", "raw16",
          "packpnm", "precomp2", "nest"
      };
      static const size_t kAutoClsCount =
          sizeof(kAutoClsOrder) / sizeof(kAutoClsOrder[0]);
      std::string cls_base =
          use_auto ? auto_default_method(auto_groups) : default_method;
      if (cls_base.empty())
        cls_base = "lzma:8m";
      // Only probe plugins that are actually present and return a real score.
      std::vector<const char *> active_plugins;
      active_plugins.reserve(kAutoClsCount);
      for (size_t pi = 0; pi < kAutoClsCount; pi++) {
        unsigned char dummy[16] = {0};
        int pr = ProbeClsPlugin(kAutoClsOrder[pi], dummy, (int)sizeof(dummy));
        if (pr >= 0)
          active_plugins.push_back(kAutoClsOrder[pi]);
      }
      if (!active_plugins.empty() && cls_base != aNO_COMPRESSION) {
        std::vector<std::vector<FileRec> > cls_buckets(active_plugins.size());
        std::vector<FileRec> remaining;
        remaining.reserve(normal.size());
        const size_t kClsProbeBytes = 64u * 1024u;
        std::vector<unsigned char> pbuf(kClsProbeBytes);
        for (size_t i = 0; i < normal.size(); i++) {
          const FileRec &fr = normal[i];
          int matched = -1;
          if (!fr.isdir && !fr.is_symlink && fr.size >= 64 &&
              !fr.path.empty()) {
            FILE *pfp = fopen(fr.path.c_str(), "rb");
            if (pfp) {
              size_t got = fread(pbuf.data(), 1, pbuf.size(), pfp);
              fclose(pfp);
              if (got > 0) {
                for (size_t pi = 0; pi < active_plugins.size(); pi++) {
                  int score = ProbeClsPlugin(active_plugins[pi], pbuf.data(),
                                             (int)got);
                  if (score >= 80) {
                    matched = (int)pi;
                    break;
                  }
                }
              }
            }
          }
          if (matched >= 0)
            cls_buckets[(size_t)matched].push_back(fr);
          else
            remaining.push_back(fr);
        }
        for (size_t pi = 0; pi < active_plugins.size(); pi++) {
          if (cls_buckets[pi].empty())
            continue;
          const char *pname = active_plugins[pi];
          int smode = GetClsStreamMode(pname);
          // Prepend precompressor before backend (even if backend is 4x4:...)
          // so the plugin sees intact containers rather than blind slices.
          std::string chained = std::string(pname) + "+" + cls_base;
          char ppath[4096] = "";
          std::string lib_name = std::string("cls-") + pname;
          if (GetClsPluginPath(pname, ppath, (int)sizeof(ppath)) > 0) {
            const char *sl = strrchr(ppath, '/');
            const char *bsl = strrchr(ppath, '\\');
            const char *sep = sl > bsl ? sl : bsl;
            lib_name = sep ? (sep + 1) : ppath;
          }
          msg("Auto-CLS: %zu file(s) -> %s (lib: %s, mode=%d)\n",
              cls_buckets[pi].size(), chained.c_str(), lib_name.c_str(), smode);
          legacy_split_one_type(chained, cls_buckets[pi], solid_crits,
                                new_files, tasks);
        }
        normal.swap(remaining);
      }
    }

    if (use_auto && !normal.empty()) {
      int detect_level = (g_opt_autodetect >= 0) ? g_opt_autodetect
                                                 : auto_method_level(method);
      std::vector<LegacyStageMethodGroup> merged;
      legacy_split_file_types_and_merge(normal, legacy_groups, auto_groups,
                                        detect_level, merged);
      for (size_t gi = 0; gi < merged.size(); gi++) {
        legacy_split_one_type(merged[gi].method, merged[gi].files, solid_crits,
                              new_files, tasks);
      }
    } else if (!normal.empty()) {
      legacy_split_one_type(default_method, normal, solid_crits, new_files,
                            tasks);
    }
    files.swap(new_files);
  }

  struct MdlHelper {
    static uint64 probe(const std::vector<BYTE> &buf, const char *m) {
      return mdl_probe_bytes(buf.empty() ? NULL : &buf[0], buf.size(), m);
    }
    static void sample_block(const FileRec *files, int start, int count,
                             uint64 insize, std::vector<BYTE> &out) {
      out.clear();
      // Sample 4 x 1 MiB windows spread across the block so heterogeneous
      // containers (.pak/tar) cannot fool probes by hitting a single local
      // compressed/random chunk.
      const size_t WIN = 1024u * 1024u;
      const uint64 targets[4] = {
          (insize * 15ull) / 100ull, (insize * 38ull) / 100ull,
          (insize * 62ull) / 100ull, (insize * 85ull) / 100ull};
      out.reserve(WIN * 4u);
      uint64 cum = 0, cur_rem = WIN;
      int wi = 0;
      for (int k = 0; k < count && wi < 4; k++) {
        const FileRec &f = files[start + k];
        if (f.isdir || f.is_symlink || f.size == 0 || f.path.empty())
          continue;
        uint64 fsz = f.size;
        if (cum + fsz <= targets[wi]) {
          cum += fsz;
          continue;
        }
        FILE *fp = fopen(f.path.c_str(), "rb");
        if (fp) {
          while (wi < 4 && cum + fsz > targets[wi]) {
            uint64 off = targets[wi] > cum ? (targets[wi] - cum) : 0;
            if (off > 0)
              fseeko(fp, (off_t)off, SEEK_SET);
            while (cur_rem > 0 && off < fsz) {
              size_t want = (size_t)std::min<uint64>(cur_rem, fsz - off);
              size_t old_n = out.size();
              out.resize(old_n + want);
              size_t got = fread(&out[old_n], 1, want, fp);
              out.resize(old_n + got);
              if (got == 0)
                break;
              off += got;
              cur_rem -= got;
            }
            if (cur_rem == 0) {
              wi++;
              cur_rem = WIN;
            } else {
              break;
            }
          }
          fclose(fp);
        }
        cum += fsz;
        while (wi < 4 && cum > targets[wi] && cur_rem == WIN)
          wi++;
      }
    }
    static void make_sub2m(const std::vector<BYTE> &in,
                           std::vector<BYTE> &out) {
      out.clear();
      if (in.size() <= 2048u * 1024u) {
        out = in;
        return;
      }
      // Take up to 512 KiB from each quarter so 2 MiB still spans all 4
      // distributed windows.
      const size_t q = in.size() / 4u;
      const size_t take = std::min<size_t>(q, 512u * 1024u);
      out.reserve(take * 4u);
      for (int w = 0; w < 4; w++) {
        size_t off = (size_t)w * q;
        out.insert(out.end(), in.begin() + off, in.begin() + off + take);
      }
    }
    static void set_lzma_props(std::string &chain, int lc, int lp, int pb) {
      size_t p = 0;
      std::string out;
      while (p <= chain.size()) {
        size_t plus = chain.find('+', p);
        std::string stage = chain.substr(
            p, plus == std::string::npos ? std::string::npos : plus - p);
        size_t lpos = stage.find("lzma:");
        if (lpos != std::string::npos &&
            (lpos == 0 || stage[lpos - 1] == ':')) {
          std::string prefix = stage.substr(0, lpos);
          std::string lrest = stage.substr(lpos);
          std::string cleaned;
          size_t sp = 0;
          while (sp <= lrest.size()) {
            size_t col = lrest.find(':', sp);
            std::string tok = lrest.substr(
                sp, col == std::string::npos ? std::string::npos : col - sp);
            bool is_lclppb =
                ((tok.compare(0, 2, "lc") == 0 ||
                  tok.compare(0, 2, "lp") == 0 ||
                  tok.compare(0, 2, "pb") == 0) &&
                 tok.size() >= 3 && isdigit((unsigned char)tok[2]));
            if (!is_lclppb) {
              if (!cleaned.empty())
                cleaned += ':';
              cleaned += tok;
            }
            if (col == std::string::npos)
              break;
            sp = col + 1;
          }
          char buf[32];
          snprintf(buf, sizeof(buf), ":lc%d:lp%d:pb%d", lc, lp, pb);
          stage = prefix + cleaned + buf;
        }
        if (!out.empty() || p > 0)
          out += '+';
        out += stage;
        if (plus == std::string::npos)
          break;
        p = plus + 1;
      }
      chain.swap(out);
    }
  };

  std::vector<DataBlockRec> data_blocks;
  FileRec *files_ptr = files.empty() ? NULL : &files[0];
  int threads = GetCompressionThreads();

  bool mdl_eligible =
      g_opt_nobitexact && use_auto && method && !strchr(method, '/') &&
      extra_filters.empty() && limit_decomp_mem == 0 && limit_comp_mem == 0 &&
      is_standard_or_x_auto(method) && auto_method_level(method) >= 5;
  if (mdl_eligible && files_ptr) {
    uint64 nbx_budget = default_parallel_mem_budget(limit_comp_mem);
    int cur_lvl = auto_method_level(method);
    struct MdlRunCtx {
      std::vector<BlockTask> *tasks;
      const FileRec *files_ptr;
      int threads;
      int cur_lvl;
      uint64 nbx_budget;
      volatile long next_idx;
      const std::string *def_method;
    };
    struct MdlRunner {
      static void process_one(MdlRunCtx *rc, size_t i,
                              std::vector<BYTE> &sample,
                              std::vector<BYTE> &sample2m) {
        std::vector<BlockTask> &tasks = *rc->tasks;
        const FileRec *files = rc->files_ptr;
        int threads = rc->threads;
        int cur_lvl = rc->cur_lvl;
        uint64 nbx_budget = rc->nbx_budget;
        uint64 insize = 0;
        for (int k = 0; k < tasks[i].count; k++)
          insize += files[tasks[i].start + k].size;
        bool is_mm_raw_cfg = (tasks[i].method.compare(0, 3, "mm:") == 0);
        bool is_bmp_cfg = (tasks[i].method.compare(0, 3, "mm+") == 0 ||
                           tasks[i].method.find("+mm+") != std::string::npos);
        if (insize < (is_mm_raw_cfg ? 512ull * kb
                                    : (is_bmp_cfg ? 2ull * mb : 12ull * mb)))
          return;
        std::string &mth = tasks[i].method;
        if (mth.find(":l128:s64+") != std::string::npos ||
            mth.find(":l64:s16+") != std::string::npos)
          return; // Keep calibrated $dna chain intact
        std::string rep_pfx = "rep:256m";
        size_t rpos = (mth.compare(0, 4, "rep:") == 0) ? 0 : mth.find("+rep:");
        if (rpos != std::string::npos) {
          size_t start_r = (mth[rpos] == '+') ? rpos + 1 : rpos;
          size_t plus = mth.find('+', start_r);
          std::string head = (plus == std::string::npos)
                                 ? mth.substr(start_r)
                                 : mth.substr(start_r, plus - start_r);
          size_t colon = head.find(':', 4);
          rep_pfx = (colon == std::string::npos) ? head : head.substr(0, colon);
        }
        std::string comp_fallback =
            rep_pfx + ":l24:s12+" +
            (threads >= 2 ? "4x4:tor:8m:c3" : "tor:8m:c3");
        std::string ppmd_dict_pfx =
            (cur_lvl >= 6) ? "dict:p:128m:80%+" : "dict:p:64m:80%+";
        const char *ppmd_inner =
            (cur_lvl >= 6)
                ? ((cur_lvl >= 8) ? "ppmd:12:384m:r" : "ppmd:10:384m:r")
                : "ppmd:8:96m:r";
        std::string ppmd_fallback =
            rep_pfx + "+" + ppmd_dict_pfx +
            ((threads >= 2 && !g_opt_solid_continuous)
                 ? nbx_fit_4x4_workers(rep_pfx + "+" + ppmd_dict_pfx,
                                       ppmd_inner, 32 * mb, "", threads, true,
                                       nbx_budget)
                 : std::string(ppmd_inner));
        size_t dpos = mth.find("+delta+");
        bool is_def_delta =
            (mth.compare(0, 4, "rep:") == 0 && dpos != std::string::npos &&
             mth.find("+exe") == std::string::npos);
        bool is_mm_raw = (mth.compare(0, 3, "mm:") == 0);
        bool is_bmp_mm = (mth.compare(0, 3, "mm+") == 0 ||
                          mth.find("+mm+") != std::string::npos);
        bool probe_lclppb = (mth.find("lzma:") != std::string::npos &&
                             mth.find("+exe") == std::string::npos);
        if (!is_def_delta && !is_bmp_mm && !is_mm_raw && !probe_lclppb)
          return;

        MdlHelper::sample_block(files, tasks[i].start, tasks[i].count, insize,
                                sample);
        if (sample.size() < (is_mm_raw ? 256u * 1024u : 512u * 1024u))
          return;

        if (is_mm_raw) {
          MdlHelper::make_sub2m(sample, sample2m);
          nbx_arbitrate_mm_raw(
              mth, sample2m, rc->def_method ? *rc->def_method : std::string());
          return;
        }

        if (is_bmp_mm) {
          uint64 s_tor = MdlHelper::probe(sample, "tor:8m:c3");
          if (mth.compare(0, 3, "mm+") == 0) {
            static const struct {
              const char *mm_hdr;
              const char *probe_spec;
              bool m2;
            } kMmCands[] = {
                {"mm:3*8+", "mm:3*8+grzip:m1:l2048:a", false},
                {"mm:1*8+", "mm:1*8+grzip:m1:l2048:a", false},
                {"mm:4*8+", "mm:4*8+grzip:m1:l2048:a", false},
                {"mm+", "mm+grzip:m1:l2048:a", false},
                {"mm:3*8+", "mm:3*8+grzip:m2:l2048:a", true},
            };
            uint64 base_sz = MdlHelper::probe(sample, kMmCands[0].probe_spec);
            uint64 best_sz = base_sz;
            int best_idx = 0;
            for (int c = 1; c < 5; c++) {
              uint64 sz = MdlHelper::probe(sample, kMmCands[c].probe_spec);
              if (sz != (uint64)-1 &&
                  (best_sz == (uint64)-1 || sz * 1000ull < best_sz * 997ull)) {
                best_sz = sz;
                best_idx = c;
              }
            }
            if (s_tor != (uint64)-1 && best_sz != (uint64)-1 &&
                s_tor * 1000ull < best_sz * 995ull) {
              mth = comp_fallback;
            } else {
              if (strcmp(kMmCands[best_idx].mm_hdr, "mm+") != 0)
                mth.replace(0, 3, kMmCands[best_idx].mm_hdr);
              if (kMmCands[best_idx].m2) {
                size_t gpos = mth.find(":grzip:m1:");
                if (gpos != std::string::npos)
                  mth.replace(gpos, 10, ":grzip:m2:");
              }
            }
            return;
          }
          uint64 s_gr1 = MdlHelper::probe(sample, "mm+grzip:m1:l2048:a");
          uint64 s_gr2 = MdlHelper::probe(sample, "mm+grzip:m2:l2048:a");
          uint64 best_gr = s_gr1;
          if (s_gr2 != (uint64)-1 &&
              (best_gr == (uint64)-1 || s_gr2 * 1000ull < best_gr * 997ull)) {
            best_gr = s_gr2;
            size_t gpos = mth.find(":grzip:m1:");
            if (gpos != std::string::npos)
              mth.replace(gpos, 10, ":grzip:m2:");
            else {
              gpos = mth.find("+grzip:m1:");
              if (gpos != std::string::npos)
                mth.replace(gpos, 10, "+grzip:m2:");
            }
          }
          if (s_tor != (uint64)-1 && best_gr != (uint64)-1 &&
              s_tor * 1000ull < best_gr * 995ull)
            mth = comp_fallback;
          return;
        }

        MdlHelper::make_sub2m(sample, sample2m);
        std::string lzma_probe_prefix;
        uint64 def_base_sz = (uint64)-1;
        if (is_def_delta) {
          uint64 s_tor = MdlHelper::probe(sample, "tor:8m:c3");
          if (s_tor == (uint64)-1)
            return;
          double r_tor = (double)s_tor / (double)sample.size();
          if (r_tor >= 0.98) {
            mth = comp_fallback;
            return;
          }
          uint64 s_del = MdlHelper::probe(
              sample2m, "delta+lzma:4m:fast:32:mc16:lc3:lp0:pb2");
          uint64 s_nod =
              MdlHelper::probe(sample2m, "lzma:4m:fast:32:mc16:lc3:lp0:pb2");
          if (s_del == (uint64)-1 && s_nod == (uint64)-1)
            return;
          uint64 s_lz_best = s_del;
          bool use_delta = true;
          if (s_nod != (uint64)-1 &&
              (s_del == (uint64)-1 || s_nod * 1000ull < s_del * 997ull)) {
            s_lz_best = s_nod;
            use_delta = false;
          }
          double r_lz = (double)s_lz_best / (double)sample2m.size();
          if (r_tor >= 0.85 && r_tor * 0.985 < r_lz) {
            mth = comp_fallback;
            return;
          }
          if (!use_delta)
            mth.replace(dpos, 7, "+");
          else
            lzma_probe_prefix = "delta+";
          def_base_sz = s_lz_best;

          bool allow_ppmd_fb =
              (tasks[i].dtype != "$obj" && tasks[i].dtype != "$tar");
          if (r_tor < 0.85 && allow_ppmd_fb) {
            uint64 s_lz_strong = MdlHelper::probe(
                sample2m,
                (lzma_probe_prefix + "lzma:4m:normal:bt4:32:mc32").c_str());
            const char *ppmd_probe =
                (cur_lvl >= 6) ? "ppmd:10:64m" : "ppmd:8:64m";
            uint64 s_ppmd = MdlHelper::probe(sample2m, ppmd_probe);
            if (s_ppmd != (uint64)-1 && s_lz_strong != (uint64)-1 &&
                s_ppmd * 1000ull < s_lz_strong * 900ull) {
              mth = ppmd_fallback;
              return;
            }
          }
        }

        // Arbitrate LZMA (lc, lp, pb) on non-exe blocks using distributed 2 MiB
        // slice (>= 1.0% win)
        if (probe_lclppb && mth.find("lzma:") != std::string::npos) {
          bool is_code = (mth.find(":lc4:lp0:pb0") != std::string::npos);
          const int cands[4][3] = {{is_code ? 4 : 3, 0, is_code ? 0 : 2},
                                   {is_code ? 3 : 4, 0, is_code ? 2 : 0},
                                   {2, 1, 1},
                                   {2, 2, 2}};
          const uint64 thresh = 990ull;
          uint64 best_sz =
              (!is_code && is_def_delta) ? def_base_sz : (uint64)-1;
          int start_c = (best_sz != (uint64)-1) ? 1 : 0;
          int best_idx = 0;
          for (int c = start_c; c < 4; c++) {
            char pbuf[128];
            snprintf(pbuf, sizeof(pbuf),
                     "%slzma:4m:fast:32:mc16:lc%d:lp%d:pb%d",
                     lzma_probe_prefix.c_str(), cands[c][0], cands[c][1],
                     cands[c][2]);
            uint64 sz = MdlHelper::probe(sample2m, pbuf);
            if (sz != (uint64)-1) {
              if (c == 0) {
                best_sz = sz;
                best_idx = 0;
              } else if (best_sz == (uint64)-1 ||
                         sz * 1000ull < best_sz * thresh) {
                best_sz = sz;
                best_idx = c;
              }
            }
          }
          if (best_idx > 0) {
            MdlHelper::set_lzma_props(mth, cands[best_idx][0],
                                      cands[best_idx][1], cands[best_idx][2]);
          }
        }
      }
      static ARC_THREAD_CALL worker(void *arg) {
        MdlRunCtx *rc = (MdlRunCtx *)arg;
        std::vector<BYTE> sample, sample2m;
        for (;;) {
          long idx = __sync_fetch_and_add(&rc->next_idx, 1);
          if (idx >= (long)rc->tasks->size())
            break;
          process_one(rc, (size_t)idx, sample, sample2m);
        }
        return ARC_THREAD_RET_VAL;
      }
    };
    MdlRunCtx mctx = {&tasks,     files_ptr, threads,        cur_lvl,
                      nbx_budget, 0,         &default_method};
    int nw = std::min(std::min(threads, 4), (int)tasks.size());
    if (nw > 1) {
      std::vector<ArcThread> mthreads;
      for (int w = 1; w < nw; w++)
        mthreads.push_back(
            arc_spawn_thread((ArcThreadFunc)MdlRunner::worker, &mctx));
      MdlRunner::worker(&mctx);
      for (size_t w = 0; w < mthreads.size(); w++)
        arc_wait_thread(mthreads[w]);
    } else {
      std::vector<BYTE> sample, sample2m;
      for (size_t i = 0; i < tasks.size(); i++)
        MdlRunner::process_one(&mctx, i, sample, sample2m);
    }
  }

  if (g_opt_nobitexact && threads >= 4) {
    for (size_t i = 0; i < tasks.size(); i++) {
      uint64 insize = 0;
      for (int k = 0; k < tasks[i].count; k++)
        insize += files[tasks[i].start + k].size;
      const std::string mth =
          tasks[i].method.empty() ? default_method : tasks[i].method;
      tasks[i].method = nbx_balance_4x4_lzma(mth, insize, threads);
    }
  }

  std::vector<uint8_t> embed_cls_blob;
  if (!sfx_stub.empty() && g_opt_embed_cls) {
    std::vector<std::string> used_methods;
    used_methods.push_back(default_method);
    if (verbatim_blocks) {
      for (size_t i = 0; i < verbatim_blocks->size(); i++) {
        if (!(*verbatim_blocks)[i].compressor.empty())
          used_methods.push_back((*verbatim_blocks)[i].compressor);
      }
    }
    for (size_t i = 0; i < tasks.size(); i++) {
      if (!tasks[i].method.empty())
        used_methods.push_back(tasks[i].method);
    }
    int embed_cnt = 0;
    uint64_t embed_orig = 0;
    sfx_prepare_cls_container(g_self_argv0, sfx_stub, g_opt_sfx_spec,
                              used_methods, embed_cls_blob, embed_cnt,
                              embed_orig);
    if (embed_cnt > 0) {
      msg("Embedding %d CLS file(s) (%llu -> %llu bytes)\n", embed_cnt,
          (unsigned long long)embed_orig,
          (unsigned long long)embed_cls_blob.size());
    }
  }

  VolumeWriter out(arcname, vol_size, vol_rest_size);
  CHECK(out.open(), (s, "ERROR: can't create archive %s", arcname.c_str()));

  if (!sfx_stub.empty()) {
    FILE *sf = fopen(sfx_stub.c_str(), "rb");
    CHECK(sf != NULL, (s, "ERROR: cannot open SFX stub %s (%s)",
                       sfx_stub.c_str(), strerror(errno)));
    char sfx_buf[65536];
    size_t nr;
    uint64 stub_bytes = 0;
    while ((nr = fread(sfx_buf, 1, sizeof(sfx_buf), sf)) > 0) {
      CHECK(out.write(sfx_buf, nr),
            (s, "ERROR: failed writing SFX stub into %s", arcname.c_str()));
      stub_bytes += nr;
    }
    fclose(sf);
    CHECK(stub_bytes > 0,
          (s, "ERROR: SFX stub %s is empty or unreadable", sfx_stub.c_str()));
    if (!embed_cls_blob.empty()) {
      CHECK(out.write(&embed_cls_blob[0], embed_cls_blob.size()),
            (s, "ERROR: failed writing embedded CLS blob into %s",
             arcname.c_str()));
    }
  }

  ByteWriter header;
  header.write_u32(aSIGNATURE);
  header.write_u32(aARCHIVE_VERSION);
  BlockInfo header_block =
      write_control_block(&out, HEADER_BLOCK, aNO_COMPRESSION, header);

  std::vector<DataBlockRec> verbatim_recs;
  std::vector<FileRec> verbatim_files;
  if (verbatim_blocks && !verbatim_blocks->empty()) {
    MYFILE vsrc;
    std::string open_src;
    std::vector<char> vbuf(256u << 10);
    for (size_t vi = 0; vi < verbatim_blocks->size(); vi++) {
      const VerbatimBlockSource &vb = (*verbatim_blocks)[vi];
      if (vb.src_arcname != open_src) {
        if (!open_src.empty())
          vsrc.close();
        vsrc.open((char *)vb.src_arcname.c_str(), READ_MODE);
        CHECK(vsrc.isopen(),
              (s, "ERROR: cannot open source archive %s for verbatim block copy",
               vb.src_arcname.c_str()));
        open_src = vb.src_arcname;
      }
      FILESIZE new_pos = out.tell();
      if (vb.compsize > 0) {
        vsrc.seek(vb.pos);
        FILESIZE rem = vb.compsize;
        while (rem > 0) {
          int chunk = (int)std::min<FILESIZE>((FILESIZE)vbuf.size(), rem);
          int got = vsrc.tryRead(&vbuf[0], chunk);
          CHECK(got == chunk,
                (s, "ERROR: reading verbatim block from %s failed",
                 vb.src_arcname.c_str()));
          CHECK(out.write(&vbuf[0], (size_t)got),
                (s, "ERROR: writing verbatim block to %s failed",
                 arcname.c_str()));
          rem -= got;
        }
      }
      DataBlockRec vrec;
      vrec.start = (int)verbatim_files.size();
      vrec.count = (int)vb.files.size();
      memset(&vrec.info, 0, sizeof(vrec.info));
      vrec.info.type = DATA_BLOCK;
      strncopy(vrec.info.compressor, (char *)vb.compressor.c_str(), MAX_METHOD_STRLEN);
      vrec.info.pos = new_pos;
      vrec.info.origsize = vb.origsize;
      vrec.info.compsize = vb.compsize;
      vrec.info.crc = vb.crc;
      verbatim_recs.push_back(vrec);
      for (size_t fi = 0; fi < vb.files.size(); fi++)
        verbatim_files.push_back(vb.files[fi]);
    }
    if (!open_src.empty())
      vsrc.close();
    msg("Copied %zu intact block(s) verbatim\n", verbatim_blocks->size());
  }

  bool has_4x4 = false;
  for (size_t i = 0; i < tasks.size(); i++) {
    const std::string &mth =
        tasks[i].method.empty() ? default_method : tasks[i].method;
    if (mth.find("4x4") != std::string::npos) {
      has_4x4 = true;
      break;
    }
  }

  if (g_opt_nobitexact && threads > 1 && tasks.size() > 1) {
    choose_block_temp_dir(arcname, tasks, files_ptr, true);
    compress_blocks_concurrently(&out, tasks, default_method, password,
                                 algorithm, files_ptr, threads, limit_comp_mem,
                                 nbx_hi_auto, data_blocks);
  } else if (use_auto && threads > 1 && tasks.size() > 1) {
    choose_block_temp_dir(arcname, tasks, files_ptr, true);
    compress_groups_parallel(out, tasks, default_method, password, algorithm,
                             files_ptr, threads, limit_comp_mem, data_blocks);
  } else if (threads <= 1 || tasks.size() <= 1 || has_4x4 || use_auto ||
             (!g_opt_nobitexact &&
              method_has_global_stream_state(default_method))) {
    for (size_t i = 0; i < tasks.size(); i++) {
      DataBlockRec rec;
      rec.start = tasks[i].start;
      rec.count = tasks[i].count;
      const char *block_method = tasks[i].method.empty()
                                     ? default_method.c_str()
                                     : tasks[i].method.c_str();
      rec.info = compress_range(&out, block_method, password, algorithm,
                                files_ptr, rec.start, rec.count, true);
      data_blocks.push_back(rec);
    }
  } else {
    choose_block_temp_dir(arcname, tasks, files_ptr, false);
    std::vector<BlockCompressJob *> jobs;
    for (size_t i = 0; i < tasks.size(); i++) {
      BlockCompressJob *job = new BlockCompressJob();
      job->block_idx = (int)i;
      job->start = tasks[i].start;
      job->count = tasks[i].count;
      job->method = tasks[i].method.empty() ? default_method : tasks[i].method;
      jobs.push_back(job);
    }

    MultiBlockPoolContext ctx;
    ctx.jobs = &jobs;
    ctx.next_job = 0;
    ctx.total_jobs = jobs.size();
    ctx.method = method;
    ctx.password = password;
    ctx.algorithm = algorithm;
    ctx.files = files_ptr;
    ctx.global_error = 0;

    int num_workers = (int)std::min((size_t)threads, jobs.size());
    std::vector<ArcThread> workers;
    for (int w = 0; w < num_workers; w++) {
      ArcThread th = arc_spawn_thread((ArcThreadFunc)block_worker_func, &ctx);
      if (th) workers.push_back(th);
    }
    if (workers.empty())
      block_worker_func(&ctx);

    for (size_t w = 0; w < workers.size(); w++) {
      arc_wait_thread(workers[w]);
    }

    for (size_t i = 0; i < jobs.size(); i++) {
      BlockCompressJob *job = jobs[i];
      FILESIZE block_start_pos = out.tell();
      CHECK(job->writer.copy_to(&out),
            (s, "ERROR: writing block %d to archive failed", (int)i));
      DataBlockRec rec;
      rec.start = job->start;
      rec.count = job->count;
      rec.info = job->info;
      rec.info.pos = block_start_pos;
      data_blocks.push_back(rec);
      delete job;
    }
  }

  std::string dir_base =
      !g_opt_dir_method.empty() ? map_method(g_opt_dir_method.c_str())
                                : std::string(aDEFAULT_DIR_COMPRESSION);
  std::string dir_method = canonize_method_chain(dir_base.c_str(), 0);
  char dir_compress_m[MAX_METHOD_STRLEN], dir_store_m[MAX_METHOD_STRLEN];
  dir_compress_m[0] = 0;
  dir_store_m[0] = 0;
  struct DirBufWiper {
    char *p;
    size_t n;
    ~DirBufWiper() {
      volatile char *vp = (volatile char *)p;
      for (size_t k = 0; k < n; k++) vp[k] = 0;
    }
  } _dcm_wiper = {dir_compress_m, sizeof(dir_compress_m)}, _dsm_wiper = {dir_store_m, sizeof(dir_store_m)};
  if (g_has_hdr_secret)
    wrap_encryption_bytes(dir_method.c_str(), g_hdr_secret.data(),
                          g_hdr_secret.size(), algorithm, dir_compress_m,
                          dir_store_m);
  else
    wrap_encryption(dir_method.c_str(), hp_password, algorithm, dir_compress_m,
                    dir_store_m);

  FILESIZE dir_pos = out.tell();
  ByteWriter dir;
  if (!verbatim_recs.empty()) {
    int vfile_shift = (int)verbatim_files.size();
    std::vector<DataBlockRec> all_blocks;
    all_blocks.reserve(verbatim_recs.size() + data_blocks.size());
    for (size_t i = 0; i < verbatim_recs.size(); i++)
      all_blocks.push_back(verbatim_recs[i]);
    for (size_t i = 0; i < data_blocks.size(); i++) {
      DataBlockRec r = data_blocks[i];
      r.start += vfile_shift;
      all_blocks.push_back(r);
    }
    verbatim_files.insert(verbatim_files.end(), files.begin(), files.end());
    write_dir_block(dir, all_blocks, verbatim_files, dir_pos);
  } else {
    write_dir_block(dir, data_blocks, files, dir_pos);
  }
  BlockInfo dir_block =
      write_control_block(&out, DIR_BLOCK, dir_compress_m, dir_store_m, dir);

  std::string footer_method = canonize_method_chain(dir_base.c_str(), 0);
  char footer_compress_m[MAX_METHOD_STRLEN], footer_store_m[MAX_METHOD_STRLEN];
  footer_compress_m[0] = 0;
  footer_store_m[0] = 0;
  struct FtrBufWiper {
    char *p;
    size_t n;
    ~FtrBufWiper() {
      volatile char *vp = (volatile char *)p;
      for (size_t k = 0; k < n; k++) vp[k] = 0;
    }
  } _fcm_wiper = {footer_compress_m, sizeof(footer_compress_m)}, _fsm_wiper = {footer_store_m, sizeof(footer_store_m)};
  if (g_has_hdr_secret)
    wrap_encryption_bytes(footer_method.c_str(), g_hdr_secret.data(),
                          g_hdr_secret.size(), algorithm, footer_compress_m,
                          footer_store_m);
  else
    wrap_encryption(footer_method.c_str(), hp_password, algorithm,
                    footer_compress_m, footer_store_m);

  write_recovery_and_footer(out, header_block, dir_block, footer_compress_m,
                            footer_store_m, comment, rr_spec);

  out_vol_names = out.volume_names;
  out_total_written = out.total_written;
  CHECK(out.close(), (s, "ERROR: failed to flush/close archive '%s'", arcname.c_str()));
  if (!sfx_stub.empty()) {
#ifndef _WIN32
    chmod(arcname.c_str(), 0755);
#endif
  }
  if (g_opt_copy_cls && (sfx_stub.empty() || !g_opt_embed_cls)) {
    std::vector<std::string> used_methods;
    if (verbatim_blocks) {
      for (size_t i = 0; i < verbatim_blocks->size(); i++) {
        if (!(*verbatim_blocks)[i].compressor.empty())
          used_methods.push_back((*verbatim_blocks)[i].compressor);
      }
    }
    for (size_t i = 0; i < tasks.size(); i++) {
      used_methods.push_back(tasks[i].method.empty() ? default_method
                                                     : tasks[i].method);
    }
    copy_used_cls_beside_archive(arcname, used_methods, g_self_argv0, sfx_stub,
                                 g_opt_sfx_spec);
  }
  return true;
}

static std::vector<std::string> g_active_temp_dirs;
static std::string g_cleanup_new_arc;
static bool g_cleanup_new_arc_mv = false;

static void secure_wipe_string(std::string &s) {
  if (!s.empty()) {
    volatile char *p = (volatile char *)&s[0];
    for (size_t i = 0; i < s.size(); i++)
      p[i] = 0;
    s.clear();
  }
}

static void remove_dir_recursive(const std::string &path);

static void arc_atexit_cleanup() {
  secure_wipe_string(g_data_secret);
  secure_wipe_string(g_hdr_secret);
  secure_wipe_string(g_decrypt_secret);
  if (g_cleanup_open_fp) {
    fclose(g_cleanup_open_fp);
    g_cleanup_open_fp = NULL;
  }
  if (!g_cleanup_new_arc.empty()) {
    unlink(g_cleanup_new_arc.c_str());
    if (g_cleanup_new_arc_mv) {
      for (int i = 1; i <= MAX_VOL_SCAN; i++) {
        char vbuf[MY_FILENAME_MAX * 4];
        snprintf(vbuf, sizeof(vbuf), "%s.%03d", g_cleanup_new_arc.c_str(), i);
        if (unlink(vbuf) != 0)
          break;
      }
    }
    g_cleanup_new_arc.clear();
  }
  for (size_t i = 0; i < g_active_temp_dirs.size(); i++) {
    if (!g_active_temp_dirs[i].empty())
      remove_dir_recursive(g_active_temp_dirs[i]);
  }
  g_active_temp_dirs.clear();
}

static std::string make_temp_dir() {
#ifdef _WIN32
  wchar_t tmp_path[MAX_PATH] = {0};
  bool have_base = false;
  if (!g_work_dir.empty()) {
    std::wstring wwork = win_utf8_to_wide(g_work_dir.c_str());
    if (!wwork.empty() && wwork.size() < MAX_PATH - 24) {
      wcsncpy(tmp_path, wwork.c_str(), MAX_PATH - 1);
      tmp_path[MAX_PATH - 1] = L'\0';
      size_t l = wcslen(tmp_path);
      if (l > 0 && tmp_path[l - 1] != L'\\' && tmp_path[l - 1] != L'/') {
        tmp_path[l++] = L'\\';
        tmp_path[l] = L'\0';
      }
      have_base = true;
    }
  }
  if (!have_base) {
    DWORD tlen = GetTempPathW(MAX_PATH, tmp_path);
    if (tlen == 0 || tlen >= MAX_PATH - 24)
      CHECK(false, (s, "ERROR: can't determine temporary directory"));
  }
  unsigned long pid = (unsigned long)GetCurrentProcessId();
  ULONGLONG tick = GetTickCount64();
  wchar_t cand[MAX_PATH] = {0};
  bool created = false;
  for (unsigned attempt = 0; attempt < 256; attempt++) {
    _snwprintf(cand, MAX_PATH, L"%lsarc_%lu_%llu_%u",
               tmp_path, pid, (unsigned long long)(tick + attempt), attempt);
    cand[MAX_PATH - 1] = L'\0';
    if (CreateDirectoryW(cand, NULL)) {
      DWORD attr = GetFileAttributesW(cand);
      if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
        RemoveDirectoryW(cand);
        continue;
      }
      created = true;
      break;
    }
  }
  if (!created && !g_work_dir.empty()) {
    DWORD tlen = GetTempPathW(MAX_PATH, tmp_path);
    if (tlen > 0 && tlen < MAX_PATH - 24) {
      for (unsigned attempt = 0; attempt < 256; attempt++) {
        _snwprintf(cand, MAX_PATH, L"%lsarc_%lu_%llu_%u",
                   tmp_path, pid, (unsigned long long)(tick + 256 + attempt), attempt);
        cand[MAX_PATH - 1] = L'\0';
        if (CreateDirectoryW(cand, NULL)) {
          DWORD attr = GetFileAttributesW(cand);
          if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {
            RemoveDirectoryW(cand);
            continue;
          }
          created = true;
          break;
        }
      }
    }
  }
  CHECK(created, (s, "ERROR: can't create temporary directory"));
  std::string res = win_wide_to_utf8(cand);
  g_active_temp_dirs.push_back(res);
  return res;
#else
  char tmpl[PATH_MAX];
  if (!g_work_dir.empty())
    snprintf(tmpl, sizeof(tmpl), "%s/arc_mod_XXXXXX", g_work_dir.c_str());
  else
    snprintf(tmpl, sizeof(tmpl), "/tmp/arc_mod_XXXXXX");
  char *d = mkdtemp(tmpl);
  if (!d && !g_work_dir.empty()) {
    snprintf(tmpl, sizeof(tmpl), "/tmp/arc_mod_XXXXXX");
    d = mkdtemp(tmpl);
  }
  CHECK(d, (s, "ERROR: can't create temporary directory %s", tmpl));
  std::string res(d);
  g_active_temp_dirs.push_back(res);
  return res;
#endif
}

static void remove_dir_recursive(const std::string &path) {
  if (path.empty())
    return;
  DIR *d = opendir(path.c_str());
  if (!d)
    return;
  while (struct dirent *e = readdir(d)) {
    if (strequ(e->d_name, ".") || strequ(e->d_name, ".."))
      continue;
    std::string child = path + "/" + e->d_name;
    struct stat st;
    if (lstat(child.c_str(), &st) == 0) {
      if (S_ISDIR(st.st_mode)) {
        if (!is_link_path(child.c_str()))
          remove_dir_recursive(child);
        else
          rmdir(child.c_str());
      } else {
        unlink(child.c_str());
      }
    }
  }
  closedir(d);
  rmdir(path.c_str());
}

static void replace_archive_files(const std::string &arcname,
                                  const std::string &tmp_arcname,
                                  uint64 vol_size, bool is_sfx = false) {
  if (vol_size == 0) {
    // Atomic single-volume swap with backup rollback (never unlink original first)
#ifndef _WIN32
    struct stat orig_st;
    bool have_mode = (stat(arcname.c_str(), &orig_st) == 0);
#endif
    std::string bak = arcname + ".bak_replace";
    unlink(bak.c_str());
    bool had_orig = (arc_rename(arcname.c_str(), bak.c_str()) == 0);
    if (arc_rename(tmp_arcname.c_str(), arcname.c_str()) != 0) {
      int err = errno;
      if (had_orig)
        arc_rename(bak.c_str(), arcname.c_str());
      CHECK(false, (s, "ERROR: failed to replace archive %s (%s); original preserved",
                    arcname.c_str(), strerror(err)));
    }
    if (had_orig)
      unlink(bak.c_str());
    if (is_sfx)
      chmod(arcname.c_str(), 0755);
#ifndef _WIN32
    else if (have_mode)
      chmod(arcname.c_str(), orig_st.st_mode & 07777);
#endif
    return;
  }

  // Multi-volume safe swap: count new volumes, back up existing volumes, rename new, rollback on error
  int new_count = 0;
  for (int i = 1; i <= MAX_VOL_SCAN; i++) {
    char tmp_vbuf[MY_FILENAME_MAX * 4];
    snprintf(tmp_vbuf, sizeof(tmp_vbuf), "%s.%03d", tmp_arcname.c_str(), i);
    struct stat st;
    if (lstat(tmp_vbuf, &st) != 0)
      break;
    new_count = i;
  }
  CHECK(new_count > 0, (s, "ERROR: no replacement volumes found for %s", arcname.c_str()));

  int old_count = 0;
  for (int i = 1; i <= MAX_VOL_SCAN; i++) {
    char vbuf[MY_FILENAME_MAX * 4];
    char bak_vbuf[MY_FILENAME_MAX * 4];
    snprintf(vbuf, sizeof(vbuf), "%s.%03d", arcname.c_str(), i);
    snprintf(bak_vbuf, sizeof(bak_vbuf), "%s.%03d.bak_replace", arcname.c_str(), i);
    struct stat st;
    if (lstat(vbuf, &st) != 0)
      break;
    unlink(bak_vbuf);
    if (arc_rename(vbuf, bak_vbuf) != 0) {
      int err = errno;
      for (int j = 1; j < i; j++) {
        char rv[MY_FILENAME_MAX * 4];
        char rb[MY_FILENAME_MAX * 4];
        snprintf(rv, sizeof(rv), "%s.%03d", arcname.c_str(), j);
        snprintf(rb, sizeof(rb), "%s.%03d.bak_replace", arcname.c_str(), j);
        arc_rename(rb, rv);
      }
      CHECK(false, (s, "ERROR: failed to back up volume %.200s (%s); original preserved",
                    vbuf, strerror(err)));
    }
    old_count = i;
  }
  // Remove legacy single-file archive only after volumes are backed up
  std::string single_bak = arcname + ".bak_replace";
  unlink(single_bak.c_str());
  bool had_single = (arc_rename(arcname.c_str(), single_bak.c_str()) == 0);

  for (int i = 1; i <= new_count; i++) {
    char tmp_vbuf[MY_FILENAME_MAX * 4];
    char new_vbuf[MY_FILENAME_MAX * 4];
    snprintf(tmp_vbuf, sizeof(tmp_vbuf), "%s.%03d", tmp_arcname.c_str(), i);
    snprintf(new_vbuf, sizeof(new_vbuf), "%s.%03d", arcname.c_str(), i);
    if (arc_rename(tmp_vbuf, new_vbuf) != 0) {
      int err = errno;
      for (int j = 1; j < i; j++) {
        char rv[MY_FILENAME_MAX * 4];
        snprintf(rv, sizeof(rv), "%s.%03d", arcname.c_str(), j);
        unlink(rv);
      }
      for (int j = 1; j <= old_count; j++) {
        char vbuf[MY_FILENAME_MAX * 4];
        char bak_vbuf[MY_FILENAME_MAX * 4];
        snprintf(vbuf, sizeof(vbuf), "%s.%03d", arcname.c_str(), j);
        snprintf(bak_vbuf, sizeof(bak_vbuf), "%s.%03d.bak_replace", arcname.c_str(), j);
        arc_rename(bak_vbuf, vbuf);
      }
      if (had_single)
        arc_rename(single_bak.c_str(), arcname.c_str());
      CHECK(false, (s, "ERROR: failed to install volume %.200s (%s); original preserved",
                    new_vbuf, strerror(err)));
    }
  }
  for (int j = 1; j <= old_count; j++) {
    char bak_vbuf[MY_FILENAME_MAX * 4];
    snprintf(bak_vbuf, sizeof(bak_vbuf), "%s.%03d.bak_replace", arcname.c_str(), j);
    unlink(bak_vbuf);
  }
  if (had_single)
    unlink(single_bak.c_str());
  if (is_sfx) {
    char v1[MY_FILENAME_MAX * 4];
    snprintf(v1, sizeof(v1), "%s.001", arcname.c_str());
    chmod(v1, 0755);
  }
}

struct ExistingFile {
  std::string fullname;
  uint64 size;
  uint32 mtime;
  uint8 isdir;
  uint32 crc;
  int block_idx;
  uint32 mode;
  bool is_symlink;
  std::string symlink_target;
};

struct ExistingArchiveInfo {
  bool exists;
  bool is_multivol;
  bool is_sfx;
  bool is_locked;
  bool header_encrypted;
  time_t orig_mtime;
  time_t orig_atime;
  uint64 first_vol_size;
  uint64 rest_vol_size;
  std::string comment;
  std::string rr_settings;
  std::vector<ExistingFile> files;
  int num_blocks;
  std::vector<BLOCK> data_blocks;
  std::vector<std::string> block_compressors;
};

static bool check_archive_exists(const std::string &arcname) {
  if (file_exists((char *)arcname.c_str()))
    return true;
  char buf[MY_FILENAME_MAX * 4];
  snprintf(buf, sizeof(buf), "%s.001", arcname.c_str());
  if (file_exists(buf))
    return true;
  return false;
}

static bool is_cipher_stage_name(const std::string &stage) {
  size_t cut = stage.find_first_of(":/");
  std::string raw_name = cut == std::string::npos ? stage : stage.substr(0, cut);
  std::string name = str_lower_copy(raw_name.c_str());
  return name == "aes" || name == "aes-128" || name == "aes-192" ||
         name == "aes-256" || name == "blowfish" || name == "twofish" ||
         name == "serpent";
}

static std::string strip_encryption_stages(const std::string &chain) {
  std::string out;
  size_t pos = 0;
  while (pos < chain.size()) {
    size_t plus = chain.find('+', pos);
    std::string stage =
        plus == std::string::npos ? chain.substr(pos) : chain.substr(pos, plus - pos);
    if (!stage.empty() && !is_cipher_stage_name(stage)) {
      if (!out.empty())
        out += '+';
      out += stage;
    }
    if (plus == std::string::npos)
      break;
    pos = plus + 1;
  }
  return out;
}

static std::string pick_preserved_archive_method(const ExistingArchiveInfo &info) {
  std::vector<uint64> block_bytes(info.block_compressors.size(), 0);
  for (size_t k = 0; k < info.files.size(); k++) {
    int bi = info.files[k].block_idx;
    if (bi >= 0 && (size_t)bi < block_bytes.size())
      block_bytes[(size_t)bi] += info.files[k].size;
  }
  std::string best;
  uint64 best_size = 0;
  std::string fallback;
  size_t n = info.block_compressors.size();
  for (size_t i = 0; i < n; i++) {
    std::string m = strip_encryption_stages(info.block_compressors[i]);
    if (m.empty())
      continue;
    if (fallback.empty())
      fallback = m;
    if (strcasecmp(m.c_str(), "storing") == 0 || m == "0")
      continue;
    uint64 sz = (i < info.data_blocks.size() && info.data_blocks[i].origsize > 0)
                    ? (uint64)info.data_blocks[i].origsize
                    : block_bytes[i];
    if (best.empty() || sz > best_size) {
      best = m;
      best_size = sz;
    }
  }
  return !best.empty() ? best : fallback;
}

static bool inspect_archive(const std::string &arcname, const char *password,
                            ExistingArchiveInfo &info,
                            const std::string *explicit_secret = NULL) {
  info.exists = false;
  info.is_multivol = false;
  info.is_sfx = false;
  info.is_locked = false;
  info.header_encrypted = false;
  info.orig_mtime = 0;
  info.orig_atime = 0;
  info.first_vol_size = 0;
  info.rest_vol_size = 0;
  info.files.clear();
  info.data_blocks.clear();
  info.block_compressors.clear();
  info.comment.clear();
  info.rr_settings.clear();

  if (!check_archive_exists(arcname))
    return false;

  if (explicit_secret)
    SetArchivePasswordBytes(explicit_secret->data(), explicit_secret->size());
  else if (g_has_decrypt_secret)
    SetArchivePasswordBytes(g_decrypt_secret.data(), g_decrypt_secret.size());
  else
    SetArchivePassword((char *)password);
  ARCHIVE arc;
  arc.arcfile.open((char *)arcname.c_str(), READ_MODE);
  if (!arc.arcfile.isopen())
    return false;

  info.exists = true;
  {
    struct stat ast;
    std::string stat_path = (arc.arcfile.num_vols > 1) ? (arcname + ".001") : arcname;
    if (lstat(stat_path.c_str(), &ast) == 0) {
      info.orig_mtime = ast.st_mtime;
      info.orig_atime = ast.st_atime;
    }
  }
  if (arc.arcfile.num_vols > 1) {
    info.is_multivol = true;
    info.first_vol_size = arc.arcfile.vols[0].size;
    info.rest_vol_size = (arc.arcfile.num_vols > 2) ? arc.arcfile.vols[1].size
                                                    : info.first_vol_size;
  }

  arc.read_structure();
  info.is_sfx = (arc.SFXSize > 0);
  info.is_locked = (arc.arcLocked != 0);
  if (arc.arcComment.size > 0) {
    info.comment.assign(arc.arcComment.data, arc.arcComment.size);
  }
  if (arc.arcRRSettings && arc.arcRRSettings[0]) {
    info.rr_settings = arc.arcRRSettings;
  }

  int dir_idx = -1;
  for (int i = 0; i < arc.control_blocks_descriptors.size; i++) {
    if (arc.control_blocks_descriptors[i].type == DIR_BLOCK) {
      dir_idx = i;
      break;
    }
  }
  if (dir_idx < 0) {
    arc.arcfile.close();
    CHECK(false, (s, "ERROR: archive %s is corrupt (missing directory block)",
                  arcname.c_str()));
  }
  if (arc.control_blocks_descriptors[dir_idx].compressor &&
      compressorIsEncrypted(arc.control_blocks_descriptors[dir_idx].compressor))
    info.header_encrypted = true;

  DIRECTORY_BLOCK dir(arc, arc.control_blocks_descriptors[dir_idx]);
  info.num_blocks = dir.num_of_blocks;
  for (int b = 0; b < dir.num_of_blocks; b++) {
    info.data_blocks.push_back(dir.data_block[b]);
    info.block_compressors.push_back(
        dir.data_block[b].compressor ? std::string(dir.data_block[b].compressor)
                                     : std::string());
  }

  char namebuf[MY_FILENAME_MAX * 4];
  int b_cursor = 0;
  for (int i = 0; i < dir.total_files; i++) {
    ExistingFile ef;
    ef.fullname = dir.fullname(i, namebuf);
    ef.size = dir.size[i];
    ef.mtime = (uint32)dir.time[i];
    ef.isdir = dir.isdir[i] ? 1 : 0;
    ef.crc = dir.crc[i];
    ef.mode = dir.mode[i];
    ef.is_symlink = dir.issymlink[i] ? true : false;
    ef.symlink_target = (dir.symlink_target[i] && dir.symlink_target[i][0])
                            ? dir.symlink_target[i]
                            : "";
    while (b_cursor + 1 < dir.num_of_blocks && i >= dir.block_end(b_cursor))
      b_cursor++;
    ef.block_idx = (dir.num_of_blocks > 0) ? b_cursor : 0;
    info.files.push_back(ef);
  }
  arc.arcfile.close();
  return true;
}

struct DecompressContext {
  MYFILE *arcfile;
  FILESIZE bytes_left;
  FILESIZE bytes_to_write;
  int cur_fd;
  uint cur_crc;
  bool has_error;
  std::string cur_full_dest;
  std::vector<std::string> file_paths;
  std::vector<uint64> file_sizes;
  std::vector<uint32> file_mtimes;
  std::vector<uint32> file_crcs;
  std::set<std::string> needed;
  std::string base_dir;
  size_t base_dir_len;
  int cur_idx;
  int last_needed_idx;
};

static inline int safe_open_preserved_out(const char *base_dir, size_t base_len,
                                          const char *fullpath) {
  if (!is_resolved_path_under_base(base_dir, fullpath, false))
    return -1;
  if (path_has_symlink_component(fullpath, base_len, true) ||
      is_link_path(fullpath))
    return -1;
#ifdef FREEARC_WIN
  std::wstring wfn = win_utf8_to_wide(fullpath);
  if (wfn.empty())
    return -1;
  return ::_wopen(wfn.c_str(), _O_WRONLY | _O_BINARY | _O_CREAT | _O_TRUNC,
                  _S_IREAD | _S_IWRITE);
#else
  return ::open(fullpath, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
#endif
}

static inline bool write_preserved_all(int fd, const char *buf, int size) {
  int off = 0;
  while (off < size) {
#ifdef FREEARC_WIN
    int n = ::_write(fd, buf + off, (unsigned int)(size - off));
#else
    ssize_t n = ::write(fd, buf + off, (size_t)(size - off));
#endif
    if (n <= 0) {
#ifndef _WIN32
      if (n < 0 && errno == EINTR)
        continue;
#endif
      return false;
    }
    off += (int)n;
  }
  return true;
}

static inline void close_preserved_fd(int &fd) {
  if (fd >= 0) {
#ifdef FREEARC_WIN
    ::_close(fd);
#else
    ::close(fd);
#endif
    fd = -1;
  }
}

static int decompress_cb(const char *what, void *buf, int size, void *aux) {
  DecompressContext *ctx = (DecompressContext *)aux;
  if (strequ(what, "read")) {
    if (ctx->has_error)
      return 0;
    int to_read = (int)(ctx->bytes_left < (FILESIZE)size ? ctx->bytes_left
                                                         : (FILESIZE)size);
    if (to_read <= 0)
      return 0;
    int got = ctx->arcfile->tryRead(buf, to_read);
    if (got > 0)
      ctx->bytes_left -= got;
    return got;
  }
  if (strequ(what, "write")) {
    if (ctx->has_error)
      return FREEARC_ERRCODE_OPERATION_TERMINATED;
    int orig_size = size;
    char *p = (char *)buf;
    while (size > 0 && ctx->cur_idx < (int)ctx->file_paths.size()) {
      if (ctx->cur_fd < 0 && ctx->bytes_to_write > 0) {
        const std::string &fn = ctx->file_paths[ctx->cur_idx];
        if (ctx->needed.empty() || ctx->needed.count(fn)) {
          if (!is_safe_archive_relpath(fn.c_str())) {
            ctx->has_error = true;
            return FREEARC_ERRCODE_GENERAL;
          }
          ctx->cur_full_dest = ctx->base_dir + fn;
          if (!is_resolved_path_under_base(ctx->base_dir.c_str(),
                                           ctx->cur_full_dest.c_str(), false) ||
              path_has_symlink_component(ctx->cur_full_dest.c_str(),
                                         ctx->base_dir_len, true)) {
            ctx->has_error = true;
            return FREEARC_ERRCODE_WRITE;
          }
          BuildPathTo((char *)ctx->cur_full_dest.c_str());
          ctx->cur_fd =
              safe_open_preserved_out(ctx->base_dir.c_str(), ctx->base_dir_len,
                                      ctx->cur_full_dest.c_str());
          if (ctx->cur_fd < 0) {
            ctx->has_error = true;
            return FREEARC_ERRCODE_WRITE;
          }
          ctx->cur_crc = INIT_CRC;
        }
      }
      int take =
          (int)(ctx->bytes_to_write < (FILESIZE)size ? ctx->bytes_to_write
                                                     : (FILESIZE)size);
      if (ctx->cur_fd >= 0 && take > 0) {
        if (!write_preserved_all(ctx->cur_fd, p, take)) {
          close_preserved_fd(ctx->cur_fd);
          unlink(ctx->cur_full_dest.c_str());
          ctx->has_error = true;
          return FREEARC_ERRCODE_WRITE;
        }
        ctx->cur_crc = UpdateCRC(p, take, ctx->cur_crc);
      }
      ctx->bytes_to_write -= take;
      p += take;
      size -= take;
      if (ctx->bytes_to_write == 0) {
        if (ctx->cur_fd >= 0) {
          int close_rc;
#ifdef FREEARC_WIN
          close_rc = ::_close(ctx->cur_fd);
#else
          close_rc = ::close(ctx->cur_fd);
#endif
          ctx->cur_fd = -1;
          if (close_rc != 0) {
            unlink(ctx->cur_full_dest.c_str());
            ctx->has_error = true;
            return FREEARC_ERRCODE_WRITE;
          }
          uint32 actual_crc = (uint32)(ctx->cur_crc ^ INIT_CRC);
          if (actual_crc != ctx->file_crcs[ctx->cur_idx]) {
            unlink(ctx->cur_full_dest.c_str());
            ctx->has_error = true;
            return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
          }
          SetFileDateTime((char *)ctx->cur_full_dest.c_str(),
                          ctx->file_mtimes[ctx->cur_idx]);
        }
        ctx->cur_idx++;
        if (ctx->last_needed_idx >= 0 && ctx->cur_idx > ctx->last_needed_idx) {
          return FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED;
        }
        if (ctx->cur_idx < (int)ctx->file_paths.size()) {
          ctx->bytes_to_write = ctx->file_sizes[ctx->cur_idx];
        }
      }
    }
    if (size > 0) {
      ctx->has_error = true;
      return FREEARC_ERRCODE_BAD_COMPRESSED_DATA;
    }
    return orig_size;
  }
  return 0;
}

static bool extract_preserved_files(const std::string &arcname,
                                    const std::string &dest_dir,
                                    const ExistingArchiveInfo &info,
                                    const std::set<std::string> &needed_files,
                                    const char *password,
                                    const std::string *explicit_secret = NULL) {
  (void)info;
  if (needed_files.empty())
    return true;

  if (explicit_secret)
    SetArchivePasswordBytes(explicit_secret->data(), explicit_secret->size());
  else if (g_has_decrypt_secret)
    SetArchivePasswordBytes(g_decrypt_secret.data(), g_decrypt_secret.size());
  else
    SetArchivePassword((char *)password);
  ARCHIVE arc;
  arc.arcfile.open((char *)arcname.c_str(), READ_MODE);
  if (!arc.arcfile.isopen())
    return false;
  arc.read_structure();

  int dir_idx = -1;
  for (int i = 0; i < arc.control_blocks_descriptors.size; i++) {
    if (arc.control_blocks_descriptors[i].type == DIR_BLOCK) {
      dir_idx = i;
      break;
    }
  }
  if (dir_idx < 0) {
    arc.arcfile.close();
    CHECK(false, (s, "ERROR: archive %s is corrupt (missing directory block)",
                  arcname.c_str()));
  }
  DIRECTORY_BLOCK dir(arc, arc.control_blocks_descriptors[dir_idx]);

  std::string base_prefix = dest_dir;
  if (!base_prefix.empty() &&
      !is_path_sep_char(base_prefix[base_prefix.size() - 1]))
    base_prefix += '/';

  char namebuf[MY_FILENAME_MAX * 4];
  for (int b = 0; b < dir.num_of_blocks; b++) {
    bool block_needed = false;
    int b_start = dir.block_start(b);
    int b_end = dir.block_end(b);
    for (int i = b_start; i < b_end; i++) {
      std::string fn = dir.fullname(i, namebuf);
      if (needed_files.count(fn)) {
        if (!is_safe_archive_relpath(fn.c_str())) {
          arc.arcfile.close();
          remove_dir_recursive(dest_dir);
          return false;
        }
        std::string full_dest = base_prefix + fn;
        if (!is_resolved_path_under_base(base_prefix.c_str(), full_dest.c_str(),
                                         dir.isdir[i] != FALSE)) {
          arc.arcfile.close();
          remove_dir_recursive(dest_dir);
          return false;
        }
        // Dirs, symlinks, and 0-byte preserved entries never touch disk during
        // repack; FileRec preserves their metadata purely in memory.
        if (!dir.isdir[i] && !dir.issymlink[i] && dir.size[i] > 0)
          block_needed = true;
      }
    }

    if (!block_needed)
      continue;

    DecompressContext ctx;
    ctx.arcfile = &arc.arcfile;
    ctx.bytes_left = dir.data_block[b].compsize;
    ctx.cur_fd = -1;
    ctx.cur_crc = INIT_CRC;
    ctx.has_error = false;
    ctx.base_dir = base_prefix;
    ctx.base_dir_len = base_prefix.size();
    ctx.cur_idx = 0;
    ctx.needed = needed_files;

    for (int i = b_start; i < b_end; i++) {
      if (!dir.isdir[i] && !dir.issymlink[i] && dir.size[i] > 0) {
        std::string fn = dir.fullname(i, namebuf);
        ctx.file_paths.push_back(fn);
        ctx.file_sizes.push_back(dir.size[i]);
        ctx.file_mtimes.push_back((uint32)dir.time[i]);
        ctx.file_crcs.push_back(dir.crc[i]);
      }
    }

    int last_idx = -1;
    for (int i = 0; i < (int)ctx.file_paths.size(); i++) {
      if (ctx.needed.count(ctx.file_paths[i]))
        last_idx = i;
    }
    ctx.last_needed_idx = last_idx;

    if (!ctx.file_paths.empty() && last_idx >= 0) {
      ctx.bytes_to_write = ctx.file_sizes[0];
      arc.arcfile.seek(dir.data_block[b].pos);
      char resolved[MAX_METHOD_STRLEN];
      resolved[0] = 0;
      struct PresResolvedWiper {
        char *p;
        size_t n;
        ~PresResolvedWiper() {
          volatile char *vp = (volatile char *)p;
          for (size_t k = 0; k < n; k++) vp[k] = 0;
        }
      } _pres_res_wiper = {resolved, sizeof(resolved)};
      size_t plen = 0;
      const char *pbytes = GetArchivePasswordBytes(&plen);
      int prc = ApplyPasswordBytesToCompressor(dir.data_block[b].compressor,
                                               pbytes, plen, resolved);
      if (prc < 0) {
        arc.arcfile.close();
        remove_dir_recursive(dest_dir);
        return false;
      }
      int rc = MultiDecompress(resolved, decompress_cb, &ctx);
      if (ctx.cur_fd >= 0) {
        close_preserved_fd(ctx.cur_fd);
        unlink(ctx.cur_full_dest.c_str());
        ctx.has_error = true;
      }
      if (ctx.has_error ||
          (rc < 0 && rc != FREEARC_ERRCODE_NO_MORE_DATA_REQUIRED) ||
          ctx.cur_idx <= ctx.last_needed_idx) {
        arc.arcfile.close();
        remove_dir_recursive(dest_dir);
        return false;
      }
    }
  }

  arc.arcfile.close();
  return true;
}

static void append_preserved_file_recs(const ExistingArchiveInfo &existing_info,
                                       const std::set<std::string> &to_preserve,
                                       const std::string &temp_dir,
                                       std::vector<FileRec> &out) {
  for (size_t i = 0; i < existing_info.files.size(); i++) {
    const ExistingFile &ef = existing_info.files[i];
    if (to_preserve.count(ef.fullname)) {
      FileRec f;
      f.path = (ef.isdir || ef.is_symlink || ef.size == 0)
                   ? std::string()
                   : (temp_dir + "/" + ef.fullname);
      split_path(ef.fullname.c_str(), f.dir, f.name);
      f.size = ef.size;
      f.mtime = ef.mtime;
      f.isdir = ef.isdir;
      f.crc = ef.crc;
      f.mode = ef.mode;
      f.is_symlink = ef.is_symlink;
      f.symlink_target = ef.symlink_target;
      f.datatype.clear();
      out.push_back(f);
    }
  }
}

static void partition_preserved_blocks(
    const std::string &src_arcname, const ExistingArchiveInfo &info,
    const std::set<std::string> &to_preserve,
    std::vector<VerbatimBlockSource> &verbatim_blocks,
    std::set<std::string> &partial_preserve) {
  partial_preserve.clear();
  int nb = (int)info.data_blocks.size();
  if (nb <= 0) {
    partial_preserve = to_preserve;
    return;
  }
  std::vector<bool> block_intact((size_t)nb, true);
  std::vector<int> block_total((size_t)nb, 0);
  std::vector<std::vector<FileRec>> block_files((size_t)nb);
  for (size_t i = 0; i < info.files.size(); i++) {
    const ExistingFile &ef = info.files[i];
    int b = ef.block_idx;
    if (b < 0 || b >= nb) {
      partial_preserve = to_preserve;
      return;
    }
    block_total[(size_t)b]++;
    if (!to_preserve.count(ef.fullname)) {
      block_intact[(size_t)b] = false;
    } else {
      FileRec f;
      f.path.clear();
      split_path(ef.fullname.c_str(), f.dir, f.name);
      f.size = ef.size;
      f.mtime = ef.mtime;
      f.isdir = ef.isdir;
      f.crc = ef.crc;
      f.mode = ef.mode;
      f.is_symlink = ef.is_symlink;
      f.symlink_target = ef.symlink_target;
      f.datatype.clear();
      block_files[(size_t)b].push_back(f);
    }
  }
  for (int b = 0; b < nb; b++) {
    const BLOCK &blk = info.data_blocks[(size_t)b];
    bool valid_blk = (block_total[(size_t)b] > 0 && blk.pos >= 0 &&
                      blk.compsize >= 0);
    if (block_intact[(size_t)b] && valid_blk) {
      VerbatimBlockSource vb;
      vb.src_arcname = src_arcname;
      vb.compressor = (b < (int)info.block_compressors.size())
                          ? info.block_compressors[(size_t)b]
                          : std::string();
      vb.pos = blk.pos;
      vb.compsize = blk.compsize;
      vb.origsize = blk.origsize;
      vb.crc = blk.crc;
      vb.files.swap(block_files[(size_t)b]);
      verbatim_blocks.push_back(vb);
    } else {
      for (size_t i = 0; i < block_files[(size_t)b].size(); i++) {
        partial_preserve.insert(join_stored(
            block_files[(size_t)b][i].dir,
            block_files[(size_t)b][i].name.c_str()));
      }
    }
  }
}

struct LogFileGuard {
  ~LogFileGuard() { close_logfile(); }
};

static void emit_archive_checksums(const std::string &target_arc,
                                   size_t expected_vols, bool gen_md5,
                                   bool gen_sha256, bool stem_naming) {
  if (!gen_md5 && !gen_sha256)
    return;
  std::vector<std::string> targets;
  std::string v1 = target_arc + ".001";
  if ((expected_vols > 1 || access(target_arc.c_str(), 0) != 0) &&
      access(v1.c_str(), 0) == 0) {
    size_t limit = expected_vols > 1 ? expected_vols : (size_t)MAX_VOL_SCAN;
    for (size_t i = 1; i <= limit; i++) {
      char vbuf[MY_FILENAME_MAX * 4];
      snprintf(vbuf, sizeof(vbuf), "%s.%03zu", target_arc.c_str(), i);
      if (access(vbuf, 0) != 0)
        break;
      targets.push_back(vbuf);
    }
  }
  if (targets.empty())
    targets.push_back(target_arc);
  std::string summary, err;
  CHECK(write_archive_checksums(target_arc, targets, gen_md5, gen_sha256,
                                stem_naming, summary, err),
        (s, "%s", err.c_str()));
  if (!g_quiet && !summary.empty())
    msg("%s\n", summary.c_str());
}

#ifdef FREEARC_ENABLE_FPM
static bool g_fpm_armed = false;
static int g_fpm_armed_cmd = 'a';
static uint64_t g_fpm_armed_start_ms = 0;
static std::string g_fpm_armed_arcname;

static void fpm_arc_atexit_hook() {
  if (g_fpm_armed && fpm_host_has_plugins()) {
    g_fpm_armed = false;
    fpm_host_set_quiet(g_quiet);
    fpm_host_notify_error_exit(g_fpm_armed_cmd, g_fpm_armed_arcname.c_str(),
                               g_fpm_armed_start_ms, FREEARC_EXIT_ERROR);
  }
}

static void emit_fpm_file_rec(const FileRec &f, int32_t block_index,
                              const char *compressor, uint64_t &file_count,
                              uint64_t &dir_count, uint64_t &orig_bytes) {
  std::string rel = join_stored(f.dir, f.name.c_str());
  FpmEntryInfo ei;
  memset(&ei, 0, sizeof(ei));
  ei.struct_size = (uint32_t)sizeof(ei);
  ei.stage = FPM_STAGE_ADD;
  ei.status = FPM_STATUS_OK;
  ei.block_index = block_index;
  if (f.isdir) {
    ei.flags |= FPM_ENTRY_IS_DIR;
    dir_count++;
  } else {
    file_count++;
    orig_bytes += (uint64_t)f.size;
  }
  if (f.is_symlink)
    ei.flags |= FPM_ENTRY_IS_SYMLINK;
  if (f.crc != 0 || (!f.isdir && f.size == 0)) {
    ei.flags |= FPM_ENTRY_HAS_CRC;
    ei.crc32 = f.crc;
  }
  if (f.mode != 0) {
    ei.flags |= FPM_ENTRY_HAS_MODE;
    ei.mode = f.mode;
  }
  ei.mtime = (int64_t)f.mtime;
  ei.size = (uint64_t)f.size;
  ei.rel_path = rel.c_str();
  ei.disk_path = f.path.empty() ? NULL : f.path.c_str();
  ei.symlink_target =
      f.symlink_target.empty() ? NULL : f.symlink_target.c_str();
  ei.compressor = (compressor && *compressor) ? compressor : NULL;
#ifndef _WIN32
  if (!f.path.empty()) {
    struct stat st;
    if (lstat(f.path.c_str(), &st) == 0) {
      ei.flags |= FPM_ENTRY_HAS_UID_GID;
      ei.uid = (uint32_t)st.st_uid;
      ei.gid = (uint32_t)st.st_gid;
    }
  }
#endif
  int erc = fpm_host_entry(&ei);
  CHECK(erc == 0, (s, "ERROR: FPM entry hook failed (%d)", erc));
}

static std::string sanitize_container_stem(const std::string &stem) {
  if (stem.empty() || stem == "." || stem == ".." ||
      !is_safe_archive_relpath(stem.c_str()))
    return std::string();
  return stem;
}

static std::string fpm_container_stem(const std::string &name) {
  size_t sl = name.find_last_of("/\\");
  std::string base = (sl == std::string::npos) ? name : name.substr(sl + 1);
  static const char *const tar_exts[] = {
      ".tar.gz", ".tar.bz2", ".tar.xz", ".tar.zst", ".tar.lz4",
      ".tar.lz", ".tar.lzma", ".tar.sz", ".tar.br", ".tar.z", NULL};
  std::string low = base;
  for (size_t i = 0; i < low.size(); i++)
    low[i] = (char)tolower((unsigned char)low[i]);
  for (int i = 0; tar_exts[i]; i++) {
    size_t elen = strlen(tar_exts[i]);
    if (low.size() > elen && low.compare(low.size() - elen, elen, tar_exts[i]) == 0)
      return sanitize_container_stem(base.substr(0, base.size() - elen));
  }
  size_t dot = base.find_last_of('.');
  if (dot != std::string::npos && dot > 0)
    return sanitize_container_stem(base.substr(0, dot));
  return sanitize_container_stem(base);
}

static void fpm_release_temp_dir(const std::string &dir) {
  if (dir.empty())
    return;
  remove_dir_recursive(dir);
  for (size_t i = g_active_temp_dirs.size(); i > 0; i--) {
    if (g_active_temp_dirs[i - 1] == dir) {
      g_active_temp_dirs.erase(g_active_temp_dirs.begin() + (ptrdiff_t)(i - 1));
      break;
    }
  }
}

static int run_fpm_containers(
    int cmd, const std::string &target_arc, std::vector<FileRec> &files,
    std::set<std::string> &seen, const struct stat *skip_arc,
    const std::vector<std::string> &ex, const std::vector<std::string> &inc,
    const std::string &ap, const char *skip_arc_path, bool include_dirs,
    bool stem_naming, uint64_t start_ms,
    std::vector<std::string> &container_temp_dirs, bool &converted_any) {
  converted_any = false;
  if (!fpm_host_has_plugins())
    return FPM_ACTION_ALLOW;
  fpm_host_set_quiet(g_quiet);
  fpm_host_set_stem_naming(stem_naming ? 1 : 0);
  int lrc = fpm_host_load_all();
  CHECK(lrc == 0, (s, "ERROR: failed to initialize FPM plugin(s) (%d)", lrc));
  if (!fpm_host_has_container())
    return FPM_ACTION_ALLOW;

  std::vector<FileRec> out_files;
  std::set<std::string> out_seen;
  std::set<std::string> used_roots;
  out_files.reserve(files.size());

  for (size_t i = 0; i < files.size(); i++) {
    const FileRec &f = files[i];
    if (f.isdir || f.is_symlink || f.path.empty()) {
      out_files.push_back(f);
      std::string key = normalize_stored(join_stored(f.dir, f.name.c_str()).c_str());
      if (!key.empty())
        out_seen.insert(key);
      continue;
    }

    FpmContainerRequest probe;
    memset(&probe, 0, sizeof(probe));
    probe.struct_size = (uint32_t)sizeof(probe);
    probe.flags = FPM_CONTAINER_FLAG_PROBE;
    probe.src_path = f.path.c_str();
    int prc = fpm_host_container_extract(&probe);
    if (prc == FPM_ACTION_SKIP) {
      out_files.push_back(f);
      std::string key = normalize_stored(join_stored(f.dir, f.name.c_str()).c_str());
      if (!key.empty())
        out_seen.insert(key);
      continue;
    }
    if (prc == FPM_ACTION_ABORT || prc < 0) {
      uint64_t now_ms = fpm_host_now_ms();
      FpmArchiveSummary sum;
      memset(&sum, 0, sizeof(sum));
      sum.struct_size = (uint32_t)sizeof(sum);
      sum.cmd = (int32_t)cmd;
      sum.exit_code = FREEARC_EXIT_ERROR;
      sum.error_count = 1;
      sum.elapsed_ms = (now_ms >= start_ms) ? (now_ms - start_ms) : 0;
      sum.archive_path = target_arc.c_str();
      sum.first_volume_path = target_arc.c_str();
      (void)fpm_host_archive_end(&sum);
      g_fpm_armed = false;
      fpm_host_unload_all();
      return FPM_ACTION_ABORT;
    }

    std::string tdir = make_temp_dir();
    FpmContainerRequest req;
    memset(&req, 0, sizeof(req));
    req.struct_size = (uint32_t)sizeof(req);
    req.flags = 0;
    req.src_path = f.path.c_str();
    req.dest_dir = tdir.c_str();
    int erc = fpm_host_container_extract(&req);
    if (erc == FPM_ACTION_SKIP) {
      fpm_release_temp_dir(tdir);
      out_files.push_back(f);
      std::string key = normalize_stored(join_stored(f.dir, f.name.c_str()).c_str());
      if (!key.empty())
        out_seen.insert(key);
      continue;
    }
    if (erc == FPM_ACTION_ABORT || erc < 0) {
      fpm_release_temp_dir(tdir);
      uint64_t now_ms = fpm_host_now_ms();
      FpmArchiveSummary sum;
      memset(&sum, 0, sizeof(sum));
      sum.struct_size = (uint32_t)sizeof(sum);
      sum.cmd = (int32_t)cmd;
      sum.exit_code = FREEARC_EXIT_ERROR;
      sum.error_count = 1;
      sum.elapsed_ms = (now_ms >= start_ms) ? (now_ms - start_ms) : 0;
      sum.archive_path = target_arc.c_str();
      sum.first_volume_path = target_arc.c_str();
      (void)fpm_host_archive_end(&sum);
      g_fpm_armed = false;
      fpm_host_unload_all();
      return FPM_ACTION_ABORT;
    }

    converted_any = true;
    container_temp_dirs.push_back(tdir);
    std::string root_stored =
        (req.out_flags & FPM_CONTAINER_FLAG_KEEP_ROOT)
            ? fpm_container_stem(f.name.empty() ? f.path : f.name)
            : std::string();
    if (!root_stored.empty()) {
      std::string cand = root_stored;
      std::string low_cand = arc_ascii_tolower_str(cand);
      if (used_roots.count(low_cand)) {
        int suffix = 2;
        do {
          cand = root_stored + "~" + std::to_string(suffix++);
          low_cand = arc_ascii_tolower_str(cand);
        } while (used_roots.count(low_cand));
        msg("WARNING: container root '%s' collides; extracting as '%s'\n",
            root_stored.c_str(), cand.c_str());
        root_stored = cand;
      }
      used_roots.insert(low_cand);
    }
    if (!root_stored.empty()) {
      walk_path(out_files, out_seen, tdir.c_str(), root_stored, skip_arc, 1, 0,
                ex, inc, ap, skip_arc_path, include_dirs);
    } else if (!g_opt_nobitexact) {
      legacy_walk_dir_children(out_files, out_seen, tdir, std::string(),
                               skip_arc, 0, ex, inc, ap, skip_arc_path,
                               include_dirs);
    } else {
      DIR *d = opendir(tdir.c_str());
      if (d) {
        while (struct dirent *e = readdir(d)) {
          if (strequ(e->d_name, ".") || strequ(e->d_name, ".."))
            continue;
          std::string child_fs = tdir + "/" + e->d_name;
          walk_path(out_files, out_seen, child_fs.c_str(),
                    std::string(e->d_name), skip_arc, 1, 0, ex, inc, ap,
                    skip_arc_path, include_dirs);
        }
        closedir(d);
      }
    }
  }

  files.swap(out_files);
  seen.swap(out_seen);
  return FPM_ACTION_ALLOW;
}

static int run_fpm_pre_add(int cmd, const std::string &target_arc,
                           std::vector<FileRec> &files, int solid,
                           const char *method, bool encrypted, bool is_sfx,
                           bool stem_naming, uint64_t start_ms) {
  if (!fpm_host_has_plugins())
    return FPM_ACTION_ALLOW;
  fpm_host_set_quiet(g_quiet);
  fpm_host_set_stem_naming(stem_naming ? 1 : 0);
  int lrc = fpm_host_load_all();
  CHECK(lrc == 0, (s, "ERROR: failed to initialize FPM plugin(s) (%d)", lrc));
  if (!fpm_host_has_pre_add())
    return FPM_ACTION_ALLOW;

  FpmArchiveInfo ainfo;
  memset(&ainfo, 0, sizeof(ainfo));
  ainfo.struct_size = (uint32_t)sizeof(ainfo);
  ainfo.cmd = (int32_t)cmd;
  if (solid)
    ainfo.flags |= FPM_ARC_FLAG_SOLID;
  if (encrypted)
    ainfo.flags |= FPM_ARC_FLAG_ENCRYPTED;
  if (is_sfx)
    ainfo.flags |= FPM_ARC_FLAG_SFX;
  if (stem_naming)
    ainfo.flags |= FPM_ARC_FLAG_STEM_NAME;
  ainfo.volume_count = 1;
  ainfo.entry_count = (uint64_t)files.size();
  ainfo.archive_path = target_arc.c_str();
  ainfo.method = (method && *method) ? method : "";

  int brc = fpm_host_pre_add_begin(&ainfo);
  if (brc == FPM_ACTION_STOP) {
    FpmArchiveSummary sum;
    memset(&sum, 0, sizeof(sum));
    sum.struct_size = sizeof(sum);
    sum.cmd = (int32_t)cmd;
    sum.exit_code = 0;
    sum.archive_path = target_arc.c_str();
    sum.first_volume_path = target_arc.c_str();
    (void)fpm_host_archive_end(&sum);
    g_fpm_armed = false;
    fpm_host_unload_all();
    return FPM_ACTION_STOP;
  }
  if (brc == FPM_ACTION_ABORT || brc < 0)
    return brc;

  std::vector<FileRec> kept;
  kept.reserve(files.size());
  for (size_t i = 0; i < files.size(); i++) {
    const FileRec &f = files[i];
    std::string rel = join_stored(f.dir, f.name.c_str());
    FpmEntryInfo ei;
    memset(&ei, 0, sizeof(ei));
    ei.struct_size = (uint32_t)sizeof(ei);
    ei.stage = FPM_STAGE_PRE_ADD;
    ei.status = FPM_STATUS_OK;
    ei.block_index = -1;
    if (f.isdir)
      ei.flags |= FPM_ENTRY_IS_DIR;
    if (f.is_symlink)
      ei.flags |= FPM_ENTRY_IS_SYMLINK;
    if (f.mode != 0) {
      ei.flags |= FPM_ENTRY_HAS_MODE;
      ei.mode = f.mode;
    }
    ei.mtime = (int64_t)f.mtime;
    ei.size = (uint64_t)f.size;
    ei.rel_path = rel.c_str();
    ei.disk_path = f.path.empty() ? NULL : f.path.c_str();
    ei.symlink_target =
        f.symlink_target.empty() ? NULL : f.symlink_target.c_str();
    ei.compressor = (method && *method) ? method : NULL;
    int rc = fpm_host_pre_add_entry(&ei);
    if (rc == FPM_ACTION_ABORT || rc < 0) {
      uint64_t now_ms = fpm_host_now_ms();
      FpmArchiveSummary sum;
      memset(&sum, 0, sizeof(sum));
      sum.struct_size = (uint32_t)sizeof(sum);
      sum.cmd = (int32_t)cmd;
      sum.exit_code = FREEARC_EXIT_ERROR;
      sum.error_count = 1;
      sum.elapsed_ms = (now_ms >= start_ms) ? (now_ms - start_ms) : 0;
      sum.entry_count = (uint64_t)files.size();
      sum.archive_path = target_arc.c_str();
      sum.first_volume_path = target_arc.c_str();
      (void)fpm_host_archive_end(&sum);
      g_fpm_armed = false;
      fpm_host_unload_all();
      return FPM_ACTION_ABORT;
    }
    if (rc == FPM_ACTION_STOP) {
      uint64_t now_ms = fpm_host_now_ms();
      FpmArchiveSummary sum;
      memset(&sum, 0, sizeof(sum));
      sum.struct_size = (uint32_t)sizeof(sum);
      sum.cmd = (int32_t)cmd;
      sum.exit_code = 0;
      sum.elapsed_ms = (now_ms >= start_ms) ? (now_ms - start_ms) : 0;
      sum.entry_count = (uint64_t)files.size();
      sum.archive_path = target_arc.c_str();
      sum.first_volume_path = target_arc.c_str();
      (void)fpm_host_archive_end(&sum);
      g_fpm_armed = false;
      fpm_host_unload_all();
      return FPM_ACTION_STOP;
    }
    if (rc != FPM_ACTION_SKIP)
      kept.push_back(f);
  }
  files.swap(kept);
  return FPM_ACTION_ALLOW;
}

static void emit_fpm_after_write(
    int cmd, const std::string &target_arc, const std::vector<FileRec> &files,
    const std::vector<std::string> &out_vols, uint64 total_w, int solid,
    const char *method, bool encrypted, bool is_sfx, bool stem_naming,
    uint64_t start_ms,
    const std::vector<VerbatimBlockSource> *verbatim_blocks = NULL) {
  if (!fpm_host_has_plugins())
    return;
  fpm_host_set_quiet(g_quiet);
  fpm_host_set_stem_naming(stem_naming ? 1 : 0);
  int lrc = fpm_host_load_all();
  CHECK(lrc == 0, (s, "ERROR: failed to initialize FPM plugin(s) (%d)", lrc));

  uint64_t total_entries = (uint64_t)files.size();
  if (verbatim_blocks) {
    for (size_t vb = 0; vb < verbatim_blocks->size(); vb++)
      total_entries += (uint64_t)(*verbatim_blocks)[vb].files.size();
  }

  bool is_multivol =
      (out_vols.size() > 1) ||
      (!out_vols.empty() && out_vols[0].size() > 4 &&
       out_vols[0].compare(out_vols[0].size() - 4, 4, ".001") == 0);
  FpmArchiveInfo ainfo;
  memset(&ainfo, 0, sizeof(ainfo));
  ainfo.struct_size = (uint32_t)sizeof(ainfo);
  ainfo.cmd = (int32_t)cmd;
  if (solid)
    ainfo.flags |= FPM_ARC_FLAG_SOLID;
  if (is_multivol)
    ainfo.flags |= FPM_ARC_FLAG_MULTIVOL;
  if (encrypted)
    ainfo.flags |= FPM_ARC_FLAG_ENCRYPTED;
  if (is_sfx)
    ainfo.flags |= FPM_ARC_FLAG_SFX;
  if (stem_naming)
    ainfo.flags |= FPM_ARC_FLAG_STEM_NAME;
  ainfo.volume_count = (uint32_t)(out_vols.empty() ? 1 : out_vols.size());
  ainfo.entry_count = total_entries;
  ainfo.archive_size = (uint64_t)total_w;
  ainfo.archive_path = target_arc.c_str();
  ainfo.method = (method && *method) ? method : "";

  int brc = fpm_host_archive_begin(&ainfo);
  CHECK(brc == 0, (s, "ERROR: FPM archive-begin hook failed (%d)", brc));

  uint64_t file_count = 0, dir_count = 0, orig_bytes = 0;
  for (size_t i = 0; i < files.size(); i++) {
    emit_fpm_file_rec(files[i], -1, ainfo.method, file_count, dir_count,
                      orig_bytes);
  }
  if (verbatim_blocks) {
    for (size_t vb = 0; vb < verbatim_blocks->size(); vb++) {
      const VerbatimBlockSource &b = (*verbatim_blocks)[vb];
      const char *bc = b.compressor.empty() ? NULL : b.compressor.c_str();
      for (size_t j = 0; j < b.files.size(); j++) {
        emit_fpm_file_rec(b.files[j], (int32_t)vb, bc, file_count, dir_count,
                          orig_bytes);
      }
    }
  }

  std::string final_first_vol = target_arc;
  if (is_multivol) {
    bool has_001 = (target_arc.size() > 4 &&
                    target_arc.compare(target_arc.size() - 4, 4, ".001") == 0);
    if (!has_001)
      final_first_vol += ".001";
  }

  uint64_t now_ms = fpm_host_now_ms();
  FpmArchiveSummary sum;
  memset(&sum, 0, sizeof(sum));
  sum.struct_size = (uint32_t)sizeof(sum);
  sum.cmd = (int32_t)cmd;
  sum.exit_code = 0;
  sum.volume_count = ainfo.volume_count;
  sum.elapsed_ms = (now_ms >= start_ms) ? (now_ms - start_ms) : 0;
  sum.entry_count = total_entries;
  sum.file_count = file_count;
  sum.dir_count = dir_count;
  sum.total_orig_bytes = orig_bytes;
  sum.total_packed_bytes = (uint64_t)total_w;
  sum.archive_path = target_arc.c_str();
  sum.first_volume_path = final_first_vol.c_str();
  int endrc = fpm_host_archive_end(&sum);
  if (endrc == 0)
    g_fpm_armed = false;
  CHECK(endrc == 0, (s, "ERROR: FPM archive-end hook failed (%d)", endrc));
  g_fpm_armed = false;
  fpm_host_unload_all();
}
#else
static inline void fpm_arc_atexit_hook() {}
static inline int run_fpm_containers(int, const std::string &,
                                     std::vector<FileRec> &,
                                     std::set<std::string> &,
                                     const struct stat *,
                                     const std::vector<std::string> &,
                                     const std::vector<std::string> &,
                                     const std::string &, const char *, bool,
                                     bool, uint64_t,
                                     std::vector<std::string> &,
                                     bool &converted_any) {
  converted_any = false;
  return 0;
}
static inline void fpm_release_temp_dir(const std::string &dir) {
  if (!dir.empty())
    remove_dir_recursive(dir);
}
static inline int run_fpm_pre_add(int, const std::string &,
                                  std::vector<FileRec> &, int, const char *,
                                  bool, bool, bool, uint64_t) {
  return 0;
}
static inline void emit_fpm_after_write(
    int, const std::string &, const std::vector<FileRec> &,
    const std::vector<std::string> &, uint64, int, const char *, bool, bool,
    bool, uint64_t, const std::vector<VerbatimBlockSource> * = NULL) {}
#endif

static bool is_value_taking_arc_opt(const char *a) {
  if (!a || a[0] != '-')
    return false;
  static const char *const kExactOpts[] = {
      "-p", "-hp", "-op", "-kf", "-okf", "-ae", "-m", "-md", "-dm",
      "-z", "-x", "-i", "-n", "-ap", "-v", "-sl", "-sm", "-w", "-dp",
      "-mc", "-fb", "-cfg", "-ld", "-lc", "-log",
      "--password", "--headerspassword", "--oldpassword",
      "--keyfile", "--oldkeyfile", "--encryption", "--method",
      "--dictionary", "--dirmethod", "--comment", "--exclude", "--include",
      "--arcpath", "--volume", "--sizeless", "--sizemore", "--workdir",
      "--outpath", "--config",
      "--limit-decomp-mem", "--limit-comp-mem", "--logfile",
      "--fpm", "--fpm-dir", "--cls-dir", "--cls-info", "--fpm-info",
      "--groups", "--groups-file", NULL};
  for (int i = 0; kExactOpts[i]; i++) {
    if (strcasecmp(a, kExactOpts[i]) == 0)
      return true;
  }
  return false;
}

int main(int argc, char **argv) {
#ifdef _WIN32
  WinUtf8CliGuard win_cli_guard(argc, argv);
#endif
  LogFileGuard log_guard;
  g_self_argv0 = (argc > 0) ? argv[0] : NULL;
  fpm_host_set_exe_path(g_self_argv0);
  uint64_t fpm_start_ms = fpm_host_now_ms();
  char cmd = 'a';
  bool cmd_specified = false;
  int custom_threads = 0;
  uint64 limit_decomp_mem = 0;
  uint64 limit_comp_mem = 0;
  std::string logfile_path;
  std::string diskpath;
  const char *method = NULL;
  const char *password = NULL;
  const char *hp_password = NULL;
  const char *algorithm = "aes";
  std::string keyfile_path;
  bool has_keyfile = false;
  std::string old_keyfile_path;
  bool has_old_keyfile = false;
  const char *old_password = NULL;
  bool method_specified = false;
  bool explicit_codec_method = false;
  bool solid_specified = false;
  bool enc_specified = false;
  bool ae_specified = false;
  int argi = 1;
  int recurse = 1;
  int solid = 1;
  uint64 solid_block_size = 0;
  int solid_block_files = 0;
  int ep = 0;
  int noarcext = 0;
  bool sort_files = true;
  bool include_dirs = true;
  bool create_sfx = false;
  bool gen_md5 = false;
  bool gen_sha256 = false;
  bool checksum_stem = false;
  std::string sfx_stub_path;
  uint64 vol_size = 0;
  uint64 vol_rest_size = 0;
  std::string comment;
  std::string rr_spec;
  std::string rr_cmd_spec;
  bool rr_disabled = false;
  std::string arcprefix;
  std::vector<std::string> excludes;
  std::vector<std::string> includes;
  std::vector<std::string> inputs;
  std::vector<std::string> filters;
  std::string arcname;

  if (argc < 2) {
    fputs(g_usage, stdout);
    return argc == 1 ? 0 : FREEARC_EXIT_ERROR;
  }

  {
    bool seen_positional = false;
    for (int i = 1; i < argc; i++) {
      if (strequ(argv[i], "--"))
        break;
      if (strequ(argv[i], "--version")) {
        if (!seen_positional) {
          fputs(FREEARC_C_VERSION_LINE, stdout);
          return 0;
        }
        break;
      }
      if (strequ(argv[i], "-h") || strequ(argv[i], "--help") ||
          strequ(argv[i], "--about") || strequ(argv[i], "-?") ||
          strequ(argv[i], "/?") || strequ(argv[i], "/h") ||
          strequ(argv[i], "/help")) {
        fputs(g_usage, stdout);
        return 0;
      }
      if (!seen_positional &&
          (strequ(argv[i], "help") || strequ(argv[i], "about"))) {
        fputs(g_usage, stdout);
        return 0;
      }
      if (is_value_taking_arc_opt(argv[i]) && i + 1 < argc) {
        i++;
        continue;
      }
      if (argv[i][0] != '-')
        seen_positional = true;
    }
  }

  ArcIni::ConfigScanResult cfg_scan = ArcIni::scan_config_options(argc, argv);
  atexit(compressionLib_cleanup);
  atexit(arc_atexit_cleanup);
#ifdef FREEARC_ENABLE_FPM
  atexit(fpm_arc_atexit_hook);
#endif
  if (cfg_scan.print_config) {
    ArcIni ini;
    bool pc_from_cwd = false;
    std::string ini_path = ArcIni::find_arc_ini(argv[0], cfg_scan.custom_cfg,
                                                cfg_scan.cfg_disabled, &pc_from_cwd);
    if (!ini_path.empty())
      ini.load(ini_path, pc_from_cwd);
    ini.print_config(stdout);
    return 0;
  }

  bool ini_from_cwd = false;
  std::string ini_path =
      ArcIni::find_arc_ini(argv[0], cfg_scan.custom_cfg, cfg_scan.cfg_disabled,
                           &ini_from_cwd);
  if (!ini_path.empty()) {
    g_ini.load(ini_path, ini_from_cwd);
    g_ini.register_external_compressors();
  }

  {
    const char *cls_info_name = NULL;
    const char *fpm_info_name = NULL;
    bool do_list_cls = false;
    bool do_list_fpm = false;
    for (int i = 1; i < argc; i++) {
      if (strequ(argv[i], "--"))
        break;
      const char *a = argv[i];
      if (strncmp(a, "--fpm-dir=", 10) == 0) {
        fpm_host_set_dir(a + 10);
      } else if (strequ(a, "--fpm-dir") && i + 1 < argc) {
        fpm_host_set_dir(argv[++i]);
      } else if (strncasecmp(a, "--cls-dir=", 10) == 0) {
        SetClsExplicitDir(a + 10);
      } else if (strcasecmp(a, "--cls-dir") == 0 && i + 1 < argc) {
        SetClsExplicitDir(argv[++i]);
      } else if (strcasecmp(a, "--list-cls") == 0) {
        do_list_cls = true;
      } else if (strcasecmp(a, "--list-fpm") == 0) {
        do_list_fpm = true;
      } else if (strncasecmp(a, "--cls-info=", 11) == 0) {
        cls_info_name = a + 11;
      } else if (strcasecmp(a, "--cls-info") == 0) {
        if (i + 1 >= argc) {
          err_msg("ERROR: --cls-info requires a plugin name\n");
          return FREEARC_EXIT_ERROR;
        }
        cls_info_name = argv[++i];
      } else if (strncasecmp(a, "--fpm-info=", 11) == 0) {
        fpm_info_name = a + 11;
      } else if (strcasecmp(a, "--fpm-info") == 0) {
        if (i + 1 >= argc) {
          err_msg("ERROR: --fpm-info requires a plugin name or path\n");
          return FREEARC_EXIT_ERROR;
        }
        fpm_info_name = argv[++i];
      } else if (is_value_taking_arc_opt(a) && i + 1 < argc) {
        i++;
      }
    }
    if (do_list_cls || cls_info_name) {
      std::string ini_dir;
      if (!ini_path.empty()) {
        size_t sl = ini_path.find_last_of("/\\");
        if (sl != std::string::npos)
          ini_dir = ini_path.substr(0, sl);
      }
      SetClsSearchDirs(ini_dir.empty() ? NULL : ini_dir.c_str(), NULL);
      RefreshClsCompressors();
      if (do_list_cls) {
        ListClsPlugins();
        return 0;
      }
      return ShowClsPluginInfo(cls_info_name) == 0 ? 0 : FREEARC_EXIT_ERROR;
    }
    if (do_list_fpm) {
      fpm_host_set_exe_path(argv[0]);
      fpm_host_list_plugins();
      return 0;
    }
    if (fpm_info_name) {
      fpm_host_set_exe_path(argv[0]);
      return fpm_host_show_plugin_info(fpm_info_name) == 0 ? 0
                                                            : FREEARC_EXIT_ERROR;
    }
  }

  // Check if this is an unpacker command (l, v, t, e, x, p, list, test,
  // extract) or pipe flag (-so)
  for (int i = 1; i < argc; i++) {
    if (strequ(argv[i], "--"))
      break;
    if (strequ(argv[i], "-so")) {
      std::string unarc_bin = find_unarc_binary(argv[0]);
#ifdef _WIN32
      int rc = run_win_utf8_spawn(unarc_bin.c_str(), argc, argv);
      if (rc < 0) {
        err_msg("ERROR: failed to execute unarc (%s): %s\n", unarc_bin.c_str(),
                strerror(errno));
        return FREEARC_EXIT_ERROR;
      }
      return rc;
#else
      execvp(unarc_bin.c_str(), argv);
      err_msg("ERROR: failed to execute unarc (%s): %s\n", unarc_bin.c_str(),
              strerror(errno));
      return FREEARC_EXIT_ERROR;
#endif
    }
    if (argv[i][0] != '-') {
      if (is_unpacker_cmd(argv[i])) {
        std::string unarc_bin = find_unarc_binary(argv[0]);
#ifdef _WIN32
        int rc = run_win_utf8_spawn(unarc_bin.c_str(), argc, argv);
        if (rc < 0) {
          err_msg("ERROR: failed to execute unarc (%s): %s\n",
                  unarc_bin.c_str(), strerror(errno));
          return FREEARC_EXIT_ERROR;
        }
        return rc;
#else
        execvp(unarc_bin.c_str(), argv);
        err_msg("ERROR: failed to execute unarc (%s): %s\n", unarc_bin.c_str(),
                strerror(errno));
        return FREEARC_EXIT_ERROR;
#endif
      }
      break;
    }
    if (is_value_taking_arc_opt(argv[i]) && i + 1 < argc)
      i++;
  }

  char detected_cmd = 'a';
  std::string detected_cmd_word = "a";
  for (int i = 1; i < argc; i++) {
    if (strequ(argv[i], "--"))
      break;
    if (argv[i][0] != '-') {
      char parsed = parse_arc_cmd(argv[i]);
      if (parsed) {
        detected_cmd = parsed;
        detected_cmd_word = argv[i];
      }
      break;
    }
    if (is_value_taking_arc_opt(argv[i]) && i + 1 < argc)
      i++;
  }

  std::vector<std::string> def_opts =
      g_ini.get_default_options(detected_cmd, detected_cmd_word);
  std::vector<std::string> expanded_args;
  std::vector<char *> expanded_argv_ptrs;
  if (!def_opts.empty()) {
    expanded_args.push_back(argv[0]);
    for (size_t di = 0; di < def_opts.size(); di++)
      expanded_args.push_back(def_opts[di]);
    for (int ai = 1; ai < argc; ai++)
      expanded_args.push_back(argv[ai]);

    expanded_argv_ptrs.resize(expanded_args.size() + 1);
    for (size_t ai = 0; ai < expanded_args.size(); ai++)
      expanded_argv_ptrs[ai] = (char *)expanded_args[ai].c_str();
    expanded_argv_ptrs[expanded_args.size()] = NULL;

    argc = (int)expanded_args.size();
    argv = &expanded_argv_ptrs[0];
  }
  bool stop_opts = false;
  while (argi < argc) {
    const char *a = argv[argi];
    if (!stop_opts && strequ(a, "--")) {
      stop_opts = true;
      argi++;
      continue;
    }
    if (!stop_opts && a[0] == '-' && a[1] != '\0') {
      std::string opt_val;
      bool opt_next = false;
      if (strequ(a, "-h") || strequ(a, "--help") || strequ(a, "--about") ||
          strequ(a, "-?") || strequ(a, "/?") || strequ(a, "/h") ||
          strequ(a, "/help")) {
        fputs(g_usage, stdout);
        return 0;
      }
      if (strequ(a, "-q"))
        g_quiet = 1;
      else if (strequ(a, "-sfx")) {
        create_sfx = true;
      } else if (start_with(a, "-sfx=")) {
        create_sfx = true;
        sfx_stub_path = a + 5;
      } else if (strcasecmp(a, "--embed-cls") == 0 ||
                 strcasecmp(a, "-ec") == 0) {
        g_opt_embed_cls = true;
      } else if (strncasecmp(a, "--embed-cls=", 12) == 0) {
        g_opt_embed_cls = true;
        if (!g_opt_embed_cls_spec.empty() && a[12])
          g_opt_embed_cls_spec += ",";
        g_opt_embed_cls_spec += (a + 12);
      } else if (strncasecmp(a, "-ec=", 4) == 0) {
        g_opt_embed_cls = true;
        if (!g_opt_embed_cls_spec.empty() && a[4])
          g_opt_embed_cls_spec += ",";
        g_opt_embed_cls_spec += (a + 4);
      } else if (strcasecmp(a, "--embed-cls-") == 0 ||
                 strcasecmp(a, "-ec-") == 0) {
        g_opt_embed_cls = false;
        g_opt_embed_cls_spec.clear();
      } else if (strequ(a, "-s")) {
        solid = 1;
        solid_block_size = 0;
        solid_block_files = 0;
        g_has_solid_raw = true;
        g_opt_solid_raw = "";
      } else if (strcasecmp(a, "-srep") == 0 || strcasecmp(a, "--srep") == 0) {
        filters.push_back("srep");
      } else if (strncasecmp(a, "-srep:", 6) == 0 ||
                 strncasecmp(a, "--srep:", 7) == 0 ||
                 strncasecmp(a, "--srep=", 7) == 0) {
        const char *opts = (a[1] == '-') ? (a + 7) : (a + 6);
        filters.push_back(*opts ? (std::string("srep:") + opts)
                                : std::string("srep"));
      } else if (strequ(a, "--solid") || strequ(a, "-solid") ||
                 strequ(a, "-s+")) {
        solid = 1;
        solid_block_size = 0;
        solid_block_files = 0;
        g_opt_solid_continuous = true;
        g_has_solid_raw = true;
        g_opt_solid_raw = "";
      } else if (strequ(a, "-s-")) {
        solid = 0;
        solid_block_size = 0;
        solid_block_files = 0;
        g_has_solid_raw = true;
        g_opt_solid_raw = "-";
        solid_specified = true;
      } else if (strcasecmp(a, "-sl") == 0 || strcasecmp(a, "--sizeless") == 0) {
        if (argi + 1 >= argc || !parse_legacy_size_arg(argv[++argi], g_opt_size_less)) {
          err_msg("ERROR: invalid -sl (SizeLess) size specification\n");
          return FREEARC_EXIT_ERROR;
        }
        g_has_size_less = true;
      } else if (strncasecmp(a, "--sizeless=", 11) == 0) {
        if (!parse_legacy_size_arg(a + 11, g_opt_size_less)) {
          err_msg("ERROR: invalid --sizeless size specification '%s'\n", a + 11);
          return FREEARC_EXIT_ERROR;
        }
        g_has_size_less = true;
      } else if (strncasecmp(a, "-sl", 3) == 0 && a[3] != '\0') {
        if (!parse_legacy_size_arg(a + 3, g_opt_size_less)) {
          err_msg("ERROR: invalid -sl (SizeLess) size specification '%s'\n", a + 3);
          return FREEARC_EXIT_ERROR;
        }
        g_has_size_less = true;
      } else if (strcasecmp(a, "-sm") == 0 || strcasecmp(a, "--sizemore") == 0) {
        if (argi + 1 >= argc || !parse_legacy_size_arg(argv[++argi], g_opt_size_more)) {
          err_msg("ERROR: invalid -sm (SizeMore) size specification\n");
          return FREEARC_EXIT_ERROR;
        }
        g_has_size_more = true;
      } else if (strncasecmp(a, "--sizemore=", 11) == 0) {
        if (!parse_legacy_size_arg(a + 11, g_opt_size_more)) {
          err_msg("ERROR: invalid --sizemore size specification '%s'\n", a + 11);
          return FREEARC_EXIT_ERROR;
        }
        g_has_size_more = true;
      } else if (strncasecmp(a, "-sm", 3) == 0 && a[3] != '\0') {
        if (!parse_legacy_size_arg(a + 3, g_opt_size_more)) {
          err_msg("ERROR: invalid -sm (SizeMore) size specification '%s'\n", a + 3);
          return FREEARC_EXIT_ERROR;
        }
        g_has_size_more = true;
      } else if (start_with(a, "-s")) {
        const char *sp = a + 2;
        if (*sp == '=')
          sp++;
        if (!parse_strict_solid_arg(sp, solid, solid_block_size,
                                    solid_block_files)) {
          err_msg("ERROR: invalid -s solid specification '%s'\n", a);
          return FREEARC_EXIT_ERROR;
        }
        g_has_solid_raw = true;
        g_opt_solid_raw = sp;
        solid_specified = true;
      } else if (strequ(a, "-r"))
        recurse = 1;
      else if (strequ(a, "-r-"))
        recurse = 0;
      else if (strcasecmp(a, "-rr-") == 0) {
        rr_disabled = true;
        rr_spec.clear();
      } else if (strcasecmp(a, "-rr") == 0) {
        rr_disabled = false;
        rr_spec = "3%";
      } else if (strncasecmp(a, "-rr", 3) == 0) {
        const char *spec = a + 3;
        if (*spec == '=')
          spec++;
        if (!recovery_spec_valid(spec)) {
          err_msg("ERROR: invalid -rr recovery record specification '%s'\n",
                  spec);
          return FREEARC_EXIT_ERROR;
        }
        rr_disabled = false;
        rr_spec = spec;
      }
      else if (strequ(a, "-ep") || strequ(a, "-ep0"))
        ep = 1;
      else if (strequ(a, "-ep1"))
        ep = 2;
      else if (strequ(a, "-ep2"))
        ep = 3;
      else if (strequ(a, "-ep3"))
        ep = 4;
      else if (strcasecmp(a, "-k") == 0 || strcasecmp(a, "--lock") == 0)
        g_opt_lock = true;
      else if (strcasecmp(a, "-tk") == 0 || strcasecmp(a, "--keeptime") == 0)
        g_opt_keeptime = true;
      else if (strcasecmp(a, "--sync") == 0)
        g_opt_sync = true;
      else if (strcasecmp(a, "--recompress") == 0)
        g_opt_recompress = true;
      else if ((strcasecmp(a, "-dm") == 0 || strcasecmp(a, "--dirmethod") == 0) &&
               argi + 1 < argc) {
        g_opt_dir_method = argv[++argi];
      } else if (strncasecmp(a, "--dirmethod=", 12) == 0) {
        g_opt_dir_method = a + 12;
      } else if (strncasecmp(a, "-dm=", 4) == 0) {
        g_opt_dir_method = a + 4;
      } else if (strncasecmp(a, "-dm", 3) == 0 && a[3] != '\0') {
        g_opt_dir_method = a + 3;
      } else if (strequ(a, "--noarcext"))
        noarcext = 1;
      else if (strequ(a, "-bcj") || strequ(a, "--bcj") || strequ(a, "-exe") ||
               strequ(a, "--exe"))
        filters.push_back("exe");
      else if (strequ(a, "-rep") || strequ(a, "--rep"))
        filters.push_back("rep:64m");
      else if (strequ(a, "-delta") || strequ(a, "--delta"))
        filters.push_back("delta");
      else if (strequ(a, "-dict") || strequ(a, "--dict"))
        filters.push_back("dict");
      else if (strequ(a, "-lzp") || strequ(a, "--lzp"))
        filters.push_back("lzp");
      else if (strequ(a, "-mm") || strequ(a, "--mm"))
        filters.push_back("mm");
      else if (strequ(a, "-tta") || strequ(a, "--tta"))
        filters.push_back("tta");
      else if (is_diskpath_opt(a, opt_val, opt_next)) {
        if (opt_next && argi + 1 < argc)
          diskpath = clean_option_path(argv[++argi]);
        else
          diskpath = clean_option_path(opt_val);
      } else if (is_multithread_opt(a, opt_val, opt_next)) {
        if (opt_next && argi + 1 < argc && argv[argi + 1][0] != '-')
          custom_threads = parse_threads_val(argv[++argi]);
        else
          custom_threads = parse_threads_val(opt_val.c_str());
      } else if (is_limit_decomp_opt(a, opt_val, opt_next)) {
        const char *mval =
            (opt_next && argi + 1 < argc && argv[argi + 1][0] != '-')
                ? argv[++argi]
                : opt_val.c_str();
        bool m_ok = false;
        limit_decomp_mem = parse_mem_limit(mval, &m_ok);
        CHECK(m_ok, (s, "ERROR: invalid memory limit '%s' for '%s'", mval, a));
      } else if (is_limit_comp_opt(a, opt_val, opt_next)) {
        const char *mval =
            (opt_next && argi + 1 < argc && argv[argi + 1][0] != '-')
                ? argv[++argi]
                : opt_val.c_str();
        bool m_ok = false;
        limit_comp_mem = parse_mem_limit(mval, &m_ok);
        CHECK(m_ok, (s, "ERROR: invalid memory limit '%s' for '%s'", mval, a));
      } else if (is_logfile_opt(a, opt_val, opt_next)) {
        if (opt_next && argi + 1 < argc && argv[argi + 1][0] != '-')
          logfile_path = clean_option_path(argv[++argi]);
        else
          logfile_path = clean_option_path(opt_val);
        open_logfile(logfile_path);
      } else if (strcasecmp(a, "-w") == 0 || strcasecmp(a, "--workdir") == 0) {
        if (argi + 1 < argc && argv[argi + 1][0] != '-')
          g_work_dir = clean_option_path(argv[++argi]);
        SetTempDir((CFILENAME)g_work_dir.c_str());
      } else if (start_with(a, "-w")) {
        g_work_dir = clean_option_path(a + 2);
        SetTempDir((CFILENAME)g_work_dir.c_str());
      } else if (strncasecmp(a, "--workdir=", 10) == 0) {
        g_work_dir = clean_option_path(a + 10);
        SetTempDir((CFILENAME)g_work_dir.c_str());
      } else if (strcasecmp(a, "-ds-") == 0 || strcasecmp(a, "--sort=-") == 0) {
        sort_files = false;
        g_sort_explicit = true;
      } else if (start_with(a, "-ds") || start_with(a, "--sort")) {
        sort_files = true;
        g_sort_explicit = true;
        const char *spec = NULL;
        if (start_with(a, "-ds")) {
          spec = a + 3;
          if (*spec == '=')
            spec++;
        } else {
          spec = a + 6;
          if (*spec == '=')
            spec++;
        }
        if (*spec == '+' || *spec == '\0')
          g_sort_order = "gerpn";
        else
          g_sort_order = spec;
      } else if (strcasecmp(a, "-ed-") == 0 || strcasecmp(a, "--dirs") == 0) {
        include_dirs = true;
      } else if (strcasecmp(a, "-ed") == 0 || strcasecmp(a, "-ed+") == 0 ||
                 strcasecmp(a, "--nodirs") == 0) {
        include_dirs = false;
      } else if (strncasecmp(a, "-di", 3) == 0 || strcasecmp(a, "-o+") == 0 ||
                 strcasecmp(a, "-o-") == 0 || strcasecmp(a, "-y") == 0 ||
                 strcasecmp(a, "-n") == 0 || strcasecmp(a, "--nodir") == 0 ||
                 strcasecmp(a, "--no-pause") == 0 ||
                 strcasecmp(a, "-kb") == 0 || strcasecmp(a, "-ka") == 0 ||
                 strcasecmp(a, "-kc") == 0) {
      } else if (strequ(a, "-cfg") || strequ(a, "--config")) {
        if (argi + 1 < argc && argv[argi + 1][0] != '-')
          argi++;
      } else if (start_with(a, "-cfg") || start_with(a, "--config") ||
                 strequ(a, "--no-config") || start_with(a, "--display") ||
                 start_with(a, "--language")) {
      } else if (strequ(a, "-nobitexact") || strequ(a, "--nobitexact") ||
                 strequ(a, "-nobitexact+") || strequ(a, "--max-ratio") ||
                 strequ(a, "-max-ratio")) {
        g_opt_nobitexact = true;
      } else if (strequ(a, "-nobitexact-") || strequ(a, "--nobitexact-")) {
        g_opt_nobitexact = false;
      } else if (strcasecmp(a, "--auto-cls") == 0 ||
                 strcasecmp(a, "--auto-cls+") == 0) {
        g_opt_auto_cls = true;
      } else if (strcasecmp(a, "--auto-cls-") == 0 ||
                 strcasecmp(a, "--no-auto-cls") == 0) {
        g_opt_auto_cls = false;
      } else if (strcasecmp(a, "--copy-cls") == 0 ||
                 strcasecmp(a, "--copy-cls+") == 0 ||
                 strcasecmp(a, "--auto-cls-copy") == 0 ||
                 strcasecmp(a, "--auto-cls-copy+") == 0) {
        g_opt_copy_cls = true;
      } else if (strcasecmp(a, "--copy-cls-") == 0 ||
                 strcasecmp(a, "--no-copy-cls") == 0 ||
                 strcasecmp(a, "--auto-cls-copy-") == 0) {
        g_opt_copy_cls = false;
      } else if (strcasecmp(a, "--external-srep") == 0) {
        SetSrepExternalMode(1);
      } else if (strcasecmp(a, "--sha256") == 0 ||
                 strcasecmp(a, "--sha256+") == 0) {
        gen_sha256 = true;
      } else if (strcasecmp(a, "--sha256-") == 0) {
        gen_sha256 = false;
      } else if (strcasecmp(a, "--md5") == 0 || strcasecmp(a, "--md5+") == 0) {
        gen_md5 = true;
      } else if (strcasecmp(a, "--md5-") == 0) {
        gen_md5 = false;
      } else if (strcasecmp(a, "--checksum-") == 0) {
        gen_md5 = false;
        gen_sha256 = false;
      } else if (strcasecmp(a, "--checksum-stem") == 0 ||
                 strcasecmp(a, "--checksum-stem+") == 0) {
        checksum_stem = true;
      } else if (strcasecmp(a, "--checksum-stem-") == 0) {
        checksum_stem = false;
      } else if (strncasecmp(a, "--checksum=", 11) == 0 ||
                 strcasecmp(a, "--checksum") == 0) {
        const char *alg = NULL;
        if (strncasecmp(a, "--checksum=", 11) == 0) {
          alg = a + 11;
        } else if (argi + 1 < argc) {
          const char *nx = argv[argi + 1];
          if (strcasecmp(nx, "sha256") == 0 || strcasecmp(nx, "md5") == 0 ||
              strcasecmp(nx, "both") == 0 || strcasecmp(nx, "all") == 0 ||
              strcasecmp(nx, "none") == 0 || strequ(nx, "-")) {
            alg = argv[++argi];
          }
        }
        if (!alg || !*alg) {
          gen_sha256 = true;
        } else if (strcasecmp(alg, "sha256") == 0) {
          gen_sha256 = true;
        } else if (strcasecmp(alg, "md5") == 0) {
          gen_md5 = true;
        } else if (strcasecmp(alg, "both") == 0 ||
                   strcasecmp(alg, "all") == 0) {
          gen_sha256 = true;
          gen_md5 = true;
        } else if (strcasecmp(alg, "none") == 0 || strequ(alg, "-")) {
          gen_sha256 = false;
          gen_md5 = false;
        } else {
          err_msg("ERROR: unknown --checksum algorithm '%s' (expected sha256, "
                  "md5, both, or none)\n",
                  alg);
          return FREEARC_EXIT_ERROR;
        }
      } else if (strcasecmp(a, "--verify-checksum") == 0 ||
                 strcasecmp(a, "--verify-checksum+") == 0 ||
                 strcasecmp(a, "--verify-checksum-") == 0 ||
                 strcasecmp(a, "--no-verify-checksum") == 0 ||
                 strcasecmp(a, "--verify-sha256") == 0 ||
                 strcasecmp(a, "--verify-md5") == 0 ||
                 strcasecmp(a, "--verify-hash") == 0 ||
                 strcasecmp(a, "--check-sidecar") == 0) {
        /* Handled on unarc / extraction commands */
      } else if (strncasecmp(a, "--crc-poly=", 11) == 0 ||
                 strcasecmp(a, "--crc-poly") == 0) {
        err_msg("ERROR: --crc-poly is only supported for reading/listing/"
                "testing/extracting archives (l/v/lt/lb/t/e/x/p)\n");
        return FREEARC_EXIT_ERROR;
      } else if (strcasecmp(a, "--no-fpm") == 0 ||
                 strcasecmp(a, "--fpm-") == 0) {
        fpm_host_clear();
      } else if (strncasecmp(a, "--fpm=", 6) == 0) {
        fpm_host_add_spec(a + 6);
      } else if (strcasecmp(a, "--fpm") == 0) {
        CHECK(argi + 1 < argc, (s, "ERROR: missing argument after '--fpm'"));
        fpm_host_add_spec(argv[++argi]);
      } else if (strncasecmp(a, "--fpm-dir=", 10) == 0) {
        fpm_host_set_dir(a + 10);
      } else if (strcasecmp(a, "--fpm-dir") == 0) {
        CHECK(argi + 1 < argc, (s, "ERROR: missing argument after '--fpm-dir'"));
        fpm_host_set_dir(argv[++argi]);
      } else if (strncasecmp(a, "--cls-dir=", 10) == 0) {
        SetClsExplicitDir(a + 10);
      } else if (strcasecmp(a, "--cls-dir") == 0) {
        CHECK(argi + 1 < argc, (s, "ERROR: missing argument after '--cls-dir'"));
        SetClsExplicitDir(argv[++argi]);
      } else if (strequ(a, "--groups-")) {
        g_opt_groups_file = "";
      } else if (strncasecmp(a, "--groups=", 9) == 0) {
        g_opt_groups_file = a + 9;
      } else if (strequ(a, "--groups")) {
        CHECK(argi + 1 < argc, (s, "ERROR: missing argument after '--groups'"));
        g_opt_groups_file = argv[++argi];
      } else if (strcasecmp(a, "-ms") == 0 || strcasecmp(a, "-ms+") == 0 ||
                 strcasecmp(a, "--storecompressed") == 0) {
        g_opt_store_compressed = true;
        g_opt_store_compressed_disable = false;
      } else if (strcasecmp(a, "-ms-") == 0 ||
                 strcasecmp(a, "--storecompressed-") == 0) {
        g_opt_store_compressed = false;
        g_opt_store_compressed_disable = true;
      } else if (strcasecmp(a, "-md") == 0 || strcasecmp(a, "--dictionary") == 0) {
        CHECK(argi + 1 < argc, (s, "ERROR: missing dictionary size after '%s'", a));
        if (!parse_legacy_dict_spec(argv[++argi], g_opt_dict_size)) {
          err_msg("ERROR: invalid -md dictionary size '%s'\n", argv[argi]);
          return FREEARC_EXIT_ERROR;
        }
        method_specified = true;
      } else if (strncasecmp(a, "--dictionary=", 13) == 0) {
        if (!parse_legacy_dict_spec(a + 13, g_opt_dict_size)) {
          err_msg("ERROR: invalid --dictionary size '%s'\n", a + 13);
          return FREEARC_EXIT_ERROR;
        }
        method_specified = true;
      } else if (start_with(a, "-md") && a[3] != '\0') {
        const char *dspec = a[3] == '=' ? a + 4 : a + 3;
        if (parse_legacy_dict_spec(dspec, g_opt_dict_size)) {
          method_specified = true;
        } else if (a[3] == '=' || isdigit((unsigned char)a[3])) {
          err_msg("ERROR: invalid -md dictionary size '%s'\n", dspec);
          return FREEARC_EXIT_ERROR;
        } else {
          // Not a -md<size> switch (e.g. -mdds+lzma, -mdelta, -mdict, -mdecalpha)
          method = a + 2;
          method_specified = true;
          explicit_codec_method = true;
        }
      } else if (start_with(a, "-ma") || start_with(a, "--autodetect")) {
        int ma_lvl = -1;
        if (is_valid_ma_option(a, ma_lvl)) {
          g_opt_autodetect = ma_lvl;
        } else if (strcasecmp(a, "-max") == 0) {
          method = "max";
          method_specified = true;
          explicit_codec_method = true;
        } else if (start_with(a, "-ma")) {
          // Not an -ma switch (e.g. -mad...) -> treat as -m<method>
          method = a + 2;
          method_specified = true;
          explicit_codec_method = true;
        } else {
          err_msg("ERROR: invalid --autodetect option '%s'\n", a);
          return FREEARC_EXIT_ERROR;
        }
      } else if (start_with(a, "-mc") && a[3] != '\0' && a[3] != '=' &&
                 !isdigit((unsigned char)a[3])) {
        MethodChange mc;
        if (parse_legacy_mc_toggle(a + 3, mc)) {
          g_mc_changes.push_back(mc);
          method_specified = true;
        } else if (strequ(a + 3, "-") || strequ(a + 3, "+") ||
                   start_with(a + 3, "d-")) {
          err_msg("ERROR: invalid -mc option '%s'\n", a);
          return FREEARC_EXIT_ERROR;
        } else {
          // Fallback to -m<method> for method names starting with mc (rare)
          method = a + 2;
          method_specified = true;
          explicit_codec_method = true;
        }
      } else if (start_with(a, "-mc=") || start_with(a, "--mc=") ||
                 strequ(a, "-mc") || strequ(a, "--mc") ||
                 (start_with(a, "-mc") && isdigit((unsigned char)a[3])) ||
                 (start_with(a, "--mc") && isdigit((unsigned char)a[4]))) {
        const char *val = NULL;
        if (strncasecmp(a, "--mc=", 5) == 0)
          val = a + 5;
        else if (strncasecmp(a, "-mc=", 4) == 0)
          val = a + 4;
        else if (strncasecmp(a, "--mc", 4) == 0 && a[4] != '\0')
          val = a + 4;
        else if (strncasecmp(a, "-mc", 3) == 0 && a[3] != '\0')
          val = a + 3;
        else if ((strequ(a, "-mc") || strequ(a, "--mc")) && argi + 1 < argc &&
                 argv[argi + 1][0] != '-') {
          MethodChange mc;
          if (!isdigit((unsigned char)argv[argi + 1][0]) &&
              parse_legacy_mc_toggle(argv[argi + 1], mc)) {
            g_mc_changes.push_back(mc);
            method_specified = true;
            explicit_codec_method = true;
            argi++;
          } else {
            val = argv[++argi];
          }
        }
        if (val) {
          char *endp = NULL;
          long mcv = strtol(val, &endp, 10);
          if (endp == val || *endp != '\0' || mcv < 1 || mcv > 10000) {
            err_msg("ERROR: invalid -mc value '%s' (expected integer 1..10000)\n", val);
            return FREEARC_EXIT_ERROR;
          }
          g_opt_mc = (int)mcv;
        }
      } else if (start_with(a, "-fb=") || start_with(a, "--fb=") ||
                 start_with(a, "-fb") || start_with(a, "--fb")) {
        const char *val = NULL;
        if (strncasecmp(a, "--fb=", 5) == 0)
          val = a + 5;
        else if (strncasecmp(a, "-fb=", 4) == 0)
          val = a + 4;
        else if (strncasecmp(a, "--fb", 4) == 0 && a[4] != '\0')
          val = a + 4;
        else if (strncasecmp(a, "-fb", 3) == 0 && a[3] != '\0')
          val = a + 3;
        else if ((strequ(a, "-fb") || strequ(a, "--fb")) && argi + 1 < argc &&
                 argv[argi + 1][0] != '-')
          val = argv[++argi];
        if (val) {
          char *endp = NULL;
          errno = 0;
          long fbv = strtol(val, &endp, 10);
          if (errno != 0 || endp == val || *endp != '\0' || fbv < 0 || fbv > INT_MAX) {
            err_msg("ERROR: invalid -fb value '%s'\n", val);
            return FREEARC_EXIT_ERROR;
          }
          g_opt_fb = (int)fbv;
        }
      } else if (strequ(a, "-v") && argi + 1 < argc) {
        const char *spec = argv[++argi];
        if (!parse_vol_spec(spec, vol_size, vol_rest_size)) {
          err_msg("ERROR: invalid volume size specification '%s' (expected "
                  "e.g. -v10m or -v390m,400m)\n",
                  spec);
          return FREEARC_EXIT_ERROR;
        }
      } else if (start_with(a, "-v")) {
        const char *spec = a + 2;
        if (!parse_vol_spec(spec, vol_size, vol_rest_size)) {
          err_msg("ERROR: invalid volume size specification '%s' (expected "
                  "e.g. -v10m or -v390m,400m)\n",
                  spec);
          return FREEARC_EXIT_ERROR;
        }
      } else if (start_with(a, "-mm") && isdigit((unsigned char)a[3])) {
        err_msg("ERROR: legacy option '%s' is not supported (use plain '-mm' for the multimedia filter)\n", a);
        return FREEARC_EXIT_ERROR;
      } else if (strequ(a, "-m") && argi + 1 < argc) {
        method = argv[++argi];
        method_specified = true;
        explicit_codec_method = true;
      } else if (start_with(a, "-m")) {
        method = a + 2;
        method_specified = true;
        explicit_codec_method = true;
      } else if (strequ(a, "-z") && argi + 1 < argc)
        comment = load_comment(argv[++argi]);
      else if (start_with(a, "-z"))
        comment = load_comment(a + 2);
      else if (strequ(a, "-x") && argi + 1 < argc)
        add_pattern_arg(argv[++argi], excludes, diskpath);
      else if (start_with(a, "-x"))
        add_pattern_arg(a + 2, excludes, diskpath);
      else if (strequ(a, "-i") && argi + 1 < argc)
        add_pattern_arg(argv[++argi], includes, diskpath);
      else if (start_with(a, "-i"))
        add_pattern_arg(a + 2, includes, diskpath);
      else if (start_with(a, "-n") && a[2] != '\0')
        add_pattern_arg(a + 2, includes, diskpath);
      else if (strequ(a, "-ap") && argi + 1 < argc)
        arcprefix = argv[++argi];
      else if (start_with(a, "-ap"))
        arcprefix = a + 3;
      else if (strequ(a, "-hp")) {
        CHECK(argi + 1 < argc,
              (s, "ERROR: missing password after '-hp' (use -hp<password> or -kf <file>)"));
        hp_password = argv[++argi];
        if (hp_password[0] == '-')
          err_msg("WARNING: password after '-hp' starts with '-'; if this is an option, place the password immediately after '-hp'\n");
        enc_specified = true;
      } else if (start_with(a, "-hp")) {
        hp_password = a + 3;
        enc_specified = true;
      } else if (strequ(a, "-p")) {
        CHECK(argi + 1 < argc,
              (s, "ERROR: missing password after '-p' (use -p<password> or -kf <file>)"));
        password = argv[++argi];
        if (password[0] == '-')
          err_msg("WARNING: password after '-p' starts with '-'; if this is an option, place the password immediately after '-p'\n");
        enc_specified = true;
      } else if (start_with(a, "-p")) {
        password = a + 2;
        enc_specified = true;
      } else if (strcasecmp(a, "-kf") == 0 || strcasecmp(a, "--keyfile") == 0) {
        CHECK(argi + 1 < argc,
              (s, "ERROR: missing keyfile path after '%s'", a));
        keyfile_path = clean_option_path(argv[++argi]);
        has_keyfile = true;
        enc_specified = true;
      } else if (strncasecmp(a, "--keyfile=", 10) == 0) {
        keyfile_path = clean_option_path(a + 10);
        has_keyfile = true;
        enc_specified = true;
      } else if (strncasecmp(a, "-kf=", 4) == 0) {
        keyfile_path = clean_option_path(a + 4);
        has_keyfile = true;
        enc_specified = true;
      } else if (strncasecmp(a, "-kf", 3) == 0 && a[3] != '\0') {
        keyfile_path = clean_option_path(a + 3);
        has_keyfile = true;
        enc_specified = true;
      } else if (strcasecmp(a, "-okf") == 0 ||
                 strcasecmp(a, "--oldkeyfile") == 0) {
        CHECK(argi + 1 < argc,
              (s, "ERROR: missing keyfile path after '%s'", a));
        old_keyfile_path = clean_option_path(argv[++argi]);
        has_old_keyfile = true;
      } else if (strncasecmp(a, "--oldkeyfile=", 13) == 0) {
        old_keyfile_path = clean_option_path(a + 13);
        has_old_keyfile = true;
      } else if (strncasecmp(a, "-okf=", 5) == 0) {
        old_keyfile_path = clean_option_path(a + 5);
        has_old_keyfile = true;
      } else if (strncasecmp(a, "-okf", 4) == 0 && a[4] != '\0') {
        old_keyfile_path = clean_option_path(a + 4);
        has_old_keyfile = true;
      } else if (strequ(a, "-op") && argi + 1 < argc) {
        old_password = argv[++argi];
      } else if (start_with(a, "-op") && a[3] != '\0') {
        old_password = a + 3;
      } else if (strequ(a, "-ae") && argi + 1 < argc) {
        algorithm = argv[++argi];
        enc_specified = true;
        ae_specified = true;
      } else if (start_with(a, "-ae")) {
        const char *v = a + 3;
        if (*v == '=')
          v++;
        algorithm = v;
        enc_specified = true;
        ae_specified = true;
      } else if (strncasecmp(a, "--password=", 11) == 0 ||
                 strncasecmp(a, "--headerspassword=", 18) == 0 ||
                 strncasecmp(a, "--encryption=", 13) == 0 ||
                 strncasecmp(a, "--oldpassword=", 14) == 0) {
        err_msg("ERROR: legacy long option '%s' is not supported; use -p / -hp / -ae / -op (refusing to continue without requested encryption)\n",
                a);
        return FREEARC_EXIT_ERROR;
      } else if (strcasecmp(a, "--password") == 0 ||
                 strcasecmp(a, "--headerspassword") == 0 ||
                 strcasecmp(a, "--encryption") == 0 ||
                 strcasecmp(a, "--oldpassword") == 0) {
        err_msg("ERROR: legacy long option '%s' is not supported; use -p / -hp / -ae / -op (refusing to continue without requested encryption)\n",
                a);
        return FREEARC_EXIT_ERROR;
      } else if (strncasecmp(a, "--include=", 10) == 0) {
        add_pattern_arg(a + 10, includes, diskpath);
      } else if (strncasecmp(a, "--exclude=", 10) == 0) {
        add_pattern_arg(a + 10, excludes, diskpath);
      } else if (strncasecmp(a, "--method=", 9) == 0 && a[9] != '\0') {
        method = a + 9;
        method_specified = true;
        explicit_codec_method = true;
      } else if (strncasecmp(a, "--volume=", 9) == 0) {
        if (!parse_vol_spec(a + 9, vol_size, vol_rest_size)) {
          err_msg("ERROR: invalid volume size specification '%s' (expected "
                  "e.g. -v10m or -v390m,400m)\n",
                  a + 9);
          return FREEARC_EXIT_ERROR;
        }
      } else if (strncasecmp(a, "--archive-comment=", 18) == 0 ||
                 strncasecmp(a, "--arccmt=", 9) == 0) {
        const char *cv = (strncasecmp(a, "--arccmt=", 9) == 0) ? a + 9 : a + 18;
        comment = load_comment(cv);
      } else {
        err_msg("WARNING: unrecognized legacy option '%s' ignored\n", a);
      }
    } else {
      if (!cmd_specified) {
        char parsed_cmd = parse_arc_cmd(a, &rr_cmd_spec);
        if (!parsed_cmd) {
          err_msg("ERROR: unknown command '%s'\n", a);
          return FREEARC_EXIT_ERROR;
        }
        cmd = parsed_cmd;
        cmd_specified = true;
        argi++;
        continue;
      }
      if (arcname.empty()) {
        arcname = clean_option_path(a);
      } else {
        if (a[0] == '@')
          read_listfile(clean_option_path(a + 1).c_str(), inputs, diskpath);
        else
          inputs.push_back(clean_option_path(a));
      }
    }
    argi++;
  }
  while (!arcprefix.empty() && arcprefix[arcprefix.size() - 1] == '/')
    arcprefix.resize(arcprefix.size() - 1);
  if (arcname.empty()) {
    fputs(g_usage, stdout);
    return FREEARC_EXIT_ERROR;
  }
  arcname = ensure_arc_ext(arcname.c_str(), noarcext, create_sfx,
                           sfx_spec_prefers_exe(sfx_stub_path));
#ifdef FREEARC_ENABLE_FPM
  if (fpm_host_has_plugins() && strchr("amMufdj", cmd) != NULL) {
    g_fpm_armed = true;
    g_fpm_armed_cmd = cmd;
    g_fpm_armed_start_ms = fpm_start_ms;
    g_fpm_armed_arcname = arcname;
  }
#endif
  if (cmd == 'd') {
    CHECK(!inputs.empty(), (s, "ERROR: specify files or patterns to delete"));
  } else if (cmd == 'j') {
    CHECK(!inputs.empty(), (s, "ERROR: specify source archive(s) to join"));
  } else if (cmd == 's' || cmd == 'r' || cmd == 'R' || cmd == 'c' ||
             cmd == 'w' || cmd == 'C' || cmd == 'k') {
    // Archive-only / comment / modify / lock / SFX / repair commands
  } else {
    CHECK(!inputs.empty(), (s, "ERROR: no files to archive"));
  }

  if ((vol_size > 0 && vol_size < 10240) ||
      (vol_rest_size > 0 && vol_rest_size < 10240)) {
    err_msg("ERROR: volume size must be at least 10KB (e.g. -v10m or "
            "-v390m,400m)\n");
    return FREEARC_EXIT_ERROR;
  }

  if (password && !*password) {
    err_msg("ERROR: empty password specified with -p (use -p- for no password)\n");
    return FREEARC_EXIT_ERROR;
  }
  if (hp_password && !*hp_password) {
    err_msg("ERROR: empty password specified with -hp (use -hp- for no password)\n");
    return FREEARC_EXIT_ERROR;
  }
  if (old_password && !*old_password) {
    err_msg("ERROR: empty password specified with -op\n");
    return FREEARC_EXIT_ERROR;
  }
  if (password && strequ(password, "-"))
    password = NULL;
  if (hp_password && strequ(hp_password, "-"))
    hp_password = NULL;
  if (old_password && strequ(old_password, "-"))
    old_password = NULL;

  std::string keyfile_bytes;
  if (has_keyfile) {
    CHECK(!keyfile_path.empty(), (s, "ERROR: empty keyfile path"));
    CHECK(read_binary_file_bytes(keyfile_path, keyfile_bytes),
          (s, "ERROR: cannot read keyfile '%s': %s", keyfile_path.c_str(),
           strerror(errno)));
    CHECK(!keyfile_bytes.empty(),
          (s, "ERROR: keyfile '%s' is empty", keyfile_path.c_str()));
  }
  std::string old_keyfile_bytes;
  if (has_old_keyfile) {
    CHECK(!old_keyfile_path.empty(), (s, "ERROR: empty old keyfile path"));
    CHECK(read_binary_file_bytes(old_keyfile_path, old_keyfile_bytes),
          (s, "ERROR: cannot read old keyfile '%s': %s",
           old_keyfile_path.c_str(), strerror(errno)));
    CHECK(!old_keyfile_bytes.empty(),
          (s, "ERROR: old keyfile '%s' is empty", old_keyfile_path.c_str()));
  }

  secure_wipe_string(g_data_secret);
  secure_wipe_string(g_hdr_secret);
  g_has_data_secret = false;
  g_has_hdr_secret = false;
  if (hp_password) {
    g_hdr_secret = hp_password;
    if (has_keyfile)
      g_hdr_secret.append(keyfile_bytes);
    g_has_hdr_secret = true;
  }
  if (password || hp_password || has_keyfile) {
    const char *dp = password ? password : hp_password;
    if (dp)
      g_data_secret = dp;
    if (has_keyfile)
      g_data_secret.append(keyfile_bytes);
    g_has_data_secret = !g_data_secret.empty();
  }
  if (hp_password && !password)
    password = hp_password;

  secure_wipe_string(g_decrypt_secret);
  g_has_decrypt_secret = false;
  if (old_password || has_old_keyfile) {
    if (old_password)
      g_decrypt_secret = old_password;
    if (has_old_keyfile)
      g_decrypt_secret.append(old_keyfile_bytes);
    g_has_decrypt_secret = !g_decrypt_secret.empty();
  } else if (g_has_data_secret) {
    g_decrypt_secret = g_data_secret;
    g_has_decrypt_secret = true;
  } else if (g_has_hdr_secret) {
    g_decrypt_secret = g_hdr_secret;
    g_has_decrypt_secret = true;
  }
  secure_wipe_string(keyfile_bytes);
  secure_wipe_string(old_keyfile_bytes);
  if (g_opt_lock || cmd == 'k')
    g_opt_locked_write = 1;

  int num_threads =
      (custom_threads > 0) ? custom_threads : GetProcessorsCount();
  SetCompressionThreads(num_threads);
  SetSrepRuntimeDecompLimit(limit_decomp_mem);
  SetSrepRuntimeCompLimit(limit_comp_mem);
  SetEncryptionRuntimeDecompLimit(limit_decomp_mem);
  // Speed-oriented encoder paths in the compression library are enabled only in
  // -nobitexact mode
  nobitexact_speed_mode = g_opt_nobitexact ? 1 : 0;

  std::string resolved_method_storage;
  if (method) {
    std::string resolved = g_ini.resolve_method(method, num_threads);
    if (!resolved.empty()) {
      resolved_method_storage = resolved;
      method = resolved_method_storage.c_str();
    }
  }

  bool auto_m = method && (is_auto_method_name(method) || strchr(method, '/'));
  std::vector<std::string> extra_filters;
  std::string base_method;
  if (auto_m) {
    base_method = method;
    extra_filters = filters;
  } else {
    base_method = method ? map_method(method)
                         : (!filters.empty() ? "lzma:8m" : "storing");
    extra_filters.clear();
  }
  std::string final_method =
      auto_m ? base_method : apply_extra_filters(base_method, filters);
  if (limit_decomp_mem > 0 || limit_comp_mem > 0) {
    final_method =
        apply_mem_limits(final_method, limit_decomp_mem, limit_comp_mem);
  }
  std::string method_str = final_method;
  method = method_str.c_str();

  if (!g_quiet && (cmd == 'a' || cmd == 'u' || cmd == 'f' || cmd == 'm')) {
    if (g_opt_nobitexact) {
      msg("*** NOTICE: -nobitexact specified: the resulting archive is fully "
          "format-compatible\n"
          "*** with legacy FreeArc (decodable by legacy unarc 0.6x), but will "
          "not be byte-for-byte\n"
          "*** identical to archives created by the historical FreeArc 0.67 "
          "encoder.\n");
    }
  }

  g_opt_sfx_spec = sfx_stub_path;

  if (cmd == 'r') {
    RecoveryRepairResult rres;
    std::string out_override = inputs.empty() ? std::string() : inputs[0];
    bool ok = recovery_repair_archive(arcname, out_override, rres);
    if (!rres.found) {
      err_msg("ERROR: %s\n", rres.error_message.c_str());
      return FREEARC_EXIT_ERROR;
    }
    msg("Recovery record: %llu bytes (%u parity x %llu stripe(s) x %u B "
        "sectors, %llu data sector(s))\n",
        (unsigned long long)rres.info.rec_len, (unsigned)rres.info.parity,
        (unsigned long long)rres.info.stripes, (unsigned)rres.info.sector_size,
        (unsigned long long)rres.info.num_data);
    if (rres.intact) {
      msg("Archive %s is intact, no repair needed.\nAll OK\n", arcname.c_str());
      return 0;
    }
    if (ok && rres.repaired_all) {
      msg("Repaired %llu damaged data sector(s) and %llu recovery record "
          "part(s) -> %s\nAll OK\n",
          (unsigned long long)rres.repaired_data_sectors,
          (unsigned long long)rres.bad_record_parts, rres.output_path.c_str());
      return 0;
    }
    if (!rres.error_message.empty()) {
      err_msg("ERROR: %s\n", rres.error_message.c_str());
    } else {
      err_msg("ERROR: archive %s has %llu unrecoverable sector(s) (%llu "
              "damaged data sector(s), %llu damaged record part(s))\n",
              arcname.c_str(), (unsigned long long)rres.unrecoverable_sectors,
              (unsigned long long)rres.bad_data_sectors,
              (unsigned long long)rres.bad_record_parts);
    }
    return FREEARC_EXIT_ERROR;
  }

  if (cmd == 'R' || cmd == 'k' ||
      ((cmd == 'c' || cmd == 'C') && !g_opt_recompress && !method_specified &&
       !solid_specified && !enc_specified && g_opt_dir_method.empty() &&
       !g_opt_store_compressed && !g_opt_store_compressed_disable &&
       g_opt_mc == 0 && g_mc_changes.empty())) {
    std::string eff_spec = rr_spec;
    if (cmd == 'R') {
      if (eff_spec.empty())
        eff_spec = rr_cmd_spec.empty() ? "3%" : rr_cmd_spec;
      if (rr_disabled)
        eff_spec.clear();
    }
    CHECK(check_archive_exists(arcname),
          (s, "ERROR: archive %s not found", arcname.c_str()));

    if (g_has_decrypt_secret)
      SetArchivePasswordBytes(g_decrypt_secret.data(), g_decrypt_secret.size());
    else
      SetArchivePassword((char *)(password ? password : hp_password));
    ARCHIVE arc;
    arc.arcfile.open((char *)arcname.c_str(), READ_MODE);
    CHECK(arc.arcfile.isopen(),
          (s, "ERROR: cannot open archive %s", arcname.c_str()));
    struct stat orig_st;
    memset(&orig_st, 0, sizeof(orig_st));
    std::string stat_path = (arc.arcfile.num_vols > 1) ? (arcname + ".001") : arcname;
    lstat(stat_path.c_str(), &orig_st);

    bool is_mv = (arc.arcfile.num_vols > 1);
    uint64 mv_first = is_mv ? (uint64)arc.arcfile.vols[0].size : 0;
    uint64 mv_rest =
        (is_mv && arc.arcfile.num_vols > 2) ? (uint64)arc.arcfile.vols[1].size : mv_first;

    arc.read_structure();
    if (arc.arcLocked != 0) {
      if (cmd == 'k') {
        msg("Archive %s is already locked.\nAll OK\n", arcname.c_str());
        arc.arcfile.close();
        return 0;
      }
      arc.arcfile.close();
      err_msg("ERROR: archive %s is locked and cannot be modified\n",
              arcname.c_str());
      return FREEARC_EXIT_ERROR;
    }
    if (cmd == 'k')
      g_opt_locked_write = 1;
    if (!rr_disabled && eff_spec.empty() && arc.arcRRSettings &&
        arc.arcRRSettings[0])
      eff_spec = arc.arcRRSettings;
    if (rr_disabled)
      eff_spec.clear();

    bool is_sfx_arc = (arc.SFXSize > 0);
    std::string orig_comment;
    if (arc.arcComment.size > 0)
      orig_comment.assign(arc.arcComment.data, arc.arcComment.size);

    BlockInfo header_block, dir_block;
    memset(&header_block, 0, sizeof(header_block));
    memset(&dir_block, 0, sizeof(dir_block));
    bool has_header = false, has_dir = false;
    FILESIZE cut_pos = arc.footerPos;
    for (int i = 0; i < arc.control_blocks_descriptors.size; i++) {
      BLOCK_DESCRIPTOR &bd = arc.control_blocks_descriptors[i];
      if (bd.type == HEADER_BLOCK && !has_header) {
        header_block.type = bd.type;
        strncopy(header_block.compressor, bd.compressor, MAX_METHOD_STRLEN);
        header_block.pos = bd.pos;
        header_block.origsize = bd.origsize;
        header_block.compsize = bd.compsize;
        header_block.crc = bd.crc;
        has_header = true;
      } else if (bd.type == DIR_BLOCK && !has_dir) {
        dir_block.type = bd.type;
        strncopy(dir_block.compressor, bd.compressor, MAX_METHOD_STRLEN);
        dir_block.pos = bd.pos;
        dir_block.origsize = bd.origsize;
        dir_block.compsize = bd.compsize;
        dir_block.crc = bd.crc;
        has_dir = true;
      } else if (bd.type == RECOVERY_BLOCK) {
        if (bd.pos < cut_pos)
          cut_pos = bd.pos;
      }
    }
    CHECK(has_header && has_dir && cut_pos > 0,
          (s, "ERROR: archive %s has unsupported control block layout",
           arcname.c_str()));
    if (!g_has_hdr_secret && dir_block.compressor[0] &&
        compressorIsEncrypted(dir_block.compressor)) {
      if (g_has_data_secret) {
        g_hdr_secret = g_data_secret;
        g_has_hdr_secret = true;
      } else if (g_has_decrypt_secret) {
        g_hdr_secret = g_decrypt_secret;
        g_has_hdr_secret = true;
      } else {
        arc.arcfile.close();
        err_msg("ERROR: archive has encrypted headers; use -hp or -p\n");
        return FREEARC_EXIT_ERROR;
      }
    }

    std::string tmp_arc = arcname + ".tmp_rr";
    g_cleanup_new_arc = tmp_arc;
    g_cleanup_new_arc_mv = is_mv;
    VolumeWriter out(tmp_arc, is_mv ? mv_first : 0, is_mv ? mv_rest : 0);
    CHECK(out.open(), (s, "ERROR: cannot create temporary archive %s",
                       tmp_arc.c_str()));

    // Copy [0 .. cut_pos) verbatim (no recompression of data blocks!)
    arc.arcfile.seek(0);
    std::vector<char> copybuf(1u << 20);
    FILESIZE rem = cut_pos;
    while (rem > 0) {
      int chunk = (int)std::min<FILESIZE>((FILESIZE)copybuf.size(), rem);
      int got = arc.arcfile.tryRead(&copybuf[0], chunk);
      CHECK(got == chunk, (s, "ERROR: reading source archive %s failed",
                           arcname.c_str()));
      CHECK(out.write(&copybuf[0], (size_t)got),
            (s, "ERROR: writing temporary archive %s failed", tmp_arc.c_str()));
      rem -= got;
    }
    arc.arcfile.close();

    std::string dir_base =
        !g_opt_dir_method.empty() ? map_method(g_opt_dir_method.c_str())
                                  : std::string(aDEFAULT_DIR_COMPRESSION);
    std::string footer_method = canonize_method_chain(dir_base.c_str(), 0);
    char footer_compress_m[MAX_METHOD_STRLEN],
        footer_store_m[MAX_METHOD_STRLEN];
    if (g_has_hdr_secret)
      wrap_encryption_bytes(footer_method.c_str(), g_hdr_secret.data(),
                            g_hdr_secret.size(), algorithm, footer_compress_m,
                            footer_store_m);
    else
      wrap_encryption(footer_method.c_str(), hp_password, algorithm,
                      footer_compress_m, footer_store_m);
    write_recovery_and_footer(out, header_block, dir_block, footer_compress_m,
                              footer_store_m,
                              comment.empty() ? orig_comment : comment,
                              eff_spec);
    size_t nvols = out.volume_names.size();
    CHECK(out.close(), (s, "ERROR: failed to flush/close archive '%s'", tmp_arc.c_str()));

    replace_archive_files(arcname, tmp_arc, is_mv ? mv_first : 0, is_sfx_arc);
    g_cleanup_new_arc.clear();
    if (g_opt_keeptime)
      preserve_archive_mtime(arcname, orig_st.st_mtime, orig_st.st_atime, is_mv);
    emit_archive_checksums(arcname, nvols, gen_md5, gen_sha256, checksum_stem);
    if (cmd == 'k')
      msg("Locked archive %s\nAll OK\n", arcname.c_str());
    else if (cmd == 'c')
      msg("Updated comment on %s\nAll OK\n", arcname.c_str());
    else if (cmd == 'C')
      msg("Modified archive %s\nAll OK\n", arcname.c_str());
    else if (eff_spec.empty())
      msg("Removed recovery record from %s\nAll OK\n", arcname.c_str());
    else
      msg("All OK\n");
    return 0;
  }

  ExistingArchiveInfo existing_info;
  // On modify/join commands, read existing destination with -op/decrypt secret (not new -p secret).
  const std::string *dest_inspect_sec =
      (cmd == 'j' && g_has_decrypt_secret) ? &g_decrypt_secret : NULL;
  bool archive_exists = inspect_archive(
      arcname, password ? password : hp_password, existing_info,
      dest_inspect_sec);

  // P0-02: Preserve header encryption when modifying an -hp archive without repeating -hp.
  if (archive_exists && existing_info.header_encrypted && !g_has_hdr_secret) {
    if (g_has_data_secret) {
      g_hdr_secret = g_data_secret;
      g_has_hdr_secret = true;
    } else if (g_has_decrypt_secret) {
      g_hdr_secret = g_decrypt_secret;
      g_has_hdr_secret = true;
    }
  }

  // P0-01/P1-01: On modify commands (c/C/d/f/u/j/a/m/M) without an explicit codec or filter,
  // preserve the existing archive's compression method instead of rewriting as storing.
  if (archive_exists && !explicit_codec_method && filters.empty() &&
      (cmd == 'c' || cmd == 'C' || cmd == 'd' || cmd == 'f' || cmd == 'u' ||
       cmd == 'j' || cmd == 'a' || cmd == 'm' || cmd == 'M')) {
    std::string preserved_m = pick_preserved_archive_method(existing_info);
    if (!preserved_m.empty()) {
      if (g_opt_dict_size > 0 || g_opt_mc > 0 || !g_mc_changes.empty()) {
        preserved_m = apply_mc_and_dict_to_chain(preserved_m, "");
      }
      if (limit_decomp_mem > 0 || limit_comp_mem > 0) {
        preserved_m =
            apply_mem_limits(preserved_m, limit_decomp_mem, limit_comp_mem);
      }
      method_str = preserved_m;
      method = method_str.c_str();
    }
  }

  if (cmd == 'w') {
    CHECK(archive_exists, (s, "ERROR: archive %s not found", arcname.c_str()));
    if (!inputs.empty()) {
      ensure_parent_dirs(inputs[0]);
#ifdef _WIN32
      FILE *cf = win_fopen_utf8(inputs[0].c_str(), "wb");
#else
      FILE *cf = fopen(inputs[0].c_str(), "wb");
#endif
      CHECK(cf != NULL, (s, "ERROR: cannot write comment file '%s': %s",
                         inputs[0].c_str(), strerror(errno)));
      if (!existing_info.comment.empty()) {
        size_t nw = fwrite(existing_info.comment.data(), 1, existing_info.comment.size(), cf);
        CHECK(nw == existing_info.comment.size(),
              (s, "ERROR: failed writing comment file '%s'", inputs[0].c_str()));
      }
      CHECK(fclose(cf) == 0, (s, "ERROR: failed closing comment file '%s'", inputs[0].c_str()));
      msg("Wrote comment (%llu bytes) -> %s\nAll OK\n",
          (unsigned long long)existing_info.comment.size(), inputs[0].c_str());
    } else {
      if (!existing_info.comment.empty()) {
        fwrite(existing_info.comment.data(), 1, existing_info.comment.size(),
               stdout);
        if (existing_info.comment[existing_info.comment.size() - 1] != '\n')
          fputc('\n', stdout);
      }
      fflush(stdout);
    }
    return 0;
  }

  if (archive_exists && existing_info.is_locked &&
      (cmd == 'a' || cmd == 'u' || cmd == 'f' || cmd == 'd' || cmd == 'm' ||
       cmd == 'M' || cmd == 'c' || cmd == 'C' || cmd == 'j')) {
    err_msg("ERROR: archive %s is locked and cannot be modified\n",
            arcname.c_str());
    return FREEARC_EXIT_ERROR;
  }

  if (!rr_disabled && rr_spec.empty() && archive_exists &&
      !existing_info.rr_settings.empty()) {
    rr_spec = existing_info.rr_settings;
  }

  if (g_opt_embed_cls && cmd != 's' && !create_sfx &&
      !(archive_exists && existing_info.is_sfx)) {
    err_msg("ERROR: --embed-cls requires -sfx (or 'arc s' / updating an SFX "
            "executable)\n");
    return FREEARC_EXIT_ERROR;
  }

  if (cmd == 's') {
    CHECK(archive_exists,
          (s, "ERROR: source archive %s not found", arcname.c_str()));
    if (existing_info.is_sfx) {
      msg("Archive %s is already a self-extracting executable.\nAll OK\n",
          arcname.c_str());
      return 0;
    }
    std::string stub = find_sfx_stub(argv[0], sfx_stub_path);
    CHECK(!stub.empty(),
          (s, "ERROR: SFX stub not found (expected arc.sfx.exe on Windows or "
              "arc.sfx on Unix); specify -sfx=<stub>"));
    std::vector<uint8_t> embed_cls_blob;
    if (g_opt_embed_cls) {
      int embed_cnt = 0;
      uint64_t embed_orig = 0;
      sfx_prepare_cls_container(argv[0], stub, sfx_stub_path,
                                existing_info.block_compressors, embed_cls_blob,
                                embed_cnt, embed_orig);
      if (embed_cnt > 0) {
        msg("Embedding %d CLS file(s) (%llu -> %llu bytes)\n", embed_cnt,
            (unsigned long long)embed_orig,
            (unsigned long long)embed_cls_blob.size());
      }
    }
    std::string sfx_dest;
    if (!inputs.empty()) {
      sfx_dest = inputs[0];
    } else {
      const bool stub_is_exe =
          stub.size() >= 4 &&
          strcasecmp(stub.c_str() + stub.size() - 4, ".exe") == 0;
#ifdef _WIN32
      const char *def_ext = ".exe";
      (void)stub_is_exe;
#else
      const char *def_ext = stub_is_exe ? ".exe" : ".sfx";
#endif
      sfx_dest = arcname;
      size_t dot = sfx_dest.rfind('.');
      if (dot != std::string::npos &&
          strcasecmp(sfx_dest.c_str() + dot, ".arc") == 0)
        sfx_dest = sfx_dest.substr(0, dot) + def_ext;
      else
        sfx_dest += def_ext;
    }

    std::string tmp_dest = sfx_dest + ".tmp_sfx";
    g_cleanup_new_arc = tmp_dest;
    g_cleanup_new_arc_mv = false;
    ensure_parent_dirs(tmp_dest);
    FILE *fout = VolumeWriter::fopen_exclusive_write(tmp_dest.c_str(), true);
    CHECK(fout, (s, "ERROR: cannot create output file %s (%s)",
                 tmp_dest.c_str(), strerror(errno)));

    FILE *fstub = fopen(stub.c_str(), "rb");
    CHECK(fstub, (s, "ERROR: cannot open SFX stub %s (%s)", stub.c_str(),
                  strerror(errno)));
    char buf[65536];
    size_t nr;
    uint64 total_written = 0;
    bool write_ok = true;
    while ((nr = fread(buf, 1, sizeof(buf), fstub)) > 0) {
      if (fwrite(buf, 1, nr, fout) != nr) {
        write_ok = false;
        break;
      }
      total_written += nr;
    }
    if (ferror(fstub))
      write_ok = false;
    fclose(fstub);

    if (write_ok && !embed_cls_blob.empty()) {
      if (fwrite(&embed_cls_blob[0], 1, embed_cls_blob.size(), fout) !=
          embed_cls_blob.size())
        write_ok = false;
      else
        total_written += embed_cls_blob.size();
    }

    FILE *farc = NULL;
    if (write_ok) {
      farc = fopen(arcname.c_str(), "rb");
      if (!farc) {
        int saved_e = errno;
        fclose(fout);
        unlink(tmp_dest.c_str());
        CHECK(0, (s, "ERROR: cannot open source archive %s (%s)",
                  arcname.c_str(), strerror(saved_e)));
      }
      while ((nr = fread(buf, 1, sizeof(buf), farc)) > 0) {
        if (fwrite(buf, 1, nr, fout) != nr) {
          write_ok = false;
          break;
        }
        total_written += nr;
      }
      if (ferror(farc))
        write_ok = false;
      fclose(farc);
    }
    if (fflush(fout) != 0)
      write_ok = false;
    if (fclose(fout) != 0)
      write_ok = false;
    if (!write_ok) {
      int saved_e = errno;
      unlink(tmp_dest.c_str());
      CHECK(0, (s, "ERROR: failed to write SFX %s (%s)", sfx_dest.c_str(),
                strerror(saved_e)));
    }

    replace_archive_files(sfx_dest, tmp_dest, 0, false);
    g_cleanup_new_arc.clear();
    chmod(sfx_dest.c_str(), 0755);
    emit_archive_checksums(sfx_dest, 1, gen_md5, gen_sha256, checksum_stem);
    if (g_opt_copy_cls && !g_opt_embed_cls) {
      copy_used_cls_beside_archive(sfx_dest, existing_info.block_compressors,
                                   argv[0], stub, sfx_stub_path);
    }
    msg("Converted %s -> %s (%llu bytes)\nAll OK\n", arcname.c_str(),
        sfx_dest.c_str(), (unsigned long long)total_written);
    return 0;
  }

  std::string active_sfx_stub;
  if (create_sfx || (archive_exists && existing_info.is_sfx)) {
    active_sfx_stub = find_sfx_stub(argv[0], sfx_stub_path);
    CHECK(!active_sfx_stub.empty(),
          (s,
           "ERROR: SFX stub '%s' not found; build SFX targets or specify "
           "-sfx=<path>",
           sfx_stub_path.empty() ? "arc.sfx" : sfx_stub_path.c_str()));
  }

  if (g_opt_sync && cmd == 'u')
    cmd = 'a';

  if (cmd == 'c' || cmd == 'C') {
    CHECK(archive_exists, (s, "ERROR: archive %s not found", arcname.c_str()));
    std::set<std::string> to_preserve;
    for (size_t i = 0; i < existing_info.files.size(); i++)
      to_preserve.insert(existing_info.files[i].fullname);
    std::string temp_dir = make_temp_dir();
    CHECK(extract_preserved_files(arcname, temp_dir, existing_info, to_preserve,
                                  password ? password : hp_password),
          (s, "ERROR: failed to extract preserved files for repacking"));
    std::vector<FileRec> combined_files;
    append_preserved_file_recs(existing_info, to_preserve, temp_dir,
                               combined_files);
    if (vol_size == 0 && existing_info.is_multivol) {
      vol_size = existing_info.first_vol_size;
      vol_rest_size = existing_info.rest_vol_size;
    }
    std::string tmp_arc = arcname + ".tmp_update";
    g_cleanup_new_arc = tmp_arc;
    g_cleanup_new_arc_mv = (vol_size > 0);
    std::vector<std::string> out_vols;
    uint64 total_w = 0;
    write_archive(tmp_arc, vol_size, combined_files, solid, method, password,
                  hp_password, algorithm,
                  comment.empty() ? existing_info.comment : comment, out_vols,
                  total_w, active_sfx_stub, solid_block_size, solid_block_files,
                  extra_filters, sort_files, limit_decomp_mem, limit_comp_mem,
                  vol_rest_size, rr_spec);
    replace_archive_files(arcname, tmp_arc, vol_size, !active_sfx_stub.empty());
    g_cleanup_new_arc.clear();
    if (g_opt_keeptime)
      preserve_archive_mtime(arcname, existing_info.orig_mtime,
                             existing_info.orig_atime, vol_size > 0);
    remove_dir_recursive(temp_dir);
    emit_archive_checksums(arcname, out_vols.size(), gen_md5, gen_sha256,
                           checksum_stem);
    msg("%s %s\nAll OK\n",
        cmd == 'c' ? "Updated comment on" : "Modified archive",
        arcname.c_str());
    return 0;
  }

  auto can_reuse_encrypted_blocks_verbatim = [&]() -> bool {
    if (!g_has_data_secret || g_data_secret.empty() ||
        existing_info.block_compressors.empty() ||
        existing_info.block_compressors.size() !=
            existing_info.data_blocks.size())
      return false;
    char resolved[MAX_METHOD_STRLEN];
    for (size_t i = 0; i < existing_info.block_compressors.size(); i++) {
      const std::string &comp = existing_info.block_compressors[i];
      if (comp.empty())
        return false;
      std::string comp_copy = comp;
      if (!compressorIsEncrypted(&comp_copy[0]))
        return false;
      int prc = ApplyPasswordBytesToCompressor(
          (char *)comp.c_str(), g_data_secret.data(), g_data_secret.size(),
          resolved);
      volatile char *vr = (volatile char *)resolved;
      for (size_t k = 0; k < sizeof(resolved); k++)
        vr[k] = 0;
      if (prc < 0)
        return false;
    }
    return true;
  };
  const bool allow_verbatim_copy =
      !g_opt_recompress && !method_specified && !solid_specified &&
      g_opt_mc == 0 && !enc_specified && !g_has_decrypt_secret &&
      filters.empty() && limit_decomp_mem == 0 && limit_comp_mem == 0;
  const bool can_try_enc_verbatim_copy =
      archive_exists && cmd != 'j' && !g_opt_recompress && !method_specified &&
      !solid_specified && g_opt_mc == 0 && !old_password && !has_old_keyfile &&
      !ae_specified && g_has_data_secret && filters.empty() &&
      limit_decomp_mem == 0 && limit_comp_mem == 0;
  auto should_verbatim_copy = [&]() -> bool {
    return allow_verbatim_copy ||
           (can_try_enc_verbatim_copy && can_reuse_encrypted_blocks_verbatim());
  };

  if (cmd == 'j') {
    std::vector<std::string> temp_dirs;
    std::vector<FileRec> combined_files;
    std::vector<VerbatimBlockSource> verbatim_blocks;
    std::map<std::string, size_t> file_index;

    struct JoinArc {
      std::string path;
      ExistingArchiveInfo info;
      const std::string *sec;
    };
    std::vector<JoinArc> join_arcs;
    if (archive_exists) {
      JoinArc ja;
      ja.path = arcname;
      ja.info = existing_info;
      ja.sec = dest_inspect_sec;
      join_arcs.push_back(ja);
    }
    const std::string *src_sec =
        g_has_decrypt_secret ? &g_decrypt_secret
                             : (g_has_data_secret ? &g_data_secret : NULL);
    for (size_t i = 0; i < inputs.size(); i++) {
      std::string src = ensure_arc_ext(inputs[i].c_str(), noarcext, false, false);
      JoinArc ja;
      ja.path = src;
      ja.sec = src_sec;
      if (!inspect_archive(src, password ? password : hp_password, ja.info,
                           src_sec)) {
        err_msg("ERROR: cannot open source archive '%s'\n", src.c_str());
        return FREEARC_EXIT_ERROR;
      }
      join_arcs.push_back(ja);
    }

    size_t total_join_files = 0;
    if (allow_verbatim_copy) {
      std::map<std::string, size_t> winner_arc;
      for (size_t ai = 0; ai < join_arcs.size(); ai++) {
        for (size_t fi = 0; fi < join_arcs[ai].info.files.size(); fi++)
          winner_arc[join_arcs[ai].info.files[fi].fullname] = ai;
      }
      total_join_files = winner_arc.size();
      for (size_t ai = 0; ai < join_arcs.size(); ai++) {
        std::set<std::string> keep;
        for (size_t fi = 0; fi < join_arcs[ai].info.files.size(); fi++) {
          const std::string &fn = join_arcs[ai].info.files[fi].fullname;
          if (winner_arc[fn] == ai)
            keep.insert(fn);
        }
        std::set<std::string> partial;
        partition_preserved_blocks(join_arcs[ai].path, join_arcs[ai].info, keep,
                                   verbatim_blocks, partial);
        if (!partial.empty()) {
          std::string tdir = make_temp_dir();
          temp_dirs.push_back(tdir);
          if (!extract_preserved_files(join_arcs[ai].path, tdir,
                                       join_arcs[ai].info, partial,
                                       password ? password : hp_password,
                                       join_arcs[ai].sec)) {
            for (size_t td = 0; td < temp_dirs.size(); td++)
              remove_dir_recursive(temp_dirs[td]);
            err_msg("ERROR: failed to extract source archive '%s'\n",
                    join_arcs[ai].path.c_str());
            return FREEARC_EXIT_ERROR;
          }
          std::vector<FileRec> recs;
          append_preserved_file_recs(join_arcs[ai].info, partial, tdir, recs);
          for (size_t i = 0; i < recs.size(); i++)
            combined_files.push_back(recs[i]);
        }
      }
    } else {
      for (size_t ai = 0; ai < join_arcs.size(); ai++) {
        std::set<std::string> need;
        for (size_t i = 0; i < join_arcs[ai].info.files.size(); i++)
          need.insert(join_arcs[ai].info.files[i].fullname);
        std::string tdir = make_temp_dir();
        temp_dirs.push_back(tdir);
        if (!extract_preserved_files(join_arcs[ai].path, tdir,
                                     join_arcs[ai].info, need,
                                     password ? password : hp_password,
                                     join_arcs[ai].sec)) {
          for (size_t td = 0; td < temp_dirs.size(); td++)
            remove_dir_recursive(temp_dirs[td]);
          err_msg("ERROR: failed to extract source archive '%s'\n",
                  join_arcs[ai].path.c_str());
          return FREEARC_EXIT_ERROR;
        }
        std::vector<FileRec> recs;
        append_preserved_file_recs(join_arcs[ai].info, need, tdir, recs);
        for (size_t i = 0; i < recs.size(); i++) {
          std::string st = join_stored(recs[i].dir, recs[i].name.c_str());
          std::map<std::string, size_t>::iterator it = file_index.find(st);
          if (it != file_index.end())
            combined_files[it->second] = recs[i];
          else {
            file_index[st] = combined_files.size();
            combined_files.push_back(recs[i]);
          }
        }
      }
      total_join_files = combined_files.size();
    }
    CHECK(total_join_files > 0,
          (s, "ERROR: no files found in joined archives"));
    if (archive_exists && vol_size == 0 && existing_info.is_multivol) {
      vol_size = existing_info.first_vol_size;
      vol_rest_size = existing_info.rest_vol_size;
    }
    if (!archive_exists && !explicit_codec_method && filters.empty()) {
      for (size_t ai = 0; ai < join_arcs.size(); ai++) {
        std::string preserved_m = pick_preserved_archive_method(join_arcs[ai].info);
        if (!preserved_m.empty()) {
          if (g_opt_dict_size > 0 || g_opt_mc > 0)
            preserved_m = apply_mc_and_dict_to_chain(preserved_m, "");
          if (limit_decomp_mem > 0 || limit_comp_mem > 0)
            preserved_m =
                apply_mem_limits(preserved_m, limit_decomp_mem, limit_comp_mem);
          method_str = preserved_m;
          method = method_str.c_str();
          break;
        }
      }
    }
    std::string out_path = archive_exists ? (arcname + ".tmp_join") : arcname;
    g_cleanup_new_arc = out_path;
    g_cleanup_new_arc_mv = (vol_size > 0);
    std::vector<std::string> out_vols;
    uint64 total_w = 0;
    write_archive(out_path, vol_size, combined_files, solid, method, password,
                  hp_password, algorithm,
                  comment.empty() ? existing_info.comment : comment, out_vols,
                  total_w, active_sfx_stub, solid_block_size, solid_block_files,
                  extra_filters, sort_files, limit_decomp_mem, limit_comp_mem,
                  vol_rest_size, rr_spec,
                  verbatim_blocks.empty() ? NULL : &verbatim_blocks);
    if (archive_exists) {
      replace_archive_files(arcname, out_path, vol_size,
                            !active_sfx_stub.empty());
      if (g_opt_keeptime)
        preserve_archive_mtime(arcname, existing_info.orig_mtime,
                               existing_info.orig_atime, vol_size > 0);
    }
    g_cleanup_new_arc.clear();
    emit_archive_checksums(arcname, out_vols.size(), gen_md5, gen_sha256,
                           checksum_stem);
    emit_fpm_after_write(cmd, arcname, combined_files, out_vols, total_w, solid,
                         method, (password != NULL || hp_password != NULL ||
                                  has_keyfile),
                         !active_sfx_stub.empty(), checksum_stem, fpm_start_ms,
                         verbatim_blocks.empty() ? NULL : &verbatim_blocks);
    for (size_t td = 0; td < temp_dirs.size(); td++)
      remove_dir_recursive(temp_dirs[td]);
    msg("Joined %d archive(s) -> %s (%d files)\nAll OK\n",
        (int)inputs.size(), arcname.c_str(), (int)total_join_files);
    return 0;
  }

  if (cmd == 'd') {
    CHECK(archive_exists, (s, "ERROR: archive %s not found", arcname.c_str()));
    std::set<std::string> to_delete;
    std::set<std::string> to_preserve;
    for (size_t i = 0; i < existing_info.files.size(); i++) {
      const ExistingFile &ef = existing_info.files[i];
      bool match = false;
      const char *base = strrchr(ef.fullname.c_str(), '/');
      base = base ? base + 1 : ef.fullname.c_str();
      for (size_t p = 0; p < inputs.size(); p++) {
        if (glob_match(inputs[p].c_str(), ef.fullname.c_str()) ||
            glob_match(inputs[p].c_str(), base)) {
          match = true;
          break;
        }
      }
      if (match && excluded(ef.fullname, excludes)) {
        match = false;
      }
      if (match) {
        to_delete.insert(ef.fullname);
        msg("Deleting %s\n", ef.fullname.c_str());
      } else {
        to_preserve.insert(ef.fullname);
      }
    }
    if (to_delete.empty()) {
#ifdef FREEARC_ENABLE_FPM
      g_fpm_armed = false;
#endif
      msg("No matching files found to delete.\nAll OK\n");
      return 0;
    }
    if (to_preserve.empty()) {
#ifdef FREEARC_ENABLE_FPM
      g_fpm_armed = false;
#endif
      unlink(arcname.c_str());
      for (int i = 1; i <= MAX_VOL_SCAN; i++) {
        char vbuf[MY_FILENAME_MAX * 4];
        snprintf(vbuf, sizeof(vbuf), "%s.%03d", arcname.c_str(), i);
        if (unlink(vbuf) != 0)
          break;
      }
      msg("All files deleted from archive.\nAll OK\n");
      return 0;
    }
    std::vector<VerbatimBlockSource> verbatim_blocks;
    std::set<std::string> partial_preserve;
    if (should_verbatim_copy())
      partition_preserved_blocks(arcname, existing_info, to_preserve,
                                 verbatim_blocks, partial_preserve);
    else
      partial_preserve = to_preserve;

    std::string temp_dir;
    std::vector<FileRec> new_files;
    if (!partial_preserve.empty()) {
      temp_dir = make_temp_dir();
      CHECK(extract_preserved_files(arcname, temp_dir, existing_info,
                                    partial_preserve,
                                    password ? password : hp_password),
            (s, "ERROR: failed to extract preserved files for repacking"));
      append_preserved_file_recs(existing_info, partial_preserve, temp_dir,
                                 new_files);
    }

    if (vol_size == 0 && existing_info.is_multivol) {
      vol_size = existing_info.first_vol_size;
      vol_rest_size = existing_info.rest_vol_size;
    }
    std::string tmp_arc = arcname + ".tmp_update";
    g_cleanup_new_arc = tmp_arc;
    g_cleanup_new_arc_mv = (vol_size > 0);
    std::vector<std::string> out_vols;
    uint64 total_w = 0;
    write_archive(tmp_arc, vol_size, new_files, solid, method, password,
                  hp_password, algorithm,
                  comment.empty() ? existing_info.comment : comment, out_vols,
                  total_w, active_sfx_stub, solid_block_size, solid_block_files,
                  extra_filters, true, limit_decomp_mem, limit_comp_mem,
                  vol_rest_size, rr_spec,
                  verbatim_blocks.empty() ? NULL : &verbatim_blocks);
    replace_archive_files(arcname, tmp_arc, vol_size, !active_sfx_stub.empty());
    g_cleanup_new_arc.clear();
    if (g_opt_keeptime)
      preserve_archive_mtime(arcname, existing_info.orig_mtime,
                             existing_info.orig_atime, vol_size > 0);
    if (vol_size > 0 && out_vols.size() > 1) {
      msg("Created %d volumes (%llu bytes total)\n", (int)out_vols.size(),
          (unsigned long long)total_w);
    }
    emit_archive_checksums(arcname, out_vols.size(), gen_md5, gen_sha256,
                           checksum_stem);
    emit_fpm_after_write(cmd, arcname, new_files, out_vols, total_w, solid,
                         method, (password != NULL || hp_password != NULL ||
                                  has_keyfile),
                         !active_sfx_stub.empty(), checksum_stem, fpm_start_ms,
                         verbatim_blocks.empty() ? NULL : &verbatim_blocks);
    if (!temp_dir.empty())
      remove_dir_recursive(temp_dir);
    msg("Deleted %d file(s)\nAll OK\n", (int)to_delete.size());
    return 0;
  }

  if (cmd == 'f') {
    CHECK(archive_exists, (s, "ERROR: archive %s not found", arcname.c_str()));
    struct stat arc_st;
    const struct stat *skip_arc = NULL;
    std::string check_arc = (vol_size > 0) ? (arcname + ".001") : arcname;
    if (lstat(check_arc.c_str(), &arc_st) == 0 && S_ISREG(arc_st.st_mode))
      skip_arc = &arc_st;

    std::vector<FileRec> disk_files;
    std::set<std::string> seen;
    collect_inputs(disk_files, seen, inputs, diskpath, skip_arc, recurse, ep,
                   excludes, includes, arcprefix, check_arc.c_str(),
                   include_dirs);
    std::vector<std::string> container_temp_dirs;
    bool containers_converted = false;
    {
      int crc = run_fpm_containers(
          cmd, arcname, disk_files, seen, skip_arc, excludes, includes, arcprefix,
          check_arc.c_str(), include_dirs, checksum_stem, fpm_start_ms,
          container_temp_dirs, containers_converted);
      if (crc == FPM_ACTION_ABORT || crc < 0)
        return FREEARC_EXIT_ERROR;
    }
    {
      int prc = run_fpm_pre_add(
          cmd, arcname, disk_files, solid, method,
          (password != NULL || hp_password != NULL || has_keyfile),
          !active_sfx_stub.empty(), checksum_stem, fpm_start_ms);
      if (prc == FPM_ACTION_STOP) {
        for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
          fpm_release_temp_dir(container_temp_dirs[cti]);
        return 0;
      }
      if (prc == FPM_ACTION_ABORT || prc < 0) {
        for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
          fpm_release_temp_dir(container_temp_dirs[cti]);
        return FREEARC_EXIT_ERROR;
      }
    }
    std::map<std::string, ExistingFile> arc_map;
    for (size_t i = 0; i < existing_info.files.size(); i++) {
      arc_map[existing_info.files[i].fullname] = existing_info.files[i];
    }
    std::set<std::string> to_update_from_disk;
    for (size_t i = 0; i < disk_files.size(); i++) {
      std::string st =
          join_stored(disk_files[i].dir, disk_files[i].name.c_str());
      if (arc_map.find(st) != arc_map.end()) {
        const ExistingFile &ef = arc_map[st];
        bool needs_freshen = false;
        if (disk_files[i].mtime > ef.mtime || disk_files[i].size != ef.size)
          needs_freshen = true;
        else if ((disk_files[i].mode & 07777) != (ef.mode & 07777))
          needs_freshen = true;
        else if (disk_files[i].is_symlink != ef.is_symlink)
          needs_freshen = true;
        else if (disk_files[i].is_symlink &&
                 disk_files[i].symlink_target != ef.symlink_target)
          needs_freshen = true;

        if (needs_freshen) {
          to_update_from_disk.insert(st);
        }
      }
    }
    if (to_update_from_disk.empty() && !g_opt_recompress) {
      for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
        fpm_release_temp_dir(container_temp_dirs[cti]);
#ifdef FREEARC_ENABLE_FPM
      g_fpm_armed = false;
      fpm_host_unload_all();
#endif
      emit_archive_checksums(arcname, 0, gen_md5, gen_sha256, checksum_stem);
      msg("Archive is up to date, nothing to freshen.\nAll OK\n");
      return 0;
    }
    std::set<std::string> to_preserve;
    for (size_t i = 0; i < existing_info.files.size(); i++) {
      const ExistingFile &ef = existing_info.files[i];
      if (to_update_from_disk.find(ef.fullname) == to_update_from_disk.end()) {
        to_preserve.insert(ef.fullname);
      }
    }
    std::vector<VerbatimBlockSource> verbatim_blocks;
    std::set<std::string> partial_preserve;
    if (should_verbatim_copy())
      partition_preserved_blocks(arcname, existing_info, to_preserve,
                                 verbatim_blocks, partial_preserve);
    else
      partial_preserve = to_preserve;

    std::string temp_dir;
    std::vector<FileRec> combined_files;
    if (!partial_preserve.empty()) {
      temp_dir = make_temp_dir();
      CHECK(extract_preserved_files(arcname, temp_dir, existing_info,
                                    partial_preserve,
                                    password ? password : hp_password),
            (s, "ERROR: failed to extract preserved files for repacking"));
      append_preserved_file_recs(existing_info, partial_preserve, temp_dir,
                                 combined_files);
    }
    for (size_t i = 0; i < disk_files.size(); i++) {
      std::string st =
          join_stored(disk_files[i].dir, disk_files[i].name.c_str());
      if (to_update_from_disk.count(st)) {
        combined_files.push_back(disk_files[i]);
      }
    }
    if (vol_size == 0 && existing_info.is_multivol) {
      vol_size = existing_info.first_vol_size;
      vol_rest_size = existing_info.rest_vol_size;
    }
    std::string tmp_arc = arcname + ".tmp_update";
    g_cleanup_new_arc = tmp_arc;
    g_cleanup_new_arc_mv = (vol_size > 0);
    std::vector<std::string> out_vols;
    uint64 total_w = 0;
    write_archive(tmp_arc, vol_size, combined_files, solid, method, password,
                  hp_password, algorithm,
                  comment.empty() ? existing_info.comment : comment, out_vols,
                  total_w, active_sfx_stub, solid_block_size, solid_block_files,
                  extra_filters, true, limit_decomp_mem, limit_comp_mem,
                  vol_rest_size, rr_spec,
                  verbatim_blocks.empty() ? NULL : &verbatim_blocks);
    replace_archive_files(arcname, tmp_arc, vol_size, !active_sfx_stub.empty());
    g_cleanup_new_arc.clear();
    if (g_opt_keeptime)
      preserve_archive_mtime(arcname, existing_info.orig_mtime,
                             existing_info.orig_atime, vol_size > 0);
    if (vol_size > 0 && out_vols.size() > 1) {
      msg("Created %d volumes (%llu bytes total)\n", (int)out_vols.size(),
          (unsigned long long)total_w);
    }
    emit_archive_checksums(arcname, out_vols.size(), gen_md5, gen_sha256,
                           checksum_stem);
    emit_fpm_after_write(cmd, arcname, combined_files, out_vols, total_w, solid,
                         method, (password != NULL || hp_password != NULL ||
                                  has_keyfile),
                         !active_sfx_stub.empty(), checksum_stem, fpm_start_ms,
                         verbatim_blocks.empty() ? NULL : &verbatim_blocks);
    for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
      fpm_release_temp_dir(container_temp_dirs[cti]);
    if (!temp_dir.empty())
      remove_dir_recursive(temp_dir);
    msg("Freshened %d file(s)\nAll OK\n", (int)to_update_from_disk.size());
    return 0;
  }

  if (cmd == 'u' && archive_exists) {
    struct stat arc_st;
    const struct stat *skip_arc = NULL;
    std::string check_arc = (vol_size > 0) ? (arcname + ".001") : arcname;
    if (lstat(check_arc.c_str(), &arc_st) == 0 && S_ISREG(arc_st.st_mode))
      skip_arc = &arc_st;

    std::vector<FileRec> disk_files;
    std::set<std::string> seen;
    collect_inputs(disk_files, seen, inputs, diskpath, skip_arc, recurse, ep,
                   excludes, includes, arcprefix, check_arc.c_str(),
                   include_dirs);
    std::vector<std::string> container_temp_dirs;
    bool containers_converted = false;
    {
      int crc = run_fpm_containers(
          cmd, arcname, disk_files, seen, skip_arc, excludes, includes, arcprefix,
          check_arc.c_str(), include_dirs, checksum_stem, fpm_start_ms,
          container_temp_dirs, containers_converted);
      if (crc == FPM_ACTION_ABORT || crc < 0)
        return FREEARC_EXIT_ERROR;
    }
    {
      int prc = run_fpm_pre_add(
          cmd, arcname, disk_files, solid, method,
          (password != NULL || hp_password != NULL || has_keyfile),
          !active_sfx_stub.empty(), checksum_stem, fpm_start_ms);
      if (prc == FPM_ACTION_STOP) {
        for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
          fpm_release_temp_dir(container_temp_dirs[cti]);
        return 0;
      }
      if (prc == FPM_ACTION_ABORT || prc < 0) {
        for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
          fpm_release_temp_dir(container_temp_dirs[cti]);
        return FREEARC_EXIT_ERROR;
      }
    }
    std::map<std::string, ExistingFile> arc_map;
    for (size_t i = 0; i < existing_info.files.size(); i++) {
      arc_map[existing_info.files[i].fullname] = existing_info.files[i];
    }
    std::set<std::string> to_update_from_disk;
    int added_count = 0, updated_count = 0;
    for (size_t i = 0; i < disk_files.size(); i++) {
      std::string st =
          join_stored(disk_files[i].dir, disk_files[i].name.c_str());
      if (arc_map.find(st) != arc_map.end()) {
        const ExistingFile &ef = arc_map[st];
        bool needs_update = false;
        if (disk_files[i].mtime > ef.mtime || disk_files[i].size != ef.size)
          needs_update = true;
        else if ((disk_files[i].mode & 07777) != (ef.mode & 07777))
          needs_update = true;
        else if (disk_files[i].is_symlink != ef.is_symlink)
          needs_update = true;
        else if (disk_files[i].is_symlink &&
                 disk_files[i].symlink_target != ef.symlink_target)
          needs_update = true;

        if (needs_update) {
          to_update_from_disk.insert(st);
          updated_count++;
        }
      } else {
        to_update_from_disk.insert(st);
        added_count++;
      }
    }
    if (to_update_from_disk.empty() && !g_opt_recompress) {
      for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
        fpm_release_temp_dir(container_temp_dirs[cti]);
#ifdef FREEARC_ENABLE_FPM
      g_fpm_armed = false;
      fpm_host_unload_all();
#endif
      emit_archive_checksums(arcname, 0, gen_md5, gen_sha256, checksum_stem);
      msg("Archive is up to date, nothing to update.\nAll OK\n");
      return 0;
    }
    std::set<std::string> to_preserve;
    for (size_t i = 0; i < existing_info.files.size(); i++) {
      const ExistingFile &ef = existing_info.files[i];
      if (to_update_from_disk.find(ef.fullname) == to_update_from_disk.end()) {
        to_preserve.insert(ef.fullname);
      }
    }
    std::vector<VerbatimBlockSource> verbatim_blocks;
    std::set<std::string> partial_preserve;
    if (should_verbatim_copy())
      partition_preserved_blocks(arcname, existing_info, to_preserve,
                                 verbatim_blocks, partial_preserve);
    else
      partial_preserve = to_preserve;

    std::string temp_dir;
    std::vector<FileRec> combined_files;
    if (!partial_preserve.empty()) {
      temp_dir = make_temp_dir();
      CHECK(extract_preserved_files(arcname, temp_dir, existing_info,
                                    partial_preserve,
                                    password ? password : hp_password),
            (s, "ERROR: failed to extract preserved files for repacking"));
      append_preserved_file_recs(existing_info, partial_preserve, temp_dir,
                                 combined_files);
    }
    for (size_t i = 0; i < disk_files.size(); i++) {
      std::string st =
          join_stored(disk_files[i].dir, disk_files[i].name.c_str());
      if (to_update_from_disk.count(st)) {
        combined_files.push_back(disk_files[i]);
      }
    }
    if (vol_size == 0 && existing_info.is_multivol) {
      vol_size = existing_info.first_vol_size;
      vol_rest_size = existing_info.rest_vol_size;
    }
    std::string tmp_arc = arcname + ".tmp_update";
    g_cleanup_new_arc = tmp_arc;
    g_cleanup_new_arc_mv = (vol_size > 0);
    std::vector<std::string> out_vols;
    uint64 total_w = 0;
    write_archive(tmp_arc, vol_size, combined_files, solid, method, password,
                  hp_password, algorithm,
                  comment.empty() ? existing_info.comment : comment, out_vols,
                  total_w, active_sfx_stub, solid_block_size, solid_block_files,
                  extra_filters, true, limit_decomp_mem, limit_comp_mem,
                  vol_rest_size, rr_spec,
                  verbatim_blocks.empty() ? NULL : &verbatim_blocks);
    replace_archive_files(arcname, tmp_arc, vol_size, !active_sfx_stub.empty());
    g_cleanup_new_arc.clear();
    if (g_opt_keeptime)
      preserve_archive_mtime(arcname, existing_info.orig_mtime,
                             existing_info.orig_atime, vol_size > 0);
    if (vol_size > 0 && out_vols.size() > 1) {
      msg("Created %d volumes (%llu bytes total)\n", (int)out_vols.size(),
          (unsigned long long)total_w);
    }
    emit_archive_checksums(arcname, out_vols.size(), gen_md5, gen_sha256,
                           checksum_stem);
    emit_fpm_after_write(cmd, arcname, combined_files, out_vols, total_w, solid,
                         method, (password != NULL || hp_password != NULL ||
                                  has_keyfile),
                         !active_sfx_stub.empty(), checksum_stem, fpm_start_ms,
                         verbatim_blocks.empty() ? NULL : &verbatim_blocks);
    for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
      fpm_release_temp_dir(container_temp_dirs[cti]);
    if (!temp_dir.empty())
      remove_dir_recursive(temp_dir);
    msg("Updated %d file(s), added %d new file(s)\nAll OK\n", updated_count,
        added_count);
    return 0;
  }

  if ((cmd == 'a' || cmd == 'm' || cmd == 'M') && archive_exists) {
    struct stat arc_st;
    const struct stat *skip_arc = NULL;
    std::string check_arc = (vol_size > 0) ? (arcname + ".001") : arcname;
    if (lstat(check_arc.c_str(), &arc_st) == 0 && S_ISREG(arc_st.st_mode))
      skip_arc = &arc_st;

    std::vector<FileRec> disk_files;
    std::set<std::string> seen;
    collect_inputs(disk_files, seen, inputs, diskpath, skip_arc, recurse, ep,
                   excludes, includes, arcprefix, check_arc.c_str(),
                   include_dirs);
    std::vector<std::string> container_temp_dirs;
    bool containers_converted = false;
    {
      int crc = run_fpm_containers(
          cmd, arcname, disk_files, seen, skip_arc, excludes, includes, arcprefix,
          check_arc.c_str(), include_dirs, checksum_stem, fpm_start_ms,
          container_temp_dirs, containers_converted);
      if (crc == FPM_ACTION_ABORT || crc < 0)
        return FREEARC_EXIT_ERROR;
    }
    {
      int prc = run_fpm_pre_add(
          cmd, arcname, disk_files, solid, method,
          (password != NULL || hp_password != NULL || has_keyfile),
          !active_sfx_stub.empty(), checksum_stem, fpm_start_ms);
      if (prc == FPM_ACTION_STOP) {
        for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
          fpm_release_temp_dir(container_temp_dirs[cti]);
        return 0;
      }
      if (prc == FPM_ACTION_ABORT || prc < 0) {
        for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
          fpm_release_temp_dir(container_temp_dirs[cti]);
        return FREEARC_EXIT_ERROR;
      }
    }
    std::set<std::string> disk_set;
    for (size_t i = 0; i < disk_files.size(); i++) {
      disk_set.insert(
          join_stored(disk_files[i].dir, disk_files[i].name.c_str()));
    }
    std::set<std::string> to_preserve;
    if (!g_opt_sync) {
      for (size_t i = 0; i < existing_info.files.size(); i++) {
        if (disk_set.find(existing_info.files[i].fullname) == disk_set.end()) {
          to_preserve.insert(existing_info.files[i].fullname);
        }
      }
    } else {
      // With --sync, preserve archived members that still exist on disk under the
      // supplied inputs (even if excluded by -x/-i/-sl/-sm) or lie outside a partial
      // input directory spec.
      bool save_sm = g_has_size_more, save_sl = g_has_size_less;
      g_has_size_more = false;
      g_has_size_less = false;
      std::vector<FileRec> all_disk;
      std::set<std::string> all_seen;
      std::vector<std::string> no_exc, no_inc;
      collect_inputs(all_disk, all_seen, inputs, diskpath, skip_arc, recurse, ep,
                     no_exc, no_inc, arcprefix, check_arc.c_str(),
                     include_dirs);
      g_has_size_more = save_sm;
      g_has_size_less = save_sl;
      std::set<std::string> all_disk_set;
      for (size_t i = 0; i < all_disk.size(); i++) {
        all_disk_set.insert(
            join_stored(all_disk[i].dir, all_disk[i].name.c_str()));
      }
      std::vector<std::string> sync_prefixes;
      bool sync_all_roots = (ep != 0 || inputs.empty());
      if (!sync_all_roots) {
        for (size_t ii = 0; ii < inputs.size(); ii++) {
          std::string inp = inputs[ii];
          while (inp.size() > 1 && (inp.back() == '/' || inp.back() == '\\'))
            inp.pop_back();
          if (inp == "." || inp == "*" || inp == "./*") {
            sync_all_roots = true;
            break;
          }
          for (size_t k = 0; k < inp.size(); k++)
            if (inp[k] == '\\') inp[k] = '/';
          while (inp.size() >= 2 && inp[0] == '.' && inp[1] == '/')
            inp.erase(0, 2);
          if (!arcprefix.empty()) {
            std::string ap = arcprefix;
            for (size_t k = 0; k < ap.size(); k++)
              if (ap[k] == '\\') ap[k] = '/';
            while (!ap.empty() && ap.back() == '/') ap.pop_back();
            if (!ap.empty()) inp = ap + "/" + inp;
          }
          if (!inp.empty())
            sync_prefixes.push_back(inp);
        }
      }
      for (size_t i = 0; i < existing_info.files.size(); i++) {
        const std::string &fn = existing_info.files[i].fullname;
        if (disk_set.find(fn) != disk_set.end())
          continue;
        if (all_disk_set.count(fn) || all_seen.count(fn)) {
          to_preserve.insert(fn);
          continue;
        }
        if (!sync_all_roots) {
          bool in_scope = false;
          for (size_t pi = 0; pi < sync_prefixes.size(); pi++) {
            const std::string &pfx = sync_prefixes[pi];
            if (fn == pfx ||
                (fn.size() > pfx.size() && fn.compare(0, pfx.size(), pfx) == 0 &&
                 fn[pfx.size()] == '/')) {
              in_scope = true;
              break;
            }
          }
          if (!in_scope)
            to_preserve.insert(fn);
        }
      }
    }
    std::vector<VerbatimBlockSource> verbatim_blocks;
    std::set<std::string> partial_preserve;
    if (should_verbatim_copy())
      partition_preserved_blocks(arcname, existing_info, to_preserve,
                                 verbatim_blocks, partial_preserve);
    else
      partial_preserve = to_preserve;

    std::string temp_dir;
    std::vector<FileRec> combined_files;
    if (!partial_preserve.empty()) {
      temp_dir = make_temp_dir();
      CHECK(extract_preserved_files(arcname, temp_dir, existing_info,
                                    partial_preserve,
                                    password ? password : hp_password),
            (s, "ERROR: failed to extract preserved files for repacking"));
      append_preserved_file_recs(existing_info, partial_preserve, temp_dir,
                                 combined_files);
    }
    for (size_t i = 0; i < disk_files.size(); i++) {
      combined_files.push_back(disk_files[i]);
    }
    if (vol_size == 0 && existing_info.is_multivol) {
      vol_size = existing_info.first_vol_size;
      vol_rest_size = existing_info.rest_vol_size;
    }
    std::string tmp_arc = arcname + ".tmp_update";
    g_cleanup_new_arc = tmp_arc;
    g_cleanup_new_arc_mv = (vol_size > 0);
    std::vector<std::string> out_vols;
    uint64 total_w = 0;
    write_archive(tmp_arc, vol_size, combined_files, solid, method, password,
                  hp_password, algorithm,
                  comment.empty() ? existing_info.comment : comment, out_vols,
                  total_w, active_sfx_stub, solid_block_size, solid_block_files,
                  extra_filters, true, limit_decomp_mem, limit_comp_mem,
                  vol_rest_size, rr_spec,
                  verbatim_blocks.empty() ? NULL : &verbatim_blocks);
    replace_archive_files(arcname, tmp_arc, vol_size, !active_sfx_stub.empty());
    g_cleanup_new_arc.clear();
    if (g_opt_keeptime)
      preserve_archive_mtime(arcname, existing_info.orig_mtime,
                             existing_info.orig_atime, vol_size > 0);
    if (vol_size > 0 && out_vols.size() > 1) {
      msg("Created %d volumes (%llu bytes total)\n", (int)out_vols.size(),
          (unsigned long long)total_w);
    }
    emit_fpm_after_write(cmd, arcname, combined_files, out_vols, total_w, solid,
                         method, (password != NULL || hp_password != NULL ||
                                  has_keyfile),
                         !active_sfx_stub.empty(), checksum_stem, fpm_start_ms,
                         verbatim_blocks.empty() ? NULL : &verbatim_blocks);
    if (!temp_dir.empty())
      remove_dir_recursive(temp_dir);
    for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
      fpm_release_temp_dir(container_temp_dirs[cti]);
    if (cmd == 'm' || cmd == 'M') {
      if (containers_converted) {
        msg("WARNING: container conversion active; original source archives were not deleted.\n");
      } else {
        int moved = 0;
        for (size_t i = 0; i < disk_files.size(); i++) {
          if (!disk_files[i].isdir) {
            if (unlink(disk_files[i].path.c_str()) == 0)
              moved++;
          }
        }
        if (cmd == 'm') {
          for (int i = (int)disk_files.size() - 1; i >= 0; i--) {
            if (disk_files[i].isdir)
              rmdir(disk_files[i].path.c_str());
          }
        }
        msg("Moved %d file(s) into archive.\n", moved);
      }
    }
    emit_archive_checksums(arcname, out_vols.size(), gen_md5, gen_sha256,
                           checksum_stem);
    msg("All OK\n");
    return 0;
  }

  // Creating new archive
  struct stat arc_st;
  const struct stat *skip_arc = NULL;
  std::string check_arc = (vol_size > 0) ? (arcname + ".001") : arcname;
  if (lstat(check_arc.c_str(), &arc_st) == 0 && S_ISREG(arc_st.st_mode))
    skip_arc = &arc_st;

  std::vector<FileRec> files;
  std::set<std::string> seen;
  collect_inputs(files, seen, inputs, diskpath, skip_arc, recurse, ep, excludes,
                 includes, arcprefix, check_arc.c_str(), include_dirs);
  CHECK(!files.empty(), (s, "ERROR: no files to archive"));

  std::vector<std::string> container_temp_dirs;
  bool containers_converted = false;
  {
    int crc = run_fpm_containers(
        cmd, arcname, files, seen, skip_arc, excludes, includes, arcprefix,
        check_arc.c_str(), include_dirs, checksum_stem, fpm_start_ms,
        container_temp_dirs, containers_converted);
    if (crc == FPM_ACTION_ABORT || crc < 0)
      return FREEARC_EXIT_ERROR;
    CHECK(!files.empty(),
          (s, "ERROR: no files left to archive after FPM container conversion"));
  }

  {
    int prc = run_fpm_pre_add(
        cmd, arcname, files, solid, method,
        (password != NULL || hp_password != NULL || has_keyfile),
        !active_sfx_stub.empty(), checksum_stem, fpm_start_ms);
    if (prc == FPM_ACTION_STOP) {
      for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
        fpm_release_temp_dir(container_temp_dirs[cti]);
      return 0;
    }
    if (prc == FPM_ACTION_ABORT || prc < 0) {
      for (size_t cti = 0; cti < container_temp_dirs.size(); cti++)
        fpm_release_temp_dir(container_temp_dirs[cti]);
      return FREEARC_EXIT_ERROR;
    }
    CHECK(!files.empty(), (s, "ERROR: no files left to archive after FPM pre-add filter"));
  }

  std::vector<std::string> out_vols;
  uint64 total_w = 0;
  g_cleanup_new_arc = arcname;
  g_cleanup_new_arc_mv = (vol_size > 0);
  write_archive(arcname, vol_size, files, solid, method, password, hp_password,
                algorithm, comment, out_vols, total_w, active_sfx_stub,
                solid_block_size, solid_block_files, extra_filters, sort_files,
                limit_decomp_mem, limit_comp_mem, vol_rest_size, rr_spec);
  g_cleanup_new_arc.clear();
  if (!active_sfx_stub.empty()) {
    chmod(arcname.c_str(), 0755);
    msg("Created SFX archive %s (%llu bytes)\n", arcname.c_str(),
        (unsigned long long)total_w);
  }

  if (vol_size > 0 && out_vols.size() > 1) {
    msg("Created %d volumes (%llu bytes total)\n", (int)out_vols.size(),
        (unsigned long long)total_w);
  }
  emit_fpm_after_write(cmd, arcname, files, out_vols, total_w, solid, method,
                       (password != NULL || hp_password != NULL || has_keyfile),
                       !active_sfx_stub.empty(), checksum_stem, fpm_start_ms);
  if (cmd == 'm' || cmd == 'M') {
    if (containers_converted) {
      msg("WARNING: container conversion active; original source archives were not deleted.\n");
    } else {
      int moved = 0;
      for (size_t i = 0; i < files.size(); i++) {
        if (!files[i].isdir) {
          if (unlink(files[i].path.c_str()) == 0)
            moved++;
        }
      }
      if (cmd == 'm') {
        for (int i = (int)files.size() - 1; i >= 0; i--) {
          if (files[i].isdir)
            rmdir(files[i].path.c_str());
        }
      }
      msg("Moved %d file(s) into archive.\n", moved);
    }
  }
  for (size_t i = 0; i < container_temp_dirs.size(); i++)
    fpm_release_temp_dir(container_temp_dirs[i]);
  container_temp_dirs.clear();
  emit_archive_checksums(arcname, out_vols.size(), gen_md5, gen_sha256,
                         checksum_stem);
  msg("All OK\n");
  return 0;
}
