/*
 * Version.h - Single source of truth for FreeArc-c release version and codename.
 *
 * Update FREEARC_C_VERSION and FREEARC_C_CODENAME here for each release.
 * Codenames must be shorter than 32 characters (enforced below).
 */
#ifndef FREEARC_C_VERSION_H
#define FREEARC_C_VERSION_H

#define FREEARC_C_VERSION  "1.5.2"
#define FREEARC_C_CODENAME "chucky"

#if defined(__cplusplus) && __cplusplus >= 201103L
static_assert(sizeof(FREEARC_C_CODENAME) <= 32,
              "FREEARC_C_CODENAME must be shorter than 32 characters");
#elif defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(sizeof(FREEARC_C_CODENAME) <= 32,
               "FREEARC_C_CODENAME must be shorter than 32 characters");
#endif

/* Keep double spaces around <version> and "-" per project banner format. */
#define FREEARC_C_BANNER_LINE1 "*** FreeArc-c  " FREEARC_C_VERSION "  -  (c) Bulat Ziganshin"
#define FREEARC_C_BANNER \
  FREEARC_C_BANNER_LINE1 "\n" \
  "c-reimplementation and enhancements by seb3773\n" \
  "https://github.com/seb3773/freearc-c ***\n\n"

#define FREEARC_C_VERSION_LINE \
  "version: " FREEARC_C_VERSION " - codename: \"" FREEARC_C_CODENAME "\"\n"

#endif /* FREEARC_C_VERSION_H */

