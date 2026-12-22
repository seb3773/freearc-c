/* Whole-file size guard and deterministic LZMA1 size trial. */
#include "mesh_guard.h"

#include <stdint.h>
#include <string.h>

#include <vector>

#include "lzma_fastenc.h"
#include "mesh_common.h"

namespace meshlp {

static const uint64_t kMaxTransformMetaBytes = 512;
static const uint64_t kMinEncodeRawSaving = 128;
static const uint64_t kMaxTrialOverhead = 64;

struct TrialReader {
  const uint8_t* data;
  size_t len;
  size_t pos;
};

static int trial_read(void* aux, void* buf, size_t* size) {
  TrialReader* r = (TrialReader*)aux;
  size_t left = r->len - r->pos;
  size_t n = *size < left ? *size : left;
  if (n > 0) memcpy(buf, r->data + r->pos, n);
  r->pos += n;
  *size = n;
  return 0;
}

static size_t trial_write(void* aux, const void* buf, size_t size) {
  (void)buf;
  size_t* total = (size_t*)aux;
  *total += size;
  return size;
}

/* Deterministic single-threaded LZMA1 trial matching the default -mlzma
 * settings (8 MiB dictionary, normal parse, bt4, fb32). Returns the raw
 * LZMA stream size without allocating an output buffer. */
static bool lzma_trial_size(const uint8_t* data, size_t len, uint64_t* out) {
  lzfe_props props;
  memset(&props, 0, sizeof(props));
  props.dictSize = 8u << 20;
  props.lc = 3;
  props.lp = 0;
  props.pb = 2;
  props.algo = 1;
  props.fb = 32;
  props.btMode = 1;
  props.numHashBytes = 4;
  props.mc = 32;
  props.numThreads = 1;
  lzfe* enc = lzfe_create(&props, NULL, NULL);
  if (!enc) return false;
  TrialReader r = {data, len, 0};
  size_t written = 0;
  int rc = lzfe_encode_stream(enc, trial_read, &r, trial_write, &written);
  lzfe_destroy(enc);
  if (rc != 0) return false;
  *out = written;
  return true;
}

bool accept_transformed_payload(const uint8_t* orig, uint64_t orig_len,
                                const std::vector<uint8_t>& pay,
                                const TransformStats& stats) {
  if (pay.empty() || stats.meta_bytes > kMaxTransformMetaBytes)
    return false;
  if (!orig || orig_len == 0 || orig_len > kMaxFileBytes ||
      orig_len > (uint64_t)SIZE_MAX)
    return false;
  if (!stats.has_unfold && !stats.is_raw_layout &&
      (uint64_t)pay.size() + kMinEncodeRawSaving > orig_len)
    return false;
  uint64_t orig_trial = 0, pay_trial = 0;
  if (!lzma_trial_size(orig, (size_t)orig_len, &orig_trial) ||
      !lzma_trial_size(pay.data(), pay.size(), &pay_trial))
    return false;
  if (pay_trial <= orig_trial) return true;
  return pay_trial - orig_trial <= kMaxTrialOverhead;
}

}  // namespace meshlp
