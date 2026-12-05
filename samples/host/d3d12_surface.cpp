#include "d3d12_surface.h"
#include "d3d12_metal.h"
#include "guest_memory.h"
#include <algorithm>
#include <cstdio>

int main() {
    try {
        constexpr unsigned width = 13, height = 7;
        ipa::D3D12Surface surface(nullptr, width, height);
        std::vector<uint8_t> pixels;
        double changed = 0;
        const std::array<uint8_t, 4> expected = {255, 0, 255, 255};
        surface.clear({1.0f, 0.0f, 1.0f, 1.0f});
        surface.present(&pixels, &changed);
        if (changed != -1) return 7;
        for (size_t i = 0; i < width * height * 4; ++i) {
            if (pixels.at(i) != expected[i % 4]) {
                std::fprintf(stderr, "clear mismatch at byte %zu, expected %u, read %u\n", i, expected[i % 4], pixels.at(i));
                return 1;
            }
        }
        constexpr size_t stride = width * 4 + 12;
        std::vector<uint8_t> image(height * stride, 0xee);
        for (unsigned y = 0; y < height; ++y)
            for (unsigned x = 0; x < width; ++x) {
                uint8_t* rgba = image.data() + y * stride + x * 4;
                rgba[0] = uint8_t(x);
                rgba[1] = uint8_t(y);
                rgba[2] = 17;
                rgba[3] = 255;
            }
        surface.upload_rgba(image, stride);
        surface.present(&pixels, &changed);
        if (changed != 1) return 8;
        for (unsigned y = 0; y < height; ++y)
            if (!std::equal(image.data() + y * stride, image.data() + y * stride + width * 4,
                            pixels.data() + y * width * 4)) return 2;
        std::puts("D3D12 clear RGBA 255 0 255 255, upload 91/91 pixels, 2 DXGI presents");
        // The 13x7 surface has two sampled pixels, at (3,1) and (7,1).
        ++image[stride + 3 * 4];
        --image[stride + 7 * 4 + 3];
        ++image[0];
        surface.upload_rgba(image, stride);
        surface.present(nullptr, &changed);
        if (changed != 0.5) return 9;
        surface.upload_rgba(image, stride);
        surface.present(&pixels, &changed);
        if (changed != 0) return 10;
        std::puts("D3D12 scene readback: first frame, all changed, half changed, unchanged");
        ipa::GuestMemory memory;
        constexpr uint64_t address = 0x10000;
        if (!memory.map(address, ipa::GuestMemory::kPage, ipa::kProtRead | ipa::kProtWrite, "PVRTC probe")) return 4;
        ipa::MetalGraphics metal;
        for (uint32_t format = 160; format <= 167; ++format) {
            // PVRTC1: identical endpoints in every word. RGB with transparent
            // black endpoints must force opaque alpha. RGBA uses opaque green.
            uint32_t words[16]{};
            if (format >= 164)
                for (size_t i = 1; i < std::size(words); i += 2) words[i] = 0x83e083e0;
            if (!memory.write(address,words,sizeof words)) return 5;
            auto handle = metal.create_texture({2,format,16,8,1,1,1,1,1});
            metal.transfer(handle, {0,0,0,16,8,1,0,0,address,0,0}, memory,true);
            auto decoded = metal.read(handle, {0,0,16,8,0,64});
            const std::array<uint8_t,4> color{0, uint8_t(format >= 164 ? 255 : 0), 0, 255};
            for (size_t i = 0; i < 16*8*4; ++i) if (decoded.at(i) != color[i%4]) return 6;
            metal.release(handle);
        }
        std::puts("D3D12 PVRTC 2/4 bpp RGB/RGBA linear/sRGB, 1024 GPU texels verified");
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s\n", e.what());
        return 3;
    }
}
