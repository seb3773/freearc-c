/* GLB container and glTF JSON model parsing, view role analysis. */
#include "mesh_gltf_parse.h"

#include <stdint.h>
#include <string.h>

#include <string>
#include <vector>

#include "mesh_codec.h"
#include "mesh_common.h"

namespace meshlp {

struct AccInfo {
  long long bufferView = -1;
  long long byteOffset = 0;
  long long componentType = 0;
  long long count = 0;
  int comps = 0;
  int compSize = 0;
  bool typeOk = false;
  bool typeScalar = false;
  int role = 0; /* 0 none, 1 vertex attribute, 2 index, 3 conflict */
  bool triPossible = true;
};

static int comps_of_type(const std::string& t) {
  if (t == "SCALAR") return 1;
  if (t == "VEC2") return 2;
  if (t == "VEC3") return 3;
  if (t == "VEC4") return 4;
  if (t == "MAT2") return 4;
  if (t == "MAT3") return 9;
  if (t == "MAT4") return 16;
  return 0;
}

static int comp_size_of(long long ct) {
  switch (ct) {
    case 5120:
    case 5121: return 1;
    case 5122:
    case 5123: return 2;
    case 5125:
    case 5126: return 4;
    default: return 0;
  }
}

/* Extract base64 payload range of a data URI string value. */
static bool data_uri_payload(const JVal& uri, size_t* payload_off,
                             size_t* payload_len) {
  const std::string& s = uri.str;
  if (s.compare(0, 5, "data:") != 0) return false;
  size_t marker = s.find(";base64,");
  if (marker == std::string::npos) return false;
  size_t po = marker + 8;
  if (po > s.size()) return false;
  *payload_off = po;
  *payload_len = s.size() - po;
  return true;
}

static bool parse_gltf_buffers(const uint8_t* file, size_t json_off,
                               int file_type, bool has_bin, size_t bin_off,
                               size_t bin_len, const JVal& root,
                               std::vector<BufInfo>& bufs) {
  const JVal* buffers = root.get("buffers");
  if (!buffers || buffers->type != JVal::JArr || buffers->arr.empty())
    return false;
  bufs.assign(buffers->arr.size(), BufInfo());
  bool bin_assigned = false;
  for (size_t i = 0; i < buffers->arr.size(); i++) {
    const JVal& b = buffers->arr[i];
    if (b.type != JVal::JObj) return false;
    long long blen = 0;
    if (!jint(&b, "byteLength", &blen) || blen < 0) return false;
    bufs[i].byteLength = (uint64_t)blen;
    const JVal* uri = b.get("uri");
    if (uri && uri->type == JVal::JStr) {
      size_t po = 0, pl = 0;
      if (data_uri_payload(*uri, &po, &pl)) {
        /* The raw JSON token must match the decoded string so offsets are
         * exact, and the base64 text must round-trip bit-exactly. */
        if (uri->str.size() == (size_t)(uri->str_end - uri->str_begin) &&
            pl > 0 && (pl % 4u) == 0 && po + pl == uri->str.size()) {
          const uint8_t* raw_text = file + json_off + uri->str_begin;
          bool has_escape = false;
          for (size_t k = uri->str_begin; k < uri->str_end; k++)
            if (file[json_off + k] == '\\') has_escape = true;
          if (!has_escape) {
            uint64_t dec_len = ((uint64_t)pl / 4u) * 3u;
            const uint8_t* b64text = raw_text + po;
            if (pl >= 1 && b64text[pl - 1] == '=') dec_len--;
            if (pl >= 2 && b64text[pl - 2] == '=') dec_len--;
            if (dec_len == bufs[i].byteLength && dec_len <= kMaxFileBytes) {
              std::vector<uint8_t> dec;
              if (b64_decode(b64text, pl, dec) && dec.size() == dec_len) {
                std::string re;
                b64_encode(dec.data(), dec.size(), re);
                if (re.size() == pl && memcmp(re.data(), b64text, pl) == 0) {
                  bufs[i].kind = 2;
                  bufs[i].text_off = json_off + uri->str_begin + po;
                  bufs[i].text_len = pl;
                  bufs[i].data.swap(dec);
                }
              }
            }
          }
        }
      }
    } else if (!uri) {
      if (file_type == kFileGlb && has_bin && !bin_assigned) {
        if (bufs[i].byteLength > bin_len) return false;
        bufs[i].kind = 1;
        bufs[i].file_off = bin_off;
        bin_assigned = true;
      }
    } else if (uri->type != JVal::JStr) {
      return false;
    }
  }
  return true;
}

static bool parse_ext_info(const JVal* exts, const std::vector<BufInfo>& bufs,
                           ExtInfo& e) {
  if (exts->type != JVal::JObj) return false;
  const JVal* eext = exts->get("EXT_meshopt_compression");
  const JVal* kext = exts->get("KHR_meshopt_compression");
  if (eext && kext) return false;
  const JVal* ext = eext ? eext : kext;
  if (!ext) return true;
  if (ext->type != JVal::JObj) return false;
  e.present = eext ? 1 : 2;
  if (!jint(ext, "buffer", &e.buffer) || e.buffer < 0 ||
      (uint64_t)e.buffer >= bufs.size())
    return false;
  if (!jint_default(ext, "byteOffset", 0, &e.byteOffset) || e.byteOffset < 0)
    return false;
  if (!jint(ext, "byteLength", &e.byteLength) || e.byteLength <= 0)
    return false;
  if (!jint(ext, "byteStride", &e.byteStride) || e.byteStride <= 0)
    return false;
  if (!jint(ext, "count", &e.count) || e.count <= 0) return false;
  const JVal* mode = ext->get("mode");
  if (!mode || mode->type != JVal::JStr) return false;
  if (mode->str == "ATTRIBUTES")
    e.mode = kModeAttr;
  else if (mode->str == "TRIANGLES")
    e.mode = kModeTri;
  else if (mode->str == "INDICES")
    e.mode = kModeIdx;
  else
    return false;
  const JVal* filt = ext->get("filter");
  if (filt) {
    if (filt->type != JVal::JStr) return false;
    if (filt->str == "NONE")
      e.filter = kFilterNone;
    else if (filt->str == "OCTAHEDRAL")
      e.filter = kFilterOct;
    else if (filt->str == "QUATERNION")
      e.filter = kFilterQuat;
    else if (filt->str == "EXPONENTIAL")
      e.filter = kFilterExp;
    else if (filt->str == "COLOR")
      e.filter = kFilterColor;
    else
      return false;
  }
  int is_color = 0;
  if (!filter_allowed(e.filter, e.mode, (uint64_t)e.byteStride, &is_color))
    return false;
  if (is_color) {
    if (e.present == 1) return false; /* COLOR is KHR only */
    e.unsupported = 1;
  }
  if (e.mode == kModeAttr) {
    if (e.byteStride % 4 != 0 || e.byteStride > 256) return false;
  } else {
    if (e.byteStride != 2 && e.byteStride != 4) return false;
    if (e.mode == kModeTri && (e.count % 3) != 0) return false;
  }
  if ((uint64_t)e.count > kMaxViewRaw / (uint64_t)e.byteStride) return false;
  if (!range_ok((uint64_t)e.byteOffset, (uint64_t)e.byteLength,
                bufs[(size_t)e.buffer].byteLength))
    return false;
  return true;
}

static bool parse_gltf_views(const JVal& root, const std::vector<BufInfo>& bufs,
                             std::vector<ViewInfo>& views) {
  const JVal* bvs = root.get("bufferViews");
  if (!bvs || bvs->type != JVal::JArr) return false;
  views.assign(bvs->arr.size(), ViewInfo());
  for (size_t i = 0; i < bvs->arr.size(); i++) {
    const JVal& bv = bvs->arr[i];
    if (bv.type != JVal::JObj) return false;
    ViewInfo& v = views[i];
    if (!jint(&bv, "buffer", &v.buffer) || v.buffer < 0 ||
        (uint64_t)v.buffer >= bufs.size())
      return false;
    if (!jint_default(&bv, "byteOffset", 0, &v.byteOffset) || v.byteOffset < 0)
      return false;
    if (!jint(&bv, "byteLength", &v.byteLength) || v.byteLength <= 0)
      return false;
    const JVal* bs = bv.get("byteStride");
    if (bs) {
      if (bs->type != JVal::JNum || !bs->is_int || bs->num <= 0) return false;
      v.byteStride = bs->num;
    }
    if (!range_ok((uint64_t)v.byteOffset, (uint64_t)v.byteLength,
                  bufs[(size_t)v.buffer].byteLength))
      return false;

    const JVal* exts = bv.get("extensions");
    if (exts && !parse_ext_info(exts, bufs, v.ext)) return false;
    if (v.ext.present) {
      if (v.byteStride > 0 && v.byteStride != v.ext.byteStride) return false;
      if ((uint64_t)v.ext.byteStride * (uint64_t)v.ext.count !=
          (uint64_t)v.byteLength)
        return false;
    }
  }
  return true;
}

static bool mark_attribute_ref(const JVal& av,
                               std::vector<AccInfo>& accessors) {
  if (av.type != JVal::JNum || !av.is_int || av.num < 0 ||
      (uint64_t)av.num >= accessors.size())
    return false;
  AccInfo& ai = accessors[(size_t)av.num];
  if (ai.role == 0)
    ai.role = 1;
  else if (ai.role != 1)
    ai.role = 3;
  return true;
}

static bool mark_accessor_roles(const JVal* meshes,
                                std::vector<AccInfo>& accessors) {
  if (!meshes) return true;
  if (meshes->type != JVal::JArr) return false;
  for (size_t mi = 0; mi < meshes->arr.size(); mi++) {
    const JVal& m = meshes->arr[mi];
    if (m.type != JVal::JObj) return false;
    const JVal* prims = m.get("primitives");
    if (!prims) continue;
    if (prims->type != JVal::JArr) return false;
    for (size_t pi = 0; pi < prims->arr.size(); pi++) {
      const JVal& prim = prims->arr[pi];
      if (prim.type != JVal::JObj) return false;
      long long pmode = 4;
      if (!jint_default(&prim, "mode", 4, &pmode) || pmode < 0 || pmode > 6)
        return false;
      const JVal* ind = prim.get("indices");
      if (ind) {
        if (ind->type != JVal::JNum || !ind->is_int || ind->num < 0 ||
            (uint64_t)ind->num >= accessors.size())
          return false;
        AccInfo& ai = accessors[(size_t)ind->num];
        if (ai.role == 0)
          ai.role = 2;
        else if (ai.role != 2)
          ai.role = 3;
        if (pmode != 4) ai.triPossible = false;
      }
      const JVal* attrs = prim.get("attributes");
      if (attrs) {
        if (attrs->type != JVal::JObj) return false;
        for (size_t k = 0; k < attrs->obj.size(); k++)
          if (!mark_attribute_ref(attrs->obj[k].second, accessors))
            return false;
      }
      const JVal* targets = prim.get("targets");
      if (targets) {
        if (targets->type != JVal::JArr) return false;
        for (size_t ti = 0; ti < targets->arr.size(); ti++) {
          const JVal& tgt = targets->arr[ti];
          if (tgt.type != JVal::JObj) return false;
          for (size_t k = 0; k < tgt.obj.size(); k++)
            if (!mark_attribute_ref(tgt.obj[k].second, accessors))
              return false;
        }
      }
    }
  }
  return true;
}

static bool parse_gltf_accessors(const JVal& root, size_t nviews,
                                 std::vector<AccInfo>& accessors) {
  const JVal* accs = root.get("accessors");
  if (accs) {
    if (accs->type != JVal::JArr) return false;
    accessors.resize(accs->arr.size());
    for (size_t i = 0; i < accs->arr.size(); i++) {
      const JVal& a = accs->arr[i];
      if (a.type != JVal::JObj) return false;
      AccInfo& ai = accessors[i];
      if (!jint(&a, "componentType", &ai.componentType)) return false;
      if (!jint_default(&a, "byteOffset", 0, &ai.byteOffset) || ai.byteOffset < 0)
        return false;
      if (!jint(&a, "count", &ai.count) || ai.count < 0) return false;
      const JVal* type = a.get("type");
      if (type) {
        if (type->type != JVal::JStr) return false;
        ai.comps = comps_of_type(type->str);
        ai.typeScalar = (type->str == "SCALAR");
      }
      ai.compSize = comp_size_of(ai.componentType);
      ai.typeOk = (ai.comps > 0 && ai.compSize > 0);
      const JVal* bview = a.get("bufferView");
      if (bview) {
        if (bview->type != JVal::JNum || !bview->is_int || bview->num < 0 ||
            (uint64_t)bview->num >= nviews)
          return false;
        ai.bufferView = bview->num;
      }
    }
  }
  return mark_accessor_roles(root.get("meshes"), accessors);
}

static void compute_view_roles(const std::vector<ViewInfo>& views,
                               const std::vector<AccInfo>& accessors,
                               std::vector<ViewRole>& vroles) {
  vroles.assign(views.size(), ViewRole());
  for (size_t i = 0; i < accessors.size(); i++) {
    const AccInfo& ai = accessors[i];
    if (ai.bufferView < 0) continue;
    const ViewInfo& v = views[(size_t)ai.bufferView];
    ViewRole& vr = vroles[(size_t)ai.bufferView];
    if (ai.role == 0 || ai.role == 3) {
      vr.hasOther = 1;
      continue;
    }
    if (ai.role == 2) {
      bool ok = ai.typeOk && ai.typeScalar &&
                (ai.componentType == 5123 || ai.componentType == 5125) &&
                ai.byteOffset == 0 && ai.count > 0 && v.byteStride < 0 &&
                v.ext.present == 0 && ai.compSize > 0 &&
                (uint64_t)v.byteLength % (uint64_t)ai.compSize == 0 &&
                (uint64_t)ai.count ==
                    (uint64_t)v.byteLength / (uint64_t)ai.compSize;
      if (!ok) {
        vr.hasOther = 1;
        continue;
      }
      vr.hasIndex = 1;
      if (vr.idxSize == 0)
        vr.idxSize = ai.compSize;
      else if (vr.idxSize != ai.compSize)
        vr.idxBad = true;
      if (!(ai.triPossible && (ai.count % 3) == 0)) vr.idxTri = false;
    } else if (ai.role == 1) {
      if (ai.componentType == 5126) vr.attrFloat = true;
      if (!ai.typeOk || ai.count <= 0) {
        vr.hasOther = 1;
        continue;
      }
      long long elem = (long long)ai.comps * (long long)ai.compSize;
      long long stride = 0;
      if (v.byteStride > 0) {
        stride = v.byteStride;
        /* Overflow-safe bounds check for untrusted JSON numbers. */
        uint64_t uoff = (uint64_t)ai.byteOffset;
        uint64_t ucnt = (uint64_t)ai.count;
        uint64_t ustr = (uint64_t)stride;
        uint64_t uelem = (uint64_t)elem;
        bool fits = false;
        if (ucnt > 0 && ustr > 0 && uelem > 0 &&
            ucnt - 1u <= (UINT64_MAX - uelem) / ustr) {
          uint64_t need = (ucnt - 1u) * ustr + uelem;
          uint64_t vlen = (uint64_t)v.byteLength;
          fits = (uoff <= vlen && need <= vlen - uoff);
        }
        if (!fits) {
          vr.hasOther = 1;
          continue;
        }
      } else {
        if (ai.byteOffset != 0 ||
            (uint64_t)ai.count > UINT64_MAX / (uint64_t)elem ||
            (uint64_t)ai.count * (uint64_t)elem != (uint64_t)v.byteLength) {
          vr.hasOther = 1;
          continue;
        }
        stride = elem;
      }
      if (stride <= 0 || stride > 0x7FFFFFFF) {
        vr.hasOther = 1;
        continue;
      }
      vr.hasAttr = 1;
      if (vr.attrStride == 0)
        vr.attrStride = (int)stride;
      else if (vr.attrStride != (int)stride)
        vr.attrStrideAmb = true;
    }
  }
}

bool parse_gltf_model(const uint8_t* file, size_t json_off, int file_type,
                      bool has_bin, size_t bin_off, size_t bin_len,
                      const JVal& root, std::vector<BufInfo>& bufs,
                      std::vector<ViewInfo>& views,
                      std::vector<ViewRole>& vroles) {
  if (!parse_gltf_buffers(file, json_off, file_type, has_bin, bin_off, bin_len,
                          root, bufs))
    return false;
  if (!parse_gltf_views(root, bufs, views)) return false;
  std::vector<AccInfo> accessors;
  if (!parse_gltf_accessors(root, views.size(), accessors)) return false;
  compute_view_roles(views, accessors, vroles);
  return true;
}

bool parse_glb(const uint8_t* p, size_t len, GlbInfo* out) {
  uint32_t total = 0;
  if (!glb_prefix_ok(p, len, &total)) return false;
  if ((uint64_t)total != (uint64_t)len) return false;
  size_t off = 12;
  bool has_json = false, has_bin = false;
  out->json_off = 0;
  out->json_len = 0;
  out->has_bin = false;
  out->bin_off = 0;
  out->bin_len = 0;
  while (off < len) {
    if (len - off < 8u) return false;
    uint32_t clen = ld32(p + off);
    uint32_t ctype = ld32(p + off + 4);
    off += 8u;
    if ((uint64_t)clen > (uint64_t)(len - off)) return false;
    if (!has_json) {
      if (ctype != 0x4E4F534Au) return false;
      has_json = true;
      out->json_off = off;
      out->json_len = clen;
    } else if (ctype == 0x004E4942u && !has_bin) {
      has_bin = true;
      out->bin_off = off;
      out->bin_len = clen;
    }
    off += clen;
  }
  out->has_bin = has_bin;
  return has_json && out->json_len > 0;
}

}  // namespace meshlp
