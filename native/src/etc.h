#pragma once
#include <cstdint>
#include <optional>

namespace ipa {
struct EtcFormat {
    unsigned block_bytes;
    unsigned texel_bytes;
};
std::optional<EtcFormat> etc_format(uint32_t format);
void decode_etc(uint32_t format, unsigned width, unsigned height, const uint8_t* blocks, uint8_t* pixels);
}
