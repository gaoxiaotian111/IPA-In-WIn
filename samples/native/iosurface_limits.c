#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>

// 21D61 IOSurface.framework forwards these four arguments to selector 21.
extern kern_return_t IOSurfaceSetOwnership(IOSurfaceRef, mach_port_t, int, unsigned);
// Original 21D61 IOSurface exports used by QuartzCore's backing surfaces.
extern kern_return_t IOSurfaceSetBulkAttachments2(IOSurfaceRef, const void *, size_t, uint64_t);
extern kern_return_t IOSurfaceGetBulkAttachments(IOSurfaceRef, void *, size_t *);

static int check_bulk(IOSurfaceRef surface) {
    uint8_t original[112], input[112], expected[112], actual[112];
    size_t size = sizeof original;
    if (IOSurfaceGetBulkAttachments(surface, original, &size)) return 31;
    memcpy(expected, original, size);
    const unsigned boundaries[] = {0,32,48,56,57,58,59,60,61,62,63,64,88,92,100,104,112};
    for (unsigned bit=0; bit<16; ++bit) {
        memset(input, 0x20+bit, sizeof input);
        if (IOSurfaceSetBulkAttachments2(surface,input,size,1ull<<bit)) return 32;
        unsigned bytes = bit == 14 ? 1 : boundaries[bit+1]-boundaries[bit];
        memcpy(expected+boundaries[bit],input+boundaries[bit],bytes);
        if (IOSurfaceGetBulkAttachments(surface,actual,&size) || memcmp(actual,expected,size)) return 33;
    }
    if (IOSurfaceSetBulkAttachments2(surface,original,size,0xffff) ||
        IOSurfaceGetBulkAttachments(surface,actual,&size) || memcmp(actual,original,size)) return 34;
    puts("IOSurface 16 bulk fields preserved through masked updates and shared-state readback");
    return 0;
}

static int check_ownership(IOSurfaceRef surface) {
    const mach_port_t task = mach_task_self();
    task_vm_info_data_t before, media, graphics, reclaimable;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(task, TASK_VM_INFO, (task_info_t)&before, &count) ||
        count < TASK_VM_INFO_REV3_COUNT) return 21;
    if (IOSurfaceSetOwnership(surface, task, 3, 0)) return 22;
    if (task_info(task, TASK_VM_INFO, (task_info_t)&media, &count)) return 23;
    const int64_t bytes = media.ledger_tag_media_footprint - before.ledger_tag_media_footprint;
    if (bytes != vm_page_size) return 24;
    if (IOSurfaceSetOwnership(surface, task, -1, 0) ||
        IOSurfaceSetOwnership(surface, task, 3, 1) != KERN_NO_ACCESS ||
        IOSurfaceSetOwnership(surface, task, 2, 0) != KERN_NO_ACCESS ||
        IOSurfaceSetOwnership(surface, task, 6, 0) != KERN_INVALID_ARGUMENT ||
        IOSurfaceSetOwnership(surface, task, 3, 4) != KERN_INVALID_ARGUMENT ||
        IOSurfaceSetOwnership(surface, MACH_PORT_NULL, 3, 0) == KERN_SUCCESS) return 25;
    if (task_info(task, TASK_VM_INFO, (task_info_t)&graphics, &count) ||
        graphics.ledger_tag_media_footprint != media.ledger_tag_media_footprint) return 26;
    if (IOSurfaceSetOwnership(surface, task, 4, 0) ||
        task_info(task, TASK_VM_INFO, (task_info_t)&graphics, &count) ||
        graphics.ledger_tag_graphics_footprint - before.ledger_tag_graphics_footprint != bytes ||
        graphics.ledger_tag_media_footprint != before.ledger_tag_media_footprint) return 27;
    if (IOSurfaceSetPurgeable(surface, kIOSurfacePurgeableVolatile, NULL) ||
        task_info(task, TASK_VM_INFO, (task_info_t)&reclaimable, &count) ||
        reclaimable.ledger_tag_graphics_footprint != before.ledger_tag_graphics_footprint ||
        reclaimable.ledger_tag_graphics_nofootprint - before.ledger_tag_graphics_nofootprint != bytes ||
        IOSurfaceSetPurgeable(surface, kIOSurfacePurgeableNonVolatile, NULL)) return 28;
    printf("IOSurface ownership moved %lld bytes between media, graphics and volatile ledgers\n", bytes);
    return 0;
}

static int check_attachments(IOSurfaceRef surface) {
    CFStringRef key = CFSTR("image-info");
    const UInt8 bytes[] = {0, 1, 0xff, 0, 7};
    CFDataRef data = CFDataCreate(NULL, bytes, sizeof bytes);
    const void *members[] = {data, kCFBooleanTrue, data};
    CFArrayRef array = CFArrayCreate(NULL, members, 3, &kCFTypeArrayCallBacks);
    const void *keys[] = {key, CFSTR("label")}, *values[] = {array, CFSTR("Display P3")};
    CFDictionaryRef dict = CFDictionaryCreate(NULL, keys, values, 2,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFDictionaryRef empty = CFDictionaryCreate(NULL, NULL, NULL, 0,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    const CFTypeRef expected[] = {dict, empty};
    UInt8 profile[6145];
    for (size_t i = 0; i < sizeof profile; ++i) profile[i] = (UInt8)(i * 37);
    CFDataRef profile_data = CFDataCreate(NULL, profile, sizeof profile);
    IOSurfaceSetValue(surface, CFSTR("aux"), array);
    IOSurfaceSetValue(surface, CFSTR("profile-data"), profile_data);
    int status = 0;
    for (size_t i = 0; i < 2; ++i) {
        IOSurfaceSetValue(surface, key, expected[i]);
        CFTypeRef copy = IOSurfaceCopyValue(surface, key);
        if (!copy || !CFEqual(copy, expected[i])) {
            fprintf(stderr, "IOSurface dictionary %zu readback %s\n", i, copy ? "differs" : "missing");
            status = 13;
        }
        if (copy) CFRelease(copy);
    }
    CFDictionaryRef all = IOSurfaceCopyAllValues(surface);
    if (!all || CFDictionaryGetCount(all) != 3 ||
        !CFDictionaryGetValue(all, CFSTR("profile-data")) ||
        !CFEqual(CFDictionaryGetValue(all, CFSTR("profile-data")), profile_data) ||
        !CFDictionaryGetValue(all, CFSTR("aux")) ||
        !CFEqual(CFDictionaryGetValue(all, CFSTR("aux")), array)) status = 14;
    if (all) CFRelease(all);
    IOSurfaceRemoveValue(surface, CFSTR("aux"));
    IOSurfaceRemoveValue(surface, CFSTR("aux"));
    all = IOSurfaceCopyAllValues(surface);
    if (!all || CFDictionaryGetCount(all) != 2 || CFDictionaryContainsKey(all, CFSTR("aux")) ||
        !CFDictionaryContainsKey(all, CFSTR("profile-data"))) status = 15;
    if (all) CFRelease(all);
    IOSurfaceRemoveAllValues(surface);
    all = IOSurfaceCopyAllValues(surface);
    if (all && CFDictionaryGetCount(all)) status = 16;
    if (all) CFRelease(all);
    IOSurfaceSetValue(surface, key, data);
    CFTypeRef restored = IOSurfaceCopyValue(surface, key);
    if (!restored || !CFEqual(restored, data)) status = 17;
    if (restored) CFRelease(restored);
    if (!status) puts("IOSurface removed individual and all keys and stored a new value");
    CFRelease(profile_data);
    CFRelease(empty);
    CFRelease(dict);
    CFRelease(array);
    CFRelease(data);
    if (!status) puts("IOSurface nested and empty dictionary attachments round-tripped");
    return status;
}

// Exercise the same public creation path as a UI backing store, separately
// from the property-limit check. Verify that the surface retains pixel data.
static int create_pixels(void) {
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement};
    const int dimensions[] = {37, 19, 4};
    const void *values[3];
    for (int i = 0; i < 3; ++i)
        values[i] = CFNumberCreate(NULL, kCFNumberIntType, &dimensions[i]);
    CFDictionaryRef props = CFDictionaryCreate(NULL, keys, values, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (int i = 0; i < 3; ++i) CFRelease(values[i]);
    IOSurfaceRef surface = IOSurfaceCreate(props);
    CFRelease(props);
    if (!surface) return 2;
    const size_t width = IOSurfaceGetWidth(surface), height = IOSurfaceGetHeight(surface);
    const size_t pitch = IOSurfaceGetBytesPerRow(surface);
    if (width != 37 || height != 19 || pitch < width * 4 || !IOSurfaceGetID(surface) ||
        IOSurfaceGetAllocSize(surface) < pitch * height || IOSurfaceLock(surface, 0, NULL)) return 3;
    unsigned char *bytes = IOSurfaceGetBaseAddress(surface);
    if (!bytes) return 4;
    for (size_t y = 0; y < height; ++y)
        memset(bytes + y*pitch, (int)y + 1, width*4);
    if (IOSurfaceUnlock(surface, 0, NULL) || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL)) return 5;
    bytes = IOSurfaceGetBaseAddress(surface);
    if (!bytes) return 6;
    for (size_t y = 0; y < height; ++y)
        for (size_t x = 0; x < width*4; ++x)
            if (bytes[y*pitch+x] != y+1) return 7;
    if (IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL)) return 8;
    if (IOSurfaceIsInUse(surface) || IOSurfaceGetUseCount(surface)) return 9;
    IOSurfaceIncrementUseCount(surface);
    IOSurfaceIncrementUseCount(surface);
    if (!IOSurfaceIsInUse(surface) || IOSurfaceGetUseCount(surface) != 2) return 10;
    IOSurfaceDecrementUseCount(surface);
    if (!IOSurfaceIsInUse(surface) || IOSurfaceGetUseCount(surface) != 1) return 11;
    IOSurfaceDecrementUseCount(surface);
    if (IOSurfaceIsInUse(surface) || IOSurfaceGetUseCount(surface)) return 12;
    const int attachment_status = check_attachments(surface);
    const int ownership_status = check_ownership(surface);
    const int bulk_status = check_bulk(surface);
    CFRelease(surface);
    if (bulk_status) return bulk_status;
    if (attachment_status) return attachment_status;
    if (ownership_status) return ownership_status;
    puts("IOSurface 37x19 pixel rows retained across unlock/lock");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "pixels")) return create_pixels();
    size_t width = IOSurfaceGetPropertyMaximum(kIOSurfaceWidth);
    size_t height = IOSurfaceGetPropertyMaximum(kIOSurfaceHeight);
    size_t pitch = IOSurfaceGetPropertyAlignment(kIOSurfaceBytesPerRow);
    size_t offset = IOSurfaceGetPropertyAlignment(kIOSurfaceOffset);
    printf("IOSurface maximum %zux%zu, pitch %zu, placement %zu\n", width, height, pitch, offset);
    return width != 16384 || height != 16384 || pitch != 256 || offset != 512;
}
