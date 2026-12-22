/* JSON accessors and base64 helpers. */
#include "mesh_json.h"

namespace meshlp {

bool jint(const JVal* obj, const char* key, long long* out) {
  const JVal* v = obj ? obj->get(key) : NULL;
  if (!v || v->type != JVal::JNum || !v->is_int) return false;
  *out = v->num;
  return true;
}

bool jint_default(const JVal* obj, const char* key, long long def, long long* out) {
  const JVal* v = obj ? obj->get(key) : NULL;
  if (!v) {
    *out = def;
    return true;
  }
  if (v->type != JVal::JNum || !v->is_int) return false;
  *out = v->num;
  return true;
}

static const char kB64Chars[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int b64_val(uint8_t c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

bool b64_decode(const uint8_t* s, size_t n, std::vector<uint8_t>& out) {
  if ((n % 4u) != 0) return false;
  out.clear();
  if (n == 0) return true;
  out.reserve((n / 4u) * 3u);
  for (size_t i = 0; i < n; i += 4) {
    int a = b64_val(s[i]);
    int b = b64_val(s[i + 1]);
    if (a < 0 || b < 0) return false;
    uint8_t c2 = s[i + 2];
    uint8_t c3 = s[i + 3];
    if (c2 == '=') {
      if (c3 != '=' || i + 4 != n) return false;
      if ((b & 0x0F) != 0) return false;
      out.push_back((uint8_t)((a << 2) | (b >> 4)));
    } else {
      int v2 = b64_val(c2);
      if (v2 < 0) return false;
      if (c3 == '=') {
        if (i + 4 != n) return false;
        if ((v2 & 0x03) != 0) return false;
        out.push_back((uint8_t)((a << 2) | (b >> 4)));
        out.push_back((uint8_t)(((b & 0x0F) << 4) | (v2 >> 2)));
      } else {
        int v3 = b64_val(c3);
        if (v3 < 0) return false;
        out.push_back((uint8_t)((a << 2) | (b >> 4)));
        out.push_back((uint8_t)(((b & 0x0F) << 4) | (v2 >> 2)));
        out.push_back((uint8_t)(((v2 & 0x03) << 6) | v3));
      }
    }
  }
  return true;
}

void b64_encode(const uint8_t* in, size_t n, std::string& out) {
  out.clear();
  out.reserve(((n + 2u) / 3u) * 4u);
  size_t i = 0;
  while (i + 3 <= n) {
    uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
    out.push_back(kB64Chars[(v >> 18) & 63]);
    out.push_back(kB64Chars[(v >> 12) & 63]);
    out.push_back(kB64Chars[(v >> 6) & 63]);
    out.push_back(kB64Chars[v & 63]);
    i += 3;
  }
  if (i + 1 == n) {
    uint32_t v = (uint32_t)in[i] << 16;
    out.push_back(kB64Chars[(v >> 18) & 63]);
    out.push_back(kB64Chars[(v >> 12) & 63]);
    out.push_back('=');
    out.push_back('=');
  } else if (i + 2 == n) {
    uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8);
    out.push_back(kB64Chars[(v >> 18) & 63]);
    out.push_back(kB64Chars[(v >> 12) & 63]);
    out.push_back(kB64Chars[(v >> 6) & 63]);
    out.push_back('=');
  }
}

}  // namespace meshlp
