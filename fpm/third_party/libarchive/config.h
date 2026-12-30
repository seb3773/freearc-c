/* Minimal portable read-only config.h for vendored libarchive 3.8.12.
 * Zero external deps beyond vendored zlib, bzip2, liblzma, zstd, lz4.
 * Targets: Linux x86_64, Linux ARM64, Linux RISC-V 64, Windows x64 (MinGW-w64). */
#ifndef FPM_LIBARCHIVE_CONFIG_H
#define FPM_LIBARCHIVE_CONFIG_H

#define LIBARCHIVE_STATIC 1
#define __LIBARCHIVE_CONFIG_H_INCLUDED 1

/* Compression libraries (all vendored statically in repo) */
#define HAVE_ZLIB_H 1
#define HAVE_BZLIB_H 1
#define HAVE_LZMA_H 1
#define HAVE_LZMA_STREAM_ENCODER_MT 0
#define HAVE_LIBLZMA 1
#define HAVE_ZSTD_H 1
#define HAVE_LIBZSTD 1
#define HAVE_LZ4_H 1
#define HAVE_LIBLZ4 1

/* Disabled optional features (keep binary small & zero external deps) */
/* No libxml2, expat, iconv, acl, xattr, nettle, openssl, mbedtls, cng, lzo, regex */

/* Standard C headers */
#define HAVE_CTYPE_H 1
#define HAVE_ERRNO_H 1
#define HAVE_FCNTL_H 1
#define HAVE_INTTYPES_H 1
#define HAVE_LIMITS_H 1
#define HAVE_STDARG_H 1
#define HAVE_STDINT_H 1
#define HAVE_STDLIB_H 1
#define HAVE_STRING_H 1
#define HAVE_SYS_STAT_H 1
#define HAVE_SYS_TYPES_H 1
#define HAVE_TIME_H 1
#define HAVE_WCHAR_H 1
#define HAVE_WCTYPE_H 1
#define HAVE_LOCALE_H 1
#define HAVE_SIGNAL_H 1
#define HAVE_STRERROR 1
#define HAVE_STRCHR 1
#define HAVE_STRRCHR 1
#define HAVE_STRDUP 1
#define HAVE_STRCMP 1
#define HAVE_STRNCMP 1
#define HAVE_MEMCHR 1
#define HAVE_MEMMOVE 1
#define HAVE_MEMSET 1
#define HAVE_MEMCPY 1
#define HAVE_STRTOL 1
#define HAVE_STRTOUL 1
#define HAVE_STRTOLL 1
#define HAVE_STRTOULL 1
#define HAVE_TZSET 1
#define HAVE_MKTIME 1
#define HAVE_LOCALTIME_R 1
#define HAVE_GMTIME_R 1
#define HAVE_WCSCPY 1
#define HAVE_WCSLEN 1
#define HAVE_WMEMCMP 1
#define HAVE_WMEMCPY 1
#define HAVE_WMEMMOVE 1
#define HAVE_MBSRTOWCS 1
#define HAVE_WCSRTOMBS 1
#define HAVE_MBRTOWC 1
#define HAVE_WCRTOMB 1
#define HAVE_BCRYPT_H 0

#define TIME_WITH_SYS_TIME 1
#define HAVE_DECL_INT32_MAX 1
#define HAVE_DECL_INT32_MIN 1
#define HAVE_DECL_INT64_MAX 1
#define HAVE_DECL_INT64_MIN 1
#define HAVE_DECL_UINT32_MAX 1
#define HAVE_DECL_UINT64_MAX 1
#define HAVE_DECL_SIZE_MAX 1
#define HAVE_DECL_SSIZE_MAX 1
#define HAVE_DECL_STRERROR_R 1
#define SIZEOF_WCHAR_T 4

#ifdef _WIN32
#  undef SIZEOF_WCHAR_T
#  define SIZEOF_WCHAR_T 2
#  undef HAVE_LOCALTIME_R
#  undef HAVE_GMTIME_R
#  define _WIN32_WINNT 0x0600
#  define WINVER 0x0600
#  define NTDDI_VERSION 0x06000000
#  define HAVE_IO_H 1
#  define HAVE_DIRECT_H 1
#  define HAVE_SYS_UTIME_H 1
#  define HAVE_WINDOWS_H 1
#  define HAVE_WINIOCTL_H 1
#  define HAVE_LOCALTIME_S 1
#  define HAVE_GMTIME_S 1
#  define HAVE__FSEEKI64 1
#  define HAVE__STRDUP 1
#  define HAVE__MKGMTIME64 1
#  define HAVE_SNPRINTF 1
#  define HAVE_VSNPRINTF 1
#  define HAVE_STRERROR_S 1
#  define HAVE_CREATE_PIPE 1
#  define HAVE_OPEN 1
#  define HAVE_READ 1
#  define HAVE_CLOSE 1
#  define HAVE_LSEEK 1
#  define HAVE_FSTAT 1
#  define HAVE_STAT 1
#  define HAVE_STRUCT_STAT_ST_MTIME 1
#  define HAVE_READDIR_R 0
#  define HAVE_WCSCASECMP 0
#  define HAVE_WCSTRCMP 0
#  ifndef uid_t
#    define uid_t short
#  endif
#  ifndef gid_t
#    define gid_t short
#  endif
#else
#  define _GNU_SOURCE 1
#  define _FILE_OFFSET_BITS 64
#  define HAVE_UNISTD_H 1
#  define HAVE_DIRENT_H 1
#  define HAVE_DLFCN_H 1
#  define HAVE_GRP_H 1
#  define HAVE_PWD_H 1
#  define HAVE_PATHS_H 1
#  define HAVE_POLL_H 1
#  define HAVE_SYS_IOCTL_H 1
#  define HAVE_SYS_PARAM_H 1
#  define HAVE_SYS_SELECT_H 1
#  define HAVE_SYS_TIME_H 1
#  define HAVE_SYS_WAIT_H 1
#  define HAVE_UTIME_H 1
#  define HAVE_SYS_MMAN_H 1
#  define HAVE_LANGINFO_H 1
#  define HAVE_STRINGS_H 1
#  define HAVE_NL_LANGINFO 1
#  define HAVE_FSEEKO 1
#  define HAVE_FTELLO 1
#  define HAVE_PIPE 1
#  define HAVE_FORK 1
#  define HAVE_VFORK 1
#  define HAVE_POLL 1
#  define HAVE_SELECT 1
#  define HAVE_FCNTL 1
#  define HAVE_FSTAT 1
#  define HAVE_LSTAT 1
#  define HAVE_STAT 1
#  define HAVE_OPEN 1
#  define HAVE_READ 1
#  define HAVE_CLOSE 1
#  define HAVE_LSEEK 1
#  define HAVE_OPENAT 1
#  define HAVE_FSTATAT 1
#  define HAVE_READLINK 1
#  define HAVE_READLINKAT 1
#  define HAVE_SYMLINK 1
#  define HAVE_LINK 1
#  define HAVE_STRERROR_R 1
#  define HAVE_TIMEGM 1
#  define HAVE_SNPRINTF 1
#  define HAVE_VSNPRINTF 1
#  define HAVE_FNMATCH 1
#  define HAVE_FNMATCH_H 1
#  define HAVE_GETEUID 1
#  define HAVE_GETPID 1
#  define HAVE_CHDIR 1
#  define HAVE_FCHDIR 1
#  define HAVE_OPENDIR 1
#  define HAVE_READDIR 1
#  define HAVE_CLOSEDIR 1
#  define HAVE_DIRFD 1
#  define HAVE_STRUCT_STAT_ST_MTIM_TV_NSEC 1
#  define HAVE_STRUCT_STAT_ST_BLKSIZE 1
#  define HAVE_SYS_STATVFS_H 1
#  define HAVE_STATVFS 1
#  define HAVE_STRUCT_STATVFS_F_NAMEMAX 1
#  define HAVE_SETLOCALE 1
#  define HAVE_D_MD_ORDER 0
#  define HAVE_STRCASECMP 1
#  define HAVE_STRNCASECMP 1
#  define HAVE_STRNLEN 1
#  define HAVE_WCSNLEN 1
#  define HAVE_WCSCPY 1
#  define HAVE_STRFTIME 1
#  define HAVE_STRPTIME 1
#  define HAVE_SYS_CDEFS_H 1
#  define HAVE_SYS_SYSMACROS_H 1
#  define HAVE_MMAP 1
#  define HAVE_ARC4RANDOM_BUF 0
#  define HAVE_WORKING_EXT2_IOC_GETFLAGS 0
#endif

#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
#  define WORDS_BIGENDIAN 1
#endif

#define SAFE_TO_DEFINE_EXTENSIONS 1
#define PACKAGE_NAME "libarchive"
#define PACKAGE_VERSION "3.8.12"

#endif /* FPM_LIBARCHIVE_CONFIG_H */
