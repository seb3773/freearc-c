// nz_cls_co_cm_encode.cpp -- CM (-cc) encoder backend.
#include "nz_cls_co_encode_pipeline.h"

#include "nz_cm.h"

#include <memory>
#include <vector>

namespace nz_cls {

struct CmBackend {
    std::unique_ptr<NzCmDecoder, CmDeleter> cm;

    CmBackend(u8 a_bits, u8 b_bits, u32 window)
        : cm(NzCmCreate(a_bits, b_bits, window)) {
        if (cm) NzCmReset(cm.get());
    }
    bool valid() const { return cm != nullptr; }

    bool encode(const u8*, u32, const u8* cm_in, u32 m,
                const CoBlockTail& tail, CoPipeline& pipe) {
        std::vector<u8> payload;
        NzCmEncode(cm.get(), cm_in, m, &payload);
        const bool stored = (payload.size() >= m);
        std::vector<u8> rec;
        if (stored) {
            begin_co_record(rec, cm_in, m, 0u, 0u, 0u);
        } else {
            begin_co_record(rec, payload.data(), payload.size(), 0u, 1u, m);
        }
        append_co_tail(rec, tail);
        pipe.body.insert(pipe.body.end(), rec.begin(), rec.end());
        return true;
    }
};

static bool encode_cm_impl(const u8* in, u32 n, u32 mem, std::vector<u8>& out) {
    const CmTune tune = pick_cm_tune(mem, n);
    const u32 block_size = 1u << 20;
    CmBackend backend(tune.a_bits, tune.b_bits, tune.window);
    if (!backend.valid()) return false;
    CoPipeline pipe;
    CoBlockConfig cfg;
    cfg.family = CoFamily::Cm;
    if (!run_co_blocks(cfg, pipe, backend, in, n, block_size)) return false;
    write_codec_header(out, kModeC, tune.a_bits, tune.b_bits, tune.window, mem);
    out.insert(out.end(), pipe.body.begin(), pipe.body.end());
    return true;
}

bool encode_cm_chunk(const u8* in, u32 n, u32 mem, std::vector<u8>& out) {
    return encode_cm_impl(in, n, mem, out);
}

}  // namespace nz_cls
