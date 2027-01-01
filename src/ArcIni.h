#ifndef FREEARC_ARC_INI_H
#define FREEARC_ARC_INI_H

#include <string>
#include <vector>
#include <map>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#include <limits.h>
#endif

extern "C" {
  int AddExternalCompressor(char *params);
  void ClearExternalCompressorsTable(void);
  void SetExternalToolDirs(const char *ini_dir, const char *exe_dir);
}

static inline void arcini_set_tool_dirs(const char *ini_dir, const char *exe_dir) {
#ifdef FREEARC_SFX_MINI
  (void)ini_dir;
  (void)exe_dir;
#else
  SetExternalToolDirs(ini_dir, exe_dir);
#endif
}

static inline int arcini_add_ext_compressor(char *params) {
#ifdef FREEARC_SFX_MINI
  (void)params;
  return -1;
#else
  return AddExternalCompressor(params);
#endif
}

class ArcIni {
public:
  struct DefaultRule {
    std::vector<std::string> commands;
    std::vector<std::string> options;
  };

  struct ConfigScanResult {
    std::string custom_cfg;
    bool cfg_disabled;
    bool print_config;

    ConfigScanResult() : cfg_disabled(false), print_config(false) {}
  };

  std::string filepath;
  bool loaded;
  std::vector<std::string> global_options;
  std::vector<DefaultRule> default_rules;
  std::map<std::string, std::string> compression_methods;
  std::vector<std::string> external_compressor_sections;

  bool has_external_compressor(const std::string &name) const {
    std::string needle = "external compressor:" + to_lower(trim(name));
    for (size_t i = 0; i < external_compressor_sections.size(); i++) {
      const std::string &sec = external_compressor_sections[i];
      size_t lb = sec.find('[');
      size_t rb = (lb == std::string::npos) ? std::string::npos : sec.find(']', lb + 1);
      if (lb != std::string::npos && rb != std::string::npos) {
        if (to_lower(trim(sec.substr(lb + 1, rb - lb - 1))) == needle)
          return true;
      }
    }
    return false;
  }

  bool loaded_from_cwd;

  ArcIni() : loaded(false), loaded_from_cwd(false) {}

  static std::string trim(const std::string &s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n'))
      start++;
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n'))
      end--;
    return s.substr(start, end - start);
  }

  static std::string to_lower(const std::string &s) {
    std::string r = s;
    for (size_t i = 0; i < r.size(); i++)
      r[i] = (char)tolower((unsigned char)r[i]);
    return r;
  }

  static std::string replace_all(const std::string &str, const std::string &from, const std::string &to) {
    if (from.empty()) return str;
    std::string result;
    size_t start_pos = 0;
    size_t find_pos;
    while ((find_pos = str.find(from, start_pos)) != std::string::npos) {
      result.append(str, start_pos, find_pos - start_pos);
      result.append(to);
      start_pos = find_pos + from.length();
    }
    result.append(str, start_pos, str.length() - start_pos);
    return result;
  }

  static std::vector<std::string> tokenize(const std::string &s) {
    std::vector<std::string> tokens;
    std::string cur;
    char in_quote = 0;
    for (size_t i = 0; i < s.size(); i++) {
      char c = s[i];
      if (in_quote) {
        if (c == in_quote) {
          in_quote = 0;
        } else {
          cur += c;
        }
      } else {
        if (c == '"' || c == '\'') {
          in_quote = c;
        } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
          if (!cur.empty()) {
            tokens.push_back(cur);
            cur.clear();
          }
        } else {
          cur += c;
        }
      }
    }
    if (!cur.empty()) {
      tokens.push_back(cur);
    }
    return tokens;
  }

  static std::string strip_comment(const std::string &line) {
    std::string trimmed = trim(line);
    if (trimmed.empty() || trimmed[0] == ';' || (trimmed[0] == '#' && trimmed.find('=') == std::string::npos))
      return "";

    std::string clean;
    char in_quote = 0;
    for (size_t i = 0; i < line.size(); i++) {
      char c = line[i];
      if (in_quote) {
        clean += c;
        if (c == in_quote) in_quote = 0;
      } else {
        if (c == '"' || c == '\'') {
          in_quote = c;
          clean += c;
        } else if (c == ';') {
          break; // inline comment starting with ';'
        } else {
          clean += c;
        }
      }
    }
    return trim(clean);
  }

  static FILE *open_rb(const std::string &path) {
#ifdef _WIN32
    if (!path.empty()) {
      int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
      if (wlen > 0) {
        std::vector<WCHAR> wpath((size_t)wlen);
        if (MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wpath[0], wlen) > 0) {
          FILE *wf = _wfopen(&wpath[0], L"rb");
          if (wf) return wf;
        }
      }
    }
#endif
    return fopen(path.c_str(), "rb");
  }

  static std::string dir_from_path(const char *path) {
    if (path && *path) {
      std::string s(path);
      size_t slash = s.find_last_of("/\\");
      if (slash != std::string::npos) return s.substr(0, slash + 1);
    }
    return "";
  }

  static std::string make_abs_dir(const std::string &dir) {
#ifdef _WIN32
    std::string probe = dir.empty() ? "." : dir;
    int wlen = MultiByteToWideChar(CP_UTF8, 0, probe.c_str(), -1, NULL, 0);
    if (wlen > 0) {
      std::wstring wprobe((size_t)wlen, L'\0');
      if (MultiByteToWideChar(CP_UTF8, 0, probe.c_str(), -1, &wprobe[0], wlen) > 0) {
        WCHAR wfull[32768];
        DWORD n = GetFullPathNameW(wprobe.c_str(), (DWORD)(sizeof(wfull) / sizeof(wfull[0])), wfull, NULL);
        if (n > 0 && n < (DWORD)(sizeof(wfull) / sizeof(wfull[0]))) {
          int ulen = WideCharToMultiByte(CP_UTF8, 0, wfull, -1, NULL, 0, NULL, NULL);
          if (ulen > 0) {
            std::string utf8((size_t)ulen - 1, '\0');
            if (WideCharToMultiByte(CP_UTF8, 0, wfull, -1, &utf8[0], ulen, NULL, NULL) > 0) {
              if (!utf8.empty() && utf8[utf8.size() - 1] != '\\' && utf8[utf8.size() - 1] != '/')
                utf8 += '\\';
              return utf8;
            }
          }
        }
      }
    }
    return dir;
#else
    if (!dir.empty() && dir[0] == '/') return dir;
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd)) != NULL) {
      std::string base(cwd);
      if (base.empty() || base[base.size() - 1] != '/') base += '/';
      if (dir.empty() || dir == "." || dir == "./") return base;
      if (dir.size() >= 2 && dir[0] == '.' && dir[1] == '/') return base + dir.substr(2);
      return base + dir;
    }
    return dir;
#endif
  }

  static std::string get_executable_dir(const char *argv0) {
#ifdef FREEARC_LIBRARY
    std::string lib_dir = dir_from_path(argv0);
    if (!lib_dir.empty()) return lib_dir;
#endif
#ifdef _WIN32
    WCHAR wbuf[32768];
    DWORD wlen = GetModuleFileNameW(NULL, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])) - 1);
    if (wlen > 0 && wlen < (DWORD)(sizeof(wbuf) / sizeof(wbuf[0]))) {
      wbuf[wlen] = L'\0';
      int ulen = WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, NULL, 0, NULL, NULL);
      if (ulen > 0) {
        std::string s((size_t)ulen - 1, '\0');
        if (WideCharToMultiByte(CP_UTF8, 0, wbuf, -1, &s[0], ulen, NULL, NULL) > 0) {
          std::string dir = dir_from_path(s.c_str());
          if (!dir.empty()) return dir;
        }
      }
    }
#else
    char buf[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
      buf[len] = '\0';
      std::string s(buf);
      size_t slash = s.find_last_of('/');
      if (slash != std::string::npos) return s.substr(0, slash + 1);
    }
#endif
    std::string fallback = dir_from_path(argv0);
    if (!fallback.empty()) return fallback;
    return "./";
  }

  static std::string find_arc_ini(const char *argv0, const std::string &custom_cfg, bool cfg_disabled, bool *out_from_cwd = NULL) {
    if (out_from_cwd) *out_from_cwd = false;
    std::string exe_dir = make_abs_dir(get_executable_dir(argv0));
    if (cfg_disabled) {
      arcini_set_tool_dirs("", exe_dir.c_str());
      return "";
    }
    if (!custom_cfg.empty()) {
      arcini_set_tool_dirs(make_abs_dir(dir_from_path(custom_cfg.c_str())).c_str(), exe_dir.c_str());
      return custom_cfg;
    }

    // 1. Next to executable (or DLL when built as FREEARC_LIBRARY)
    std::string raw_exe_dir = get_executable_dir(argv0);
    std::string exe_ini = raw_exe_dir + "arc.ini";
    FILE *f = open_rb(exe_ini);
    if (f) {
      fclose(f);
      arcini_set_tool_dirs(exe_dir.c_str(), exe_dir.c_str());
      return exe_ini;
    }

#if !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
    // 2. Current working directory (disabled in SFX and library builds to avoid untrusted cwd ini RCE)
    std::string cwd_ini = "arc.ini";
    f = open_rb(cwd_ini);
    if (f) {
      fclose(f);
      if (out_from_cwd) *out_from_cwd = true;
      arcini_set_tool_dirs("", exe_dir.c_str());
      return cwd_ini;
    }
#endif

    // 3. /etc/arc.ini on Unix
#ifndef _WIN32
    std::string etc_ini = "/etc/arc.ini";
    f = open_rb(etc_ini);
    if (f) {
      fclose(f);
      arcini_set_tool_dirs("/etc/", exe_dir.c_str());
      return etc_ini;
    }
#endif

    arcini_set_tool_dirs("", exe_dir.c_str());
    return "";
  }

  static ConfigScanResult scan_config_options(int argc, char **argv) {
    ConfigScanResult res;
    for (int i = 1; i < argc; i++) {
      const char *a = argv[i];
      if (!a) continue;
      if (strcmp(a, "--") == 0) break;
      if (strcmp(a, "--print-config") == 0) {
        res.print_config = true;
      } else if (strcmp(a, "-cfg-") == 0 || strcmp(a, "--config-") == 0 || strcmp(a, "--no-config") == 0) {
        res.cfg_disabled = true;
      } else if (strncmp(a, "-cfg=", 5) == 0) {
        res.custom_cfg = a + 5;
      } else if (strncmp(a, "--config=", 9) == 0) {
        res.custom_cfg = a + 9;
      } else if (strcmp(a, "-cfg") == 0 && i + 1 < argc && argv[i + 1][0] != '-') {
        res.custom_cfg = argv[++i];
      } else if (strcmp(a, "--config") == 0 && i + 1 < argc && argv[i + 1][0] != '-') {
        res.custom_cfg = argv[++i];
      } else if (strncmp(a, "-cfg", 4) == 0 && a[4] != '\0' && a[4] != '-') {
        res.custom_cfg = a + 4;
      }
    }
    return res;
  }

  bool load(const std::string &path, bool from_cwd = false) {
    if (path.empty()) return false;
    FILE *f = open_rb(path);
    if (!f) return false;

    loaded_from_cwd = from_cwd;
    filepath = path;
    enum SectionType { SEC_GLOBAL, SEC_DEFAULT_OPTIONS, SEC_COMPRESSION_METHODS, SEC_EXTERNAL, SEC_OTHER };
    SectionType sec = SEC_GLOBAL;
    std::string ext_current_sec;

    char line_buf[4096];
    while (fgets(line_buf, sizeof(line_buf), f)) {
      std::string raw_line(line_buf);
      std::string clean = strip_comment(raw_line);

      // Section header detection
      if (!clean.empty() && clean[0] == '[' && clean.find(']') != std::string::npos) {
        if (sec == SEC_EXTERNAL && !ext_current_sec.empty()) {
          external_compressor_sections.push_back(ext_current_sec);
          ext_current_sec.clear();
        }

        size_t close_bracket = clean.find(']');
        std::string section_name = trim(clean.substr(1, close_bracket - 1));
        std::string sec_lower = to_lower(section_name);

        if (sec_lower == "default options" || sec_lower == "options" || sec_lower == "general" || sec_lower == "settings") {
          sec = SEC_DEFAULT_OPTIONS;
        } else if (sec_lower == "compression methods") {
          sec = SEC_COMPRESSION_METHODS;
        } else if (sec_lower.find("external compressor:") == 0) {
          sec = SEC_EXTERNAL;
          ext_current_sec = clean + "\n";
        } else {
          sec = SEC_OTHER;
        }
        continue;
      }

      if (clean.empty() && sec != SEC_EXTERNAL)
        continue;

      if (sec == SEC_GLOBAL) {
        std::vector<std::string> opts = tokenize(clean);
        global_options.insert(global_options.end(), opts.begin(), opts.end());
      } else if (sec == SEC_DEFAULT_OPTIONS) {
        size_t eq = clean.find('=');
        if (eq != std::string::npos) {
          std::string left = trim(clean.substr(0, eq));
          std::string right = trim(clean.substr(eq + 1));
          std::string left_lower = to_lower(left);

          // Support key-value style configuration for nobitexact / bitexact:
          if (left_lower == "nobitexact" || left_lower == "max-ratio" || left_lower == "max_ratio") {
            std::string rv = to_lower(right);
            if (rv == "1" || rv == "true" || rv == "yes" || rv == "on" || rv.empty()) {
              global_options.push_back("-nobitexact");
            } else if (rv == "0" || rv == "false" || rv == "no" || rv == "off") {
              global_options.push_back("-nobitexact-");
            }
            continue;
          }
          if (left_lower == "bitexact") {
            std::string rv = to_lower(right);
            if (rv == "1" || rv == "true" || rv == "yes" || rv == "on" || rv.empty()) {
              global_options.push_back("-nobitexact-");
            } else if (rv == "0" || rv == "false" || rv == "no" || rv == "off") {
              global_options.push_back("-nobitexact");
            }
            continue;
          }
          if (left_lower == "mode") {
            std::string rv = to_lower(right);
            if (rv == "nobitexact" || rv == "max-ratio" || rv == "max_ratio") {
              global_options.push_back("-nobitexact");
            } else if (rv == "bitexact") {
              global_options.push_back("-nobitexact-");
            }
            continue;
          }

          std::vector<std::string> cmds = tokenize(to_lower(left));
          std::vector<std::string> opts = tokenize(right);
          if (!cmds.empty() && !opts.empty()) {
            DefaultRule rule;
            rule.commands = cmds;
            rule.options = opts;
            default_rules.push_back(rule);
          }
        } else if (clean[0] == '-') {
          // Bare option line like "-nobitexact" or "-mx" under [Default options]
          std::vector<std::string> opts = tokenize(clean);
          global_options.insert(global_options.end(), opts.begin(), opts.end());
        }
      } else if (sec == SEC_COMPRESSION_METHODS) {
        size_t eq = clean.find('=');
        if (eq != std::string::npos) {
          std::string alias = trim(clean.substr(0, eq));
          std::string val = trim(clean.substr(eq + 1));
          if (!alias.empty() && !val.empty()) {
            if (alias.find('#') != std::string::npos) {
              for (char d = '1'; d <= '9'; d++) {
                std::string k = replace_all(alias, "#", std::string(1, d));
                std::string v = replace_all(val, "#", std::string(1, d));
                compression_methods[to_lower(trim(k))] = trim(v);
              }
            } else {
              compression_methods[to_lower(alias)] = val;
            }
          }
        }
      } else if (sec == SEC_EXTERNAL) {
        ext_current_sec += raw_line;
      }
    }

    if (sec == SEC_EXTERNAL && !ext_current_sec.empty()) {
      external_compressor_sections.push_back(ext_current_sec);
      ext_current_sec.clear();
    }

    fclose(f);
    loaded = true;
    return true;
  }

  void register_external_compressors() const {
    if (loaded_from_cwd) {
      if (!external_compressor_sections.empty()) {
        fprintf(stderr, "WARNING: ignoring %u [External compressor] section(s) from untrusted CWD arc.ini (use -cfg ./arc.ini to trust)\n",
                (unsigned)external_compressor_sections.size());
      }
      return;
    }
    if (!filepath.empty()) {
      arcini_set_tool_dirs(make_abs_dir(dir_from_path(filepath.c_str())).c_str(), NULL);
    }
    if (external_compressor_sections.empty()) return;
    ClearExternalCompressorsTable();
    for (size_t i = 0; i < external_compressor_sections.size(); i++) {
      std::string sec = external_compressor_sections[i];
      arcini_add_ext_compressor((char*)sec.c_str());
    }
  }

  static bool command_matches(const std::string &rule_cmd, char cmd, const std::string &cmd_word) {
    if (rule_cmd == "*") return true;
    std::string rc = to_lower(rule_cmd);
    std::string cw = to_lower(cmd_word);
    if (!cw.empty() && rc == cw) return true;
    char c = (char)tolower((unsigned char)cmd);
    if (cmd == 'C' && (rc == "ch" || rc == "modify")) return true;
    if (cmd != 'C' && cmd != 'L' && c != ' ' && rc.size() == 1 && rc[0] == c) return true;
    if (rc == "arc") {
      // Matches archiver commands in arc: a, c, ch/modify, u, f, m, d, s
      return (c == 'a' || c == 'u' || c == 'f' || c == 'm' || c == 'd' || c == 's' || c == 'c');
    }
    if (rc == "unarc") {
      // Matches extractor commands in unarc: x, e, t, l, v, lt, lb, p
      return (c == 'x' || c == 'e' || c == 't' || c == 'l' || c == 'v' || cmd == 'L' || c == 'b' || c == 'p');
    }
    if (c == 'a' && (rc == "a" || rc == "add" || rc == "create")) return true;
    if (c == 'x' && (rc == "x" || rc == "extract")) return true;
    if (c == 'e' && rc == "e") return true;
    if (c == 't' && (rc == "t" || rc == "test")) return true;
    if (c == 'l' && (rc == "l" || rc == "list")) return true;
    if (c == 'v' && (rc == "v" || rc == "view")) return true;
    if (cmd == 'L' && rc == "lt") return true;
    if (c == 'u' && (rc == "u" || rc == "update")) return true;
    if (c == 'f' && (rc == "f" || rc == "freshen")) return true;
    if (c == 'm' && (rc == "m" || rc == "move")) return true;
    if (c == 'd' && (rc == "d" || rc == "delete")) return true;
    if (c == 's' && (rc == "s" || rc == "sfx")) return true;
    if (c == 'p' && rc == "p") return true;
    return false;
  }

  static bool is_known_two_token_unsafe_cwd_opt(const std::string &tok) {
    static const char *const kTwoTok[] = {
      "--cls-dir", "--cls-info",
#if defined(FREEARC_ENABLE_FPM) && !defined(FREEARC_SFX) && !defined(FREEARC_LIBRARY)
      "--fpm", "--fpm-dir", "--fpm-info",
#endif
      "--groups", "--crc-poly", "-cfg", "--config", "-w", "--work-dir",
      "-dp", "-ap", "-sfx", "--sfx", "-log", "--logfile",
      "-kf", "--keyfile", "-okf", "--old-keyfile", "-p", "-hp", "-op",
      "-z", "--comment", "--run"
    };
    for (size_t i = 0; i < sizeof(kTwoTok) / sizeof(kTwoTok[0]); i++) {
      if (strcasecmp(tok.c_str(), kTwoTok[i]) == 0)
        return true;
    }
    return false;
  }

  static bool is_safe_cwd_default_option(const std::string &tok, bool &takes_value) {
    takes_value = false;
    if (tok.size() < 2 || tok[0] != '-')
      return false;
    const char *s = tok.c_str();
    if (strcasecmp(s, "--") == 0)
      return false;
    if (strcasecmp(s, "--dictionary") == 0) {
      takes_value = true;
      return true;
    }
    if (strncasecmp(s, "--method=", 9) == 0 ||
        strncasecmp(s, "--dictionary=", 13) == 0 ||
        strcasecmp(s, "--storecompressed") == 0 ||
        strcasecmp(s, "--storecompressed-") == 0 ||
        strcasecmp(s, "--max-ratio") == 0 ||
        strcasecmp(s, "--nobitexact") == 0 ||
        strcasecmp(s, "--bitexact") == 0 ||
        strcasecmp(s, "--solid") == 0 ||
        strcasecmp(s, "--no-solid") == 0 ||
        strcasecmp(s, "--recurse") == 0 ||
        strcasecmp(s, "--no-recurse") == 0 ||
        strcasecmp(s, "--keep-time") == 0 ||
        strcasecmp(s, "--no-rr") == 0)
      return true;
    if (s[1] == '-')
      return false;
    /* Short options safe for untrusted CWD arc.ini (compression/filter/display only) */
    char c = (char)tolower((unsigned char)s[1]);
    if (c == 'm') {
      /* -m*, -mc*, -md*, -mm*, -ms*, -mt*, -mx, -max (must carry a value; bare -m/-mc/-md/-mt swallow next arg) */
      if (s[2] == '\0')
        return false;
      if ((strcasecmp(s, "-mc") == 0 || strcasecmp(s, "-md") == 0 ||
           strcasecmp(s, "-mt") == 0))
        return false;
      return true;
    }
    if (c == 's') {
      /* Strict allowlist: solid & size filters ONLY (never -sfx*, -srep*) */
      if (strncasecmp(s, "-sfx", 4) == 0 || strncasecmp(s, "-srep", 5) == 0)
        return false;
      if (strcasecmp(s, "-s") == 0 || strcasecmp(s, "-s+") == 0 ||
          strcasecmp(s, "-s-") == 0 || strcasecmp(s, "-se") == 0 ||
          strcasecmp(s, "-solid") == 0 || strcasecmp(s, "-s0") == 0 ||
          strcasecmp(s, "-s1") == 0 || strcasecmp(s, "-s2") == 0 ||
          strcasecmp(s, "-s7z") == 0 || strcasecmp(s, "-scab") == 0 ||
          strcasecmp(s, "-szip") == 0 || strcasecmp(s, "-sarj") == 0)
        return true;
      if (strcasecmp(s, "-sl") == 0 || strcasecmp(s, "-sm") == 0) {
        takes_value = true;
        return true;
      }
      if ((strncasecmp(s, "-sl", 3) == 0 || strncasecmp(s, "-sm", 3) == 0) &&
          s[3] != '\0')
        return true;
      if (s[2] == '=' && s[3] != '\0')
        return true;
      if (isdigit((unsigned char)s[2]))
        return true;
      return false;
    }
    if (c == 'r') {
      /* -r, -r+, -r-, -rr* */
      return (s[2] == '\0' || s[2] == '+' || s[2] == '-' ||
              tolower((unsigned char)s[2]) == 'r');
    }
    if (c == 'l') {
      /* -ld*, -lc* only with attached value (never -log, never bare -ld/-lc) */
      char c2 = (char)tolower((unsigned char)s[2]);
      return (c2 == 'd' || c2 == 'c') && s[3] != '\0';
    }
    if (c == 'd') {
      /* -ds* only (never -dp) */
      return (tolower((unsigned char)s[2]) == 's');
    }
    if (c == 'e') {
      /* -ep* only (never -ec) */
      return (tolower((unsigned char)s[2]) == 'p');
    }
    if (c == 'n') {
      /* -n<mask> / -nbx (never bare -n) */
      return s[2] != '\0';
    }
    if (c == 't') {
      /* -t, -tk, -tl */
      return (s[2] == '\0' || tolower((unsigned char)s[2]) == 'k' ||
              tolower((unsigned char)s[2]) == 'l');
    }
    if (c == 'i') {
      /* -i0/-i1/-i2/-i<mask> (never bare -i which swallows next arg) */
      return s[2] != '\0';
    }
    if (c == 'x')
      return s[2] != '\0';
    if (c == 'v')
      return isdigit((unsigned char)s[2]) || (s[2] == '=' && s[3] != '\0');
    if (c == 'q')
      return true;
    if (c == 'f' && tolower((unsigned char)s[2]) == 'b')
      return true;
    return false;
  }

  std::vector<std::string> get_default_options(char cmd, const std::string &cmd_word = "") const {
    std::vector<std::string> opts = global_options;
    for (size_t i = 0; i < default_rules.size(); i++) {
      const DefaultRule &rule = default_rules[i];
      bool matched = false;
      for (size_t j = 0; j < rule.commands.size(); j++) {
        if (command_matches(rule.commands[j], cmd, cmd_word)) {
          matched = true;
          break;
        }
      }
      if (matched) {
        opts.insert(opts.end(), rule.options.begin(), rule.options.end());
      }
    }
    if (loaded_from_cwd && !opts.empty()) {
      std::vector<std::string> filtered;
      filtered.reserve(opts.size());
      for (size_t i = 0; i < opts.size(); i++) {
        const std::string &tok = opts[i];
        bool takes_value = false;
        if (!is_safe_cwd_default_option(tok, takes_value)) {
          fprintf(stderr, "WARNING: ignoring '%s' from untrusted CWD arc.ini (use -cfg ./arc.ini to trust)\n",
                  tok.c_str());
          if (is_known_two_token_unsafe_cwd_opt(tok) && i + 1 < opts.size())
            i++;
          continue;
        }
        filtered.push_back(tok);
        if (takes_value) {
          if (i + 1 < opts.size() && !opts[i + 1].empty() && opts[i + 1][0] != '-') {
            filtered.push_back(opts[++i]);
          } else {
            fprintf(stderr, "WARNING: ignoring '%s' missing safe value from untrusted CWD arc.ini (use -cfg ./arc.ini to trust)\n",
                    tok.c_str());
            filtered.pop_back();
          }
        }
      }
      opts.swap(filtered);
    }
    return opts;
  }

  static std::string select_cpu_branch(const std::vector<std::string> &branches,
                                         int cpus, bool allow_empty_zero) {
    if (branches.empty())
      return "";
    int n = (int)branches.size();
    int idx = (cpus < 1) ? 0 : ((cpus >= n) ? (n - 1) : (cpus - 1));
    std::string chosen = trim(branches[idx]);
    if (chosen.empty() && (!allow_empty_zero || idx > 0)) {
      int k = idx;
      while (k > 0 && trim(branches[k]).empty())
        k--;
      chosen = trim(branches[k]);
    }
    return chosen;
  }

  static std::string expand_cpu_parens(const std::string &s, int cpus) {
    std::string cur = s;
    for (int pass = 0; pass < 16; pass++) {
      bool changed = false;
      std::string out;
      for (size_t i = 0; i < cur.size();) {
        if (cur[i] == '(') {
          int depth = 1;
          size_t j = i + 1;
          bool has_pipe = false;
          while (j < cur.size() && depth > 0) {
            if (cur[j] == '(')
              depth++;
            else if (cur[j] == ')')
              depth--;
            else if (cur[j] == '|' && depth == 1)
              has_pipe = true;
            j++;
          }
          if (depth == 0 && has_pipe) {
            std::string inside = cur.substr(i + 1, j - i - 2);
            std::vector<std::string> branches;
            size_t bstart = 0;
            int bd = 0;
            for (size_t k = 0; k <= inside.size(); k++) {
              if (k == inside.size() || (inside[k] == '|' && bd == 0)) {
                branches.push_back(inside.substr(bstart, k - bstart));
                bstart = k + 1;
              } else if (inside[k] == '(') {
                bd++;
              } else if (inside[k] == ')') {
                bd--;
              }
            }
            out += select_cpu_branch(branches, cpus, true);
            i = j;
            changed = true;
            continue;
          }
        }
        out += cur[i++];
      }
      cur.swap(out);
      if (!changed)
        break;
    }
    return cur;
  }

  static size_t find_top_level(const std::string &s, char ch, size_t start = 0) {
    int depth = 0;
    for (size_t i = start; i < s.size(); i++) {
      if (s[i] == '(')
        depth++;
      else if (s[i] == ')' && depth > 0)
        depth--;
      else if (s[i] == ch && depth == 0)
        return i;
    }
    return std::string::npos;
  }

  std::string resolve_method(const std::string &m_in, int cpus = 1, int depth = 0) const {
    if (m_in.empty() || depth > 16) return m_in;

    std::string m = expand_cpu_parens(m_in, cpus);

    // Top-level '|' CPU count selector: a | b (| c ...)
    if (find_top_level(m, '|') != std::string::npos) {
      std::vector<std::string> branches;
      size_t start = 0;
      while (start <= m.size()) {
        size_t pipe = find_top_level(m, '|', start);
        branches.push_back(pipe == std::string::npos ? m.substr(start) : m.substr(start, pipe - start));
        if (pipe == std::string::npos) break;
        start = pipe + 1;
      }
      std::string chosen = select_cpu_branch(branches, cpus, false);
      return chosen.empty() ? chosen : resolve_method(chosen, cpus, depth + 1);
    }

    // If compound method with '/', resolve each branch
    if (m.find('/') != std::string::npos) {
      std::string out;
      size_t start = 0;
      while (start < m.size()) {
        size_t slash = m.find('/', start);
        std::string part = (slash == std::string::npos) ? m.substr(start) : m.substr(start, slash - start);
        std::string tp = trim(part);
        size_t eq = tp.find('=');
        if (!out.empty()) out += " / ";
        if (eq != std::string::npos && !tp.empty() && tp[0] == '$') {
          std::string rhs = trim(tp.substr(eq + 1));
          out += trim(tp.substr(0, eq)) + "=" + (rhs.empty() ? std::string("") : resolve_method(rhs, cpus, depth + 1));
        } else {
          out += resolve_method(tp, cpus, depth + 1);
        }
        if (slash == std::string::npos) break;
        start = slash + 1;
      }
      return out;
    }

    // If compound method with '+', resolve each part
    if (m.find('+') != std::string::npos) {
      std::string out;
      size_t start = 0;
      while (start < m.size()) {
        size_t plus = m.find('+', start);
        std::string part = (plus == std::string::npos) ? m.substr(start) : m.substr(start, plus - start);
        if (!out.empty()) out += "+";
        out += resolve_method(trim(part), cpus, depth + 1);
        if (plus == std::string::npos) break;
        start = plus + 1;
      }
      return out;
    }

    // Direct lookup in compression_methods
    std::string m_key = to_lower(m);
    std::map<std::string, std::string>::const_iterator it = compression_methods.find(m_key);
    if (it != compression_methods.end()) {
      std::string rhs = to_lower(trim(it->second));
      bool self_ref = (rhs == m_key);
      if (!self_ref && m_key.size() < rhs.size() &&
          rhs.compare(0, m_key.size(), m_key) == 0 && rhs[m_key.size()] == ':')
        self_ref = true;
      if (!self_ref && m.size() < 1024 && it->second.size() < 1024) {
        return resolve_method(it->second, cpus, depth + 1);
      }
      return m;
    }

    // Prefix alias lookup with ':params' suffix (e.g. mylzma:32m)
    size_t colon = m.find(':');
    if (colon != std::string::npos) {
      std::string head = to_lower(m.substr(0, colon));
      it = compression_methods.find(head);
      if (it != compression_methods.end()) {
        std::string rhs = to_lower(trim(it->second));
        bool self_ref = (rhs == head) ||
            (head.size() < rhs.size() && rhs.compare(0, head.size(), head) == 0 && rhs[head.size()] == ':');
        if (self_ref) {
          return m;
        }
        std::string resolved_head = resolve_method(it->second, cpus, depth + 1);
        std::string expanded = resolved_head + m.substr(colon);
        if (expanded.size() > 1024)
          return m;
        if (to_lower(expanded) != m_key)
          return expanded;
      }
    }

    return m;
  }

  void print_config(FILE *out = stdout) const {
    fprintf(out, "\n;You can insert these lines into ARC.INI\n");
    fprintf(out, "[Compression methods]\n");
    fprintf(out, ";High-level method definitions\n");
    fprintf(out, "x  = 9\n");
    fprintf(out, "0  = storing\n");
    fprintf(out, "#  = #rep+exe+#xb / $obj=#b / $text=#t\n");
    fprintf(out, "#x = #xb/#xt\n");
    fprintf(out, "1  = tor:4\n");
    fprintf(out, "2  = rep:96m:256:c256+exe+tor:6 / $obj=rep:96m:256:c256+tor:6 / $text=grzip:m4:8m:32:h15 | ex2t\n");
    fprintf(out, "3  = rep:96m+exe+delta+3binary / $obj=rep:96m+delta+3binary / $text=dict:p:64m:85%%+lzp:64m:24:h20:92%%+grzip:m3:8m:l | ex3t\n");
    fprintf(out, "4  = 4x4:lzma:96m:normal:16:mc8\n");
    fprintf(out, "5  = 4x4:lzma:96m:normal:32:mc32\n");
    fprintf(out, "6  = rep:256m+exe+delta+lzma:32m:max\n");
    fprintf(out, "7  = rep:512m+exe+delta+lzma:64m:max\n");
    fprintf(out, "8  = rep:1024m+exe+delta+lzma:128m:max\n");
    fprintf(out, "9  = rep:2040m+exe+delta+lzma:254m:max\n");
    fprintf(out, "1x = tor:4\n");
    fprintf(out, "2x = tor:6\n");
    fprintf(out, "3x = lzma:96m:fast:32:mc4\n");
    fprintf(out, "4x = lzma:96m:normal:16:mc8\n");
    fprintf(out, "5x = lzma:96m:normal:32:mc32\n");
    fprintf(out, "6x = exe+delta+lzma:32m:max\n");
    fprintf(out, "7x = exe+delta+lzma:64m:max\n");
    fprintf(out, "8x = exe+delta+lzma:128m:max\n");
    fprintf(out, "9x = exe+delta+lzma:254m:max\n");
    fprintf(out, "#d = #rep+exe+#xb / $obj=#b / $text=dict+#b / $compressed = #$compressed / $wav = #x$wav / $bmp = #x$bmp\n");
    fprintf(out, "\n;Synonyms\n");
    fprintf(out, "bcj = exe\n");
    fprintf(out, "#bx = #xb\n");
    fprintf(out, "#tx = #xt\n");
    fprintf(out, "x#  = #x\n");
    fprintf(out, "copy = storing\n");
    fprintf(out, "\n;Multi-threading compression modes\n");
    fprintf(out, "xtor  = 4x4:tor\n");
    fprintf(out, "xlzma = 4x4:lzma\n");
    fprintf(out, "xppmd = 4x4:b7mb:ppmd\n");
    fprintf(out, "etor  = (|x)tor\n");
    fprintf(out, "elzma = (|x)lzma\n");
    fprintf(out, "eppmd = (|x)ppmd\n");
    fprintf(out, "ex1 = ex1b / $wav=mm:d1+ex1b:t0 / $bmp=mm:d1+ex1b:t0 / $compressed = 1$compressed\n");
    fprintf(out, "ex# = #rep+exe+ex#b / $obj=#rep+ex#b / $text=ex#t / $wav = #$wav / $bmp = #$bmp / $compressed = #$compressed\n");
    fprintf(out, "#ex = ex#\n");
    fprintf(out, "ex1b = ex1binary\n");
    fprintf(out, "ex2b = ex2binary\n");
    fprintf(out, "ex#b = delta + ex#binary\n");
    fprintf(out, "ex1binary = xtor:3:8mb\n");
    fprintf(out, "ex2binary = xtor:5\n");
    fprintf(out, "ex3binary = xlzma:96mb:fast:32:mc4\n");
    fprintf(out, "ex4binary = xlzma:96mb:normal:16:mc8\n");
    fprintf(out, "ex5binary = xlzma:96mb:normal:32:mc32\n");
    fprintf(out, "ex6binary = 4x4:i0:lzma:8mb:max\n");
    fprintf(out, "ex7binary = 4x4:i0:lzma:16mb:max\n");
    fprintf(out, "ex8binary = 4x4:i0:lzma:32mb:max\n");
    fprintf(out, "ex9binary = 4x4:i0:lzma:64mb:max\n");
    fprintf(out, "ex1t = ex1b\n");
    fprintf(out, "ex2t = grzip:m4\n");
    fprintf(out, "ex3t = grzip:m2\n");
    fprintf(out, "ex4t = grzip:m1\n");
    fprintf(out, "ex5t = dict:p:64m:80%%+lzp:64m:65:d1m:s32:h22:90%%+xppmd:8:96m\n");
    fprintf(out, "ex6t = dict:p:64m:80%%+lzp:80m:105:d1m:s32:h22:92%%+xppmd:12:192m\n");
    fprintf(out, "ex#t = dict:p:128m:80%%+lzp:160m:145:d1m:s32:h23:92%%+xppmd:16:384m\n");
    fprintf(out, "\n;Primitive methods\n");
    fprintf(out, "lzma = lzma:8m\n");
    fprintf(out, "tor  = tor:3\n");
    fprintf(out, "ppmd = ppmd:8:1m\n");
    fprintf(out, "exe  = exe\n");
    fprintf(out, "rep  = rep:64m\n");
    fprintf(out, "delta = delta\n");
    fprintf(out, "dict = dict\n");
    fprintf(out, "lzp  = lzp\n");
    fprintf(out, "mm   = mm\n");
    fprintf(out, "grzip = grzip:a\n");
    fprintf(out, "tta  = tta\n");

    if (!compression_methods.empty()) {
      fprintf(out, "\n;Custom compression methods from %s\n", filepath.c_str());
      for (std::map<std::string, std::string>::const_iterator it = compression_methods.begin();
           it != compression_methods.end(); ++it) {
        fprintf(out, "%s = %s\n", it->first.c_str(), it->second.c_str());
      }
    }
    if (!external_compressor_sections.empty()) {
      if (loaded_from_cwd) {
        fprintf(out, "\n;External compressor sections ignored (untrusted CWD arc.ini; use -cfg ./arc.ini to trust): %u\n",
                (unsigned)external_compressor_sections.size());
      } else {
        fprintf(out, "\n;External compressor sections loaded: %u\n", (unsigned)external_compressor_sections.size());
      }
    }
    fprintf(out, "\nAll OK\n");
  }
};

#endif // FREEARC_ARC_INI_H

