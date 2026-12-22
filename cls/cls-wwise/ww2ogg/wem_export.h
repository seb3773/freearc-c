#pragma once
#include <stddef.h>
#include <stdint.h>
#include <vector>

struct WwiseMap {
  int header_size;
  int mod_packets;
  int mode_bits;
  int mode_count;
  uint8_t mode_flag[64];
  uint32_t data_off;
  uint32_t data_size;
  uint32_t first_audio;
};

bool wwise_wem_to_ogg(const uint8_t* wem, size_t wem_len, std::vector<uint8_t>& ogg,
                      WwiseMap* map, int use_classic_codebooks = 0);
