// iPhoneOS16.5 SDK IOSurfaceTypes.h: kIOSurfaceMapWriteCombineCache == 0x400.
// 21D61 IOSurfaceGetCacheMode (0x1a9c03bdc) forwards to the client getter
// (0x1a9bff19c), which returns uint32_t at client + 0xac. Driver create reply
// +0x44 supplies that field from the masked IOSurfaceCacheMode property.
// IOSurfaceCopyValue reads attachments, not this allocation property.
#include <IOSurface/IOSurfaceRef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern uint32_t IOSurfaceGetCacheMode(IOSurfaceRef);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "surface cache mode line %d: %s\n", __LINE__, #x); return 1; \
} } while (0)

enum { Width = 37, Height = 19, PixelBytes = 4, RowBytes = 256, AllocBytes = 16384 };
_Static_assert(kIOSurfaceMapWriteCombineCache == 0x400, "observed write-combine allocation mode");

static IOSurfaceRef create_surface(int explicit_mode, uint32_t mode) {
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
                         kIOSurfaceBytesPerRow, kIOSurfaceAllocSize, kIOSurfacePixelFormat,
                         kIOSurfaceCacheMode};
    const int64_t values[] = {Width, Height, PixelBytes, RowBytes, AllocBytes, 0x42475241, mode};
    const unsigned count = explicit_mode ? 7 : 6;
    CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, count,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!properties) return NULL;
    for (unsigned i = 0; i < count; ++i) {
        CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt64Type, &values[i]);
        if (!number) { CFRelease(properties); return NULL; }
        CFDictionarySetValue(properties, keys[i], number);
        CFRelease(number);
    }
    printf("surface cache mode: creating %s mode 0x%x\n", explicit_mode ? "explicit" : "default", mode);
    fflush(stdout);
    IOSurfaceRef surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    return surface;
}

static uint8_t pixel_byte(size_t x, size_t y, size_t channel, unsigned pass) {
    switch (channel) {
    case 0: return (uint8_t)(x * 7 + y * 3 + pass * 11);
    case 1: return (uint8_t)(x ^ y ^ (pass * 19));
    case 2: return (uint8_t)(x + y * 2 + pass * 31);
    default: return 255;
    }
}

static int write_read_pixels(IOSurfaceRef surface, unsigned pass) {
    const uint32_t initial_seed = IOSurfaceGetSeed(surface);
    uint32_t write_seed = 0, unlock_seed = 0;
    CHECK(IOSurfaceLock(surface, 0, &write_seed) == KERN_SUCCESS);
    CHECK(IOSurfaceGetSeed(surface) == write_seed);
    uint8_t *bytes = IOSurfaceGetBaseAddress(surface);
    CHECK(bytes != NULL);
    memset(bytes, 0xcc, AllocBytes);
    for (size_t y = 0; y < Height; ++y)
        for (size_t x = 0; x < Width; ++x)
            for (size_t channel = 0; channel < PixelBytes; ++channel)
                bytes[y * RowBytes + x * PixelBytes + channel] = pixel_byte(x, y, channel, pass);
    CHECK(IOSurfaceUnlock(surface, 0, &unlock_seed) == KERN_SUCCESS);
    // The SDK promises a changed seed across a writable lock/unlock cycle.
    // 21D61 updates the shared seed while acquiring the write lock; do not
    // assume an extra increment at unlock or a particular initial seed.
    CHECK(unlock_seed != initial_seed && IOSurfaceGetSeed(surface) == unlock_seed);

    uint32_t read_seed = 0, read_unlock_seed = 0;
    CHECK(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, &read_seed) == KERN_SUCCESS);
    CHECK(read_seed == unlock_seed && IOSurfaceGetSeed(surface) == read_seed);
    const uint8_t *readback = IOSurfaceGetBaseAddress(surface);
    CHECK(readback != NULL);
    for (size_t y = 0; y < Height; ++y) {
        for (size_t x = 0; x < Width; ++x)
            for (size_t channel = 0; channel < PixelBytes; ++channel)
                CHECK(readback[y * RowBytes + x * PixelBytes + channel] == pixel_byte(x, y, channel, pass));
        for (size_t at = Width * PixelBytes; at < RowBytes; ++at)
            CHECK(readback[y * RowBytes + at] == 0xcc);
    }
    for (size_t at = Height * RowBytes; at < AllocBytes; ++at) CHECK(readback[at] == 0xcc);
    CHECK(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, &read_unlock_seed) == KERN_SUCCESS);
    CHECK(read_unlock_seed == read_seed && IOSurfaceGetSeed(surface) == read_seed);
    return 0;
}

static int empty_write_combined(IOSurfaceRef surface) {
    const IOSurfaceID original_id = IOSurfaceGetID(surface);
    const size_t original_size = IOSurfaceGetAllocSize(surface);
    const Boolean original_casting = IOSurfaceAllowsPixelSizeCasting(surface);
    CHECK(original_casting);
    uint32_t old_state = UINT32_MAX;
    // IOSurfaceRef.h: EMPTY discards storage immediately, and oldState reports
    // the previous state. Return to nonvolatile before reading or rewriting.
    CHECK(IOSurfaceSetPurgeable(surface, kIOSurfacePurgeableEmpty, &old_state) == KERN_SUCCESS);
    CHECK(old_state == kIOSurfacePurgeableNonVolatile);
    CHECK(IOSurfaceSetPurgeable(surface, kIOSurfacePurgeableNonVolatile, &old_state) == KERN_SUCCESS);
    CHECK(old_state == kIOSurfacePurgeableEmpty);
    CHECK(IOSurfaceGetID(surface) == original_id && IOSurfaceGetAllocSize(surface) == original_size &&
          IOSurfaceGetWidth(surface) == Width && IOSurfaceGetHeight(surface) == Height &&
          IOSurfaceGetBytesPerElement(surface) == PixelBytes && IOSurfaceGetBytesPerRow(surface) == RowBytes &&
          IOSurfaceGetPixelFormat(surface) == 0x42475241 &&
          IOSurfaceGetCacheMode(surface) == kIOSurfaceMapWriteCombineCache &&
          IOSurfaceAllowsPixelSizeCasting(surface) == original_casting);
    // AllowsPixelSizeCasting is stored on the independent shared state page;
    // clearing that page along with pixels would incorrectly turn it off.
    uint32_t seed = 0, unlock_seed = 0;
    CHECK(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, &seed) == KERN_SUCCESS);
    CHECK(IOSurfaceGetSeed(surface) == seed);
    const uint8_t *bytes = IOSurfaceGetBaseAddress(surface);
    CHECK(bytes != NULL);
    for (size_t at = 0; at < original_size; ++at) CHECK(bytes[at] == 0);
    CHECK(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, &unlock_seed) == KERN_SUCCESS);
    CHECK(unlock_seed == seed && IOSurfaceGetSeed(surface) == seed);
    CHECK(write_read_pixels(surface, 3) == 0);
    CHECK(IOSurfaceGetCacheMode(surface) == kIOSurfaceMapWriteCombineCache &&
          IOSurfaceGetID(surface) == original_id && IOSurfaceGetAllocSize(surface) == original_size);
    puts("surface cache mode: EMPTY cleared write-combined pixels and preserved state for rewriting");
    return 0;
}

static int check_mode(int explicit_mode, uint32_t mode) {
    IOSurfaceRef surface = create_surface(explicit_mode, mode);
    CHECK(surface != NULL);
    CHECK(IOSurfaceGetID(surface) != 0 && IOSurfaceGetWidth(surface) == Width &&
          IOSurfaceGetHeight(surface) == Height && IOSurfaceGetBytesPerElement(surface) == PixelBytes &&
          IOSurfaceGetBytesPerRow(surface) == RowBytes && IOSurfaceGetAllocSize(surface) >= AllocBytes &&
          IOSurfaceGetPixelFormat(surface) == 0x42475241);
    CHECK(IOSurfaceGetCacheMode(surface) == mode);
    CHECK(write_read_pixels(surface, 1) == 0);
    CHECK(write_read_pixels(surface, 2) == 0);
    CHECK(IOSurfaceGetCacheMode(surface) == mode);
    if (mode == kIOSurfaceMapWriteCombineCache) CHECK(empty_write_combined(surface) == 0);
    CFRelease(surface);
    printf("surface cache mode: %s 0x%x retained BGRA pixels, row padding and read-only seeds\n",
           explicit_mode ? "explicit" : "default", mode);
    return 0;
}

int main(void) {
    // Keep the observed 0x400 request first; the old candidate must stop here.
    CHECK(check_mode(1, kIOSurfaceMapWriteCombineCache) == 0);
    CHECK(check_mode(0, kIOSurfaceMapDefaultCache) == 0);
    CHECK(check_mode(1, kIOSurfaceMapCopybackCache) == 0);
    // 21D61 driver 0xfffffff029cf4324..4334 rejects a masked mode >= 0xa00,
    // branching through 0xfffffff029cf4784 to the false return at cf34fc.
    IOSurfaceRef unsupported = create_surface(1, 0xa00);
    CHECK(unsupported == NULL);
    puts("surface cache mode: 0x400 and default pixels, seeds, mode readback and invalid-mode rejection verified");
    return 0;
}
