/*
 * lang_detect.h - Shared header-only path tokenizer & language-pack detector
 *                 for FreeArc Plugin Modules (fpm-repack, fpm-selective).
 *
 * Pure inline C++ helpers (no static destructors; safe with dlopen/__cxa_atexit).
 * Normalizes language codes to lowercase ISO 639-1 ("ja", not "jp"), preserving
 * regional/script tags such as "zh-hans", "zh-hant", and "pt-br" in
 * detect_lang_detailed().
 */
#ifndef FREEARC_FPM_LANG_DETECT_H
#define FREEARC_FPM_LANG_DETECT_H

#include <ctype.h>
#include <stddef.h>
#include <string>
#include <vector>

namespace fpm_lang {

struct LangMatch {
  std::string code;      /* e.g. "fr", "ja", "zh-hans", "zh-hant", "pt-br" */
  std::string base_code; /* 2-letter ISO 639-1 base, e.g. "fr", "ja", "zh", "pt" */
  double confidence;     /* [0.0, 1.0] */
  bool contextual;       /* true if language-pack context token was present */
  LangMatch() : confidence(0.0), contextual(false) {}
};

static inline std::string lower_ascii(const char *s) {
  std::string out;
  if (!s)
    return out;
  out.reserve(64);
  for (const unsigned char *p = (const unsigned char *)s; *p; p++)
    out.push_back((char)tolower(*p));
  return out;
}

static inline void tokenize_path(const std::string &rel_l,
                                 std::vector<std::string> &tokens) {
  tokens.clear();
  std::string cur;
  for (size_t i = 0; i < rel_l.size(); i++) {
    char c = rel_l[i];
    if (c == '/' || c == '\\' || c == '_' || c == '-' || c == '.' || c == ' ' ||
        c == '(' || c == ')' || c == '[' || c == ']') {
      if (!cur.empty()) {
        tokens.push_back(cur);
        cur.clear();
      }
    } else {
      cur.push_back(c);
    }
  }
  if (!cur.empty())
    tokens.push_back(cur);
}

static inline bool is_strong_lang_ctx(const std::string &t) {
  return t == "voice" || t == "voices" || t == "vo" || t == "lang" ||
         t == "langs" || t == "locale" || t == "locales" ||
         t == "localization" || t == "localisation" || t == "sub" ||
         t == "subs" || t == "subtitle" || t == "subtitles" || t == "selective" ||
         t == "dub" || t == "dubbing" || t == "i18n" || t == "l10n";
}

static inline bool is_lang_ctx_token(const std::string &t) {
  return is_strong_lang_ctx(t) || t == "audio" || t == "speech" ||
         t == "loc" || t == "dialog" || t == "dialogue" || t == "soundbank" ||
         t == "soundbanks" || t == "strings";
}

static inline bool is_tok_sep(unsigned char c) {
  return c == '/' || c == '\\' || c == '_' || c == '-' || c == '.' || c == ' ' ||
         c == '(' || c == ')' || c == '[' || c == ']';
}

/* Detects explicit locale pairs like fr-fr, fr_FR, en-us, zh-hans, zh_hant,
 * pt-br, ja-jp inside an already-lowercased path string. */
static inline bool detect_locale_tag(const std::string &rel_l,
                                     std::string &out_code,
                                     std::string &out_base) {
  const size_t n = rel_l.size();
  for (size_t i = 0; i < n; ) {
    while (i < n && is_tok_sep((unsigned char)rel_l[i]))
      i++;
    if (i >= n)
      break;
    size_t a_start = i;
    while (i < n && !is_tok_sep((unsigned char)rel_l[i]))
      i++;
    size_t a_len = i - a_start;
    if (a_len != 2 || i >= n || (rel_l[i] != '-' && rel_l[i] != '_'))
      continue;
    size_t b_start = i + 1;
    size_t j = b_start;
    while (j < n && !is_tok_sep((unsigned char)rel_l[j]))
      j++;
    size_t b_len = j - b_start;
    if (b_len != 2 && b_len != 3 && b_len != 4)
      continue;
    std::string a = rel_l.substr(a_start, a_len);
    std::string b = rel_l.substr(b_start, b_len);

    if (a == "zh" && (b == "hans" || b == "cn" || b == "sg" || b == "chs")) {
      out_code = (b == "hans" || b == "chs") ? "zh-hans" : "zh";
      out_base = "zh";
      return true;
    }
    if (a == "zh" && (b == "hant" || b == "tw" || b == "hk" || b == "cht")) {
      out_code = (b == "hant" || b == "cht") ? "zh-hant" : "zh";
      out_base = "zh";
      return true;
    }
    if (a == "pt" && b == "br") {
      out_code = "pt-br";
      out_base = "pt";
      return true;
    }
    if ((a == "en" && (b == "us" || b == "gb" || b == "uk" || b == "au" || b == "ca")) ||
        (a == "fr" && (b == "fr" || b == "ca" || b == "be" || b == "ch")) ||
        (a == "de" && (b == "de" || b == "at" || b == "ch")) ||
        (a == "es" && (b == "es" || b == "mx" || b == "ar" || b == "419" || b == "us")) ||
        (a == "it" && (b == "it" || b == "ch")) ||
        (a == "ru" && b == "ru") ||
        (a == "ja" && b == "jp") ||
        (a == "ko" && b == "kr") ||
        (a == "pl" && b == "pl") ||
        (a == "pt" && b == "pt") ||
        (a == "nl" && (b == "nl" || b == "be")) ||
        (a == "cs" && b == "cz") ||
        (a == "tr" && b == "tr") ||
        (a == "uk" && b == "ua") ||
        (a == "ar" && (b == "sa" || b == "ae" || b == "eg")) ||
        (a == "sv" && b == "se") ||
        (a == "da" && b == "dk") ||
        (a == "fi" && b == "fi") ||
        ((a == "nb" || a == "nn" || a == "no") && b == "no") ||
        (a == "hu" && b == "hu") ||
        (a == "ro" && b == "ro")) {
      out_code = (a == "nb" || a == "nn") ? "no" : a;
      out_base = out_code;
      return true;
    }
  }
  return false;
}

static inline void lang_context_flags(const std::vector<std::string> &tokens,
                                      bool &lang_ctx, bool &strong_ctx) {
  lang_ctx = false;
  strong_ctx = false;
  for (size_t i = 0; i < tokens.size(); i++) {
    if (is_strong_lang_ctx(tokens[i])) {
      lang_ctx = true;
      strong_ctx = true;
      return;
    }
    if (is_lang_ctx_token(tokens[i]))
      lang_ctx = true;
  }
}

static inline bool detect_lang_detailed(const std::string &rel_l,
                                        const std::vector<std::string> &tokens,
                                        LangMatch &out) {
  out = LangMatch();
  bool lang_ctx = false;
  bool strong_ctx = false;
  lang_context_flags(tokens, lang_ctx, strong_ctx);
  out.contextual = lang_ctx;

  /* 1. Explicit locale tag (e.g. fr-FR, zh-Hans, pt_BR, ja-JP). */
  if (detect_locale_tag(rel_l, out.code, out.base_code)) {
    out.confidence = lang_ctx ? 0.98 : 0.92;
    return true;
  }

  /* 2. Full names (high confidence even without folder context). */
  for (size_t i = 0; i < tokens.size(); i++) {
    const std::string &t = tokens[i];
    const char *base = NULL;
    const char *code = NULL;
    if (t == "english") { code = base = "en"; }
    else if (t == "french" || t == "francais") { code = base = "fr"; }
    else if (t == "german" || t == "deutsch") { code = base = "de"; }
    else if (t == "spanish" || t == "espanol") { code = base = "es"; }
    else if (t == "italian" || t == "italiano") { code = base = "it"; }
    else if (t == "russian") { code = base = "ru"; }
    else if (t == "japanese") { code = base = "ja"; }
    else if (t == "chinese") { code = base = "zh"; }
    else if (t == "korean") { code = base = "ko"; }
    else if (t == "polish") { code = base = "pl"; }
    else if (t == "portuguese") { code = base = "pt"; }
    else if (t == "brazilian") { code = "pt-br"; base = "pt"; }
    else if (t == "dutch" || t == "nederlands") { code = base = "nl"; }
    else if (t == "czech") { code = base = "cs"; }
    else if (t == "turkish") { code = base = "tr"; }
    else if (t == "ukrainian") { code = base = "uk"; }
    else if (t == "arabic") { code = base = "ar"; }
    else if (t == "swedish") { code = base = "sv"; }
    else if (t == "danish") { code = base = "da"; }
    else if (t == "finnish") { code = base = "fi"; }
    else if (t == "norwegian") { code = base = "no"; }
    else if (t == "hungarian") { code = base = "hu"; }
    else if (t == "romanian") { code = base = "ro"; }
    if (code) {
      out.code = code;
      out.base_code = base;
      out.confidence = lang_ctx ? 0.95 : 0.85;
      return true;
    }
  }

  /* 3. Unambiguous script/region short codes and 3-letter ISO 639-2 codes. */
  for (size_t i = 0; i < tokens.size(); i++) {
    const std::string &t = tokens[i];
    if (t == "chs" || t == "schinese") {
      out.code = "zh-hans"; out.base_code = "zh";
      out.confidence = lang_ctx ? 0.95 : 0.90;
      return true;
    }
    if (t == "cht" || t == "tchinese") {
      out.code = "zh-hant"; out.base_code = "zh";
      out.confidence = lang_ctx ? 0.95 : 0.90;
      return true;
    }
    if (t == "ptbr") {
      out.code = "pt-br"; out.base_code = "pt";
      out.confidence = lang_ctx ? 0.95 : 0.90;
      return true;
    }
    const char *base = NULL;
    if (t == "eng") base = "en";
    else if (t == "fra" || t == "fre") base = "fr";
    else if (t == "deu" || t == "ger") base = "de";
    else if (t == "esp" || t == "spa") base = "es";
    else if (t == "ita") base = "it";
    else if (t == "rus") base = "ru";
    else if (t == "jpn") base = "ja";
    else if (t == "zho") base = "zh";
    else if (t == "kor") base = "ko";
    else if (t == "pol") base = "pl";
    else if (t == "por") base = "pt";
    if (base) {
      out.code = base;
      out.base_code = base;
      out.confidence = lang_ctx ? 0.88 : 0.55;
      return true;
    }
  }

  /* 4. Context-guarded 2-letter ISO codes (prevents false positives like de_dust2). */
  if (lang_ctx) {
    for (size_t i = 0; i < tokens.size(); i++) {
      const std::string &t = tokens[i];
      if (t == "en" || t == "fr" || t == "de" || t == "es" || t == "it" ||
          t == "ru" || t == "ja" || t == "jp" || t == "zh" || t == "cn" ||
          t == "ko" || t == "pl" || t == "pt" || t == "nl" || t == "cs" ||
          t == "tr" || t == "uk" || t == "ar") {
        std::string code = (t == "jp") ? "ja" : ((t == "cn") ? "zh" : t);
        out.code = code;
        out.base_code = code;
        out.confidence = strong_ctx ? 0.92 : 0.82;
        return true;
      }
    }
  }
  return false;
}

/* Convenience wrapper returning base 2-letter ISO 639-1 code (empty if none). */
static inline std::string detect_lang(const std::vector<std::string> &tokens) {
  std::string joined;
  for (size_t i = 0; i < tokens.size(); i++) {
    if (i > 0)
      joined.push_back('/');
    joined += tokens[i];
  }
  LangMatch m;
  if (!detect_lang_detailed(joined, tokens, m))
    return "";
  return m.base_code;
}

} /* namespace fpm_lang */

#endif /* FREEARC_FPM_LANG_DETECT_H */

