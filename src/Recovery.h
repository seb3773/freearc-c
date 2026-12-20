#ifndef FREEARC_RECOVERY_H
#define FREEARC_RECOVERY_H

#include <stddef.h>
#include <stdint.h>
#include <string>
#include <vector>

// FreeArc-c Reed-Solomon Recovery Record ("FArr" v1 inside RECOVERY_BLOCK type 5).
//
// Design:
//   - Systematic Cauchy Reed-Solomon erasure code over GF(2^8) (poly 0x11D),
//     interleaved across S stripes of up to (255 - m) data sectors + m parity
//     sectors. Repairs both scattered damage (up to m sectors per stripe) and
//     contiguous bursts (up to S * m sectors).
//   - Stored as a standard FreeArc RECOVERY_BLOCK (type=5, method="storing")
//     immediately before FOOTER_BLOCK so legacy unarc 0.6x ignores it cleanly.
//   - Protects the entire archive virtually: [0 .. rec_pos) concatenated with
//     FOOTER_BLOCK + FOOTER_BLOCK_LOCAL_DESCRIPTOR, plus reconstructs the
//     RECOVERY_BLOCK payload and its LOCAL_BLOCK_DESCRIPTOR on repair.

struct RecoveryPlan {
  uint64_t prot_head_len;   // bytes before RECOVERY_BLOCK payload
  uint64_t prot_tail_len;   // bytes after RECOVERY_BLOCK + local descr (FOOTER_BLOCK)
  uint64_t prot_len;        // prot_head_len + prot_tail_len
  uint32_t sector_size;     // 512 .. 64 MiB
  uint16_t parity;          // m (0 = checks only, 1..254 = RS parity per stripe)
  uint16_t check_width;     // 2 bytes if m > 0, 4 bytes if m == 0
  uint64_t stripes;         // S (0 if m == 0)
  uint64_t num_data;        // N = ceil(prot_len / sector_size)
  uint64_t num_parity;      // P = S * m
  uint64_t rec_len;         // total byte size of RECOVERY_BLOCK payload
  uint32_t rec_descr_len;   // exact byte size of RECOVERY_BLOCK local descriptor
};

struct RecoveryRepairResult {
  bool found;
  bool intact;
  bool repaired_all;
  bool wrote_output;
  std::string output_path;
  RecoveryPlan info;
  uint64_t bad_data_sectors;
  uint64_t bad_record_parts;
  uint64_t repaired_data_sectors;
  uint64_t unrecoverable_sectors;
  std::string error_message;
};

// Validates a -rr specification string:
//   "" or default ("3%"), "<N>%", "<N>[b|k|m|g]", "<N>[s]",
//   "<amount>;<sector>", "<count>*<sector>" (count=0 for checks only).
bool recovery_spec_valid(const std::string &spec);

// Computes the exact recovery record layout for the given protected byte count.
bool recovery_make_plan(uint64_t prot_head_len, uint64_t prot_tail_len,
                        const std::string &spec, RecoveryPlan &out);

// Exact byte length of a RECOVERY_BLOCK LOCAL_BLOCK_DESCRIPTOR for payload size rec_len.
uint32_t recovery_local_descr_len(uint64_t rec_len);

// Serializes the RECOVERY_BLOCK LOCAL_BLOCK_DESCRIPTOR (type=5, "storing").
void recovery_encode_local_descr(uint64_t rec_len, uint32_t payload_crc,
                                 std::vector<uint8_t> &out);

// Callback types for streaming archive reads and writes during recovery build.
typedef bool (*RecoveryReadHeadFn)(void *ctx, uint64_t offset, uint8_t *buf,
                                   size_t len);
typedef bool (*RecoveryEmitFn)(void *ctx, const uint8_t *buf, size_t len);

// Builds the RECOVERY_BLOCK payload (plan.rec_len bytes) over:
//   [0 .. plan.prot_head_len) via read_head  ||  tail_bytes[0 .. plan.prot_tail_len)
// Streams the payload through emit_fn and returns its CRC-32 in out_payload_crc.
bool recovery_build_payload(const RecoveryPlan &plan,
                            RecoveryReadHeadFn read_head, void *read_ctx,
                            const uint8_t *tail_bytes,
                            RecoveryEmitFn emit_fn, void *emit_ctx,
                            uint32_t &out_payload_crc, std::string &err_msg);

// Inspects an archive (single file, SFX, or multi-volume .001/.002/...) for a
// FreeArc-c FArr recovery record and repairs it into output_path (or
// fixed.<name> if output_path is empty). Never modifies the original archive.
bool recovery_repair_archive(const std::string &arcname,
                             const std::string &output_path,
                             RecoveryRepairResult &res);

#endif // FREEARC_RECOVERY_H

