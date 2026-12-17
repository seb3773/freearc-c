// nz_cls_co_cm_decode.cpp -- CM (-cc) decoder backend.
#include "nz_cls_co_decode_pipeline.h"

#include "nz_cm.h"

#include <memory>
#include <vector>

namespace nz_cls {

struct CmDecodeBackend {
    NzCmDecoder* cm;

    explicit CmDecodeBackend(NzCmDecoder* c) : cm(c) {}

    bool optimum_contract() const { return false; }

    bool parse_extra(const u8*, std::size_t, std::size_t&, u8, u8) { return true; }

    bool validate(u8, u8 param6, u32 out_size, u64 remaining) const {
        if (out_size > remaining) return false;
        if (param6 && out_size == 0u) return false;
        return true;
    }

    bool decode(const u8* payload, u32 payload_size, u8 decr, u8 param6,
                u32 out_size, u32 remaining, std::vector<u8>& work, u32& cur_size) {
        if (!param6 || out_size == 0u) {
            if (payload_size > remaining) return false;
            for (u32 i = 0; i < payload_size; ++i) NzCmFeedByte(cm, payload[i]);
            work.assign(payload, payload + payload_size);
            cur_size = payload_size;
        } else {
            if (decr == 1u) NzCmReset(cm);
            work.resize(out_size);
            NzCmDecode(cm, payload, payload_size, work.data(), out_size);
            cur_size = out_size;
        }
        return true;
    }
};

bool decode_cm_chunk(const u8* in, std::size_t in_size, const CmTune& tune,
                     u32 expected_out, std::vector<u8>& out) {
    std::unique_ptr<NzCmDecoder, CmDeleter> cm(NzCmCreate(tune.a_bits, tune.b_bits, tune.window));
    if (!cm) return false;
    NzCmReset(cm.get());
    NzCmSetBitBudget(cm.get(), static_cast<u64>(expected_out) * 16u + (1u << 20));

    nzr::audio::NzAudioPred audio;
    nzr::audio::NzImageModel image;
    const CoMediaProfile& prof = co_media_profile(CoFamily::Cm);
    apply_co_audio_profile(audio, prof);
    apply_co_image_profile(image, prof);
    CmDecodeBackend backend(cm.get());
    return decode_co_records(backend, audio, image, in, in_size, expected_out, out);
}

}  // namespace nz_cls
