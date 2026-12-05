#pragma once
#include <cstddef>
#include <cstdint>
#include <optional>

// Desktop GPUs do not sample ASTC. Blocks are decoded on upload (astc-encoder, Apache-2.0).
namespace ipa {
struct AstcFormat {
    unsigned width, height; // texels of a 16-byte block
    bool srgb, hdr;
    unsigned texel() const { return hdr ? 8 : 4; } // bytes: RGBA16Float or RGBA8
};
std::optional<AstcFormat> astc_format(uint32_t metal_format);
// `blocks` and `texels` are tightly packed. Throws when the blocks cannot be decoded.
void decode_astc(const AstcFormat&, unsigned width, unsigned height, const uint8_t* blocks, size_t size, uint8_t* texels);
}
