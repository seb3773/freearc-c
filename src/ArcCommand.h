#pragma once
#include <limits.h>
#include <string>
#include <unistd.h>
#include <vector>
#ifndef FREEARC_SFX_MINI
#include "Checksum.h"
#endif
#if !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
extern "C" void SetClsExplicitDir(const char *dir);
#endif

// SFX module is just unarc.cpp compiled with FREEARC_SFX defined
#ifdef FREEARC_SFX
#ifdef FREEARC_GUI
#define NAME "GUI SFX"
#elif defined(FREEARC_INSTALLER)
#define NAME "Installer SFX"
#elif defined(FREEARC_SFX_MINI)
#define NAME "Mini SFX"
#else
#define NAME "SFX"
#endif
#else
#define NAME "unpacker"
#endif

#define HEADER1 "FreeArc-c "
#define HEADER2 FREEARC_C_BANNER

/******************************************************************************
** Callbacks ��� ����������� ������� ******************************************
******************************************************************************/
class COMMAND;

typedef FILENAME MYFILENAME;

class BASEUI {
public:
  virtual ~BASEUI() {}
  virtual void DisplayHeader(char *header) {}
  virtual bool AllowProcessing(char cmd, int silent, MYFILENAME arcname,
                               char *comment, int cmtsize, FILENAME outdir) {
    return TRUE;
  }
  virtual FILENAME GetOutDir() { return ""; }
  virtual void BeginProgress(uint64 totalBytes) {}
  virtual bool ProgressRead(uint64 readBytes) { return TRUE; }
  virtual bool ProgressWrite(uint64 writtenBytes) { return TRUE; }
  virtual bool ProgressFile(bool isdir, const char *operation,
                            MYFILENAME filename, uint64 filesize) {
    return TRUE;
  }
  virtual void EndProgress(COMMAND *) {}
  virtual char AskOverwrite(MYFILENAME filename, uint64 size, time_t modified) {
    return 'n';
  }
#if defined(FREEARC_LIBRARY) || defined(FREEARC_GUI)
  virtual int AskPassword(char *buf, int bufsize, int attempt) { return 'n'; }
  virtual void ListItem(const char *path, uint64 size, uint32 crc, bool isdir) {
  }
#endif
  virtual void ListHeader(COMMAND &) {}
  virtual void ListFooter(COMMAND &) {}
  virtual void ListFiles(DIRECTORY_BLOCK *, COMMAND &) {}
  virtual void Abort(COMMAND *, int errcode) {
    if (g_logfile) {
      fprintf(g_logfile, "ERROR: operation terminated with error code %d\n",
              errcode);
      fflush(g_logfile);
    }
    exit(FREEARC_EXIT_ERROR);
  }
};

static inline std::string clean_option_path(const std::string &raw) {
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
    } else if (s[0] == '{' && s[s.size() - 1] == '}') {
      s = s.substr(1, s.size() - 2);
      changed = true;
    }
  }
  while (s.size() > 1 && (s[s.size() - 1] == '/' || s[s.size() - 1] == '\\')) {
#ifdef _WIN32
    if (s.size() == 3 && isalpha((unsigned char)s[0]) && s[1] == ':')
      break;
#endif
    s.resize(s.size() - 1);
  }
  return s;
}

static inline uint64 parse_mem_limit(const char *s) {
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
  while (*endp == ' ')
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
    endp++;
  } else if (*endp == '\0') {
    if (val <= 65536ULL)
      mult = 1024ULL * 1024ULL;
  } else {
    return 0;
  }
  while (*endp == ' ')
    endp++;
  if (*endp == 'b' || *endp == 'B')
    endp++;
  while (*endp == ' ')
    endp++;
  if (*endp != '\0')
    return 0;
  if (mult > 1ULL && val > UINT64_MAX / mult)
    return 0;
  return (uint64)(val * mult);
}

#ifndef FREEARC_SFX
static inline bool parse_crc_poly_spec(const char *s, uint32 &out_poly) {
  if (!s || !*s)
    return false;
  if (strcasecmp(s, "ieee") == 0 || strcasecmp(s, "default") == 0) {
    out_poly = DEFAULT_CRC_POLY;
    return true;
  }
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
    s += 2;
  if (!*s)
    return false;
  size_t n = 0;
  uint64 val = 0;
  for (const char *p = s; *p; ++p) {
    unsigned d;
    if (*p >= '0' && *p <= '9')
      d = (unsigned)(*p - '0');
    else if (*p >= 'a' && *p <= 'f')
      d = (unsigned)(*p - 'a' + 10);
    else if (*p >= 'A' && *p <= 'F')
      d = (unsigned)(*p - 'A' + 10);
    else
      return false;
    if (++n > 8)
      return false;
    val = (val << 4) | d;
  }
  if (val == 0 || val > 0xffffffffULL)
    return false;
  out_poly = (uint32)val;
  return true;
}
#endif

static inline int parse_threads_val(const char *s) {
  if (!s || !*s)
    return 0;
  if (*s == '=')
    s++;
  char *end = NULL;
  long v = strtol(s, &end, 10);
  if (end == s || v <= 0)
    return 0;
  if (v > 256)
    v = 256;
  return (int)v;
}

static inline void create_dir_recursive(const std::string &path) {
  if (path.empty())
    return;
  std::string buf = path;
  for (size_t i = 1; i < buf.size(); i++) {
    if (buf[i] == '/' || buf[i] == '\\') {
      if (i == 2 && buf[1] == ':')
        continue;
      char save = buf[i];
      buf[i] = '\0';
      create_dir(&buf[0]);
      buf[i] = save;
    }
  }
  create_dir(&buf[0]);
}

static inline void ensure_parent_dirs(const std::string &filepath) {
  std::string s = clean_option_path(filepath);
  size_t pos = s.find_last_of("/\\");
  if (pos != std::string::npos && pos > 0) {
    std::string dir = s.substr(0, pos);
    if (dir.size() == 2 && dir[1] == ':')
      return;
    create_dir_recursive(dir);
  }
}

static inline bool is_diskpath_opt(const char *a, std::string &out_val,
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
  if (strncasecmp(a, "-mt", 3) == 0 && a[3] != '\0') {
    out_val = a + 3;
    return true;
  }
  if (strncasecmp(a, "--multithreaded=", 16) == 0) {
    out_val = a + 16;
    return true;
  }
  return false;
}

/******************************************************************************
** ���������� � ����������� ������������� ������� *****************************
******************************************************************************/
class COMMAND {
public:
  char cmd;                          // Executed command
  FILENAME arcname;                  // Archive name
  FILENAME *filenames;               // Pointer to argv filenames
  std::vector<std::string> excludes; // -x patterns
  std::vector<std::string> includes; // -i patterns
  std::vector<std::string>
      file_patterns;                 // Positional patterns (and @listfiles)
  std::string arcprefix;             // -ap prefix
  std::string clean_arcname_storage; // Backing storage for arcname
  std::string clean_outpath_storage; // Backing storage for outpath
  BOOL to_stdout;                    // Extract to stdout (-so or cmd 'p')
  MYDIR outpath;                     // Output path (-dp)
  MYDIR workdir;                     // Temp directory (-w)
  MYFILE runme;                      // SFX executable
  BOOL tempdir;
  BOOL wipeoutdir;
  BOOL user_set_outpath;
  BOOL keep_temp;
  BOOL force_temp;
  std::string installer_run_override;
  std::vector<std::string> installer_extra_args;
  BOOL ok;
  BOOL is_help;
  int silent;                          // Silent mode -s
  BOOL yes;                            // -o+
  BOOL no;                             // -o-
  BOOL noarcext;                       // --noarcext
  BOOL nooptions;                      // --
  BOOL external_srep;                  // --external-srep
  char *password;                      // -p / -hp
  std::string keyfile_path;            // -kf / --keyfile / -okf / --OldKeyfile
  std::string combined_password_bytes; // password + raw binary keyfile bytes
  bool has_keyfile;
  uint64 limit_decomp_mem;
  uint64 limit_comp_mem;
  int custom_threads;
  int verify_checksum_mode;
#ifndef FREEARC_SFX
  uint32 crc_poly;
#endif
  std::string logfile_path;
#ifdef FREEARC_LIBRARY
  std::vector<std::pair<char *, size_t>> dll_alloc_argv;
  ~COMMAND() {
    for (size_t i = 0; i < dll_alloc_argv.size(); i++) {
      if (dll_alloc_argv[i].first) {
        volatile char *vp = (volatile char *)dll_alloc_argv[i].first;
        for (size_t k = 0; k < dll_alloc_argv[i].second; k++)
          vp[k] = 0;
        free(dll_alloc_argv[i].first);
      }
    }
    if (!combined_password_bytes.empty()) {
      volatile char *vp = (volatile char *)&combined_password_bytes[0];
      for (size_t k = 0; k < combined_password_bytes.size(); k++)
        vp[k] = 0;
    }
    SetArchivePassword(NULL);
  }
#else
  std::vector<char *> cli_alloc_argv;
  ~COMMAND() {
    for (size_t i = 0; i < cli_alloc_argv.size(); i++)
      free(cli_alloc_argv[i]);
    if (!combined_password_bytes.empty()) {
      volatile char *vp = (volatile char *)&combined_password_bytes[0];
      for (size_t k = 0; k < combined_password_bytes.size(); k++)
        vp[k] = 0;
    }
    SetArchivePassword(NULL);
  }
#endif

  COMMAND(int argc, char *argv[]);
  void Prepare();
  bool list_cmd() {
    return cmd == 'l' || cmd == 'v' || cmd == 'L' || cmd == 'b';
  }
  BOOL accept_file(DIRECTORY_BLOCK *dirblock, int i);
  void add_exclude(const char *pat);
  void add_include(const char *pat);
};

/******************************************************************************
** External compressors support ***********************************************
******************************************************************************/
#ifndef FREEARC_SFX_MINI
extern "C" {
#include "Compression/External/C_External.h"
}
#endif
#include "ArcIni.h"
#include "FpmHost.h"
#include "Version.h"

// Register external compressors declared in arc.ini
void RegisterExternalCompressors(char *progname) {
#ifndef FREEARC_TINY
  std::string ini_path = ArcIni::find_arc_ini(progname, "", false);
  if (!ini_path.empty()) {
    ArcIni ini;
    if (ini.load(ini_path)) {
      ini.register_external_compressors();
    }
  }
#endif
}

/******************************************************************************
** ������ ��������� ������ ****************************************************
******************************************************************************/
static void read_patterns_file(const char *filename,
                               std::vector<std::string> &list) {
#ifdef _WIN32
  FILE *f = win_fopen_utf8(filename, "r");
#else
  FILE *f = fopen(filename, "r");
#endif
  if (!f)
    return;
#ifdef FREEARC_LIBRARY
  std::vector<char> line_buf(MY_FILENAME_MAX * 4);
  char *line = &line_buf[0];
  int line_cap = (int)line_buf.size();
#else
  char line[MY_FILENAME_MAX * 4];
  int line_cap = (int)sizeof(line);
#endif
  while (fgets(line, line_cap, f)) {
    char *p = line;
    while (*p == ' ' || *p == '\t')
      p++;
    char *e = p + strlen(p);
    while (e > p &&
           (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t'))
      *--e = '\0';
    if (!*p || *p == '#')
      continue;
    list.push_back(p);
  }
  fclose(f);
}

void COMMAND::add_exclude(const char *pat) {
  if (!pat || !*pat)
    return;
  if (pat[0] == '@')
    read_patterns_file(pat + 1, excludes);
  else
    excludes.push_back(pat);
}

void COMMAND::add_include(const char *pat) {
  if (!pat || !*pat)
    return;
  if (pat[0] == '@')
    read_patterns_file(pat + 1, includes);
  else
    includes.push_back(pat);
}

COMMAND::COMMAND(int argc, char *argv[]) {
#if defined(FREEARC_WIN) && !defined(FREEARC_LIBRARY)
  win_init_utf8_argv(argc, argv);
#endif
// Register external compressors using arc.ini in the same dir as argv[0]
#ifndef FREEARC_LIBRARY
  for (int i = 1; i < argc; i++) {
    if (strequ(argv[i], "--"))
      break;
    if (strequ(argv[i], "--version")) {
      fputs(FREEARC_C_VERSION_LINE, stdout);
      fflush(stdout);
      exit(0);
    }
    if (argv[i][0] != '-')
      break;
  }
#endif

  // Scan for config options
  ArcIni::ConfigScanResult cfg_scan = ArcIni::scan_config_options(argc, argv);
  if (cfg_scan.print_config) {
#ifdef FREEARC_LIBRARY
    cmd = 0;
    is_help = TRUE;
    ok = FALSE;
    return;
#else
    ArcIni ini;
    bool pc_from_cwd = false;
    std::string ini_path = ArcIni::find_arc_ini(
        argv[0], cfg_scan.custom_cfg, cfg_scan.cfg_disabled, &pc_from_cwd);
    if (!ini_path.empty())
      ini.load(ini_path, pc_from_cwd);
    ini.print_config(stdout);
    exit(0);
#endif
  }

  // Load arc.ini and register external compressors
  ArcIni g_unarc_ini;
  bool ini_from_cwd = false;
  std::string ini_path = ArcIni::find_arc_ini(
      argv[0], cfg_scan.custom_cfg, cfg_scan.cfg_disabled, &ini_from_cwd);
  if (!ini_path.empty() && g_unarc_ini.load(ini_path, ini_from_cwd)) {
    g_unarc_ini.register_external_compressors();
  }

  // Detect command to retrieve matching default options
  char detected_cmd = ' ';
  std::string detected_cmd_word;
#ifdef FREEARC_SFX
  detected_cmd = 'x';
  detected_cmd_word = "x";
#else
  for (int i = 1; i < argc; i++) {
    if (strequ(argv[i], "--"))
      break;
    if (argv[i][0] != '-') {
      if (strcasecmp(argv[i], "x") == 0 ||
          strcasecmp(argv[i], "extract") == 0) {
        detected_cmd = 'x';
        detected_cmd_word = argv[i];
        break;
      } else if (strcasecmp(argv[i], "e") == 0) {
        detected_cmd = 'e';
        detected_cmd_word = argv[i];
        break;
      } else if (strcasecmp(argv[i], "t") == 0 ||
                 strcasecmp(argv[i], "test") == 0) {
        detected_cmd = 't';
        detected_cmd_word = argv[i];
        break;
      } else if (strcasecmp(argv[i], "l") == 0 ||
                 strcasecmp(argv[i], "list") == 0) {
        detected_cmd = 'l';
        detected_cmd_word = argv[i];
        break;
      } else if (strcasecmp(argv[i], "v") == 0 ||
                 strcasecmp(argv[i], "view") == 0) {
        detected_cmd = 'v';
        detected_cmd_word = argv[i];
        break;
      } else if (strcasecmp(argv[i], "lt") == 0) {
        detected_cmd = 'L';
        detected_cmd_word = argv[i];
        break;
      } else if (strcasecmp(argv[i], "lb") == 0) {
        detected_cmd = 'b';
        detected_cmd_word = argv[i];
        break;
      } else if (strcasecmp(argv[i], "p") == 0) {
        detected_cmd = 'p';
        detected_cmd_word = argv[i];
        break;
      }
    }
  }
#endif
  std::vector<std::string> def_opts =
      g_unarc_ini.get_default_options(detected_cmd, detected_cmd_word);
  if (!def_opts.empty()) {
    std::vector<char *> expanded_argv;
    expanded_argv.push_back(argv[0]);
    for (size_t di = 0; di < def_opts.size(); di++) {
      char *s = strdup(def_opts[di].c_str());
#ifdef FREEARC_LIBRARY
      dll_alloc_argv.push_back(std::make_pair(s, strlen(s) + 1));
#else
      cli_alloc_argv.push_back(s);
#endif
      expanded_argv.push_back(s);
    }
    for (int ai = 1; ai < argc; ai++) {
      expanded_argv.push_back(argv[ai]);
    }
    expanded_argv.push_back(NULL);
    argc = (int)expanded_argv.size() - 1;
    size_t argv_bytes = (size_t)(argc + 1) * sizeof(char *);
#ifdef FREEARC_LIBRARY
    char *argv_buf = (char *)malloc(argv_bytes);
    dll_alloc_argv.push_back(std::make_pair(argv_buf, argv_bytes));
    argv = (char **)argv_buf;
#else
    char *argv_buf = (char *)malloc(argv_bytes);
    cli_alloc_argv.push_back(argv_buf);
    argv = (char **)argv_buf;
#endif
    for (int ai = 0; ai <= argc; ai++)
      argv[ai] = expanded_argv[ai];
  }

  // Default options
  is_help = FALSE;
  to_stdout = FALSE;
  noarcext = FALSE;
  nooptions = FALSE;
  outpath.setname("");
  workdir.setname("");
  runme.setname("");
  wipeoutdir = FALSE;
  user_set_outpath = FALSE;
  keep_temp = FALSE;
  force_temp = FALSE;
  tempdir = FALSE;
  yes = FALSE;
  no = FALSE;
  external_srep = FALSE;
  silent = 0;
  password = NULL;
  has_keyfile = false;
  keyfile_path.clear();
  combined_password_bytes.clear();
  limit_decomp_mem = 0;
  limit_comp_mem = 0;
  custom_threads = 0;
  verify_checksum_mode = 0;
#ifndef FREEARC_SFX
  crc_poly = DEFAULT_CRC_POLY;
#endif
  logfile_path.clear();

#ifndef FREEARC_SFX
  if (argc < 2) {
    is_help = TRUE;
  }
#endif
  {
    bool seen_positional = false;
    for (int i = 1; i < argc; i++) {
      if (strequ(argv[i], "--"))
        break;
      if (strequ(argv[i], "-h") || strequ(argv[i], "--help") ||
          strequ(argv[i], "--about") || strequ(argv[i], "-?") ||
          strequ(argv[i], "/?") || strequ(argv[i], "/h") ||
          strequ(argv[i], "/help")) {
        is_help = TRUE;
        break;
      }
      if (!seen_positional &&
          (strequ(argv[i], "help") || strequ(argv[i], "about"))) {
        is_help = TRUE;
        break;
      }
      if (argv[i][0] != '-')
        seen_positional = true;
    }
  }
#ifdef FREEARC_SFX
  arcname = argv[0];
#ifdef FREEARC_WIN
  static std::string sfx_self_path_utf8;
  wchar_t sfx_self_w[32768];
  DWORD sfx_wlen = GetModuleFileNameW(
      NULL, sfx_self_w,
      (DWORD)(sizeof(sfx_self_w) / sizeof(sfx_self_w[0])) - 1);
  if (sfx_wlen > 0 &&
      sfx_wlen < (DWORD)(sizeof(sfx_self_w) / sizeof(sfx_self_w[0]))) {
    sfx_self_w[sfx_wlen] = L'\0';
    std::string utf8 = win_wide_to_utf8(sfx_self_w);
    if (!utf8.empty()) {
      sfx_self_path_utf8 = utf8;
      arcname = (FILENAME)sfx_self_path_utf8.c_str();
    }
  }
#else
  static char sfx_exe_path[PATH_MAX];
  ssize_t sfx_len =
      readlink("/proc/self/exe", sfx_exe_path, sizeof(sfx_exe_path) - 1);
  if (sfx_len > 0) {
    sfx_exe_path[sfx_len] = '\0';
    arcname = sfx_exe_path;
  }
#endif
  cmd = 'x';

  if (is_help) {
    ok = FALSE;
  } else {
    // Parse options
    for (ok = TRUE; ok && *++argv;) {
      if (strequ(argv[0], "--")) {
        nooptions = TRUE;
#ifdef FREEARC_INSTALLER
        while (*++argv)
          installer_extra_args.push_back(argv[0]);
#else
        argv++;
#endif
        break;
      }
      if (argv[0][0] == '-' || strequ(argv[0], "/?") ||
          strequ(argv[0], "/help")) {
        std::string dp_val;
        bool dp_next = false;
        std::string opt_val;
        bool opt_next = false;
        if (strequ(argv[0], "-l"))
          cmd = 'l', silent = silent || 2;
        else if (strequ(argv[0], "-v"))
          cmd = 'v', silent = silent || 2;
        else if (strequ(argv[0], "-lt"))
          cmd = 'L', silent = silent || 2;
        else if (strequ(argv[0], "-lb"))
          cmd = 'b', silent = silent || 2;
        else if (strequ(argv[0], "-e"))
          cmd = 'e', silent = silent || 2;
        else if (strequ(argv[0], "-x") && argv[1] && argv[1][0] != '-')
          add_exclude(*++argv);
        else if (strequ(argv[0], "-x"))
          cmd = 'x', silent = silent || 2;
        else if (strequ(argv[0], "-t"))
          cmd = 't', silent = silent || 2;
        else if (strequ(argv[0], "-p") && argv[1] && argv[1][0] != '-')
          password = *++argv;
        else if (strequ(argv[0], "-p"))
          cmd = 'p', silent = silent || 2, to_stdout = TRUE;
        else if (strequ(argv[0], "-so"))
          to_stdout = TRUE;
        else if (strequ(argv[0], "-y") || strequ(argv[0], "-o+"))
          yes = TRUE, no = FALSE;
        else if (strequ(argv[0], "-n") || strequ(argv[0], "-o-"))
          no = TRUE, yes = FALSE;
        else if (start_with(argv[0], "-p") && argv[0][2])
          password = argv[0] + 2;
        else if (strequ(argv[0], "-hp") && argv[1])
          password = *++argv;
        else if (start_with(argv[0], "-hp") && argv[0][3])
          password = argv[0] + 3;
        else if (strcasecmp(argv[0], "-kf") == 0 ||
                 strcasecmp(argv[0], "--keyfile") == 0 ||
                 strcasecmp(argv[0], "-okf") == 0 ||
                 strcasecmp(argv[0], "--oldkeyfile") == 0) {
          if (!argv[1]) {
            fprintf(stderr, "ERROR: missing keyfile path after '%s'\n", argv[0]);
            ok = FALSE;
            return;
          }
          keyfile_path = clean_option_path(*++argv);
          has_keyfile = true;
        } else if (strncasecmp(argv[0], "--keyfile=", 10) == 0) {
          keyfile_path = clean_option_path(argv[0] + 10);
          has_keyfile = true;
        } else if (strncasecmp(argv[0], "--oldkeyfile=", 13) == 0) {
          keyfile_path = clean_option_path(argv[0] + 13);
          has_keyfile = true;
        } else if (strncasecmp(argv[0], "-kf=", 4) == 0) {
          keyfile_path = clean_option_path(argv[0] + 4);
          has_keyfile = true;
        } else if (strncasecmp(argv[0], "-kf", 3) == 0 && argv[0][3]) {
          keyfile_path = clean_option_path(argv[0] + 3);
          has_keyfile = true;
        } else if (strncasecmp(argv[0], "-okf=", 5) == 0) {
          keyfile_path = clean_option_path(argv[0] + 5);
          has_keyfile = true;
        } else if (strncasecmp(argv[0], "-okf", 4) == 0 && argv[0][4]) {
          keyfile_path = clean_option_path(argv[0] + 4);
          has_keyfile = true;
        } else if (strncasecmp(argv[0], "-di", 3) == 0 ||
                   strncasecmp(argv[0], "-ds", 3) == 0 ||
                   strncasecmp(argv[0], "-ed", 3) == 0) {
        } else if (strequ(argv[0], "-d") && argv[1]) {
          clean_outpath_storage = clean_option_path(*++argv);
          outpath.setname((char *)clean_outpath_storage.c_str());
          user_set_outpath = TRUE;
        } else if (start_with(argv[0], "-d") && !start_with(argv[0], "-dp")) {
          clean_outpath_storage = clean_option_path(argv[0] + 2);
          outpath.setname((char *)clean_outpath_storage.c_str());
          user_set_outpath = TRUE;
        } else if (is_diskpath_opt(argv[0], dp_val, dp_next)) {
          if (dp_next && argv[1])
            clean_outpath_storage = clean_option_path(*++argv);
          else
            clean_outpath_storage = clean_option_path(dp_val);
          outpath.setname((char *)clean_outpath_storage.c_str());
          user_set_outpath = TRUE;
        } else if (start_with(argv[0], "-w"))
          workdir.setname(argv[0] + 2);
        else if (start_with(argv[0], "-ap"))
          arcprefix = argv[0] + 3;
        else if (strequ(argv[0], "-x") && argv[1])
          add_exclude(*++argv);
        else if (start_with(argv[0], "-x") && argv[0][2])
          add_exclude(argv[0] + 2);
        else if (strequ(argv[0], "-i") && argv[1])
          add_include(*++argv);
        else if (start_with(argv[0], "-i") && argv[0][2])
          add_include(argv[0] + 2);
        else if (strequ(argv[0], "-s") || strequ(argv[0], "-s1") ||
                 strequ(argv[0], "-q"))
          silent = 1;
        else if (strequ(argv[0], "-s0"))
          silent = 0;
        else if (strequ(argv[0], "-s2"))
          silent = 2;
        else if (strcasecmp(argv[0], "--external-srep") == 0)
          external_srep = TRUE;
#ifdef FREEARC_INSTALLER
        else if (strequ(argv[0], "--keep-temp"))
          keep_temp = TRUE;
        else if (strequ(argv[0], "--temp"))
          force_temp = TRUE;
        else if (strequ(argv[0], "--run") && argv[1])
          installer_run_override = *++argv;
        else if (start_with(argv[0], "--run="))
          installer_run_override = argv[0] + 6;
#endif
#ifndef FREEARC_SFX_MINI
        else if (parse_verify_checksum_flag(argv[0], verify_checksum_mode)) {
        }
#endif
        else if (is_limit_decomp_opt(argv[0], opt_val, opt_next)) {
          if (opt_next && argv[1] && argv[1][0] != '-')
            limit_decomp_mem = parse_mem_limit(*++argv);
          else
            limit_decomp_mem = parse_mem_limit(opt_val.c_str());
        } else if (is_limit_comp_opt(argv[0], opt_val, opt_next)) {
          if (opt_next && argv[1] && argv[1][0] != '-')
            limit_comp_mem = parse_mem_limit(*++argv);
          else
            limit_comp_mem = parse_mem_limit(opt_val.c_str());
        } else if (is_multithread_opt(argv[0], opt_val, opt_next)) {
          if (opt_next && argv[1] && argv[1][0] != '-')
            custom_threads = parse_threads_val(*++argv);
          else
            custom_threads = parse_threads_val(opt_val.c_str());
        } else if (is_logfile_opt(argv[0], opt_val, opt_next)) {
          if (opt_next && argv[1] && argv[1][0] != '-')
            logfile_path = clean_option_path(*++argv);
          else
            logfile_path = clean_option_path(opt_val);
          if (!logfile_path.empty()) {
            ensure_parent_dirs(logfile_path);
            if (g_logfile) {
              fclose(g_logfile);
              g_logfile = NULL;
            }
#ifdef _WIN32
            g_logfile = win_fopen_utf8(logfile_path.c_str(), "a+");
#else
            g_logfile = fopen(logfile_path.c_str(), "a+");
#endif
          }
        } else if (strncasecmp(argv[0], "-di", 3) == 0 ||
                   strncasecmp(argv[0], "-ds", 3) == 0 ||
                   strncasecmp(argv[0], "-ed", 3) == 0 ||
                   strcasecmp(argv[0], "--nodir") == 0 ||
                   strcasecmp(argv[0], "--dirs") == 0 ||
                   strcasecmp(argv[0], "--nodirs") == 0 ||
                   strcasecmp(argv[0], "--no-pause") == 0 ||
                   strcasecmp(argv[0], "-kb") == 0 ||
                   strcasecmp(argv[0], "-ka") == 0 ||
                   strcasecmp(argv[0], "-kc") == 0) {
        } else if (strequ(argv[0], "-cfg") || strequ(argv[0], "--config")) {
          if (argv[1] && argv[1][0] != '-')
            argv++;
        } else if (start_with(argv[0], "-cfg") ||
                   start_with(argv[0], "--config") ||
                   strequ(argv[0], "--no-config") ||
                   start_with(argv[0], "--display") ||
                   start_with(argv[0], "--language") ||
                   start_with(argv[0], "-nobitexact") ||
                   start_with(argv[0], "--nobitexact") ||
                   start_with(argv[0], "-mc") || start_with(argv[0], "--mc") ||
                   start_with(argv[0], "-fb") || start_with(argv[0], "--fb") ||
                   strequ(argv[0], "--max-ratio") ||
                   strequ(argv[0], "-max-ratio")) {
        } else {
          // Do not abort on unknown legacy options
        }
      } else
        break;
    }

    filenames = argv; // the rest of arguments are filenames
    if (cmd == 'p')
      to_stdout = TRUE;
  }
  if (ok) {
    while (*argv) {
      if (argv[0][0] == '@') {
        read_patterns_file(argv[0] + 1, file_patterns);
      } else {
        file_patterns.push_back(argv[0]);
      }
      argv++;
    }
    return;
  }

  // Display help
  char *helpMsg = (char *)malloc_msg(2048 + strlen(arcname));
  sprintf(
      helpMsg,
      HEADER1 NAME
      "\n" HEADER2 "Usage: %s [options] [filenames...]\n"
      "Available options:\n"
      "  -l / -v / -lt        - list / verbose / technical archive listing\n"
      "  -x / -e              - extract with / without pathnames (default: "
      "-x)\n"
      "  -t / -p / -so        - test integrity / extract to stdout\n"
      "  -dp{Path} / -d{Path} - set destination directory\n"
      "  -w{Path}             - set temporary working directory\n"
      "  -p{Pass}             - archive password\n"
      "  -y / -n              - overwrite All / skip All existing files\n"
      "  -s / -s1 / -s2       - silent / minimal console mode\n"
      "  -mt{N} / -ld{Size}   - thread count / max decompression memory\n"
      "  -x{Pat} / -i{Pat}    - exclude / include pattern (@listfile "
      "supported)\n"
      "  --logfile={File}     - write extraction log to file\n"
#ifndef FREEARC_SFX_MINI
      "  --verify-checksum      - verify .md5 / .sha256 sidecar checksum\n"
      "  --external-srep        - force external SREP instead of built-in "
      "decoder\n"
#endif
#ifdef FREEARC_INSTALLER
      "  --run={Cmd}          - override post-extraction installer command\n"
      "  --temp / --keep-temp - force temp extraction / preserve temp "
      "directory\n"
      "  -- [args...]         - forward remaining arguments to installer\n"
#endif
      "  -cfg{File}, --no-config - use or disable arc.ini configuration\n",
      drop_dirname(arcname));
#if defined(FREEARC_WIN) && defined(FREEARC_GUI)
  {
    std::wstring wmsg;
    int wn = MultiByteToWideChar(CP_UTF8, 0, helpMsg, -1, NULL, 0);
    if (wn > 0) {
      wmsg.resize((size_t)wn);
      MultiByteToWideChar(CP_UTF8, 0, helpMsg, -1, &wmsg[0], wn);
      MessageBoxW(NULL, wmsg.c_str(), L"FreeArc-c GUI SFX Help",
                  MB_OK | MB_ICONINFORMATION);
    }
  }
#else
  printf("%s", MYFILE(helpMsg).displayname());
#endif
  free(helpMsg);

#else
  if (is_help) {
    ok = FALSE;
  } else {
    cmd = ' ';
    arcname = NULL;
    to_stdout = FALSE;
    for (ok = TRUE; ok && *++argv;) {
      if (!nooptions && argv[0][0] == '-') {
        std::string dp_val;
        bool dp_next = false;
        std::string opt_val;
        bool opt_next = false;
        if (strequ(argv[0], "--noarcext"))
          noarcext = TRUE;
        else if (strequ(argv[0], "-y") || strequ(argv[0], "-o+"))
          yes = TRUE, no = FALSE;
        else if (strequ(argv[0], "-n") || strequ(argv[0], "-o-"))
          no = TRUE, yes = FALSE;
        else if (strequ(argv[0], "-so"))
          to_stdout = TRUE;
        else if (strequ(argv[0], "-p") && argv[1] && argv[1][0] != '-')
          password = *++argv;
        else if (start_with(argv[0], "-p") && argv[0][2])
          password = argv[0] + 2;
        else if (strncasecmp(argv[0], "--password=", 11) == 0 && argv[0][11])
          password = argv[0] + 11;
        else if (strcasecmp(argv[0], "--password") == 0 && argv[1] && argv[1][0] != '-')
          password = *++argv;
        else if (strequ(argv[0], "-hp") && argv[1] && argv[1][0] != '-')
          password = *++argv;
        else if (start_with(argv[0], "-hp") && argv[0][3])
          password = argv[0] + 3;
        else if (strncasecmp(argv[0], "--headerspassword=", 18) == 0 &&
                 argv[0][18])
          password = argv[0] + 18;
        else if (strcasecmp(argv[0], "--headerspassword") == 0 && argv[1] && argv[1][0] != '-')
          password = *++argv;
        else if (strcasecmp(argv[0], "-kf") == 0 ||
                 strcasecmp(argv[0], "--keyfile") == 0) {
          if (!argv[1]) {
#ifndef FREEARC_LIBRARY
            fprintf(stderr, "ERROR: missing keyfile path after '%s'\n", argv[0]);
#endif
            ok = FALSE;
            return;
          }
          keyfile_path = clean_option_path(*++argv);
          has_keyfile = true;
        } else if (strncasecmp(argv[0], "--keyfile=", 10) == 0) {
          keyfile_path = clean_option_path(argv[0] + 10);
          has_keyfile = true;
        } else if (strncasecmp(argv[0], "-kf=", 4) == 0) {
          keyfile_path = clean_option_path(argv[0] + 4);
          has_keyfile = true;
        } else if (strncasecmp(argv[0], "-kf", 3) == 0 && argv[0][3]) {
          keyfile_path = clean_option_path(argv[0] + 3);
          has_keyfile = true;
        } else if ((strcasecmp(argv[0], "-okf") == 0 ||
                    strcasecmp(argv[0], "--oldkeyfile") == 0) &&
                   argv[1]) {
          if (!has_keyfile) {
            keyfile_path = clean_option_path(*++argv);
            has_keyfile = true;
          } else
            ++argv;
        } else if (strncasecmp(argv[0], "--oldkeyfile=", 13) == 0) {
          if (!has_keyfile) {
            keyfile_path = clean_option_path(argv[0] + 13);
            has_keyfile = true;
          }
        } else if (strncasecmp(argv[0], "-okf=", 5) == 0) {
          if (!has_keyfile) {
            keyfile_path = clean_option_path(argv[0] + 5);
            has_keyfile = true;
          }
        } else if (strncasecmp(argv[0], "-okf", 4) == 0 && argv[0][4]) {
          if (!has_keyfile) {
            keyfile_path = clean_option_path(argv[0] + 4);
            has_keyfile = true;
          }
        } else if (strequ(argv[0], "-op") && argv[1]) {
          if (!password)
            password = *++argv;
          else
            ++argv;
        } else if (start_with(argv[0], "-op") && argv[0][3]) {
          if (!password)
            password = argv[0] + 3;
        } else if (strncasecmp(argv[0], "-di", 3) == 0 ||
                   strncasecmp(argv[0], "-ds", 3) == 0 ||
                   strncasecmp(argv[0], "-ed", 3) == 0) {
        } else if (strequ(argv[0], "-d") && argv[1]) {
          clean_outpath_storage = clean_option_path(*++argv);
          outpath.setname((char *)clean_outpath_storage.c_str());
        } else if (start_with(argv[0], "-d") && !start_with(argv[0], "-dp")) {
          clean_outpath_storage = clean_option_path(argv[0] + 2);
          outpath.setname((char *)clean_outpath_storage.c_str());
        } else if (is_diskpath_opt(argv[0], dp_val, dp_next)) {
          if (dp_next && argv[1])
            clean_outpath_storage = clean_option_path(*++argv);
          else
            clean_outpath_storage = clean_option_path(dp_val);
          outpath.setname((char *)clean_outpath_storage.c_str());
        } else if (start_with(argv[0], "-ap"))
          arcprefix = argv[0] + 3;
        else if (start_with(argv[0], "-w"))
          workdir.setname(argv[0] + 2);
        else if (strequ(argv[0], "-s") || strequ(argv[0], "-s1") ||
                 strequ(argv[0], "-q"))
          silent = 1;
        else if (strequ(argv[0], "-s2"))
          silent = 2;
        else if (strequ(argv[0], "-s0"))
          silent = 0;
        else if (strequ(argv[0], "-x") && argv[1])
          add_exclude(*++argv);
        else if (start_with(argv[0], "-x") && argv[0][2])
          add_exclude(argv[0] + 2);
        else if (strequ(argv[0], "-i") && argv[1])
          add_include(*++argv);
        else if (start_with(argv[0], "-i") && argv[0][2])
          add_include(argv[0] + 2);
        else if (strequ(argv[0], "--"))
          nooptions = TRUE;
        else if (strcasecmp(argv[0], "--external-srep") == 0)
          external_srep = TRUE;
#ifndef FREEARC_SFX
        else if (parse_verify_checksum_flag(argv[0], verify_checksum_mode)) {
        } else if (strncasecmp(argv[0], "--crc-poly=", 11) == 0 ||
                   strcasecmp(argv[0], "--crc-poly") == 0) {
          const char *spec = NULL;
          if (strncasecmp(argv[0], "--crc-poly=", 11) == 0) {
            spec = argv[0] + 11;
          } else if (argv[1]) {
            spec = *++argv;
          }
          uint32 poly = 0;
          if (!spec || !parse_crc_poly_spec(spec, poly)) {
#ifndef FREEARC_LIBRARY
            fprintf(stderr,
                    "ERROR: invalid --crc-poly value '%s' (expected non-zero "
                    "32-bit hex or 'default')\n",
                    spec ? spec : "");
#endif
            ok = FALSE;
            return;
          }
          crc_poly = poly;
        }
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) &&                    \
    !defined(FREEARC_LIBRARY)
        else if (strcasecmp(argv[0], "--checksum-stem") == 0 ||
                 strcasecmp(argv[0], "--checksum-stem+") == 0) {
          fpm_host_set_stem_naming(1);
        } else if (strcasecmp(argv[0], "--checksum-stem-") == 0) {
          fpm_host_set_stem_naming(0);
        } else if (strcasecmp(argv[0], "--no-fpm") == 0 ||
                   strcasecmp(argv[0], "--fpm-") == 0) {
          fpm_host_clear();
        } else if (strncasecmp(argv[0], "--fpm=", 6) == 0) {
          if (fpm_host_add_spec(argv[0] + 6) != FPM_OK) {
            fprintf(stderr, "ERROR: empty --fpm plugin spec\n");
            ok = FALSE;
            return;
          }
        } else if (strcasecmp(argv[0], "--fpm") == 0) {
          if (!argv[1] || fpm_host_add_spec(*++argv) != FPM_OK) {
            fprintf(stderr, "ERROR: empty --fpm plugin spec\n");
            ok = FALSE;
            return;
          }
        } else if (strncasecmp(argv[0], "--fpm-dir=", 10) == 0) {
          fpm_host_set_dir(argv[0] + 10);
        } else if (strcasecmp(argv[0], "--fpm-dir") == 0 && argv[1]) {
          fpm_host_set_dir(*++argv);
        }
#endif
#endif
#if !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
        else if (strncasecmp(argv[0], "--cls-dir=", 10) == 0) {
          SetClsExplicitDir(argv[0] + 10);
        } else if (strcasecmp(argv[0], "--cls-dir") == 0 && argv[1]) {
          SetClsExplicitDir(*++argv);
        }
#endif
        else if (is_limit_decomp_opt(argv[0], opt_val, opt_next)) {
          if (opt_next && argv[1] && argv[1][0] != '-')
            limit_decomp_mem = parse_mem_limit(*++argv);
          else
            limit_decomp_mem = parse_mem_limit(opt_val.c_str());
        } else if (is_limit_comp_opt(argv[0], opt_val, opt_next)) {
          if (opt_next && argv[1] && argv[1][0] != '-')
            limit_comp_mem = parse_mem_limit(*++argv);
          else
            limit_comp_mem = parse_mem_limit(opt_val.c_str());
        } else if (is_multithread_opt(argv[0], opt_val, opt_next)) {
          if (opt_next && argv[1] && argv[1][0] != '-')
            custom_threads = parse_threads_val(*++argv);
          else
            custom_threads = parse_threads_val(opt_val.c_str());
        } else if (is_logfile_opt(argv[0], opt_val, opt_next)) {
          if (opt_next && argv[1] && argv[1][0] != '-')
            logfile_path = clean_option_path(*++argv);
          else
            logfile_path = clean_option_path(opt_val);
          if (!logfile_path.empty()) {
            ensure_parent_dirs(logfile_path);
            if (g_logfile) {
              fclose(g_logfile);
              g_logfile = NULL;
            }
#ifdef _WIN32
            g_logfile = win_fopen_utf8(logfile_path.c_str(), "a+");
#else
            g_logfile = fopen(logfile_path.c_str(), "a+");
#endif
          }
        } else if (strncasecmp(argv[0], "-di", 3) == 0 ||
                   strncasecmp(argv[0], "-ds", 3) == 0 ||
                   strncasecmp(argv[0], "-ed", 3) == 0 ||
                   strcasecmp(argv[0], "--nodir") == 0 ||
                   strcasecmp(argv[0], "--dirs") == 0 ||
                   strcasecmp(argv[0], "--nodirs") == 0 ||
                   strcasecmp(argv[0], "--no-pause") == 0 ||
                   strcasecmp(argv[0], "-kb") == 0 ||
                   strcasecmp(argv[0], "-ka") == 0 ||
                   strcasecmp(argv[0], "-kc") == 0) {
        } else if (strequ(argv[0], "-cfg") || strequ(argv[0], "--config")) {
          if (argv[1] && argv[1][0] != '-')
            argv++;
        } else if (start_with(argv[0], "-cfg") ||
                   start_with(argv[0], "--config") ||
                   strequ(argv[0], "--no-config") ||
                   start_with(argv[0], "--display") ||
                   start_with(argv[0], "--language") ||
                   start_with(argv[0], "-nobitexact") ||
                   start_with(argv[0], "--nobitexact") ||
                   start_with(argv[0], "-mc") || start_with(argv[0], "--mc") ||
                   start_with(argv[0], "-fb") || start_with(argv[0], "--fb") ||
                   strequ(argv[0], "--max-ratio") ||
                   strequ(argv[0], "-max-ratio")) {
        } else {
          // Do not abort on unknown legacy options
        }
      } else if (cmd == ' ') {
        if (strcasecmp(argv[0], "x") == 0 ||
            strcasecmp(argv[0], "extract") == 0)
          cmd = 'x';
        else if (strcasecmp(argv[0], "e") == 0)
          cmd = 'e';
        else if (strcasecmp(argv[0], "t") == 0 ||
                 strcasecmp(argv[0], "test") == 0)
          cmd = 't';
        else if (strcasecmp(argv[0], "l") == 0 ||
                 strcasecmp(argv[0], "list") == 0)
          cmd = 'l';
        else if (strcasecmp(argv[0], "v") == 0 ||
                 strcasecmp(argv[0], "view") == 0)
          cmd = 'v';
        else if (strcasecmp(argv[0], "lt") == 0)
          cmd = 'L';
        else if (strcasecmp(argv[0], "lb") == 0)
          cmd = 'b';
        else if (strcasecmp(argv[0], "p") == 0)
          cmd = 'p';
        else
          ok = FALSE;
      } else if (!arcname) {
        clean_arcname_storage = clean_option_path(argv[0]);
        arcname = (char *)clean_arcname_storage.c_str();
      } else
        break;
    }

    filenames = argv; // the rest of arguments are filenames
    if (cmd == 'p')
      to_stdout = TRUE;
    if (cmd == 'b')
      silent = silent || 2;
    if (!noarcext && arcname && *arcname) {
      size_t alen = strlen(arcname);
      bool has_arc_ext =
          (alen >= 4 && strcasecmp(arcname + alen - 4, ".arc") == 0);
      if (!has_arc_ext) {
        auto path_exists = [](const char *p) -> bool {
#ifdef _WIN32
          FILE *tf = win_fopen_utf8(p, "rb");
#else
          FILE *tf = fopen(p, "rb");
#endif
          if (tf) {
            fclose(tf);
            return true;
          }
          return false;
        };
        if (!path_exists(arcname)) {
          std::string with_ext = std::string(arcname) + ".arc";
          if (path_exists(with_ext.c_str())) {
            clean_arcname_storage = with_ext;
            arcname = (char *)clean_arcname_storage.c_str();
          }
        }
      }
    }
    ok = ok && strchr("lvLbtexp", cmd) && arcname;
  }
  if (ok) {
    while (*argv) {
      if (argv[0][0] == '@') {
        read_patterns_file(argv[0] + 1, file_patterns);
      } else {
        file_patterns.push_back(argv[0]);
      }
      argv++;
    }
    return;
  }
#ifndef FREEARC_LIBRARY
  printf(
      HEADER2
      "Usage: unarc command [options] archive[.arc] [filenames...]\n"
      "Available commands:\n"
      "  l - display archive listing\n"
      "  v - display verbose archive listing\n"
      "  lt - display technical archive listing\n"
      "  lb - display bare list of filenames\n"
      "  e - extract files into current directory\n"
      "  x - extract files with pathnames\n"
      "  t - test archive integrity\n"
      "  p - extract files to standard output (pipe)\n"
      "Available options:\n"
      "  -dp{Path}, -d{Path} - set destination path\n"
      "  -ap{Path}   - set path prefix\n"
      "  -w{Path}    - set temporary files directory (attached form, no "
      "space)\n"
      "  -o+, -y     - overwrite existing files\n"
      "  -o-, -n     - don't overwrite existing files\n"
      "  -so         - write extracted files to stdout\n"
      "  -x{Pattern} - exclude files matching pattern (@listfile supported)\n"
      "  -i{Pattern} - include only files matching pattern (@listfile "
      "supported)\n"
      "  -s[0..2], -q - silent mode\n"
      "  -mt{N}      - set number of worker threads\n"
      "  -ld{Mem}    - limit decompression memory (-lc{Mem} accepted)\n"
      "  -lo{File}   - write operation log to file (--logfile=File)\n"
      "  --noarcext  - don't add default extension to archive name\n"
      "  -p{Password}- password for encrypted archive\n"
      "  -kf{File}   - keyfile for encrypted archive (--keyfile=File)\n"
      "  -cfg{File}  - use configuration file\n"
      "  --no-config - disable reading configuration file\n"
      "  --print-config - display definitions of compression methods\n"
      "  --version   - display version and codename and exit\n"
      "  --external-srep - use external srep from arc.ini instead of built-in "
      "decoder\n"
      "  --verify-checksum - require & verify .sha256/.md5 sidecar before "
      "unpack/test\n"
      "  --verify-sha256   - require & verify .sha256 sidecar before "
      "unpack/test\n"
      "  --verify-md5      - require & verify .md5 sidecar before unpack/test\n"
      "  --crc-poly=HEX    - use custom reflected CRC-32 polynomial (e.g. "
      "0x0895171b)\n"
      "  --cls-dir=DIR     - explicit CLS plugin search directory\n"
      "  --fpm=NAME[:OPTS] - load an FPM plugin (repeatable; --fpm-dir=DIR, "
      "--no-fpm)\n"
      "  --          - no more options\n");
#endif
#endif
}

// Prepare
void COMMAND::Prepare() {
  SetTempDir(workdir.filename);
  SetCompressionThreads(GetProcessorsCount());
  if (has_keyfile) {
    CHECK(!keyfile_path.empty(), (s, "ERROR: empty keyfile path"));
#ifdef _WIN32
    FILE *kf = win_fopen_utf8(keyfile_path.c_str(), "rb");
#else
    FILE *kf = fopen(keyfile_path.c_str(), "rb");
#endif
    CHECK(kf != NULL, (s, "ERROR: cannot open keyfile '%s': %s",
                       keyfile_path.c_str(), strerror(errno)));
    const size_t MAX_KEYFILE_BYTES = 1024u * 1024u;
    std::string kdata;
    char kbuf[4096];
    size_t kn;
    while ((kn = fread(kbuf, 1, sizeof(kbuf), kf)) > 0) {
      if (kn > MAX_KEYFILE_BYTES - kdata.size()) {
        volatile char *vb = (volatile char *)kbuf;
        for (size_t i = 0; i < sizeof(kbuf); i++)
          vb[i] = 0;
        if (!kdata.empty()) {
          volatile char *vd = (volatile char *)&kdata[0];
          for (size_t i = 0; i < kdata.size(); i++)
            vd[i] = 0;
        }
        fclose(kf);
        CHECK(false,
              (s, "ERROR: keyfile '%s' exceeds maximum allowed size (1 MiB)",
               keyfile_path.c_str()));
      }
      kdata.append(kbuf, kn);
    }
    volatile char *vb = (volatile char *)kbuf;
    for (size_t i = 0; i < sizeof(kbuf); i++)
      vb[i] = 0;
    bool kerr = ferror(kf) != 0;
    fclose(kf);
    if (kerr) {
      if (!kdata.empty()) {
        volatile char *vd = (volatile char *)&kdata[0];
        for (size_t i = 0; i < kdata.size(); i++)
          vd[i] = 0;
      }
      CHECK(false,
            (s, "ERROR: failed reading keyfile '%s'", keyfile_path.c_str()));
    }
    combined_password_bytes.clear();
    if (password && *password && !strequ(password, "-"))
      combined_password_bytes.append(password);
    combined_password_bytes.append(kdata);
    if (!kdata.empty()) {
      volatile char *vd = (volatile char *)&kdata[0];
      for (size_t i = 0; i < kdata.size(); i++)
        vd[i] = 0;
    }
    SetArchivePasswordBytes(combined_password_bytes.data(),
                            combined_password_bytes.size());
  } else {
    SetArchivePassword(password);
  }
  SetSrepExternalMode(external_srep ? 1 : 0);
  SetSrepRuntimeDecompLimit(limit_decomp_mem);
  SetEncryptionRuntimeDecompLimit(limit_decomp_mem);
#ifndef FREEARC_SFX
  SetCRCPoly(crc_poly);
#endif
}

static bool glob_match_unarc(const char *pat, const char *s) {
  for (;;) {
    if (*pat == '*') {
      pat++;
      if (!*pat)
        return true;
      for (; *s; s++)
        if (glob_match_unarc(pat, s))
          return true;
      return glob_match_unarc(pat, s);
    }
    if (*pat == '?') {
      if (!*s)
        return false;
      pat++;
      s++;
      continue;
    }
    if (*pat != *s)
      return false;
    if (!*pat)
      return true;
    pat++;
    s++;
  }
}

static bool match_one_pattern(const std::string &pat, const char *full,
                              const char *base) {
  if (pat.empty())
    return false;

  std::string p = pat;
  while (!p.empty() && (p[p.size() - 1] == '/' || p[p.size() - 1] == '\\'))
    p.resize(p.size() - 1);

  if (strequ(full, p.c_str()) || strequ(base, p.c_str()))
    return true;

  std::string prefix = p + "/";
  if (strncmp(full, prefix.c_str(), prefix.size()) == 0)
    return true;

  if (glob_match_unarc(pat.c_str(), full))
    return true;

  if (pat.find('/') == std::string::npos &&
      pat.find('\\') == std::string::npos) {
    if (glob_match_unarc(pat.c_str(), base))
      return true;
  }

  return false;
}

// Accept file matching
BOOL COMMAND::accept_file(DIRECTORY_BLOCK *dirblock, int i) {
#ifdef FREEARC_LIBRARY
  static thread_local std::vector<char> fullname_vec;
  if (fullname_vec.size() < MY_FILENAME_MAX * 4)
    fullname_vec.resize(MY_FILENAME_MAX * 4);
  char *fullname_buf = &fullname_vec[0];
#else
  char fullname_buf[MY_FILENAME_MAX * 4];
#endif
  const char *full = dirblock->fullname(i, fullname_buf);
  const char *base = dirblock->name[i];

  // 0. Archive path prefix (-ap)
  if (!arcprefix.empty()) {
    std::string p = arcprefix;
    for (size_t k = 0; k < p.size(); k++)
      if (p[k] == '\\')
        p[k] = '/';
    while (!p.empty() && p[p.size() - 1] == '/')
      p.resize(p.size() - 1);
    while (!p.empty() && p[0] == '/')
      p.erase(0, 1);
    if (!p.empty()) {
      std::string f = full;
      for (size_t k = 0; k < f.size(); k++)
        if (f[k] == '\\')
          f[k] = '/';
      if (f != p && (f.size() <= p.size() || f.compare(0, p.size(), p) != 0 ||
                     f[p.size()] != '/'))
        return FALSE;
    }
  }

  // 1. Exclude patterns (-x)
  for (size_t x = 0; x < excludes.size(); x++) {
    if (match_one_pattern(excludes[x], full, base))
      return FALSE;
  }

  // 2. Include patterns (-i)
  if (!includes.empty()) {
    bool inc_matched = false;
    for (size_t inc = 0; inc < includes.size(); inc++) {
      if (match_one_pattern(includes[inc], full, base)) {
        inc_matched = true;
        break;
      }
    }
    if (!inc_matched)
      return FALSE;
  }

  // 3. Positional patterns
  if (!file_patterns.empty()) {
    bool pos_matched = false;
    for (size_t f = 0; f < file_patterns.size(); f++) {
      if (match_one_pattern(file_patterns[f], full, base)) {
        pos_matched = true;
        break;
      }
    }
    if (!pos_matched)
      return FALSE;
  }

  return TRUE;
}
