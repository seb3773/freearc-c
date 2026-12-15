#ifndef FREEARC_CHECKSUM_H
#define FREEARC_CHECKSUM_H

#include <string>
#include <vector>

enum ChecksumVerifyMode {
  CHECKSUM_VERIFY_NONE   = 0,
  CHECKSUM_VERIFY_AUTO   = 1,
  CHECKSUM_VERIFY_SHA256 = 2,
  CHECKSUM_VERIFY_MD5    = 3
};

enum ChecksumResultCode {
  CHECKSUM_OK          = 0,
  CHECKSUM_ERR_MISSING = 1,
  CHECKSUM_ERR_READ    = 2,
  CHECKSUM_ERR_CORRUPT = 3,
  CHECKSUM_ERR_MISMATCH = 4,
  CHECKSUM_ERR_WRITE   = 5
};

/* Parse a checksum-verification CLI flag (--verify-checksum, --verify-sha256,
   --verify-md5, --verify-hash, --check-sidecar, --verify-checksum-, --no-verify-checksum).
   Returns true if `arg` was recognized and updates `mode`. */
bool parse_verify_checksum_flag(const char *arg, int &mode);

/* Write MD5 and/or SHA-256 sidecar file(s) for `targets` (single archive path or
   ordered list of created volumes). Sidecar path is `<arcname>.{md5,sha256}` by
   default, or `<stem>.{md5,sha256}` when `stem_naming` is true. */
bool write_archive_checksums(const std::string &arcname,
                             const std::vector<std::string> &targets,
                             bool want_md5,
                             bool want_sha256,
                             bool stem_naming,
                             std::string &written_summary,
                             std::string &err_out);

/* Verify archive/volume sidecar checksum(s) before decompression/testing.
   Returns true on success; on failure sets `status_out` and `err_out`. */
bool verify_archive_checksum(const std::string &arcname,
                             int mode,
                             ChecksumResultCode &status_out,
                             std::string &verified_summary,
                             std::string &err_out);

#endif /* FREEARC_CHECKSUM_H */

