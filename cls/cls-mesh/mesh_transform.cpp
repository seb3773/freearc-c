/* glTF/GLB lossless view transforms and payload assembly. */
#include "mesh_transform.h"

#include <stdint.h>
#include <string.h>

#include <string>
#include <utility>
#include <vector>

#include "mesh_codec.h"
#include "mesh_common.h"
#include "mesh_container.h"
#include "mesh_gltf_parse.h"
#include "mesh_json.h"

namespace meshlp {

static bool try_unfold(const uint8_t* comp, size_t comp_len, int ext_kind,
                       int mode, int filter, uint32_t stride, uint32_t count,
                       ViewRec* c) {
  if (comp_len == 0 || count == 0 || stride == 0) return false;
  uint64_t raw_len = (uint64_t)count * (uint64_t)stride;
  if (raw_len > kMaxViewRaw) return false;
  uint8_t hdr = comp[0];

  if (mode == kModeAttr) {
    if (stride < 4 || stride > 256 || (stride % 4u) != 0) return false;
    if (hdr != 0xa0 && !(ext_kind == 2 && hdr == 0xa1)) return false;
    int ver = hdr & 0x0f;
    if (ver > 1) return false;
    std::vector<uint8_t> filtered;
    if (vertex_decode_buf(comp, comp_len, count, stride, filtered) != 0)
      return false;
    std::vector<uint8_t> raw = filtered;
    int fbits = 0, fmode = 0;
    if (filter != kFilterNone) {
      apply_decode_filter(filter, raw.data(), count, stride);
      if (!recover_filter(filter, raw.data(), filtered.data(), count, stride,
                          &fbits, &fmode))
        return false;
    }
    static const int kLevelsV1[4] = {2, 3, 1, 0};
    const int* levels = (ver == 0) ? kLevelsV1 + 3 : kLevelsV1; /* v0: level 0 */
    int nlevels = (ver == 0) ? 1 : 4;
    std::vector<uint8_t> tmp;
    int matched_level = -1;
    for (int li = 0; li < nlevels; li++) {
      size_t n = vertex_encode_buf(filtered.data(), count, stride, levels[li],
                                   ver, tmp);
      if (n == comp_len && memcmp(tmp.data(), comp, comp_len) == 0) {
        matched_level = levels[li];
        break;
      }
    }
    if (matched_level < 0) return false;
    c->kind = kViewUnfold;
    c->mode = kModeAttr;
    c->filter = (uint8_t)filter;
    c->codec_ver = (uint8_t)ver;
    c->level = (uint8_t)matched_level;
    c->fbits = (uint8_t)fbits;
    c->fmode = (uint8_t)fmode;
    c->idx_size = 0;
    c->stride = stride;
    c->count = count;
    c->orig_len = comp_len;
    c->raw_len = raw_len;
    c->data.swap(raw);
    return true;
  }

  /* Index modes. */
  if (stride != 2 && stride != 4) return false;
  uint8_t want = (mode == kModeTri) ? 0xe0 : 0xd0;
  if ((hdr & 0xf0) != want) return false;
  int ver = hdr & 0x0f;
  if (ver > 1) return false;
  if (mode == kModeTri && (count % 3u) != 0) return false;

  std::vector<uint8_t> raw((size_t)raw_len);
  if (index_decode_to_bytes((uint8_t)mode, comp, comp_len, count, stride,
                            raw.data()) != 0)
    return false;
  std::vector<uint32_t> idx;
  load_indices(raw.data(), count, stride, idx);
  std::vector<uint8_t> tmp;
  size_t n = index_encode_buf((uint8_t)mode, idx.data(), count, ver, tmp);
  if (n != comp_len || memcmp(tmp.data(), comp, comp_len) != 0) return false;

  c->kind = kViewUnfold;
  c->mode = (uint8_t)mode;
  c->filter = kFilterNone;
  c->codec_ver = (uint8_t)ver;
  c->level = 0;
  c->fbits = 0;
  c->fmode = 0;
  c->idx_size = (uint8_t)stride;
  c->stride = stride;
  c->count = count;
  c->orig_len = comp_len;
  c->raw_len = raw_len;
  c->data.swap(raw);
  return true;
}

/* Try to encode raw bytes. The result is accepted only when it is smaller
 * than the raw bytes and decodes back to the exact original bytes. */
static bool try_encode(const uint8_t* raw, uint64_t raw_len, int mode,
                       uint32_t stride, uint32_t count, uint32_t idx_size,
                       ViewRec* c) {
  if (raw_len == 0 || raw_len > kMaxViewRaw) return false;
  if (mode == kModeAttr) {
    if (stride < 4 || stride > 256 || (stride % 4u) != 0) return false;
    if (!view_bounds_ok(raw_len, stride, count)) return false;
    std::vector<uint8_t> comp;
    size_t n = vertex_encode_buf(raw, count, stride, kVertexLevel,
                                 kPinnedVertexVersion, comp);
    if (n == 0 || n >= raw_len) return false;
    std::vector<uint8_t> dec;
    if (vertex_decode_buf(comp.data(), n, count, stride, dec) != 0) return false;
    if (dec.size() != (size_t)raw_len ||
        memcmp(dec.data(), raw, (size_t)raw_len) != 0)
      return false;
    c->kind = kViewEncode;
    c->mode = kModeAttr;
    c->filter = kFilterNone;
    c->codec_ver = (uint8_t)kPinnedVertexVersion;
    c->level = (uint8_t)kVertexLevel;
    c->fbits = 0;
    c->fmode = 0;
    c->idx_size = 0;
    c->stride = stride;
    c->count = count;
    c->orig_len = raw_len;
    c->raw_len = raw_len;
    c->data.swap(comp);
    return true;
  }

  if (idx_size != 2 && idx_size != 4) return false;
  if (!view_bounds_ok(raw_len, idx_size, count)) return false;
  if (mode == kModeTri && (count % 3u) != 0) return false;
  std::vector<uint32_t> idx;
  load_indices(raw, count, idx_size, idx);
  std::vector<uint8_t> comp;
  size_t n = index_encode_buf((uint8_t)mode, idx.data(), count,
                              kPinnedIndexVersion, comp);
  if (n == 0 || n >= raw_len) return false;
  std::vector<uint8_t> dec((size_t)raw_len);
  if (index_decode_to_bytes((uint8_t)mode, comp.data(), n, count, idx_size,
                            dec.data()) != 0)
    return false;
  uint8_t chosen_mode = (uint8_t)mode;
  if (memcmp(dec.data(), raw, (size_t)raw_len) != 0) {
    /* §5: triangle encoding may reorder triangles. Try the order-preserving
     * INDICES mode and keep it only if it is smaller and decodes exactly. */
    if (mode != kModeTri) return false;
    chosen_mode = kModeIdx;
    n = index_encode_buf(chosen_mode, idx.data(), count,
                         kPinnedIndexVersion, comp);
    if (n == 0 || n >= raw_len) return false;
    if (index_decode_to_bytes(chosen_mode, comp.data(), n, count, idx_size,
                              dec.data()) != 0)
      return false;
    if (memcmp(dec.data(), raw, (size_t)raw_len) != 0) return false;
  }

  c->kind = kViewEncode;
  c->mode = chosen_mode;
  c->filter = kFilterNone;
  c->codec_ver = (uint8_t)kPinnedIndexVersion;
  c->level = 0;
  c->fbits = 0;
  c->fmode = 0;
  c->idx_size = (uint8_t)idx_size;
  c->stride = idx_size;
  c->count = count;
  c->orig_len = raw_len;
  c->raw_len = raw_len;
  c->data.swap(comp);
  return true;
}

/* A transformed candidate plus the buffer location it came from. */
struct Candidate {
  ViewRec view;
  int buf_idx = -1;
  uint64_t rel_off = 0;
};

static const uint8_t* buffer_ptr(const uint8_t* file, const BufInfo& b,
                                 uint64_t rel_off) {
  if (b.kind == 1) return file + b.file_off + rel_off;
  return b.data.data() + (size_t)rel_off;
}

static bool collect_candidates(const uint8_t* file, const MeshOpts& opts,
                               const std::vector<BufInfo>& bufs,
                               const std::vector<ViewInfo>& views,
                               const std::vector<ViewRole>& vroles,
                               std::vector<Candidate>& cands) {
  std::vector<std::vector<Span> > used(bufs.size());

  if (opts.enable_unfold) {
    for (size_t i = 0; i < views.size(); i++) {
      const ViewInfo& v = views[i];
      const ExtInfo& e = v.ext;
      if (!e.present || e.unsupported) continue;
      /* §4 unfold guards: unfiltered FLOAT32 attribute views stay compressed,
       * and so do dense views whose decoded size exceeds 2.5x compressed. */
      if (e.mode == kModeAttr && e.filter == kFilterNone &&
          vroles[i].attrFloat)
        continue;
      uint64_t orig_len_est = (uint64_t)e.byteLength;
      uint64_t raw_est = (uint64_t)e.byteStride * (uint64_t)e.count;
      if (raw_est * kUnfoldExpansionDenominator >
          orig_len_est * kUnfoldExpansionNumerator)
        continue;
      const BufInfo& eb = bufs[(size_t)e.buffer];
      if (eb.kind == 0) continue;
      const uint8_t* src = buffer_ptr(file, eb, (uint64_t)e.byteOffset);
      Candidate cand;
      if (try_unfold(src, (size_t)e.byteLength, e.present, e.mode, e.filter,
                     (uint32_t)e.byteStride, (uint32_t)e.count,
                     &cand.view)) {
        cand.buf_idx = (int)e.buffer;
        cand.rel_off = (uint64_t)e.byteOffset;
        if (!ranges_overlap(used[(size_t)e.buffer], cand.rel_off,
                            cand.view.orig_len)) {
          Span rg;
          rg.off = cand.rel_off;
          rg.len = cand.view.orig_len;
          used[(size_t)e.buffer].push_back(rg);
          cands.push_back(std::move(cand));
        }
      }
    }
  }

  if (opts.enable_encode) {
    for (size_t i = 0; i < views.size(); i++) {
      const ViewInfo& v = views[i];
      if (v.ext.present) continue;
      const ViewRole& vr = vroles[i];
      int mode = -1;
      uint32_t stride = 0, count = 0, idx_size = 0;
      /* §4 encode gate: FLOAT32 attribute views stay raw; quantized/integer
       * attributes and index views are eligible. */
      bool attr_ok = vr.hasAttr && !vr.hasIndex && !vr.hasOther &&
                     !vr.attrStrideAmb && vr.attrStride > 0 && !vr.attrFloat;
      if (vr.hasIndex && !vr.hasAttr && !vr.hasOther && !vr.idxBad &&
          (vr.idxSize == 2 || vr.idxSize == 4)) {
        uint64_t cnt = (uint64_t)v.byteLength / (uint64_t)vr.idxSize;
        if (cnt > 0 && cnt <= 0xFFFFFFFFull &&
            cnt * (uint64_t)vr.idxSize == (uint64_t)v.byteLength &&
            cnt * (uint64_t)vr.idxSize <= kMaxViewRaw) {
          mode = vr.idxTri ? kModeTri : kModeIdx;
          stride = (uint32_t)vr.idxSize;
          idx_size = (uint32_t)vr.idxSize;
          count = (uint32_t)cnt;
        }
      } else if (attr_ok) {
        /* FLOAT32 attribute views stay raw: measurements on Khronos assets
         * show meshopt's byte-delta encoding of raw float data reduces the
         * LZMA/LZMA2 efficiency of the following compressor. Quantized
         * integer attributes (KHR_mesh_quantization, gltfpack output) are
         * encoded. */
        uint64_t st = (uint64_t)vr.attrStride;
        if (st >= 4 && st <= 256 && (st % 4u) == 0 &&
            ((uint64_t)v.byteLength % st) == 0) {
          uint64_t cnt = (uint64_t)v.byteLength / st;
          if (cnt > 0 && cnt <= 0xFFFFFFFFull && cnt * st <= kMaxViewRaw) {
            mode = kModeAttr;
            stride = (uint32_t)st;
            count = (uint32_t)cnt;
          }
        }
      }
      if (mode < 0) continue;
      const BufInfo& vb = bufs[(size_t)v.buffer];
      if (vb.kind == 0) continue;
      if (ranges_overlap(used[(size_t)v.buffer], (uint64_t)v.byteOffset,
                         (uint64_t)v.byteLength))
        continue;
      const uint8_t* src = buffer_ptr(file, vb, (uint64_t)v.byteOffset);
      Candidate cand;
      if (try_encode(src, (uint64_t)v.byteLength, mode, stride, count, idx_size,
                     &cand.view)) {
        cand.buf_idx = (int)v.buffer;
        cand.rel_off = (uint64_t)v.byteOffset;
        Span rg;
        rg.off = cand.rel_off;
        rg.len = cand.view.orig_len;
        used[(size_t)v.buffer].push_back(rg);
        cands.push_back(std::move(cand));
      }
    }
  }
  return !cands.empty();
}

static bool build_gltf_outfile(const uint8_t* file, size_t file_len,
                               int file_type, const std::vector<BufInfo>& bufs,
                               std::vector<Candidate>& cands, OutFile& of) {
  of = OutFile();
  of.file_type = (uint8_t)file_type;
  of.orig_len = file_len;
  std::vector<Span> file_ranges;

  /* Containers per base64 buffer that has candidates. */
  std::vector<int> buf_container(bufs.size(), -1);
  for (size_t ci = 0; ci < cands.size(); ci++) {
    Candidate& cand = cands[ci];
    ViewRec& c = cand.view;
    const BufInfo& b = bufs[(size_t)cand.buf_idx];
    c.off = (b.kind == 1) ? b.file_off + cand.rel_off : cand.rel_off;
    if (b.kind == 1) {
      Span rg;
      rg.off = c.off;
      rg.len = c.orig_len;
      file_ranges.push_back(rg);
      of.file_views.push_back(std::move(c));
    } else { /* kind 2 */
      int idx = buf_container[(size_t)cand.buf_idx];
      if (idx < 0) {
        OutContainer ct;
        ct.text_off = b.text_off;
        ct.text_len = b.text_len;
        ct.bin_len = b.byteLength;
        of.containers.push_back(std::move(ct));
        idx = (int)of.containers.size() - 1;
        buf_container[(size_t)cand.buf_idx] = idx;
        Span tr;
        tr.off = b.text_off;
        tr.len = b.text_len;
        file_ranges.push_back(tr);
      }
      of.containers[(size_t)idx].views.push_back(std::move(c));
    }
  }

  /* Container spans and data come from the decoded buffer. */
  for (size_t bi = 0; bi < bufs.size(); bi++) {
    int idx = buf_container[bi];
    if (idx < 0) continue;
    OutContainer& ct = of.containers[(size_t)idx];
    const BufInfo& b = bufs[bi];
    std::vector<Span> vranges;
    vranges.reserve(ct.views.size());
    for (size_t i = 0; i < ct.views.size(); i++) {
      Span s;
      s.off = ct.views[i].off;
      s.len = ct.views[i].orig_len;
      vranges.push_back(s);
    }
    collect_complement_spans(b.data.data(), b.byteLength, vranges, ct.spans,
                             ct.span_data);
  }

  collect_complement_spans(file, file_len, file_ranges, of.file_spans,
                           of.file_span_data);
  return true;
}

static bool finalize_payload(OutFile& of, const uint8_t* raw, uint64_t raw_len,
                             bool verify, std::vector<uint8_t>& pay_out,
                             TransformStats* stats_out) {
  TransformStats st;
  PayloadMetaInfo meta = payload_meta_info(of);
  st.has_unfold = meta.has_unfold;
  st.meta_bytes = meta.fixed_bytes;
  std::vector<uint8_t> pay;
  bool serialized = serialize_payload(of, pay);
  of = OutFile(); /* release transform buffers before verification */
  if (!serialized) return false;
  if (verify) {
    std::vector<uint8_t> check;
    if (decode_mesh_payload(pay.data(), pay.size(), raw_len, check) !=
        DecodeStatus::Ok)
      return false;
    if (check.size() != raw_len ||
        memcmp(check.data(), raw, (size_t)raw_len) != 0)
      return false;
  }
  pay_out.swap(pay);
  if (stats_out) *stats_out = st;
  return true;
}

bool try_transform_gltf(const uint8_t* file, size_t file_len,
                        const MeshOpts& opts, int file_type, size_t json_off,
                        size_t json_len, bool has_bin, size_t bin_off,
                        size_t bin_len, std::vector<uint8_t>& pay_out,
                        TransformStats* stats_out) {
  JVal root;
  {
    JsonParser jp(file + json_off, json_len);
    if (!jp.parse_root(root)) return false;
  }
  if (root.type != JVal::JObj) return false;
  if (!root.get("asset")) return false;

  std::vector<BufInfo> bufs;
  std::vector<ViewInfo> views;
  std::vector<ViewRole> vroles;
  if (!parse_gltf_model(file, json_off, file_type, has_bin, bin_off, bin_len,
                        root, bufs, views, vroles))
    return false;
  std::vector<Candidate> cands;
  if (!collect_candidates(file, opts, bufs, views, vroles, cands))
    return false;
  OutFile of;
  if (!build_gltf_outfile(file, file_len, file_type, bufs, cands, of))
    return false;
  return finalize_payload(of, file, file_len, opts.verify_roundtrip, pay_out,
                          stats_out);
}

/* Transform an explicit raw buffer layout (whole stream is one view). */
bool try_transform_raw(const uint8_t* data, size_t len, const MeshOpts& opts,
                       std::vector<uint8_t>& pay_out,
                       TransformStats* stats_out) {
  if (!opts.enable_encode) return false;
  if (!raw_layout_matches(&opts, len)) return false;
  int mode = -1;
  uint32_t stride = 0, idx_size = 0;
  if (opts.raw_mode == 1) {
    mode = kModeAttr;
    stride = opts.vtx;
  } else if (opts.raw_mode == 2) {
    mode = kModeTri;
    stride = opts.idx;
    idx_size = opts.idx;
  } else if (opts.raw_mode == 3) {
    mode = kModeIdx;
    stride = opts.idx;
    idx_size = opts.idx;
  } else {
    return false;
  }
  ViewRec c;
  if (!try_encode(data, len, mode, stride, (uint32_t)opts.count, idx_size, &c))
    return false;
  OutFile of;
  of.file_type = kFileRawBuf;
  of.orig_len = len;
  c.off = 0;
  of.file_views.push_back(std::move(c));
  if (!finalize_payload(of, data, len, opts.verify_roundtrip, pay_out,
                        stats_out))
    return false;
  if (stats_out) stats_out->is_raw_layout = true;
  return true;
}

}  // namespace meshlp
