/* MSH1 payload serialization, validation and restoration. */
#include "mesh_container.h"

#include <stdint.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <vector>

#include "mesh_codec.h"
#include "mesh_json.h"

namespace meshlp {

static void append_span_table(std::vector<uint8_t>& v,
                              const std::vector<Span>& spans) {
  for (size_t i = 0; i < spans.size(); i++) {
    append_u64(v, spans[i].off);
    append_u64(v, spans[i].len);
  }
}

static void append_view_table(std::vector<uint8_t>& v,
                              const std::vector<ViewRec>& views) {
  for (size_t i = 0; i < views.size(); i++) {
    const ViewRec& w = views[i];
    append_u8(v, w.kind);
    append_u8(v, w.mode);
    append_u8(v, w.filter);
    append_u8(v, w.codec_ver);
    append_u8(v, w.level);
    append_u8(v, w.fbits);
    append_u8(v, w.fmode);
    append_u8(v, w.idx_size);
    append_u64(v, w.off);
    append_u64(v, w.orig_len);
    append_u64(v, w.raw_len);
    append_u32(v, w.stride);
    append_u32(v, w.count);
    append_u32(v, (uint32_t)w.data.size());
    append_u32(v, 0u);
  }
}

PayloadMetaInfo payload_meta_info(const OutFile& of) {
  PayloadMetaInfo m;
  m.fixed_bytes = (uint64_t)kPayloadHdrSize +
                  (uint64_t)kSpanRecSize * of.file_spans.size() +
                  (uint64_t)kViewRecSize * of.file_views.size();
  for (size_t i = 0; i < of.file_views.size(); i++)
    if (of.file_views[i].kind == kViewUnfold) m.has_unfold = true;
  for (size_t ci = 0; ci < of.containers.size(); ci++) {
    const OutContainer& ct = of.containers[ci];
    m.fixed_bytes += (uint64_t)kB64HdrSize +
                     (uint64_t)kSpanRecSize * ct.spans.size() +
                     (uint64_t)kViewRecSize * ct.views.size();
    for (size_t i = 0; i < ct.views.size(); i++)
      if (ct.views[i].kind == kViewUnfold) m.has_unfold = true;
  }
  return m;
}

bool serialize_payload(const OutFile& of, std::vector<uint8_t>& pay) {
  pay.clear();
  if (of.file_spans.size() > kMaxRecords || of.file_views.size() > kMaxRecords ||
      of.containers.size() > kMaxRecords)
    return false;
  append_u8(pay, of.file_type);
  append_u8(pay, 0);
  append_u8(pay, 0);
  append_u8(pay, 0);
  append_u64(pay, of.orig_len);
  append_u32(pay, (uint32_t)of.file_spans.size());
  append_u32(pay, (uint32_t)of.file_views.size());
  append_u32(pay, (uint32_t)of.containers.size());
  append_u32(pay, 0u);
  append_span_table(pay, of.file_spans);
  append_view_table(pay, of.file_views);
  for (size_t ci = 0; ci < of.containers.size(); ci++) {
    const OutContainer& ct = of.containers[ci];
    if (ct.spans.size() > kMaxRecords || ct.views.size() > kMaxRecords) return false;
    append_u64(pay, ct.text_off);
    append_u64(pay, ct.text_len);
    append_u64(pay, ct.bin_len);
    append_u32(pay, (uint32_t)ct.spans.size());
    append_u32(pay, (uint32_t)ct.views.size());
    append_span_table(pay, ct.spans);
    append_view_table(pay, ct.views);
  }
  pay.insert(pay.end(), of.file_span_data.begin(), of.file_span_data.end());
  for (size_t i = 0; i < of.file_views.size(); i++)
    pay.insert(pay.end(), of.file_views[i].data.begin(), of.file_views[i].data.end());
  for (size_t ci = 0; ci < of.containers.size(); ci++) {
    const OutContainer& ct = of.containers[ci];
    pay.insert(pay.end(), ct.span_data.begin(), ct.span_data.end());
    for (size_t i = 0; i < ct.views.size(); i++)
      pay.insert(pay.end(), ct.views[i].data.begin(), ct.views[i].data.end());
  }
  return pay.size() <= (size_t)kMaxPayloadBytes &&
         pay.size() <= (size_t)UINT32_MAX;
}

/* ------------------------------------------------------------------ */
/* Payload decoding                                                    */
/* ------------------------------------------------------------------ */

static bool parse_view_rec(const uint8_t* p, size_t avail, size_t* pos,
                           ViewRec* v, uint32_t* data_len) {
  if (*pos + kViewRecSize > avail) return false;
  const uint8_t* q = p + *pos;
  v->kind = q[0];
  v->mode = q[1];
  v->filter = q[2];
  v->codec_ver = q[3];
  v->level = q[4];
  v->fbits = q[5];
  v->fmode = q[6];
  v->idx_size = q[7];
  v->off = ld64(q + 8);
  v->orig_len = ld64(q + 16);
  v->raw_len = ld64(q + 24);
  v->stride = ld32(q + 32);
  v->count = ld32(q + 36);
  *data_len = ld32(q + 40);
  if (ld32(q + 44) != 0) return false;
  *pos += kViewRecSize;
  return true;
}

static bool validate_view_rec(const ViewRec& v, uint32_t data_len) {
  if (v.kind != kViewUnfold && v.kind != kViewEncode) return false;
  if (v.mode > kModeIdx) return false;
  if (v.filter > kFilterExp) return false;
  if (v.codec_ver > 1) return false;
  if (v.level > 3) return false;
  if (v.count == 0) return false;
  if (v.orig_len == 0 || v.orig_len > kMaxViewRaw) return false;
  if (v.raw_len == 0 || v.raw_len > kMaxViewRaw) return false;
  if ((uint64_t)v.count * (uint64_t)v.stride != v.raw_len) return false;

  if (v.mode == kModeAttr) {
    if (v.stride < 4 || v.stride > 256 || (v.stride % 4u) != 0) return false;
    if (v.idx_size != 0) return false;
    if (v.fbits > 24 || v.fmode > 3) return false;
    if (v.kind == kViewUnfold) {
      if ((uint64_t)data_len != v.raw_len) return false;
      if (v.filter == kFilterOct) {
        int hi = v.stride == 4 ? 8 : 16;
        if (v.stride != 4 && v.stride != 8) return false;
        if (v.fbits < 2 || v.fbits > hi || v.fmode != 0) return false;
      } else if (v.filter == kFilterQuat) {
        if (v.stride != 8 || v.fbits < 4 || v.fbits > 16 || v.fmode != 0) return false;
      } else if (v.filter == kFilterExp) {
        if (v.fbits < 1 || v.fbits > 24) return false;
      } else {
        if (v.fbits != 0 || v.fmode != 0) return false;
      }
    } else {
      if (v.filter != kFilterNone || v.fbits != 0 || v.fmode != 0) return false;
      if (v.codec_ver != kPinnedVertexVersion || v.level != kVertexLevel) return false;
      if (v.orig_len != v.raw_len) return false;
      if (data_len == 0 || (uint64_t)data_len >= v.raw_len) return false;
    }
  } else {
    if (v.stride != 2 && v.stride != 4) return false;
    if (v.idx_size != v.stride) return false;
    if (v.filter != kFilterNone || v.fbits != 0 || v.fmode != 0) return false;
    if (v.mode == kModeTri && (v.count % 3u) != 0) return false;
    if (v.kind == kViewUnfold) {
      if ((uint64_t)data_len != v.raw_len) return false;
      if (v.level != 0) return false;
    } else {
      if (v.codec_ver != kPinnedIndexVersion || v.level != 0) return false;
      if (v.orig_len != v.raw_len) return false;
      if (data_len == 0 || (uint64_t)data_len >= v.raw_len) return false;
    }
  }
  return true;
}

static bool restore_view(const ViewRec& v, uint32_t data_len,
                         const uint8_t* data, uint8_t* dst) {
  if (v.kind == kViewUnfold) {
    std::vector<uint8_t> out;
    if (v.mode == kModeAttr) {
      const uint8_t* fin = data;
      std::vector<uint8_t> filtered;
      if (v.filter != kFilterNone) {
        apply_encode_filter(v.filter, data, v.count, v.stride, v.fbits, v.fmode,
                            filtered);
        fin = filtered.data();
      }
      size_t n = vertex_encode_buf(fin, v.count, v.stride, v.level, v.codec_ver,
                                   out);
      if (n != (size_t)v.orig_len) return false;
      memcpy(dst, out.data(), (size_t)v.orig_len);
      return true;
    }
    std::vector<uint32_t> idx;
    load_indices(data, v.count, v.idx_size, idx);
    size_t n = index_encode_buf(v.mode, idx.data(), v.count, v.codec_ver,
                                out);
    if (n != (size_t)v.orig_len) return false;
    memcpy(dst, out.data(), (size_t)v.orig_len);
    return true;
  }

  /* kViewEncode: decode the stored meshopt stream back to raw bytes. */
  if (v.mode == kModeAttr) {
    std::vector<uint8_t> raw;
    if (vertex_decode_buf(data, data_len, v.count, v.stride, raw) != 0)
      return false;
    if (raw.size() != (size_t)v.raw_len) return false;
    memcpy(dst, raw.data(), (size_t)v.raw_len);
    return true;
  }
  if (index_decode_to_bytes(v.mode, data, data_len, v.count, v.idx_size,
                            dst) != 0)
    return false;
  return true;
}

/* Check that sorted ranges [off, off+len) cover [0, total) once, no overlap. */
static bool ranges_cover_exact(std::vector<Span>& ranges, uint64_t total) {
  if (total == 0) return ranges.empty();
  if (ranges.empty()) return false;
  std::sort(ranges.begin(), ranges.end(),
            [](const Span& a, const Span& b) { return a.off < b.off; });
  uint64_t cur = 0;
  for (size_t i = 0; i < ranges.size(); i++) {
    if (ranges[i].len == 0) return false;
    if (ranges[i].off != cur) return false;
    cur += ranges[i].len;
    if (cur > total) return false;
  }
  return cur == total;
}

void collect_complement_spans(const uint8_t* base, uint64_t total,
                              std::vector<Span> excluded,
                              std::vector<Span>& spans,
                              std::vector<uint8_t>& span_data) {
  spans.clear();
  span_data.clear();
  std::sort(excluded.begin(), excluded.end(),
            [](const Span& a, const Span& b) { return a.off < b.off; });
  uint64_t cur = 0;
  for (size_t i = 0; i < excluded.size(); i++) {
    if (excluded[i].off > cur) {
      Span s;
      s.off = cur;
      s.len = excluded[i].off - cur;
      spans.push_back(s);
    }
    cur = excluded[i].off + excluded[i].len;
  }
  if (cur < total) {
    Span s;
    s.off = cur;
    s.len = total - cur;
    spans.push_back(s);
  }
  for (size_t i = 0; i < spans.size(); i++) {
    const uint8_t* p = base + spans[i].off;
    span_data.insert(span_data.end(), p, p + spans[i].len);
  }
}

struct ParsedB64 {
  uint64_t text_off = 0, text_len = 0, bin_len = 0;
  std::vector<Span> spans;
  std::vector<ViewRec> views;
  std::vector<uint32_t> view_len;
};

struct ParsedPayload {
  uint64_t orig_len = 0;
  std::vector<Span> file_spans;
  std::vector<ViewRec> file_views;
  std::vector<uint32_t> file_view_len;
  std::vector<ParsedB64> containers;
  size_t data_pos = 0;
};

static bool parse_span_table(const uint8_t* pay, size_t pay_len, size_t* pos,
                             uint32_t n, uint64_t limit,
                             std::vector<Span>& spans) {
  if ((uint64_t)n * kSpanRecSize > pay_len - *pos) return false;
  spans.resize(n);
  for (uint32_t i = 0; i < n; i++) {
    spans[i].off = ld64(pay + *pos);
    spans[i].len = ld64(pay + *pos + 8);
    *pos += kSpanRecSize;
    if (spans[i].len == 0 || !range_ok(spans[i].off, spans[i].len, limit))
      return false;
  }
  return true;
}

static bool parse_view_table(const uint8_t* pay, size_t pay_len, size_t* pos,
                             uint32_t n, uint64_t limit,
                             std::vector<ViewRec>& views,
                             std::vector<uint32_t>& view_len) {
  if ((uint64_t)n * kViewRecSize > pay_len - *pos) return false;
  views.resize(n);
  view_len.resize(n);
  for (uint32_t i = 0; i < n; i++) {
    if (!parse_view_rec(pay, pay_len, pos, &views[i], &view_len[i]))
      return false;
    if (!validate_view_rec(views[i], view_len[i])) return false;
    if (!range_ok(views[i].off, views[i].orig_len, limit)) return false;
  }
  return true;
}

static bool parse_payload(const uint8_t* pay, size_t pay_len,
                          uint64_t expect_raw, ParsedPayload& pp) {
  if (!pay || pay_len < kPayloadHdrSize) return false;
  uint8_t file_type = pay[0];
  if (file_type > kFileRawBuf) return false;
  if (pay[1] != 0 || pay[2] != 0 || pay[3] != 0) return false;
  uint64_t orig_len = ld64(pay + 4);
  if (orig_len != expect_raw || orig_len == 0 || orig_len > kMaxFileBytes)
    return false;
  uint32_t nfile_spans = ld32(pay + 12);
  uint32_t nfile_views = ld32(pay + 16);
  uint32_t nb64 = ld32(pay + 20);
  if (ld32(pay + 24) != 0) return false;
  if (nfile_spans > kMaxRecords || nfile_views > kMaxRecords ||
      nb64 > kMaxRecords)
    return false;

  pp.orig_len = orig_len;
  size_t pos = kPayloadHdrSize;
  if (!parse_span_table(pay, pay_len, &pos, nfile_spans, orig_len,
                        pp.file_spans))
    return false;
  if (!parse_view_table(pay, pay_len, &pos, nfile_views, orig_len,
                        pp.file_views, pp.file_view_len))
    return false;

  if ((uint64_t)nb64 * kB64HdrSize > pay_len - pos) return false;
  pp.containers.resize(nb64);
  for (uint32_t ci = 0; ci < nb64; ci++) {
    if (pos + kB64HdrSize > pay_len) return false;
    ParsedB64& ct = pp.containers[ci];
    ct.text_off = ld64(pay + pos);
    ct.text_len = ld64(pay + pos + 8);
    ct.bin_len = ld64(pay + pos + 16);
    uint32_t nspans = ld32(pay + pos + 24);
    uint32_t nviews = ld32(pay + pos + 28);
    pos += kB64HdrSize;
    if (ct.bin_len == 0 || ct.bin_len > kMaxFileBytes) return false;
    if (!range_ok(ct.text_off, ct.text_len, orig_len)) return false;
    uint64_t need_text = ((ct.bin_len + 2u) / 3u) * 4u;
    if (need_text != ct.text_len) return false;
    if (nspans > kMaxRecords || nviews > kMaxRecords) return false;
    if (!parse_span_table(pay, pay_len, &pos, nspans, ct.bin_len, ct.spans))
      return false;
    if (!parse_view_table(pay, pay_len, &pos, nviews, ct.bin_len, ct.views,
                          ct.view_len))
      return false;
  }

  /* The data section size must match the payload exactly. */
  uint64_t data_total = 0;
  for (size_t i = 0; i < pp.file_spans.size(); i++)
    data_total += pp.file_spans[i].len;
  for (size_t i = 0; i < pp.file_view_len.size(); i++)
    data_total += pp.file_view_len[i];
  for (size_t ci = 0; ci < pp.containers.size(); ci++) {
    for (size_t i = 0; i < pp.containers[ci].spans.size(); i++)
      data_total += pp.containers[ci].spans[i].len;
    for (size_t i = 0; i < pp.containers[ci].view_len.size(); i++)
      data_total += pp.containers[ci].view_len[i];
  }
  if (data_total != (uint64_t)(pay_len - pos)) return false;
  pp.data_pos = pos;
  return true;
}

static bool restore_container(const uint8_t* pay, size_t pay_len, size_t* dpos,
                              const ParsedB64& ct, uint8_t* out) {
  std::vector<uint8_t> bin((size_t)ct.bin_len, 0);
  std::vector<Span> cover;
  cover.reserve(ct.spans.size() + ct.views.size());
  for (size_t i = 0; i < ct.spans.size(); i++) {
    if (ct.spans[i].len > pay_len - *dpos) return false;
    memcpy(bin.data() + ct.spans[i].off, pay + *dpos,
           (size_t)ct.spans[i].len);
    *dpos += (size_t)ct.spans[i].len;
    cover.push_back(ct.spans[i]);
  }
  for (size_t i = 0; i < ct.views.size(); i++) {
    Span s;
    s.off = ct.views[i].off;
    s.len = ct.views[i].orig_len;
    cover.push_back(s);
  }
  if (!ranges_cover_exact(cover, ct.bin_len)) return false;
  for (size_t i = 0; i < ct.views.size(); i++) {
    if (ct.view_len[i] > pay_len - *dpos) return false;
    const uint8_t* vd = pay + *dpos;
    *dpos += ct.view_len[i];
    if (!restore_view(ct.views[i], ct.view_len[i], vd,
                      bin.data() + ct.views[i].off))
      return false;
  }
  std::string enc;
  b64_encode(bin.data(), bin.size(), enc);
  if (enc.size() != (size_t)ct.text_len) return false;
  memcpy(out + ct.text_off, enc.data(), enc.size());
  return true;
}

DecodeStatus decode_mesh_payload(const uint8_t* pay, size_t pay_len,
                               uint64_t expect_raw, std::vector<uint8_t>& out) {
  try {
    ParsedPayload pp;
    if (!parse_payload(pay, pay_len, expect_raw, pp))
      return DecodeStatus::BadData;
    std::vector<uint8_t> restored((size_t)pp.orig_len, 0);

    /* File spans, views and base64 text ranges must cover the file once. */
    std::vector<Span> cover;
    cover.reserve(pp.file_spans.size() + pp.file_views.size() +
                  pp.containers.size());
    for (size_t i = 0; i < pp.file_spans.size(); i++)
      cover.push_back(pp.file_spans[i]);
    for (size_t i = 0; i < pp.file_views.size(); i++) {
      Span s;
      s.off = pp.file_views[i].off;
      s.len = pp.file_views[i].orig_len;
      cover.push_back(s);
    }
    for (size_t ci = 0; ci < pp.containers.size(); ci++) {
      Span s;
      s.off = pp.containers[ci].text_off;
      s.len = pp.containers[ci].text_len;
      cover.push_back(s);
    }
    if (!ranges_cover_exact(cover, pp.orig_len)) return DecodeStatus::BadData;

    size_t dpos = pp.data_pos;
    for (size_t i = 0; i < pp.file_spans.size(); i++) {
      memcpy(restored.data() + pp.file_spans[i].off, pay + dpos,
             (size_t)pp.file_spans[i].len);
      dpos += (size_t)pp.file_spans[i].len;
    }
    for (size_t i = 0; i < pp.file_views.size(); i++) {
      if (pp.file_view_len[i] > pay_len - dpos)
        return DecodeStatus::BadData;
      const uint8_t* vd = pay + dpos;
      dpos += pp.file_view_len[i];
      if (!restore_view(pp.file_views[i], pp.file_view_len[i], vd,
                        restored.data() + pp.file_views[i].off))
        return DecodeStatus::BadData;
    }
    for (size_t ci = 0; ci < pp.containers.size(); ci++) {
      if (!restore_container(pay, pay_len, &dpos, pp.containers[ci],
                             restored.data()))
        return DecodeStatus::BadData;
    }
    if (dpos != pay_len) return DecodeStatus::BadData;
    out.swap(restored);
    return DecodeStatus::Ok;
  } catch (const std::bad_alloc&) {
    return DecodeStatus::NoMemory;
  }
}

}  // namespace meshlp
