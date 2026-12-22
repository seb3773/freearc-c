/* Minimal strict JSON DOM parser and base64 helpers. */
#ifndef CLS_MESH_JSON_H
#define CLS_MESH_JSON_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <string>
#include <utility>
#include <vector>

#include "mesh_common.h"

namespace meshlp {

struct JVal {
  enum Type : uint8_t { JNull, JBool, JNum, JStr, JArr, JObj };
  Type type = JNull;
  bool b = false;
  bool is_int = false;
  long long num = 0;
  std::string str;
  uint32_t str_begin = 0;
  uint32_t str_end = 0;
  std::vector<JVal> arr;
  std::vector<std::pair<std::string, JVal> > obj;

  const JVal* get(const char* key) const {
    if (type != JObj) return NULL;
    for (size_t i = 0; i < obj.size(); i++)
      if (obj[i].first == key) return &obj[i].second;
    return NULL;
  }
};

struct JsonParser {
  const uint8_t* s;
  size_t n;
  size_t pos;
  int depth;
  size_t nodes;

  JsonParser(const uint8_t* p, size_t len)
      : s(p), n(len), pos(0), depth(0), nodes(0) {}

  void skip_ws() {
    while (pos < n && (s[pos] == ' ' || s[pos] == '\t' || s[pos] == '\n' || s[pos] == '\r')) pos++;
  }

  static int hexval(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  }

  static void append_utf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
      out.push_back((char)cp);
    } else if (cp < 0x800) {
      out.push_back((char)(0xC0 | (cp >> 6)));
      out.push_back((char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back((char)(0xE0 | (cp >> 12)));
      out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back((char)(0x80 | (cp & 0x3F)));
    } else {
      out.push_back((char)(0xF0 | (cp >> 18)));
      out.push_back((char)(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back((char)(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back((char)(0x80 | (cp & 0x3F)));
    }
  }

  bool parse_hex4(unsigned* out) {
    if (pos + 4 > n) return false;
    unsigned v = 0;
    for (int i = 0; i < 4; i++) {
      int h = hexval(s[pos + i]);
      if (h < 0) return false;
      v = (v << 4) | (unsigned)h;
    }
    pos += 4;
    *out = v;
    return true;
  }

  bool parse_string(JVal& v) {
    if (pos >= n || s[pos] != '"') return false;
    pos++;
    size_t raw_begin = pos;
    std::string out;
    for (;;) {
      if (pos >= n) return false;
      uint8_t c = s[pos];
      if (c == '"') {
        v.type = JVal::JStr;
        v.str_begin = (uint32_t)raw_begin;
        v.str_end = (uint32_t)pos;
        pos++;
        v.str.swap(out);
        return true;
      }
      if (c < 0x20) return false;
      if (c == '\\') {
        pos++;
        if (pos >= n) return false;
        uint8_t e = s[pos++];
        switch (e) {
          case '"': out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case '/': out.push_back('/'); break;
          case 'b': out.push_back('\b'); break;
          case 'f': out.push_back('\f'); break;
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case 'u': {
            unsigned cp = 0;
            if (!parse_hex4(&cp)) return false;
            if (cp >= 0xD800 && cp <= 0xDBFF && pos + 6 <= n && s[pos] == '\\' && s[pos + 1] == 'u') {
              size_t save = pos;
              pos += 2;
              unsigned lo = 0;
              if (parse_hex4(&lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
              } else {
                pos = save;
              }
            }
            append_utf8(out, cp);
            break;
          }
          default:
            return false;
        }
        continue;
      }
      out.push_back((char)c);
      pos++;
    }
  }

  bool parse_number(JVal& v) {
    size_t start = pos;
    bool neg = false;
    if (pos < n && s[pos] == '-') {
      neg = true;
      pos++;
    }
    if (pos >= n) return false;
    if (s[pos] == '0') {
      pos++;
    } else if (s[pos] >= '1' && s[pos] <= '9') {
      while (pos < n && isdigit((unsigned char)s[pos])) pos++;
    } else {
      return false;
    }
    size_t int_end = pos;
    bool frac = false, expo = false;
    if (pos < n && s[pos] == '.') {
      frac = true;
      pos++;
      if (pos >= n || !isdigit((unsigned char)s[pos])) return false;
      while (pos < n && isdigit((unsigned char)s[pos])) pos++;
    }
    if (pos < n && (s[pos] == 'e' || s[pos] == 'E')) {
      expo = true;
      pos++;
      if (pos < n && (s[pos] == '+' || s[pos] == '-')) pos++;
      if (pos >= n || !isdigit((unsigned char)s[pos])) return false;
      while (pos < n && isdigit((unsigned char)s[pos])) pos++;
    }
    v.type = JVal::JNum;
    v.is_int = false;
    v.num = 0;
    if (!frac && !expo) {
      unsigned long long acc = 0;
      bool over = false;
      for (size_t i = start + (neg ? 1u : 0u); i < int_end; i++) {
        unsigned d = (unsigned)(s[i] - '0');
        if (acc > (9223372036854775807ULL - d) / 10ULL) {
          over = true;
          break;
        }
        acc = acc * 10ULL + d;
      }
      if (!over) {
        v.is_int = true;
        v.num = neg ? -(long long)acc : (long long)acc;
      }
    }
    return true;
  }

  bool parse_value(JVal& v) {
    if (depth >= kMaxJsonDepth) return false;
    if (++nodes > kMaxJsonNodes) return false;
    skip_ws();
    if (pos >= n) return false;
    uint8_t c = s[pos];
    if (c == '{') {
      depth++;
      pos++;
      v.type = JVal::JObj;
      skip_ws();
      if (pos < n && s[pos] == '}') {
        pos++;
        depth--;
        return true;
      }
      for (;;) {
        skip_ws();
        JVal key;
        if (!parse_string(key)) return false;
        skip_ws();
        if (pos >= n || s[pos] != ':') return false;
        pos++;
        JVal child;
        if (!parse_value(child)) return false;
        v.obj.push_back(std::make_pair(key.str, JVal()));
        v.obj.back().second = std::move(child);
        skip_ws();
        if (pos >= n) return false;
        if (s[pos] == ',') {
          pos++;
          continue;
        }
        if (s[pos] == '}') {
          pos++;
          depth--;
          return true;
        }
        return false;
      }
    }
    if (c == '[') {
      depth++;
      pos++;
      v.type = JVal::JArr;
      skip_ws();
      if (pos < n && s[pos] == ']') {
        pos++;
        depth--;
        return true;
      }
      for (;;) {
        JVal child;
        if (!parse_value(child)) return false;
        v.arr.push_back(std::move(child));
        skip_ws();
        if (pos >= n) return false;
        if (s[pos] == ',') {
          pos++;
          continue;
        }
        if (s[pos] == ']') {
          pos++;
          depth--;
          return true;
        }
        return false;
      }
    }
    if (c == '"') return parse_string(v);
    if (c == 't' && pos + 4 <= n && memcmp(s + pos, "true", 4) == 0) {
      pos += 4;
      v.type = JVal::JBool;
      v.b = true;
      return true;
    }
    if (c == 'f' && pos + 5 <= n && memcmp(s + pos, "false", 5) == 0) {
      pos += 5;
      v.type = JVal::JBool;
      v.b = false;
      return true;
    }
    if (c == 'n' && pos + 4 <= n && memcmp(s + pos, "null", 4) == 0) {
      pos += 4;
      v.type = JVal::JNull;
      return true;
    }
    if (c == '-' || (c >= '0' && c <= '9')) return parse_number(v);
    return false;
  }

  bool parse_root(JVal& v) {
    if (!parse_value(v)) return false;
    skip_ws();
    return pos == n;
  }
};

bool jint(const JVal* obj, const char* key, long long* out);
bool jint_default(const JVal* obj, const char* key, long long def,
                  long long* out);

bool b64_decode(const uint8_t* s, size_t n, std::vector<uint8_t>& out);
void b64_encode(const uint8_t* in, size_t n, std::string& out);

}  // namespace meshlp

#endif /* CLS_MESH_JSON_H */
