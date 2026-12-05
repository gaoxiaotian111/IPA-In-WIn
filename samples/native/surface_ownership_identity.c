// 21D61 IOSurfaceSetOwnershipIdentity(surface, token, tag, flags) forwards four
// uint64_t scalars to IOSurfaceRootUserClient selector 44. A valid identity
// token resolves to its task and uses the same ownership routine as selector 21.
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern kern_return_t task_create_identity_token(task_t, mach_port_t *);
extern kern_return_t IOSurfaceSetOwnershipIdentity(IOSurfaceRef, mach_port_t, int, unsigned);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "surface ownership identity line %d: %s\n", __LINE__, #x); return 1; \
} } while (0)

enum { MediaFootprint = 4, GraphicsFootprint = 8, LedgerCount = 16 };
struct ledgers { int64_t values[LedgerCount]; };

static int snapshot(task_t task, struct ledgers *ledgers) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    CHECK(task_info(task, TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS);
    CHECK(count >= TASK_VM_INFO_REV3_COUNT);
    // task_info.h's REV3 has network/media/graphics/neural, four counters each.
    memcpy(ledgers->values, &info.ledger_tag_network_nonvolatile, sizeof(ledgers->values));
    return 0;
}

static int same_ledgers(const struct ledgers *a, const struct ledgers *b) {
    return !memcmp(a, b, sizeof(*a));
}

static int token_ref_is_one(mach_port_t token) {
    mach_port_urefs_t count = 0;
    return mach_port_get_refs(mach_task_self(), token, MACH_PORT_RIGHT_SEND, &count) == KERN_SUCCESS && count == 1;
}

static IOSurfaceRef create_pixels(void) {
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
                         kIOSurfaceBytesPerRow, kIOSurfaceAllocSize};
    const int64_t dimensions[] = {37, 19, 4, 256, (int64_t)vm_page_size};
    const void *values[5];
    for (unsigned i = 0; i < 5; ++i) values[i] = CFNumberCreate(NULL, kCFNumberSInt64Type, &dimensions[i]);
    CFDictionaryRef properties = CFDictionaryCreate(NULL, keys, values, 5,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (unsigned i = 0; i < 5; ++i) CFRelease(values[i]);
    IOSurfaceRef surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    return surface;
}

static int reject_identity(IOSurfaceRef surface, task_t task, mach_port_t token,
                            mach_port_t retained_token,
                            const struct ledgers *expected) {
    // Selector 44 maps null/dead, wrong-kind and unresolved identities to the
    // IOKit BadArgument result before invoking the ledger ownership routine.
    CHECK(token_ref_is_one(retained_token));
    CHECK((uint32_t)IOSurfaceSetOwnershipIdentity(surface, token, 4, 0) == UINT32_C(0xe00002c2));
    struct ledgers after;
    CHECK(snapshot(task, &after) == 0 && same_ledgers(expected, &after) && token_ref_is_one(retained_token));
    return 0;
}

static int reject_policy(IOSurfaceRef surface, task_t task, mach_port_t token,
                         int tag, unsigned flags, kern_return_t error,
                         const struct ledgers *expected) {
    CHECK(token_ref_is_one(token));
    CHECK(IOSurfaceSetOwnershipIdentity(surface, token, tag, flags) == error);
    struct ledgers after;
    CHECK(snapshot(task, &after) == 0 && same_ledgers(expected, &after) && token_ref_is_one(token));
    return 0;
}

int main(void) {
    const task_t task = mach_task_self();
    mach_port_t token = MACH_PORT_NULL;
    CHECK(task_create_identity_token(task, &token) == KERN_SUCCESS && token_ref_is_one(token));
    IOSurfaceRef surface = create_pixels();
    CHECK(surface != NULL && IOSurfaceGetAllocSize(surface) >= vm_page_size);
    CHECK(IOSurfaceLock(surface, 0, NULL) == KERN_SUCCESS);
    void *pixels = IOSurfaceGetBaseAddress(surface);
    CHECK(pixels != NULL);
    memset(pixels, 0x75, IOSurfaceGetAllocSize(surface));
    CHECK(IOSurfaceUnlock(surface, 0, NULL) == KERN_SUCCESS);
    const int64_t charged_bytes = (int64_t)((IOSurfaceGetAllocSize(surface) + vm_page_size - 1) &
                                           ~((size_t)vm_page_size - 1));
    struct ledgers before, after, expected;
    CHECK(snapshot(task, &before) == 0);
    puts("surface ownership identity: assigning media ownership with a valid self token"); fflush(stdout);
    CHECK(IOSurfaceSetOwnershipIdentity(surface, token, 3, 0) == KERN_SUCCESS);
    CHECK(token_ref_is_one(token));
    expected = before;
    expected.values[MediaFootprint] += charged_bytes;
    CHECK(snapshot(task, &after) == 0 && same_ledgers(&expected, &after));
    CHECK(IOSurfaceSetOwnershipIdentity(surface, token, -1, 0) == KERN_SUCCESS);
    CHECK(snapshot(task, &after) == 0 && same_ledgers(&expected, &after) && token_ref_is_one(token));

    CHECK(IOSurfaceSetOwnershipIdentity(surface, token, 4, 0) == KERN_SUCCESS);
    expected = before;
    expected.values[GraphicsFootprint] += charged_bytes;
    CHECK(snapshot(task, &after) == 0 && same_ledgers(&expected, &after) && token_ref_is_one(token));
    CHECK(IOSurfaceSetOwnershipIdentity(surface, token, -1, 0) == KERN_SUCCESS);
    CHECK(snapshot(task, &after) == 0 && same_ledgers(&expected, &after) && token_ref_is_one(token));
    CHECK(reject_identity(surface, task, MACH_PORT_NULL, token, &expected) == 0);
    CHECK(reject_identity(surface, task, MACH_PORT_DEAD, token, &expected) == 0);
    CHECK(reject_identity(surface, task, task, token, &expected) == 0);

    // An ordinary self-built app has no ownership_transfer entitlement.
    // The shared ownership routine checks that privilege before tag/flags.
    CHECK(reject_policy(surface, task, token, 2, 0, KERN_NO_ACCESS, &expected) == 0);
    for (unsigned flags = 1; flags <= 3; ++flags)
        CHECK(reject_policy(surface, task, token, 4, flags, KERN_NO_ACCESS, &expected) == 0);
    CHECK(reject_policy(surface, task, token, 6, 0, KERN_INVALID_ARGUMENT, &expected) == 0);
    CHECK(reject_policy(surface, task, token, -2, 0, KERN_INVALID_ARGUMENT, &expected) == 0);
    CHECK(reject_policy(surface, task, token, 4, 4, KERN_INVALID_ARGUMENT, &expected) == 0);
    CHECK(reject_policy(surface, task, token, 6, 1, KERN_NO_ACCESS, &expected) == 0);
    // Identity resolution itself happens before ownership privilege checks.
    CHECK((uint32_t)IOSurfaceSetOwnershipIdentity(surface, MACH_PORT_NULL, 6, 1) == UINT32_C(0xe00002c2));
    CHECK(snapshot(task, &after) == 0 && same_ledgers(&expected, &after));
    CHECK(token_ref_is_one(token));
    CHECK(mach_port_deallocate(task, token) == KERN_SUCCESS);
    CHECK(snapshot(task, &after) == 0 && same_ledgers(&expected, &after));
    CFRelease(surface);
    printf("surface ownership identity: moved %lld resident bytes between media and graphics\n",
           (long long)charged_bytes);
    puts("surface ownership identity: self token, tag transfer, preserve-tag and invalid identities verified");
    puts("surface ownership identity: policy error order preserves ledgers and token references");
    return 0;
}
