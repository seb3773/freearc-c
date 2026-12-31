/*
 * fpm-sign - FreeArc Plugin Module (FPM) for Minisign-compatible Ed25519
 *            archive signing & pre-extraction verification
 *
 * Zero external dependencies (pure C/C++11 header-only SHA-512, BLAKE2b, and
 * RFC 8032 Ed25519 in fpm/common/).
 *
 * Wire format: 100% compatible with jedisct1/minisign prehashed ("ED") mode:
 *   - Public key (.pub): 42 bytes base64 ("Ed" || key_id[8] || pk[32])
 *   - Secret key (.key): 158 bytes base64 unencrypted ("Ed" || "\0\0" || "B2" ||
 *       salt[32] || ops[8] || mem[8] || key_id[8] || sk[64] || blake2b_256[32])
 *   - Signature (.minisig):
 *       untrusted comment: signature from freearc-c fpm-sign
 *       <base64("ED" || key_id[8] || sig[64])>
 *       trusted comment: timestamp:<unix>\tfile:<name>[\t<comment>]
 *       <base64(Ed25519_Sign(sig[64] || trusted_comment_bytes))>
 *
 * Security notes:
 *   - On arc (a/m/M/u/f/d/j): hashes bytes in-flight via FPM_CAP_ARC_TAP
 *     (zero second disk read); writes .minisig only when exit_code == 0.
 *   - On unarc (x/e/t/l/v/p): verifies .minisig in FPM_ARCHIVE_BEGIN BEFORE
 *     any file is extracted; returns FPM_ACTION_ABORT on invalid/tampered sig.
 *   - Encrypted Minisign secret keys (kdf_alg="Sc" / scrypt) are rejected in
 *     v1 with a clear message (use an unencrypted key or `minisign -W`).
 *   - Generated secret keys are written with mode 0600 on POSIX, atomically,
 *     and refuse to overwrite existing files unless force=1.
 *
 * Options (via --fpm=sign:<opt1>,<opt2>... or ';' separated):
 *   mode=auto|sign|verify|keygen  Operation mode (default: auto)
 *   key=<path>                    Path to unencrypted Minisign secret key (.key)
 *   pub=<b64>                     Inline Minisign public key ("RW...")
 *   pubfile=<path>                Path to Minisign public key file (.pub)
 *   sig=<path>                    Explicit .minisig path (single-volume)
 *   keygen=<prefix>               Generate <prefix>.key & <prefix>.pub
 *   force=0|1                     Allow overwriting keys in keygen (default: 0)
 *   comment=<text>                Optional trusted comment suffix (no CR/LF)
 *   optional=0|1                  Verify: warn if .minisig missing (still fails if corrupt)
 *   stem=1|0                      Override --checksum-stem for single-volume .minisig
 *   eol=lf|crlf                   Line ending for generated files (default: lf)
 *   dry_run=0|1                   In keygen mode, stop cleanly in PRE_ADD (default: 1)
 */
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0600
#endif
#include <io.h>
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#endif

#include "../common/blake2b.h"
#include "../common/ed25519.h"
#include "../common/sha512.h"
#include "../fpm.h"

namespace {

enum SignMode {
  MODE_AUTO = 0,
  MODE_SIGN = 1,
  MODE_VERIFY = 2,
  MODE_KEYGEN = 3
};

static const size_t kMinisigPubRawLen = 42;     /* "Ed" + key_id[8] + pk[32] */
static const size_t kMinisigSecRawLen = 158;    /* "Ed" + kdf[2] + cksum[2] + salt[32] + ops[8] + mem[8] + id[8] + sk[64] + b2[32] */
static const size_t kMinisigSigRawLen = 74;     /* "ED" + key_id[8] + sig[64] */
static const size_t kMinisigGlobalSigLen = 64;  /* Ed25519 sig */
static const size_t kIoChunk = 256u * 1024u;
static const size_t kMaxSmallFile = 64u * 1024u;

struct VolHash {
  uint32_t volume_index;
  uint64_t bytes;
  uint8_t digest[64];
};

struct SignState {
  SignMode mode;
  std::string key_path;
  std::string pub_inline;
  std::string pub_file;
  std::string sig_path;
  std::string keygen_prefix;
  std::string comment;
  bool force;
  bool optional;
  bool use_crlf;
  bool dry_run;
  int stem_override; /* -1 inherit, 0 off, 1 on */

  /* Loaded secret key (zeroed in reset_secrets/FPM_DONE) */
  bool has_sk;
  uint8_t sk_id[8];
  uint8_t sk[64];

  /* Loaded public key */
  bool has_pk;
  uint8_t pk_id[8];
  uint8_t pk[32];

  /* Per-run streaming state */
  int32_t active_cmd;
  bool active_vol;
  uint32_t cur_vol_index;
  uint64_t cur_vol_bytes;
  uint64_t total_bytes;
  bool keygen_done;
  fpm_blake2b::Blake2b b2;
  std::vector<VolHash> vol_hashes;

  SignState()
      : mode(MODE_AUTO), force(false), optional(false), use_crlf(false),
        dry_run(true), stem_override(-1), has_sk(false), has_pk(false),
        active_cmd(0), active_vol(false), cur_vol_index(0), cur_vol_bytes(0), total_bytes(0),
        keygen_done(false), b2(64) {
    memset(sk_id, 0, sizeof(sk_id));
    memset(sk, 0, sizeof(sk));
    memset(pk_id, 0, sizeof(pk_id));
    memset(pk, 0, sizeof(pk));
  }

  void clear_secrets() {
    fpm_sha512::secure_zero(sk, sizeof(sk));
    fpm_sha512::secure_zero(sk_id, sizeof(sk_id));
    has_sk = false;
  }

  void reset_run() {
    active_vol = false;
    cur_vol_index = 0;
    cur_vol_bytes = 0;
    total_bytes = 0;
    keygen_done = false;
    b2.reset(64);
    vol_hashes.clear();
  }
};

static std::map<void *, SignState> *g_states = NULL;

static std::map<void *, SignState> &states() {
  if (!g_states)
    g_states = new std::map<void *, SignState>();
  return *g_states;
}

static void erase_state(void *inst) {
  if (!g_states)
    return;
  std::map<void *, SignState>::iterator it = g_states->find(inst);
  if (it != g_states->end()) {
    it->second.clear_secrets();
    g_states->erase(it);
  }
  if (g_states->empty()) {
    delete g_states;
    g_states = NULL;
  }
}

/* ---------------- UTF-8 file helpers ---------------- */

static FILE *open_utf8(const std::string &path, const char *mode) {
#ifdef _WIN32
  int wp = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
  int wm = MultiByteToWideChar(CP_UTF8, 0, mode, -1, NULL, 0);
  if (wp > 0 && wm > 0) {
    std::vector<wchar_t> wpath(wp), wmode(wm);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wpath[0], wp);
    MultiByteToWideChar(CP_UTF8, 0, mode, -1, &wmode[0], wm);
    return _wfopen(&wpath[0], &wmode[0]);
  }
#endif
  return fopen(path.c_str(), mode);
}

static bool file_exists_utf8(const std::string &path) {
  FILE *fp = open_utf8(path, "rb");
  if (!fp)
    return false;
  fclose(fp);
  return true;
}

static void remove_utf8(const std::string &path) {
#ifdef _WIN32
  int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
  if (wn > 0) {
    std::vector<wchar_t> wp(wn);
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &wp[0], wn);
    DeleteFileW(&wp[0]);
    return;
  }
  DeleteFileA(path.c_str());
#else
  unlink(path.c_str());
#endif
}

#ifdef _WIN32
static std::wstring utf8_to_wide(const std::string &path) {
  int wlen = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, NULL, 0);
  if (wlen <= 1)
    return std::wstring();
  std::wstring out((size_t)(wlen - 1), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, &out[0], wlen);
  return out;
}
#endif

static bool write_all_atomic(const std::string &dst, const std::string &data,
                             bool secret_mode) {
#ifdef _WIN32
  static volatile LONG g_tmp_seq = 0L;
  long seq = InterlockedIncrement(&g_tmp_seq);
  char uniq[64];
  snprintf(uniq, sizeof(uniq), ".tmp.%lu.%llu.%ld",
           (unsigned long)GetCurrentProcessId(),
           (unsigned long long)GetTickCount64(), seq);
  std::string tmp = dst + uniq;
  std::wstring wtmp = utf8_to_wide(tmp);
  std::wstring wdst = utf8_to_wide(dst);
  if (wtmp.empty() || wdst.empty())
    return false;
  HANDLE h = CreateFileW(wtmp.c_str(), GENERIC_WRITE, 0, NULL,
                         CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE)
    return false;
  bool ok = true;
  size_t off = 0;
  while (off < data.size()) {
    DWORD chunk = (data.size() - off > 0x40000000u)
                      ? 0x40000000u
                      : (DWORD)(data.size() - off);
    DWORD wr = 0;
    if (!WriteFile(h, data.data() + off, chunk, &wr, NULL) || wr != chunk) {
      ok = false;
      break;
    }
    off += (size_t)wr;
  }
  if (ok && !FlushFileBuffers(h))
    ok = false;
  if (!CloseHandle(h))
    ok = false;
  DWORD attr = GetFileAttributesW(wdst.c_str());
  if (attr != INVALID_FILE_ATTRIBUTES &&
      (attr & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)))
    ok = false;
  if (!ok || !MoveFileExW(wtmp.c_str(), wdst.c_str(),
                          MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(wtmp.c_str());
    return false;
  }
  (void)secret_mode;
  return true;
#else
  std::string tmp = dst + ".tmp.XXXXXX";
  std::vector<char> tmpl(tmp.begin(), tmp.end());
  tmpl.push_back('\0');
  int fd = mkstemp(&tmpl[0]);
  if (fd < 0)
    return false;
  tmp.assign(&tmpl[0]);
  (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
  (void)fchmod(fd, secret_mode ? 0600 : 0644);
  FILE *fp = fdopen(fd, "wb");
  if (!fp) {
    close(fd);
    unlink(tmp.c_str());
    return false;
  }
  bool ok = (data.empty() ||
             fwrite(data.data(), 1, data.size(), fp) == data.size());
  if (ok && fflush(fp) != 0)
    ok = false;
  if (ok && fsync(fileno(fp)) != 0)
    ok = false;
  if (fclose(fp) != 0)
    ok = false;
  if (!ok || rename(tmp.c_str(), dst.c_str()) != 0) {
    remove_utf8(tmp);
    return false;
  }
  return true;
#endif
}

static bool read_small_file(const std::string &path, std::string &out) {
  FILE *fp = open_utf8(path, "rb");
  if (!fp)
    return false;
  out.clear();
  char buf[4096];
  for (;;) {
    size_t n = fread(buf, 1, sizeof(buf), fp);
    if (n > 0) {
      if (out.size() + n > kMaxSmallFile) {
        fclose(fp);
        out.clear();
        return false;
      }
      out.append(buf, n);
    }
    if (n < sizeof(buf)) {
      if (ferror(fp)) {
        fclose(fp);
        out.clear();
        return false;
      }
      break;
    }
  }
  fclose(fp);
  return true;
}

/* ---------------- Strict RFC 4648 Base64 ---------------- */

static std::string b64_encode(const uint8_t *src, size_t len) {
  static const char kTab[65] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((len + 2) / 3) * 4);
  for (size_t i = 0; i < len; i += 3) {
    uint32_t v = ((uint32_t)src[i]) << 16;
    if (i + 1 < len)
      v |= ((uint32_t)src[i + 1]) << 8;
    if (i + 2 < len)
      v |= (uint32_t)src[i + 2];
    out.push_back(kTab[(v >> 18) & 63]);
    out.push_back(kTab[(v >> 12) & 63]);
    out.push_back((i + 1 < len) ? kTab[(v >> 6) & 63] : '=');
    out.push_back((i + 2 < len) ? kTab[v & 63] : '=');
  }
  return out;
}

static int b64_val(unsigned char c) {
  if (c >= 'A' && c <= 'Z')
    return (int)(c - 'A');
  if (c >= 'a' && c <= 'z')
    return (int)(c - 'a' + 26);
  if (c >= '0' && c <= '9')
    return (int)(c - '0' + 52);
  if (c == '+')
    return 62;
  if (c == '/')
    return 63;
  return -1;
}

static bool b64_decode(const std::string &in, std::vector<uint8_t> &out) {
  out.clear();
  if (in.empty() || (in.size() % 4) != 0)
    return false;
  out.reserve((in.size() / 4) * 3);
  for (size_t i = 0; i < in.size(); i += 4) {
    char c0 = in[i], c1 = in[i + 1], c2 = in[i + 2], c3 = in[i + 3];
    int v0 = b64_val((unsigned char)c0);
    int v1 = b64_val((unsigned char)c1);
    if (v0 < 0 || v1 < 0)
      return false;
    bool last = (i + 4 == in.size());
    if (c2 == '=') {
      if (!last || c3 != '=' || (v1 & 0x0f) != 0)
        return false;
      out.push_back((uint8_t)((v0 << 2) | (v1 >> 4)));
    } else if (c3 == '=') {
      int v2 = b64_val((unsigned char)c2);
      if (!last || v2 < 0 || (v2 & 0x03) != 0)
        return false;
      out.push_back((uint8_t)((v0 << 2) | (v1 >> 4)));
      out.push_back((uint8_t)(((v1 & 0x0f) << 4) | (v2 >> 2)));
    } else {
      int v2 = b64_val((unsigned char)c2);
      int v3 = b64_val((unsigned char)c3);
      if (v2 < 0 || v3 < 0)
        return false;
      out.push_back((uint8_t)((v0 << 2) | (v1 >> 4)));
      out.push_back((uint8_t)(((v1 & 0x0f) << 4) | (v2 >> 2)));
      out.push_back((uint8_t)(((v2 & 0x03) << 6) | v3));
    }
  }
  return true;
}

static void trim_inplace(std::string &s) {
  while (!s.empty() && isspace((unsigned char)s[0]))
    s.erase(0, 1);
  while (!s.empty() && isspace((unsigned char)s[s.size() - 1]))
    s.erase(s.size() - 1, 1);
}

static std::string to_lower_copy(const std::string &s) {
  std::string out = s;
  for (size_t i = 0; i < out.size(); i++)
    out[i] = (char)tolower((unsigned char)out[i]);
  return out;
}

static std::string base_name_of(const std::string &path) {
  if (path.empty())
    return "archive";
  size_t sl = path.find_last_of("/\\");
  return (sl == std::string::npos) ? path : path.substr(sl + 1);
}

static std::string hex_id_upper(const uint8_t id[8]) {
  static const char kHex[17] = "0123456789ABCDEF";
  std::string s;
  s.reserve(16);
  for (int i = 7; i >= 0; --i) { /* Minisign prints key_id little-endian as hex */
    s.push_back(kHex[(id[i] >> 4) & 0xf]);
    s.push_back(kHex[id[i] & 0xf]);
  }
  return s;
}

static std::vector<std::string> split_lines(const std::string &txt) {
  std::vector<std::string> lines;
  size_t pos = 0;
  while (pos < txt.size()) {
    size_t nl = txt.find('\n', pos);
    std::string ln = (nl == std::string::npos) ? txt.substr(pos)
                                               : txt.substr(pos, nl - pos);
    if (!ln.empty() && ln[ln.size() - 1] == '\r')
      ln.erase(ln.size() - 1);
    lines.push_back(ln);
    if (nl == std::string::npos)
      break;
    pos = nl + 1;
  }
  return lines;
}

/* ---------------- OS CSPRNG ---------------- */

static bool random_bytes(uint8_t *out, size_t len) {
#ifdef _WIN32
  HMODULE adv = LoadLibraryA("advapi32.dll");
  if (!adv)
    return false;
  typedef BOOLEAN(WINAPI * RtlGenRandomFn)(PVOID, ULONG);
  RtlGenRandomFn fn =
      (RtlGenRandomFn)(void *)GetProcAddress(adv, "SystemFunction036");
  bool ok = (fn && fn(out, (ULONG)len) != 0);
  FreeLibrary(adv);
  return ok;
#else
  int fd = open("/dev/urandom", O_RDONLY);
  if (fd < 0)
    return false;
  size_t got = 0;
  while (got < len) {
    ssize_t r = read(fd, out + got, len - got);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      close(fd);
      return false;
    }
    if (r == 0) {
      close(fd);
      return false;
    }
    got += (size_t)r;
  }
  close(fd);
  return true;
#endif
}

/* ---------------- Minisign format parsers & writers ---------------- */

static bool parse_pubkey_b64(const std::string &b64, uint8_t id_out[8],
                             uint8_t pk_out[32], std::string &err) {
  std::vector<uint8_t> raw;
  if (!b64_decode(b64, raw) || raw.size() != kMinisigPubRawLen) {
    err = "invalid minisign public key encoding";
    return false;
  }
  if (raw[0] != 'E' || raw[1] != 'd') {
    err = "unsupported public key algorithm (expected 'Ed')";
    return false;
  }
  memcpy(id_out, &raw[2], 8);
  memcpy(pk_out, &raw[10], 32);
  return true;
}

static bool load_pubkey(SignState &st, std::string &err) {
  if (!st.pub_inline.empty()) {
    if (!parse_pubkey_b64(st.pub_inline, st.pk_id, st.pk, err))
      return false;
    st.has_pk = true;
    return true;
  }
  if (st.pub_file.empty()) {
    err = "verify mode requires pub=<b64> or pubfile=<path>";
    return false;
  }
  std::string txt;
  if (!read_small_file(st.pub_file, txt)) {
    err = "cannot read public key file: " + st.pub_file;
    return false;
  }
  std::vector<std::string> lines = split_lines(txt);
  if (lines.size() < 2 || lines[0].compare(0, 19, "untrusted comment: ") != 0) {
    err = "invalid minisign public key file format";
    return false;
  }
  std::string b64 = lines[1];
  trim_inplace(b64);
  if (!parse_pubkey_b64(b64, st.pk_id, st.pk, err))
    return false;
  st.has_pk = true;
  return true;
}

static bool load_seckey(SignState &st, std::string &err) {
  if (st.key_path.empty()) {
    err = "sign mode requires key=<path>";
    return false;
  }
  std::string txt;
  if (!read_small_file(st.key_path, txt)) {
    err = "cannot read secret key file: " + st.key_path;
    return false;
  }
  std::vector<std::string> lines = split_lines(txt);
  if (lines.size() < 2 || lines[0].compare(0, 19, "untrusted comment: ") != 0) {
    fpm_sha512::secure_zero(&txt[0], txt.size());
    err = "invalid minisign secret key file format";
    return false;
  }
  std::string b64 = lines[1];
  trim_inplace(b64);
  std::vector<uint8_t> raw;
  bool dec_ok = b64_decode(b64, raw);
  fpm_sha512::secure_zero(&txt[0], txt.size());
  fpm_sha512::secure_zero(&b64[0], b64.size());
  if (!dec_ok || raw.size() != kMinisigSecRawLen) {
    if (!raw.empty())
      fpm_sha512::secure_zero(&raw[0], raw.size());
    err = "invalid minisign secret key encoding";
    return false;
  }
  if (raw[0] != 'E' || raw[1] != 'd') {
    fpm_sha512::secure_zero(&raw[0], raw.size());
    err = "unsupported secret key algorithm (expected 'Ed')";
    return false;
  }
  if (raw[2] == 'S' && raw[3] == 'c') {
    fpm_sha512::secure_zero(&raw[0], raw.size());
    err = "encrypted minisign secret keys (scrypt) are not supported in v1; use an unencrypted key (minisign -W)";
    return false;
  }
  if (raw[2] != 0 || raw[3] != 0) {
    fpm_sha512::secure_zero(&raw[0], raw.size());
    err = "unsupported secret key kdf algorithm";
    return false;
  }
  if (raw[4] != 'B' || raw[5] != '2') {
    fpm_sha512::secure_zero(&raw[0], raw.size());
    err = "unsupported secret key checksum algorithm (expected 'B2')";
    return false;
  }
  /* Verify BLAKE2b-256("Ed" || key_id[8] || sk[64]) == cksum[32]. */
  uint8_t chk_in[2 + 8 + 64];
  uint8_t chk_out[32];
  chk_in[0] = 'E';
  chk_in[1] = 'd';
  memcpy(chk_in + 2, &raw[54], 72);
  fpm_blake2b::hash(chk_in, sizeof(chk_in), chk_out, 32);
  uint32_t diff = 0;
  for (size_t i = 0; i < 32; i++)
    diff |= (uint32_t)(chk_out[i] ^ raw[126 + i]);
  fpm_sha512::secure_zero(chk_in, sizeof(chk_in));
  if (diff != 0) {
    fpm_sha512::secure_zero(&raw[0], raw.size());
    err = "minisign secret key checksum mismatch";
    return false;
  }

  uint8_t derived_sk[64], derived_pk[32];
  fpm_ed25519::keypair_from_seed(&raw[62], derived_sk, derived_pk);
  uint32_t ptdiff = 0;
  for (size_t i = 0; i < 32; i++)
    ptdiff |= (uint32_t)(derived_pk[i] ^ raw[94 + i]);
  fpm_sha512::secure_zero(derived_sk, sizeof(derived_sk));
  if (ptdiff != 0) {
    fpm_sha512::secure_zero(&raw[0], raw.size());
    err = "minisign secret key public part mismatch";
    return false;
  }

  memcpy(st.sk_id, &raw[54], 8);
  memcpy(st.sk, &raw[62], 64);
  st.has_sk = true;
  fpm_sha512::secure_zero(&raw[0], raw.size());
  return true;
}

static bool generate_keypair_files(const SignState &st, std::string &err,
                                   std::string &out_id_hex) {
  if (st.keygen_prefix.empty()) {
    err = "keygen requires a file prefix (keygen=<prefix>)";
    return false;
  }
  std::string sk_path = st.keygen_prefix + ".key";
  std::string pk_path = st.keygen_prefix + ".pub";
  if (!st.force && (file_exists_utf8(sk_path) || file_exists_utf8(pk_path))) {
    err = "refusing to overwrite existing key file (use force=1 to overwrite)";
    return false;
  }

  uint8_t seed[32], id[8], sk[64], pk[32];
  if (!random_bytes(seed, sizeof(seed)) || !random_bytes(id, sizeof(id))) {
    fpm_sha512::secure_zero(seed, sizeof(seed));
    err = "failed to read cryptographic random bytes";
    return false;
  }
  fpm_ed25519::keypair_from_seed(seed, sk, pk);
  fpm_sha512::secure_zero(seed, sizeof(seed));
  out_id_hex = hex_id_upper(id);

  uint8_t sec_raw[kMinisigSecRawLen];
  memset(sec_raw, 0, sizeof(sec_raw));
  sec_raw[0] = 'E';
  sec_raw[1] = 'd';
  sec_raw[2] = 0; /* unencrypted */
  sec_raw[3] = 0;
  sec_raw[4] = 'B';
  sec_raw[5] = '2';
  memcpy(sec_raw + 54, id, 8);
  memcpy(sec_raw + 62, sk, 64);
  uint8_t chk_in[2 + 8 + 64];
  chk_in[0] = 'E';
  chk_in[1] = 'd';
  memcpy(chk_in + 2, id, 8);
  memcpy(chk_in + 10, sk, 64);
  fpm_blake2b::hash(chk_in, sizeof(chk_in), sec_raw + 126, 32);
  fpm_sha512::secure_zero(chk_in, sizeof(chk_in));
  fpm_sha512::secure_zero(sk, sizeof(sk));

  uint8_t pub_raw[kMinisigPubRawLen];
  pub_raw[0] = 'E';
  pub_raw[1] = 'd';
  memcpy(pub_raw + 2, id, 8);
  memcpy(pub_raw + 10, pk, 32);

  const char *eol = st.use_crlf ? "\r\n" : "\n";
  std::string sec_b64 = b64_encode(sec_raw, sizeof(sec_raw));
  std::string sec_txt = std::string("untrusted comment: minisign unencrypted secret key ") +
                        out_id_hex + eol + sec_b64 + eol;
  fpm_sha512::secure_zero(&sec_b64[0], sec_b64.size());
  std::string pub_txt = std::string("untrusted comment: minisign public key ") +
                        out_id_hex + eol + b64_encode(pub_raw, sizeof(pub_raw)) + eol;
  fpm_sha512::secure_zero(sec_raw, sizeof(sec_raw));

  bool ok_sk = write_all_atomic(sk_path, sec_txt, true);
  fpm_sha512::secure_zero(&sec_txt[0], sec_txt.size());
  if (!ok_sk) {
    err = "cannot write secret key file: " + sk_path;
    return false;
  }
  if (!write_all_atomic(pk_path, pub_txt, false)) {
    remove_utf8(sk_path);
    err = "cannot write public key file: " + pk_path;
    return false;
  }
  return true;
}

static bool write_minisig(const SignState &st, const std::string &dst,
                          const uint8_t digest[64], const std::string &arc_name,
                          size_t total_vols, std::string &err) {
  uint8_t sig_raw[kMinisigSigRawLen];
  sig_raw[0] = 'E';
  sig_raw[1] = 'D'; /* prehashed BLAKE2b-512 */
  memcpy(sig_raw + 2, st.sk_id, 8);
  fpm_ed25519::sign_detached(sig_raw + 10, digest, 64, st.sk);

  char ts_buf[32];
  snprintf(ts_buf, sizeof(ts_buf), "%lld", (long long)time(NULL));
  std::string trusted_body = std::string("timestamp:") + ts_buf + "\tfile:" +
                             base_name_of(arc_name);
  if (total_vols > 1) {
    char vb[32];
    snprintf(vb, sizeof(vb), "\tvolumes:%zu", total_vols);
    trusted_body += vb;
  }
  if (!st.comment.empty())
    trusted_body += "\t" + st.comment;

  std::vector<uint8_t> gmsg(64 + trusted_body.size());
  memcpy(&gmsg[0], sig_raw + 10, 64);
  if (!trusted_body.empty())
    memcpy(&gmsg[64], trusted_body.data(), trusted_body.size());
  uint8_t gsig[kMinisigGlobalSigLen];
  fpm_ed25519::sign_detached(gsig, &gmsg[0], gmsg.size(), st.sk);

  const char *eol = st.use_crlf ? "\r\n" : "\n";
  std::string out = std::string("untrusted comment: signature from freearc-c fpm-sign") +
                    eol + b64_encode(sig_raw, sizeof(sig_raw)) + eol +
                    "trusted comment: " + trusted_body + eol +
                    b64_encode(gsig, sizeof(gsig)) + eol;
  if (!write_all_atomic(dst, out, false)) {
    err = "cannot write signature file: " + dst;
    return false;
  }
  return true;
}

static bool hash_file_blake2b512(const std::string &path, uint8_t out[64],
                                 uint64_t *size_out) {
  FILE *fp = open_utf8(path, "rb");
  if (!fp)
    return false;
  fpm_blake2b::Blake2b b2(64);
  std::vector<uint8_t> buf(kIoChunk);
  uint64_t total = 0;
  for (;;) {
    size_t n = fread(&buf[0], 1, buf.size(), fp);
    if (n > 0) {
      b2.update(&buf[0], n);
      total += (uint64_t)n;
    }
    if (n < buf.size()) {
      if (ferror(fp)) {
        fclose(fp);
        return false;
      }
      break;
    }
  }
  fclose(fp);
  b2.finalize(out);
  if (size_out)
    *size_out = total;
  return true;
}

static bool verify_minisig_file(const SignState &st, const std::string &arc_path,
                                const std::string &sig_path,
                                std::string &trusted_out, std::string &err) {
  std::string txt;
  if (!read_small_file(sig_path, txt)) {
    err = "cannot read signature file: " + sig_path;
    return false;
  }
  std::vector<std::string> lines = split_lines(txt);
  if (lines.size() < 4 ||
      lines[0].compare(0, 19, "untrusted comment: ") != 0 ||
      lines[2].compare(0, 17, "trusted comment: ") != 0) {
    err = "invalid minisign signature file format";
    return false;
  }
  std::string sig_b64 = lines[1];
  std::string gsig_b64 = lines[3];
  trim_inplace(sig_b64);
  trim_inplace(gsig_b64);
  std::string trusted_body = lines[2].substr(17);

  std::vector<uint8_t> sig_raw, gsig_raw;
  if (!b64_decode(sig_b64, sig_raw) || sig_raw.size() != kMinisigSigRawLen ||
      !b64_decode(gsig_b64, gsig_raw) ||
      gsig_raw.size() != kMinisigGlobalSigLen) {
    err = "invalid minisign signature base64 encoding";
    return false;
  }
  if (sig_raw[0] != 'E' || sig_raw[1] != 'D') {
    err = "unsupported signature algorithm (expected prehashed 'ED')";
    return false;
  }
  uint32_t id_diff = 0;
  for (size_t i = 0; i < 8; i++)
    id_diff |= (uint32_t)(sig_raw[2 + i] ^ st.pk_id[i]);
  if (id_diff != 0) {
    err = "signature key ID mismatch (expected " + hex_id_upper(st.pk_id) +
          ", got " + hex_id_upper(&sig_raw[2]) + ")";
    return false;
  }

  uint8_t digest[64];
  uint64_t fsz = 0;
  if (!hash_file_blake2b512(arc_path, digest, &fsz)) {
    err = "cannot read archive for signature verification: " + arc_path;
    return false;
  }
  if (!fpm_ed25519::verify_detached(&sig_raw[10], digest, 64, st.pk)) {
    err = "signature verification FAILED (archive modified or wrong key)";
    return false;
  }

  std::vector<uint8_t> gmsg(64 + trusted_body.size());
  memcpy(&gmsg[0], &sig_raw[10], 64);
  if (!trusted_body.empty())
    memcpy(&gmsg[64], trusted_body.data(), trusted_body.size());
  if (!fpm_ed25519::verify_detached(&gsig_raw[0], &gmsg[0], gmsg.size(),
                                    st.pk)) {
    err = "trusted comment global signature verification FAILED";
    return false;
  }
  trusted_out = trusted_body;
  return true;
}

static void flush_current_volume(SignState &st) {
  if (!st.active_vol)
    return;
  VolHash vh;
  vh.volume_index = st.cur_vol_index;
  vh.bytes = st.cur_vol_bytes;
  st.b2.finalize(vh.digest);
  st.vol_hashes.push_back(vh);
  st.b2.reset(64);
  st.cur_vol_bytes = 0;
  st.active_vol = false;
}

static std::string sidecar_path_for(FPM_CALLBACK cb, void *inst,
                                    const char *arc_path,
                                    const SignState &st, bool allow_out) {
  if (allow_out && !st.sig_path.empty())
    return st.sig_path;
  if (st.stem_override < 0) {
    char buf[4096];
    strncpy(buf, ".minisig", sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    int n = cb(inst, FPM_CB_GET_SIDECAR_PATH, buf, (int64_t)sizeof(buf));
    if (n > 0)
      return std::string(buf);
  }
  std::string base = (arc_path && *arc_path) ? arc_path : "archive";
  if (st.stem_override == 1) {
    size_t sl = base.find_last_of("/\\");
    size_t dot = base.find_last_of('.');
    if (dot != std::string::npos && (sl == std::string::npos || dot > sl)) {
      std::string ext = base.substr(dot);
      if (ext.size() == 4 &&
          (ext[1] == 'a' || ext[1] == 'A') &&
          (ext[2] == 'r' || ext[2] == 'R') &&
          (ext[3] == 'c' || ext[3] == 'C'))
        base.resize(dot);
    }
  }
  return base + ".minisig";
}

static std::string resolve_verify_arc_path(const FpmArchiveInfo *info) {
  if (!info->archive_path || !info->archive_path[0])
    return "";
  std::string ap(info->archive_path);
  if (!file_exists_utf8(ap) && file_exists_utf8(ap + ".001"))
    return ap + ".001";
  return ap;
}

static std::string resolve_verify_sig_path(FPM_CALLBACK cb, void *inst,
                                           const FpmArchiveInfo *info,
                                           const SignState &st) {
  if (!st.sig_path.empty())
    return st.sig_path;
  std::vector<std::string> cands;
  std::string arc_file = resolve_verify_arc_path(info);
  if (!arc_file.empty())
    cands.push_back(arc_file + ".minisig");
  if (info->archive_path && info->archive_path[0] &&
      arc_file != info->archive_path)
    cands.push_back(std::string(info->archive_path) + ".minisig");
  cands.push_back(sidecar_path_for(cb, inst, info->archive_path, st, false));
  for (size_t i = 0; i < cands.size(); i++) {
    if (file_exists_utf8(cands[i]))
      return cands[i];
  }
  return cands.empty() ? std::string() : cands[0];
}

/* ---------------- Parameter parser ---------------- */

static bool parse_bool(const std::string &v, bool &out) {
  std::string lv = to_lower_copy(v);
  if (lv == "1" || lv == "true" || lv == "yes" || lv == "on") {
    out = true;
    return true;
  }
  if (lv == "0" || lv == "false" || lv == "no" || lv == "off") {
    out = false;
    return true;
  }
  return false;
}

static bool has_ctl_crlf(const std::string &s) {
  for (size_t i = 0; i < s.size(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (c == '\r' || c == '\n' || c == '\0')
      return true;
  }
  return false;
}

static bool parse_params(const char *params, SignState &st, std::string &err) {
  if (!params || !*params)
    return true;
  std::string s(params);
  char delim = (s.find(';') != std::string::npos) ? ';' : ',';
  size_t pos = 0;
  while (pos < s.size()) {
    size_t sep = s.find(delim, pos);
    std::string tok = (sep == std::string::npos) ? s.substr(pos)
                                                 : s.substr(pos, sep - pos);
    pos = (sep == std::string::npos) ? s.size() : sep + 1;
    trim_inplace(tok);
    if (tok.empty())
      continue;
    size_t eq = tok.find('=');
    if (eq == std::string::npos) {
      std::string lt = to_lower_copy(tok);
      if (lt == "sign")
        st.mode = MODE_SIGN;
      else if (lt == "verify")
        st.mode = MODE_VERIFY;
      else if (lt == "force")
        st.force = true;
      else if (lt == "optional")
        st.optional = true;
      else if (lt == "dry_run")
        st.dry_run = true;
      else if (lt == "stem")
        st.stem_override = 1;
      else if (lt == "crlf")
        st.use_crlf = true;
      else if (lt == "lf")
        st.use_crlf = false;
      else {
        err = "unexpected option token '" + tok + "'";
        return false;
      }
      continue;
    }
    std::string k = to_lower_copy(tok.substr(0, eq));
    std::string v = tok.substr(eq + 1);
    trim_inplace(k);
    trim_inplace(v);
    bool b = false;
    if (k == "mode") {
      std::string lv = to_lower_copy(v);
      if (lv == "auto")
        st.mode = MODE_AUTO;
      else if (lv == "sign")
        st.mode = MODE_SIGN;
      else if (lv == "verify")
        st.mode = MODE_VERIFY;
      else if (lv == "keygen")
        st.mode = MODE_KEYGEN;
      else {
        err = "invalid mode value (expected auto|sign|verify|keygen)";
        return false;
      }
    } else if (k == "key" || k == "sec") {
      st.key_path = v;
    } else if (k == "pub" || k == "pubkey") {
      st.pub_inline = v;
    } else if (k == "pubfile") {
      st.pub_file = v;
    } else if (k == "sig" || k == "out") {
      st.sig_path = v;
    } else if (k == "keygen") {
      st.keygen_prefix = v;
      if (st.mode == MODE_AUTO)
        st.mode = MODE_KEYGEN;
    } else if (k == "comment") {
      if (has_ctl_crlf(v) || v.size() > 512) {
        err = "invalid comment (max 512 chars, no CR/LF/NUL)";
        return false;
      }
      st.comment = v;
    } else if (k == "force") {
      if (!parse_bool(v, st.force)) {
        err = "invalid force value (expected 0|1)";
        return false;
      }
    } else if (k == "optional") {
      if (!parse_bool(v, st.optional)) {
        err = "invalid optional value (expected 0|1)";
        return false;
      }
    } else if (k == "stem") {
      if (!parse_bool(v, b)) {
        err = "invalid stem value (expected 0|1)";
        return false;
      }
      st.stem_override = b ? 1 : 0;
    } else if (k == "eol") {
      std::string lv = to_lower_copy(v);
      if (lv == "crlf" || lv == "win" || lv == "dos")
        st.use_crlf = true;
      else if (lv == "lf" || lv == "unix")
        st.use_crlf = false;
      else {
        err = "invalid eol value (expected lf|crlf)";
        return false;
      }
    } else if (k == "dry_run") {
      if (!parse_bool(v, st.dry_run)) {
        err = "invalid dry_run value (expected 0|1)";
        return false;
      }
    } else {
      err = "unknown option '" + k + "'";
      return false;
    }
  }
  return true;
}

static SignMode effective_mode(const SignState &st, int32_t cmd) {
  if (st.mode != MODE_AUTO)
    return st.mode;
  if (!st.keygen_prefix.empty())
    return MODE_KEYGEN;
  if (cmd == 'l' || cmd == 'v' || cmd == 't' || cmd == 'x' || cmd == 'e' ||
      cmd == 'p')
    return MODE_VERIFY;
  if (!st.key_path.empty())
    return MODE_SIGN;
  if (!st.pub_inline.empty() || !st.pub_file.empty())
    return MODE_VERIFY;
  return MODE_SIGN;
}

} /* namespace */

extern "C" FPM_EXPORT int __cdecl FpmMain(int operation, FPM_CALLBACK callback,
                                          void *instance) {
  if (!callback)
    return FPM_ERROR_INVALID_PARAM;

  switch (operation) {
  case FPM_INIT: {
    SignState &st = states()[instance];
    st = SignState();
    callback(instance, FPM_CB_SET_ID, (void *)"sign", 0);
    callback(instance, FPM_CB_SET_VERSION, (void *)"1.0.0", 0);
    callback(instance, FPM_CB_SET_DESC,
             (void *)"Minisign-compatible Ed25519 archive signing & pre-extraction verification",
             0);
    callback(instance, FPM_CB_SET_HELP, (void *)"Usage: --fpm=sign[:opt1;opt2;...]\n  mode=auto|sign|verify|keygen  Operation mode (default: auto)\n  key=<path>          Unencrypted Minisign .key for signing (alias: sec)\n  pub=<b64>           Inline Minisign public key (alias: pubkey)\n  pubfile=<path>      Minisign .pub file for verification\n  sig=<path>          Explicit .minisig path (alias: out)\n  keygen=<prefix>     Generate <prefix>.key (0600) & <prefix>.pub\n  comment=<text>      Trusted comment suffix (no CR/LF)\n  force=0|1, optional=0|1, stem=0|1, eol=lf|crlf, dry_run=0|1", 0);
    char params[2048];
    params[0] = '\0';
    int n = callback(instance, FPM_CB_GET_PARAMSTR, params,
                     (int64_t)sizeof(params));
    std::string err;
    if (n >= (int)sizeof(params)) {
      fpm_sha512::secure_zero(params, sizeof(params));
      err = "option string exceeds 2047 bytes";
      callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    bool parse_ok = !(n > 0 && !parse_params(params, st, err));
    fpm_sha512::secure_zero(params, sizeof(params));
    if (!parse_ok) {
      callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    if (!st.keygen_prefix.empty()) {
      if (st.mode == MODE_SIGN || st.mode == MODE_VERIFY) {
        err = "keygen= cannot be combined with mode=sign|verify";
        callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
        erase_state(instance);
        return FPM_ERROR_INVALID_PARAM;
      }
      st.mode = MODE_KEYGEN;
    }
    int64_t caps = FPM_CAP_HOOK | FPM_CAP_ARC_TAP;
    bool need_pre_add_guard =
        (st.mode == MODE_AUTO && st.key_path.empty() &&
         st.pub_inline.empty() && st.pub_file.empty() &&
         st.keygen_prefix.empty());
    if ((st.mode == MODE_KEYGEN && st.dry_run) || need_pre_add_guard)
      caps |= FPM_CAP_PRE_ADD;
    callback(instance, FPM_CB_SET_CAPS, NULL, caps);

    if (st.mode == MODE_SIGN && !load_seckey(st, err)) {
      callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    if (st.mode == MODE_VERIFY && !load_pubkey(st, err)) {
      callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
      erase_state(instance);
      return FPM_ERROR_INVALID_PARAM;
    }
    if (st.mode == MODE_AUTO) {
      if (!st.key_path.empty() && !load_seckey(st, err)) {
        callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
        erase_state(instance);
        return FPM_ERROR_INVALID_PARAM;
      }
      if ((!st.pub_inline.empty() || !st.pub_file.empty()) &&
          !load_pubkey(st, err)) {
        callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
        erase_state(instance);
        return FPM_ERROR_INVALID_PARAM;
      }
    }
    return FPM_OK;
  }

  case FPM_DONE:
    erase_state(instance);
    return FPM_OK;

  case FPM_ARCHIVE_BEGIN: {
    SignState &st = states()[instance];
    const FpmArchiveInfo *info = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &info, 0);
    if (sz < (int)sizeof(FpmArchiveInfo) || !info)
      return FPM_ERROR_INVALID_PARAM;

    SignMode m = effective_mode(st, info->cmd);
    st.active_cmd = info->cmd;
    if (m == MODE_KEYGEN) {
      std::string err, id_hex;
      if (!generate_keypair_files(st, err, id_hex)) {
        callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
        return FPM_ACTION_ABORT;
      }
      st.keygen_done = true;
      std::string msg = "generated unencrypted minisign keypair " +
                        st.keygen_prefix + ".key / " + st.keygen_prefix +
                        ".pub (id=" + id_hex + ")";
      callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_INFO);
      return FPM_OK;
    }

    if (m == MODE_VERIFY) {
      std::string err;
      if (!st.has_pk && !load_pubkey(st, err)) {
        callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
        return FPM_ACTION_ABORT;
      }
      std::string sig_file = resolve_verify_sig_path(callback, instance, info, st);
      if (sig_file.empty() || !file_exists_utf8(sig_file)) {
        std::string msg = "signature file not found: " + sig_file;
        if (st.optional) {
          callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_WARN);
          return FPM_OK;
        }
        callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
        return FPM_ACTION_ABORT;
      }
      std::string arc_file = resolve_verify_arc_path(info);
      std::string trusted;
      if (!verify_minisig_file(st, arc_file, sig_file, trusted, err)) {
        callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
        return FPM_ACTION_ABORT;
      }
      std::string ok_msg = "signature OK (" + sig_file + ", id=" +
                           hex_id_upper(st.pk_id) + ", " + trusted + ")";
      callback(instance, FPM_CB_LOG, (void *)ok_msg.c_str(), FPM_LOG_INFO);
      /* Multi-volume: verify subsequent .002, .003, ... volumes before extract. */
      unsigned expected_vols = 0;
      size_t vpos = trusted.find("volumes:");
      if (vpos != std::string::npos &&
          (vpos == 0 || trusted[vpos - 1] == '\t' || trusted[vpos - 1] == ' ')) {
        char *vend = NULL;
        unsigned long ev = strtoul(trusted.c_str() + vpos + 8, &vend, 10);
        if (vend != trusted.c_str() + vpos + 8 && ev >= 2 && ev <= 99999)
          expected_vols = (unsigned)ev;
      }
      if (st.sig_path.empty() && arc_file.size() > 4 &&
          arc_file.compare(arc_file.size() - 4, 4, ".001") == 0) {
        std::string vbase = arc_file.substr(0, arc_file.size() - 4);
        unsigned vi = 2;
        for (; vi <= 99999; vi++) {
          char nb[32];
          snprintf(nb, sizeof(nb), ".%03u", vi);
          std::string vpath = vbase + nb;
          if (!file_exists_utf8(vpath))
            break;
          std::string vsig = vpath + ".minisig";
          if (!file_exists_utf8(vsig)) {
            std::string msg = "signature file not found: " + vsig;
            if (st.optional && expected_vols == 0) {
              callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_WARN);
              continue;
            }
            callback(instance, FPM_CB_LOG, (void *)msg.c_str(), FPM_LOG_ERROR);
            return FPM_ACTION_ABORT;
          }
          std::string vtrusted;
          if (!verify_minisig_file(st, vpath, vsig, vtrusted, err)) {
            callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
            return FPM_ACTION_ABORT;
          }
          std::string vok = "signature OK (" + vsig + ", id=" +
                            hex_id_upper(st.pk_id) + ", " + vtrusted + ")";
          callback(instance, FPM_CB_LOG, (void *)vok.c_str(), FPM_LOG_INFO);
        }
        if (expected_vols > 0 && vi - 1 != expected_vols) {
          char emsg[256];
          snprintf(emsg, sizeof(emsg),
                   "multi-volume set mismatch: signed %u volumes, verified %u",
                   expected_vols, vi - 1);
          callback(instance, FPM_CB_LOG, emsg, FPM_LOG_ERROR);
          return FPM_ACTION_ABORT;
        }
      } else if (expected_vols > 0) {
        callback(instance, FPM_CB_LOG,
                 (void *)"signed multi-volume archive missing .001 volume",
                 FPM_LOG_ERROR);
        return FPM_ACTION_ABORT;
      }
      return FPM_OK;
    }

    /* MODE_SIGN: ensure secret key loaded before writing begins */
    if (!st.has_sk) {
      std::string err;
      if (!load_seckey(st, err)) {
        callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
        return FPM_ACTION_ABORT;
      }
    }
    return FPM_OK;
  }

  case FPM_ENTRY: {
    SignState &st = states()[instance];
    const FpmEntryInfo *e = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &e, 0);
    if (sz >= (int)sizeof(FpmEntryInfo) && e && e->stage == FPM_STAGE_PRE_ADD) {
      if (st.mode == MODE_KEYGEN && st.dry_run)
        return FPM_ACTION_STOP;
      if (st.mode == MODE_AUTO && !st.has_sk &&
          effective_mode(st, st.active_cmd ? st.active_cmd : 'a') == MODE_SIGN) {
        callback(instance, FPM_CB_LOG, (void *)"sign mode requires key=<path>",
                 FPM_LOG_ERROR);
        return FPM_ACTION_ABORT;
      }
    }
    return FPM_OK;
  }

  case FPM_ARC_BYTES: {
    SignState &st = states()[instance];
    if (!st.has_sk)
      return FPM_OK;
    const FpmArcBytes *ab = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &ab, 0);
    if (sz < (int)sizeof(FpmArcBytes) || !ab || !ab->data || ab->len == 0)
      return FPM_OK;
    if (st.active_vol && ab->volume_index != st.cur_vol_index)
      flush_current_volume(st);
    if (!st.active_vol) {
      st.active_vol = true;
      st.cur_vol_index = ab->volume_index;
    }
    st.b2.update((const uint8_t *)ab->data, (size_t)ab->len);
    st.cur_vol_bytes += ab->len;
    st.total_bytes += ab->len;
    return FPM_OK;
  }

  case FPM_ARCHIVE_END: {
    SignState &st = states()[instance];
    const FpmArchiveSummary *s = NULL;
    int sz = callback(instance, FPM_CB_GET_EVENT_DATA, &s, 0);
    if (sz < (int)sizeof(FpmArchiveSummary) || !s)
      return FPM_ERROR_INVALID_PARAM;
    if (st.keygen_done || s->exit_code != 0) {
      st.reset_run();
      return FPM_OK;
    }
    SignMode m = effective_mode(st, s->cmd);
    if (m != MODE_SIGN || !st.has_sk) {
      st.reset_run();
      return FPM_OK;
    }
    flush_current_volume(st);
    if (st.vol_hashes.empty()) {
      st.reset_run();
      return FPM_OK;
    }

    bool multivol = (s->volume_count > 1 || st.vol_hashes.size() > 1);
    std::string base = (s->archive_path && s->archive_path[0])
                           ? s->archive_path
                           : "archive";
    for (size_t i = 0; i < st.vol_hashes.size(); i++) {
      std::string vol_name;
      std::string sig_dst;
      if (multivol) {
        char nb[64];
        snprintf(nb, sizeof(nb), ".%03u",
                 (unsigned)st.vol_hashes[i].volume_index);
        vol_name = base + nb;
        sig_dst = vol_name + ".minisig";
      } else {
        vol_name = base;
        sig_dst = sidecar_path_for(callback, instance, s->archive_path, st, true);
      }
      std::string err;
      if (!write_minisig(st, sig_dst, st.vol_hashes[i].digest, vol_name,
                         multivol ? st.vol_hashes.size() : 1u, err)) {
        callback(instance, FPM_CB_LOG, (void *)err.c_str(), FPM_LOG_ERROR);
        st.reset_run();
        return FPM_ERROR_IO;
      }
      char msg[512];
      snprintf(msg, sizeof(msg),
               "wrote minisign signature %s (id=%s, %llu bytes hashed in-flight)",
               sig_dst.c_str(), hex_id_upper(st.sk_id).c_str(),
               (unsigned long long)st.vol_hashes[i].bytes);
      callback(instance, FPM_CB_LOG, msg, FPM_LOG_INFO);
    }
    st.reset_run();
    return FPM_OK;
  }

  default:
    return FPM_ERROR_NOT_IMPLEMENTED;
  }
}
