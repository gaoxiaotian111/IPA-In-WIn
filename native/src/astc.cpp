#include "astc.h"
#include <astcenc.h>
#include <algorithm>
#include <map>
#include <memory>
#include <mutex>
#include <ppl.h>
#include <stdexcept>
#include <string>
#include <thread>

namespace ipa {
std::optional<AstcFormat> astc_format(uint32_t format) {
    // MTLPixelFormat.h: sRGB from 186, LDR from 204 and HDR from 222 in the same order.
    static constexpr uint8_t blocks[15][2] = {{4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {0, 0}, {8, 5}, {8, 6}, {8, 8},
                                              {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}};
    for (const uint32_t first : {186u, 204u, 222u})
        if (format >= first && format - first < 15 && blocks[format - first][0])
            return AstcFormat{blocks[format - first][0], blocks[format - first][1], first == 186, first == 222};
    return {};
}

namespace {
struct Decoder {
    std::mutex mutex; // one image at a time, with several threads
    astcenc_context* context = nullptr;
    unsigned threads = std::clamp(std::thread::hardware_concurrency(), 1u, 8u);
    explicit Decoder(const AstcFormat& f) {
        astcenc_config config{};
        const auto profile = f.hdr ? ASTCENC_PRF_HDR : f.srgb ? ASTCENC_PRF_LDR_SRGB : ASTCENC_PRF_LDR;
        if (astcenc_config_init(profile, f.width, f.height, 1, ASTCENC_PRE_FASTEST, ASTCENC_FLG_DECOMPRESS_ONLY, &config) != ASTCENC_SUCCESS ||
            astcenc_context_alloc(&config, threads, &context) != ASTCENC_SUCCESS) throw std::runtime_error("ASTC decoder");
    }
    ~Decoder() { astcenc_context_free(context); }
};
Decoder& decoder(const AstcFormat& f) {
    static std::mutex mutex;
    static std::map<uint32_t, std::unique_ptr<Decoder>> decoders;
    std::lock_guard lock(mutex);
    auto& d = decoders[f.width | f.height << 8 | f.srgb << 16 | f.hdr << 17];
    if (!d) d = std::make_unique<Decoder>(f);
    return *d;
}
}

void decode_astc(const AstcFormat& f, unsigned width, unsigned height, const uint8_t* blocks, size_t size, uint8_t* texels) {
    auto& d = decoder(f);
    void* slices[] = {texels};
    astcenc_image image{width, height, 1, f.hdr ? ASTCENC_TYPE_F16 : ASTCENC_TYPE_U8, slices};
    const astcenc_swizzle swizzle{ASTCENC_SWZ_R, ASTCENC_SWZ_G, ASTCENC_SWZ_B, ASTCENC_SWZ_A};
    std::lock_guard lock(d.mutex);
    const unsigned threads = size < 64 * 1024 ? 1 : d.threads; // small images: the threads cost more than they save
    astcenc_error results[8]{};
    const auto work = [&](unsigned i) { results[i] = astcenc_decompress_image(d.context, blocks, size, &image, &swizzle, i); };
    if (threads == 1) work(0);
    else concurrency::parallel_for(0u, threads, work);
    astcenc_decompress_reset(d.context);
    for (const auto r : results) if (r != ASTCENC_SUCCESS) throw std::runtime_error(std::string("ASTC decode: ") + astcenc_get_error_string(r));
}
}
