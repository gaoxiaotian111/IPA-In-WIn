#include "etc.h"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <detex.h>

namespace ipa {
std::optional<EtcFormat> etc_format(uint32_t format) {
    switch (format) { // MTLPixelFormat.h, all ETC2 and EAC blocks cover 4x4 texels
    case 170: case 172: return EtcFormat{8, 2};
    case 174: case 176: case 178: case 179: return EtcFormat{16, 4};
    case 180: case 181: case 182: case 183: return EtcFormat{8, 4};
    default: return {};
    }
}

void decode_etc(uint32_t format, unsigned width, unsigned height, const uint8_t* blocks, uint8_t* pixels) {
    const auto layout = etc_format(format).value();
    auto decoder = detexDecompressBlockETC2;
    switch (format) {
    case 170: decoder = detexDecompressBlockEAC_R11; break;
    case 172: decoder = detexDecompressBlockEAC_SIGNED_R11; break;
    case 174: decoder = detexDecompressBlockEAC_RG11; break;
    case 176: decoder = detexDecompressBlockEAC_SIGNED_RG11; break;
    case 178: case 179: decoder = detexDecompressBlockETC2_EAC; break;
    case 182: case 183: decoder = detexDecompressBlockETC2_PUNCHTHROUGH; break;
    }
    for (unsigned y = 0; y < height; y += 4) {
        for (unsigned x = 0; x < width; x += 4, blocks += layout.block_bytes) {
            alignas(8) uint8_t decoded[64];
            uint8_t signed_block[16];
            const uint8_t* input = blocks;
            if (format == 172 || format == 176) {
                // OpenGL ES 3.0 Appendix C: decode the reserved signed base
                // -128 as -127. detex otherwise rejects that block.
                std::memcpy(signed_block, blocks, layout.block_bytes);
                for (unsigned i = 0; i < layout.block_bytes; i += 8)
                    if (signed_block[i] == 0x80) signed_block[i] = 0x81;
                input = signed_block;
            }
            if (!decoder(input, DETEX_MODE_MASK_ALL, 0, decoded))
                throw std::invalid_argument("Metal ETC2/EAC block decode failed");
            for (unsigned row = 0; row < std::min(4u, height - y); ++row)
                std::memcpy(pixels + (size_t(y + row) * width + x) * layout.texel_bytes,
                            decoded + 4 * row * layout.texel_bytes, std::min(4u, width - x) * layout.texel_bytes);
        }
    }
}
}
