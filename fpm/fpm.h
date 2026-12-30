/*
 * fpm.h - FreeArc Plugin Module (FPM) C ABI v1
 *
 * High-level extension plugin interface above stream-level CLS codecs.
 * Export a single symbol: FpmMain.
 *
 * Pure C ABI, packed structs, versioned with struct_size for forward
 * compatibility. Suitable for C, C++, Rust, Pascal, and Go plugins.
 */
#ifndef FREEARC_FPM_H
#define FREEARC_FPM_H

#include <stdint.h>

#define FPM_API_VERSION 1

#ifndef _WIN32
#  ifndef __cdecl
#    define __cdecl
#  endif
#endif

#if defined(_WIN32)
#  define FPM_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#  define FPM_EXPORT __attribute__((visibility("default")))
#else
#  define FPM_EXPORT
#endif

#pragma pack(push, FPM, 1)

#ifdef __cplusplus
extern "C" {
#endif

/* Callback invoked by the plugin to query host services/parameters.
 * Returns >= 0 on success (or informative count/bytes), < 0 on error. */
typedef int __cdecl FPM_CALLBACK(void *instance, int op, void *ptr, int64_t n);

/* Single exported entry point implemented by every FPM plugin. */
typedef int __cdecl FPM_MAIN(int operation, FPM_CALLBACK callback, void *instance);

FPM_EXPORT FPM_MAIN FpmMain;

/* --- Operations passed to FpmMain --- */
enum FpmOperation {
  FPM_INIT          = 1,   /* Called on load; plugin reports ID/version/caps */
  FPM_DONE          = 2,   /* Called before unload */
  FPM_ARCHIVE_BEGIN = 10,  /* Event payload: FpmArchiveInfo (via FPM_CB_GET_EVENT_DATA) */
  FPM_ENTRY         = 11,  /* Event payload: FpmEntryInfo   (via FPM_CB_GET_EVENT_DATA) */
  FPM_ARCHIVE_END   = 12,  /* Event payload: FpmArchiveSummary (via FPM_CB_GET_EVENT_DATA) */
  FPM_ARC_BYTES     = 13,  /* Event payload: FpmArcBytes (streaming write-tap during archive write) */
  FPM_CONTAINER_EXTRACT = 14 /* Event payload: FpmContainerRequest (probe or extract container) */
};

/* --- Host callback operations --- */
enum FpmCallbackOp {
  FPM_CB_GET_PARAMSTR     = 1,   /* Fill ptr (cap n) with UTF-8 plugin params */
  FPM_CB_LOG              = 2,   /* ptr = UTF-8 message, n = FpmLogLevel */
  FPM_CB_GET_ARCHIVE_PATH = 3,   /* Fill ptr (cap n) with UTF-8 archive path */
  FPM_CB_GET_EXE_DIR      = 4,   /* Fill ptr (cap n) with UTF-8 host exe dir */
  FPM_CB_GET_VERSION      = 5,   /* Fill ptr (cap n) with UTF-8 host version */
  FPM_CB_GET_EVENT_DATA   = 6,   /* *(const void**)ptr = event payload; returns struct_size */
  FPM_CB_GET_SIDECAR_PATH = 7,   /* In: ASCIIZ suffix in ptr (e.g. ".xattr"); Out: resolved sidecar path honoring --checksum-stem (cap n) */

  /* FPM_INIT-stage registration callbacks */
  FPM_CB_SET_CAPS         = 101, /* n = bitmask of FpmCaps (ptr = NULL) */
  FPM_CB_SET_ID           = 102, /* ptr = ASCIIZ plugin ID (e.g. "manifest") */
  FPM_CB_SET_VERSION      = 103, /* ptr = ASCIIZ version string */
  FPM_CB_SET_DESC         = 104, /* ptr = ASCIIZ short description */
  FPM_CB_SET_SOFT_FAIL    = 105, /* n = 1 if plugin failures are warnings only */
  FPM_CB_SET_HELP         = 106  /* Optional: ptr = concise multi-line ASCIIZ usage/options help */
};

/* --- Return codes --- */
enum FpmResult {
  FPM_OK                    =  0,
  FPM_ACTION_ALLOW          =  0,  /* Continue processing entry */
  FPM_ACTION_SKIP           =  1,  /* Pre-hooks: skip this entry */
  FPM_ACTION_ABORT          =  2,  /* Abort archive operation (rc != 0) */
  FPM_ACTION_STOP           =  3,  /* Pre-hooks: stop cleanly without error (rc == 0, e.g. dry-run) */

  FPM_ERROR_GENERAL         = -1,
  FPM_ERROR_NOT_IMPLEMENTED = -2,
  FPM_ERROR_INVALID_PARAM   = -3,
  FPM_ERROR_IO              = -4,
  FPM_ERROR_SOFT            = -5   /* Non-fatal plugin error (warn only) */
};

/* --- Capability bitmask (reported via FPM_CB_SET_CAPS during FPM_INIT) --- */
enum FpmCaps {
  FPM_CAP_HOOK      = 1 << 0, /* Lifecycle/metadata hooks (BEGIN/ENTRY/END) */
  FPM_CAP_VERIFY    = 1 << 1, /* Reserved: archive signing/verification */
  FPM_CAP_CONTAINER = 1 << 2, /* External container read/convert (FPM_CONTAINER_EXTRACT) */
  FPM_CAP_STORAGE   = 1 << 3, /* Reserved: remote/virtual archive I/O */
  FPM_CAP_KEY       = 1 << 4, /* Reserved: external key/secret provider */
  FPM_CAP_ARC_TAP   = 1 << 5, /* Streaming write-tap (FPM_ARC_BYTES during archive write) */
  FPM_CAP_PRE_ADD   = 1 << 6  /* Opt-in pre-write entry hook (FPM_STAGE_PRE_ADD: ALLOW/SKIP/ABORT/STOP) */
};

/* --- Log levels (FPM_CB_LOG) --- */
enum FpmLogLevel {
  FPM_LOG_INFO  = 0,
  FPM_LOG_WARN  = 1,
  FPM_LOG_ERROR = 2
};

/* --- Entry lifecycle stage --- */
enum FpmStage {
  FPM_STAGE_ADD     = 1,
  FPM_STAGE_LIST    = 2,
  FPM_STAGE_TEST    = 3,
  FPM_STAGE_EXTRACT = 4,
  FPM_STAGE_PRE_ADD = 5   /* Before write_archive (ALLOW/SKIP/ABORT/STOP) */
};

/* --- Entry status --- */
enum FpmEntryStatus {
  FPM_STATUS_OK          = 0,
  FPM_STATUS_EXTRACTED   = 0, /* Newly created on disk (alias of OK) */
  FPM_STATUS_SKIPPED     = 1, /* Excluded or kept existing (-n / 'n') */
  FPM_STATUS_ERROR       = 2, /* Operation failed for this entry */
  FPM_STATUS_OVERWRITTEN = 3  /* Existing target on disk was replaced */
};

/* --- Archive flags --- */
enum FpmArchiveFlags {
  FPM_ARC_FLAG_SOLID     = 1 << 0,
  FPM_ARC_FLAG_MULTIVOL  = 1 << 1,
  FPM_ARC_FLAG_ENCRYPTED = 1 << 2,
  FPM_ARC_FLAG_SFX       = 1 << 3,
  FPM_ARC_FLAG_STEM_NAME = 1 << 4
};

/* --- Entry flags --- */
enum FpmEntryFlags {
  FPM_ENTRY_IS_DIR       = 1 << 0,
  FPM_ENTRY_IS_SYMLINK   = 1 << 1,
  FPM_ENTRY_HAS_CRC      = 1 << 2,
  FPM_ENTRY_HAS_MODE      = 1 << 3,
  FPM_ENTRY_HAS_COMPSIZE  = 1 << 4, /* compsize is solid-block packed size */
  FPM_ENTRY_HAS_UID_GID   = 1 << 5, /* uid/gid populated (POSIX) */
  FPM_ENTRY_HAS_VOL_INDEX = 1 << 6  /* first_volume_index populated (1-based) */
};

/* Passed on FPM_ARCHIVE_BEGIN */
typedef struct FpmArchiveInfo {
  uint32_t    struct_size;    /* sizeof(FpmArchiveInfo) */
  uint32_t    flags;          /* FpmArchiveFlags bitmask */
  int32_t     cmd;            /* 'a','u','f','m','M','l','v','L','b','t','x','e','p' */
  uint32_t    volume_count;   /* Number of volumes (1 for single-file) */
  uint64_t    entry_count;    /* Known entry count (0 if not yet known) */
  uint64_t    archive_size;   /* Total archive size in bytes (0 if unknown) */
  const char *archive_path;   /* UTF-8 archive path */
  const char *method;         /* UTF-8 compression method (may be NULL/empty) */
} FpmArchiveInfo;

/* Passed on FPM_ENTRY */
typedef struct FpmEntryInfo {
  uint32_t    struct_size;    /* sizeof(FpmEntryInfo) */
  uint32_t    flags;          /* FpmEntryFlags bitmask */
  int32_t     stage;          /* FpmStage */
  int32_t     status;         /* FpmEntryStatus */
  int32_t     block_index;    /* Solid block index (-1 if unknown) */
  uint32_t    crc32;          /* Entry CRC-32 (if FPM_ENTRY_HAS_CRC) */
  uint32_t    mode;           /* POSIX mode/attrs (if FPM_ENTRY_HAS_MODE) */
  uint32_t    reserved;       /* Reserved, set to 0 */
  int64_t     mtime;          /* Unix timestamp (seconds since epoch, 0 if unknown) */
  uint64_t    size;           /* Uncompressed size in bytes */
  uint64_t    compsize;       /* Block/packed size if FPM_ENTRY_HAS_COMPSIZE */
  const char *rel_path;       /* UTF-8 path stored inside the archive */
  const char *disk_path;      /* UTF-8 source/dest disk path (may be NULL) */
  const char *symlink_target; /* UTF-8 symlink target (may be NULL) */
  const char *compressor;     /* UTF-8 solid-block compressor (may be NULL) */
  uint32_t    uid;            /* POSIX owner uid (if FPM_ENTRY_HAS_UID_GID) */
  uint32_t    gid;            /* POSIX owner gid (if FPM_ENTRY_HAS_UID_GID) */
  uint32_t    first_volume_index; /* 1-based starting volume (if FPM_ENTRY_HAS_VOL_INDEX) */
} FpmEntryInfo;

/* Passed on FPM_ARCHIVE_END */
typedef struct FpmArchiveSummary {
  uint32_t    struct_size;        /* sizeof(FpmArchiveSummary) */
  int32_t     cmd;                /* Command char */
  int32_t     exit_code;          /* 0 on success, non-zero on error */
  uint32_t    volume_count;       /* Number of volumes */
  uint64_t    elapsed_ms;         /* Wall duration in milliseconds */
  uint64_t    entry_count;        /* Total entries emitted */
  uint64_t    file_count;         /* Non-directory entries */
  uint64_t    dir_count;          /* Directory entries */
  uint64_t    skipped_count;      /* Skipped entries */
  uint64_t    error_count;        /* Entry errors */
  uint64_t    total_orig_bytes;   /* Sum of uncompressed file sizes */
  uint64_t    total_packed_bytes; /* Total archive size in bytes */
  const char *archive_path;       /* UTF-8 base archive path */
  const char *first_volume_path;  /* UTF-8 first volume or archive path */
} FpmArchiveSummary;

/* Passed on FPM_ARC_BYTES during archive creation (append-only, per volume) */
typedef struct FpmArcBytes {
  uint32_t    struct_size;  /* sizeof(FpmArcBytes) */
  uint32_t    volume_index; /* 1-based volume index */
  uint64_t    offset;       /* Byte offset within this volume */
  uint64_t    len;          /* Number of bytes in data */
  const void *data;         /* Read-only byte buffer for this write */
} FpmArcBytes;

/* Flags for FpmContainerRequest */
enum FpmContainerFlags {
  FPM_CONTAINER_FLAG_PROBE     = 1 << 0, /* Probe only (dest_dir may be NULL): OK to claim, SKIP otherwise */
  FPM_CONTAINER_FLAG_KEEP_ROOT = 1 << 1  /* Output flag: host prefixes extracted entries with archive stem */
};

/* Passed on FPM_CONTAINER_EXTRACT before PRE_ADD / write_archive */
typedef struct FpmContainerRequest {
  uint32_t    struct_size;     /* sizeof(FpmContainerRequest) */
  uint32_t    flags;           /* Input: FpmContainerFlags */
  uint32_t    out_flags;       /* Output: FpmContainerFlags */
  uint32_t    reserved;        /* Reserved, set to 0 */
  const char *src_path;        /* UTF-8 source container path on disk */
  const char *dest_dir;        /* UTF-8 host-owned temp dir (NULL when PROBE) */
  uint64_t    max_files;       /* Optional host hint (0 = plugin default) */
  uint64_t    max_bytes;       /* Optional host hint (0 = plugin default) */
  uint64_t    out_file_count;  /* Output: extracted non-directory count */
  uint64_t    out_total_bytes; /* Output: total extracted bytes */
} FpmContainerRequest;

#ifdef __cplusplus
}
#endif

#pragma pack(pop, FPM)

#endif /* FREEARC_FPM_H */
