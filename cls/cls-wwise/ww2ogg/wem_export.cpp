#include "wem_export.h"
#include "wwriff.h"
#include <sstream>
#include <stdexcept>

extern "C" {
extern const unsigned char wwise_codebook_data[];
extern const unsigned int wwise_codebook_len;
extern const unsigned char wwise_codebook_classic_data[];
extern const unsigned int wwise_codebook_classic_len;
}

bool wwise_wem_to_ogg(const uint8_t* wem, size_t wem_len, std::vector<uint8_t>& ogg,
                      WwiseMap* map, int use_classic_codebooks) {
  if (!wem || wem_len < 12 || !map) return false;
  const unsigned char* cb_data =
      use_classic_codebooks ? wwise_codebook_classic_data : wwise_codebook_data;
  const unsigned int cb_len =
      use_classic_codebooks ? wwise_codebook_classic_len : wwise_codebook_len;
  try {
    std::string raw(reinterpret_cast<const char*>(wem), wem_len);
    std::istringstream in(raw, std::ios::binary);
    Wwise_RIFF_Vorbis ww(in, reinterpret_cast<const char*>(cb_data),
                         (long)cb_len, false, false, kNoForcePacketFormat);
    std::ostringstream out(std::ios::binary);
    ww.generate_ogg(out);
    std::string s = out.str();
    ogg.assign(s.begin(), s.end());
    map->mod_packets = ww.mod_packets() ? 1 : 0;
    map->mode_bits = ww.mode_bits();
    map->mode_count = ww.mode_count();
    for (int i = 0; i < 64; i++) map->mode_flag[i] = ww.mode_flag(i) ? 1 : 0;
    map->header_size = ww.old_packet_headers() ? 8 : (ww.no_granule() ? 2 : 6);
    map->data_off = (uint32_t)ww.data_offset();
    map->data_size = (uint32_t)ww.data_size();
    map->first_audio = ww.first_audio_packet_offset();
    return !ogg.empty();
  } catch (...) {
    return false;
  }
}
