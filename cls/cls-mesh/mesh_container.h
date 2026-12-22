/* MSH1 payload records: one view record type for transform and decode. */
#ifndef CLS_MESH_CONTAINER_H
#define CLS_MESH_CONTAINER_H

#include <stddef.h>
#include <stdint.h>

#include <vector>

#include "mesh_common.h"

namespace meshlp {

/* One transformed or stored view. Serialization uses data.size(); parsed
 * views keep their stored length in a parallel vector. */
struct ViewRec {
  uint8_t kind = 0, mode = 0, filter = 0, codec_ver = 0, level = 0;
  uint8_t fbits = 0, fmode = 0, idx_size = 0;
  uint64_t off = 0, orig_len = 0, raw_len = 0;
  uint32_t stride = 0, count = 0;
  std::vector<uint8_t> data;
};

struct OutContainer {
  uint64_t text_off = 0, text_len = 0, bin_len = 0;
  std::vector<Span> spans;
  std::vector<uint8_t> span_data;
  std::vector<ViewRec> views;
};

struct OutFile {
  uint8_t file_type = 0;
  uint64_t orig_len = 0;
  std::vector<Span> file_spans;
  std::vector<uint8_t> file_span_data;
  std::vector<ViewRec> file_views;
  std::vector<OutContainer> containers;
};

bool serialize_payload(const OutFile& of, std::vector<uint8_t>& pay);

/* Fixed metadata bytes (header, span tables, 48-byte view records and base64
 * container tables) before the data section, and whether any view unfolds. */
struct PayloadMetaInfo {
  uint64_t fixed_bytes = 0;
  bool has_unfold = false;
};
PayloadMetaInfo payload_meta_info(const OutFile& of);

/* Build the complement of excluded ranges in [0, total), sorted by offset,
 * and append the matching bytes of base to span_data in that same order. */
void collect_complement_spans(const uint8_t* base, uint64_t total,
                              std::vector<Span> excluded,
                              std::vector<Span>& spans,
                              std::vector<uint8_t>& span_data);

DecodeStatus decode_mesh_payload(const uint8_t* pay, size_t pay_len,
                                 uint64_t expect_raw,
                                 std::vector<uint8_t>& out);

}  // namespace meshlp

#endif /* CLS_MESH_CONTAINER_H */
