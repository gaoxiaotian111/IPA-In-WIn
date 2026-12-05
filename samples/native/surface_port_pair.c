// Build this source twice and run the server with --client-app CLIENT -- serve.
// Exercise public IOSurface exports across independent tasks, including an
// import performed only after the creator released its mappings and exited.
// 21D61 IOSurfaceClientGetUseCount sums the two local counters at client+8;
// IOSurfaceClientIsInUse reads the shared counter at state+0x18. An ordinary
// export contributes a global hold, without changing either local counter.
// COPY_SEND/MOVE_SEND follow XNU-10002.81.5 ipc/ipc_right.c and ipc/ipc_kmsg.c.
// The SDK IOSurfaceTypes.h defines write-combined cache mode as 0x400.
// Exit observation uses task_create_identity_token (MIG 3457), not a task
// control port. 21D61 IOSurface selector 44 returns KERN_NO_ACCESS for a live
// foreign identity and IOKit BadArgument after that identity has exited.
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern kern_return_t bootstrap_register(mach_port_t, char *, mach_port_t);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
extern kern_return_t task_create_identity_token(task_t, mach_port_t *);
extern kern_return_t IOSurfaceSetOwnershipIdentity(IOSurfaceRef, mach_port_t, int, unsigned);
extern uint32_t IOSurfaceGetCacheMode(IOSurfaceRef);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "surface port pair pid=%d line %d: %s\n", getpid(), __LINE__, #x); \
    return 1; \
} } while (0)

enum { SurfaceCount = 2, Width = 37, Height = 19, PixelBytes = 4,
       RowBytes = 256, AllocBytes = 16384, MessageBase = 8300, LedgerCount = 16 };
enum { Hello = 1, ClientWrote = 2, ClientRead = 3, ExitOwner = 4 };
static const uint32_t cache_modes[SurfaceCount] = {0, 0x400};
static const uint32_t owner_exited_status = UINT32_C(0xe00002c2); // IOKit kIOReturnBadArgument
static char service[] = "dev.ipaworkbench.surface-port-pair";
static const mach_msg_option_t receive_audit = MACH_RCV_MSG | MACH_RCV_TIMEOUT |
    MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
_Static_assert(kIOSurfaceMapWriteCombineCache == 0x400, "SDK write-combined cache mode");

struct stage_message { mach_msg_header_t header; audit_token_t sender; };
struct offer_message {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t surfaces[SurfaceCount];
    mach_msg_port_descriptor_t owner_token;
    audit_token_t sender;
    uint32_t ids[SurfaceCount];
    uint32_t modes[SurfaceCount];
};
struct move_message {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t surfaces[SurfaceCount];
    audit_token_t sender;
    uint32_t ids[SurfaceCount];
};
struct ledgers { int64_t values[LedgerCount]; };

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static int same_peer(audit_token_t payload, const mach_msg_audit_trailer_t *trailer) {
    return trailer->msgh_trailer_size == sizeof(*trailer) &&
           payload.val[5] != (unsigned)getpid() &&
           !memcmp(&payload, &trailer->msgh_audit, sizeof(payload));
}

static int send_refs(mach_port_t port, mach_port_urefs_t expected) {
    mach_port_urefs_t refs = 0;
    mach_port_type_t type = 0;
    return mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, &refs) == KERN_SUCCESS &&
           refs == expected && mach_port_type(mach_task_self(), port, &type) == KERN_SUCCESS &&
           type == MACH_PORT_TYPE_SEND;
}

static int name_is_absent(mach_port_t port) {
    mach_port_type_t type = 0;
    return mach_port_type(mach_task_self(), port, &type) == KERN_INVALID_NAME;
}

static int usage_is(IOSurfaceRef surface, int32_t local, int in_use) {
    // No-senders notification may be processed after the last deallocation.
    // Poll an asserted condition with a deadline, rather than sleeping and
    // assuming that the export's global hold has already been removed.
    const uint64_t deadline = now_ns() + UINT64_C(5000000000);
    for (unsigned attempt = 0; attempt < 5000 && now_ns() < deadline; ++attempt) {
        if (IOSurfaceGetUseCount(surface) == local &&
            !!IOSurfaceIsInUse(surface) == !!in_use) return 1;
        usleep(1000);
    }
    fprintf(stderr, "surface port pair: local=%d expected=%d in-use=%d expected=%d\n",
            IOSurfaceGetUseCount(surface), local, !!IOSurfaceIsInUse(surface), !!in_use);
    return 0;
}

static IOSurfaceRef create_surface(uint32_t mode) {
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
                         kIOSurfaceBytesPerRow, kIOSurfaceAllocSize, kIOSurfacePixelFormat,
                         kIOSurfaceCacheMode};
    const int64_t values[] = {Width, Height, PixelBytes, RowBytes, AllocBytes, 0x42475241, mode};
    CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 7,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!properties) return NULL;
    for (unsigned i = 0; i < 7; ++i) {
        CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt64Type, &values[i]);
        if (!number) { CFRelease(properties); return NULL; }
        CFDictionarySetValue(properties, keys[i], number);
        CFRelease(number);
    }
    IOSurfaceRef surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    return surface;
}

static int geometry_is(IOSurfaceRef surface, uint32_t id, uint32_t mode) {
    return surface && IOSurfaceGetID(surface) == id && id != 0 &&
           IOSurfaceGetWidth(surface) == Width && IOSurfaceGetHeight(surface) == Height &&
           IOSurfaceGetBytesPerElement(surface) == PixelBytes &&
           IOSurfaceGetBytesPerRow(surface) == RowBytes &&
           IOSurfaceGetAllocSize(surface) == AllocBytes &&
           IOSurfaceGetPixelFormat(surface) == 0x42475241 && IOSurfaceGetCacheMode(surface) == mode;
}

static uint8_t pixel_byte(size_t x, size_t y, size_t channel, unsigned pass) {
    return channel == 3 ? 255 : (uint8_t)(x * 7 + y * 19 + channel * 43 + pass * 31);
}

static int write_pixels(IOSurfaceRef surface, unsigned pass) {
    CHECK(IOSurfaceLock(surface, 0, NULL) == KERN_SUCCESS);
    uint8_t *bytes = IOSurfaceGetBaseAddress(surface);
    if (!bytes) IOSurfaceUnlock(surface, 0, NULL);
    CHECK(bytes != NULL);
    memset(bytes, 0xcc, AllocBytes);
    for (size_t y = 0; y < Height; ++y)
        for (size_t x = 0; x < Width; ++x)
            for (size_t channel = 0; channel < PixelBytes; ++channel)
                bytes[y * RowBytes + x * PixelBytes + channel] = pixel_byte(x, y, channel, pass);
    CHECK(IOSurfaceUnlock(surface, 0, NULL) == KERN_SUCCESS);
    return 0;
}

static int read_pixels(IOSurfaceRef surface, unsigned pass) {
    CHECK(IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == KERN_SUCCESS);
    const uint8_t *bytes = IOSurfaceGetBaseAddress(surface);
    int matches = bytes != NULL;
    for (size_t y = 0; matches && y < Height; ++y) {
        for (size_t x = 0; matches && x < Width; ++x)
            for (size_t channel = 0; matches && channel < PixelBytes; ++channel)
                matches = bytes[y * RowBytes + x * PixelBytes + channel] == pixel_byte(x, y, channel, pass);
        for (size_t offset = Width * PixelBytes; matches && offset < RowBytes; ++offset)
            matches = bytes[y * RowBytes + offset] == 0xcc;
    }
    for (size_t offset = Height * RowBytes; matches && offset < AllocBytes; ++offset)
        matches = bytes[offset] == 0xcc;
    const kern_return_t unlocked = IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    CHECK(matches);
    CHECK(unlocked == KERN_SUCCESS);
    return 0;
}

static int send_stage(mach_port_t remote, mach_port_t local, int phase, audit_token_t self) {
    struct stage_message message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(local ? MACH_MSG_TYPE_COPY_SEND : MACH_MSG_TYPE_MOVE_SEND_ONCE,
                                             local ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0),
                   .msgh_size = sizeof(message), .msgh_remote_port = remote,
                   .msgh_local_port = local, .msgh_id = MessageBase + phase},
        .sender = self
    };
    CHECK(mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(message),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    return 0;
}

static int receive_stage(mach_port_t local, int phase, int wants_reply,
                         audit_token_t *peer, mach_port_t *reply) {
    struct { struct stage_message message; mach_msg_audit_trailer_t trailer; } received = {0};
    CHECK(mach_msg(&received.message.header, receive_audit, 0, sizeof(received),
                   local, 10000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(received.message.header.msgh_size == sizeof(received.message) &&
          received.message.header.msgh_id == MessageBase + phase &&
          received.message.header.msgh_local_port == local &&
          !(received.message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX));
    CHECK(MACH_MSGH_BITS_REMOTE(received.message.header.msgh_bits) ==
          (wants_reply ? MACH_MSG_TYPE_PORT_SEND_ONCE : 0));
    CHECK(same_peer(received.message.sender, &received.trailer));
    CHECK(!peer->val[5] || !memcmp(peer, &received.message.sender, sizeof(*peer)));
    *peer = received.message.sender;
    if (reply) *reply = received.message.header.msgh_remote_port;
    return 0;
}

static int snapshot_ledgers(struct ledgers *ledgers) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    CHECK(task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS &&
          count >= TASK_VM_INFO_REV3_COUNT);
    memcpy(ledgers->values, &info.ledger_tag_network_nonvolatile, sizeof(ledgers->values));
    return 0;
}

static int owner_identity_status(IOSurfaceRef probe, mach_port_t token, uint32_t *status) {
    struct ledgers before, after;
    CHECK(send_refs(token, 1));
    CHECK(snapshot_ledgers(&before) == 0);
    // The probe is created locally by an ordinary unprivileged client. Both
    // expected failures must leave its ownership accounting and token intact.
    *status = (uint32_t)IOSurfaceSetOwnershipIdentity(probe, token, 3, 0);
    CHECK(*status == KERN_NO_ACCESS || *status == owner_exited_status);
    CHECK(send_refs(token, 1));
    CHECK(snapshot_ledgers(&after) == 0 && !memcmp(&before, &after, sizeof(before)));
    return 0;
}

static int check_owner_alive(IOSurfaceRef probe, mach_port_t token) {
    uint32_t status = 0;
    CHECK(owner_identity_status(probe, token, &status) == 0);
    CHECK(status == KERN_NO_ACCESS);
    return 0;
}

static int wait_for_owner_exit(IOSurfaceRef probe, mach_port_t token) {
    const uint64_t deadline = now_ns() + UINT64_C(10000000000);
    for (unsigned attempt = 0; attempt < 10000 && now_ns() < deadline; ++attempt) {
        uint32_t status = 0;
        CHECK(owner_identity_status(probe, token, &status) == 0);
        // Retaining the identity token does not keep its creator alive. After
        // the prior live KERN_NO_ACCESS result, BadArgument proves that the
        // original identity no longer resolves; the final reply alone cannot.
        if (status == owner_exited_status) return 0;
        CHECK(status == KERN_NO_ACCESS);
        usleep(1000);
    }
    fprintf(stderr, "surface port pair: creator identity remained live after its final reply\n");
    return 1;
}

static int check_pixel_mapping(vm_address_t original, int expected) {
    vm_address_t start = original;
    vm_size_t size = 0;
    vm_region_basic_info_data_64_t info = {0};
    mach_msg_type_number_t count = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t object = MACH_PORT_NULL;
    const kern_return_t status = vm_region_64(mach_task_self(), &start, &size,
        VM_REGION_BASIC_INFO_64, (vm_region_info_t)&info, &count, &object);
    // XNU vm_map_region returns the containing region or the next region.
    CHECK(status == KERN_SUCCESS || status == KERN_INVALID_ADDRESS);
    if (MACH_PORT_VALID(object)) CHECK(mach_port_deallocate(mach_task_self(), object) == KERN_SUCCESS);
    const int mapped = status == KERN_SUCCESS && start <= original && original - start < size;
    CHECK(mapped == expected);
    return 0;
}

static int serve(mach_port_t bootstrap, audit_token_t self) {
    const task_t task = mach_task_self();
    IOSurfaceRef surfaces[SurfaceCount] = {0};
    mach_port_t exports[SurfaceCount] = {0};
    uint32_t ids[SurfaceCount] = {0};
    mach_vm_address_t original_addresses[SurfaceCount] = {0};
    for (unsigned i = 0; i < SurfaceCount; ++i) {
        surfaces[i] = create_surface(cache_modes[i]);
        CHECK(surfaces[i] != NULL);
        ids[i] = IOSurfaceGetID(surfaces[i]);
        CHECK(geometry_is(surfaces[i], ids[i], cache_modes[i]));
        CHECK(usage_is(surfaces[i], 0, 0));
        CHECK(write_pixels(surfaces[i], 1 + 10 * i) == 0);
        original_addresses[i] = (mach_vm_address_t)IOSurfaceGetBaseAddress(surfaces[i]);
        CHECK(original_addresses[i] != 0);
        exports[i] = IOSurfaceCreateMachPort(surfaces[i]);
        CHECK(send_refs(exports[i], 1) && usage_is(surfaces[i], 0, 1));
        IOSurfaceIncrementUseCount(surfaces[i]);
        CHECK(usage_is(surfaces[i], 1, 1));
    }
    CHECK(ids[0] != ids[1] && original_addresses[0] != original_addresses[1]);
    mach_port_t local = MACH_PORT_NULL;
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &local) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(task, local, local, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK(bootstrap_register(bootstrap, service, local) == KERN_SUCCESS);
    audit_token_t peer = {0};
    mach_port_t reply = MACH_PORT_NULL;
    CHECK(receive_stage(local, Hello, 1, &peer, &reply) == 0);
    mach_port_t owner_token = MACH_PORT_NULL;
    CHECK(task_create_identity_token(task, &owner_token) == KERN_SUCCESS && send_refs(owner_token, 1));
    struct offer_message offer = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof(offer), .msgh_remote_port = reply, .msgh_id = MessageBase + Hello},
        .body = {.msgh_descriptor_count = SurfaceCount + 1},
        .owner_token = {.name = owner_token, .disposition = MACH_MSG_TYPE_MOVE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
        .sender = self
    };
    for (unsigned i = 0; i < SurfaceCount; ++i) {
        offer.surfaces[i] = (mach_msg_port_descriptor_t){
            .name = exports[i], .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR};
        offer.ids[i] = ids[i];
        offer.modes[i] = cache_modes[i];
    }
    CHECK(mach_msg(&offer.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(offer),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(name_is_absent(owner_token));
    for (unsigned i = 0; i < SurfaceCount; ++i) CHECK(send_refs(exports[i], 1));

    CHECK(receive_stage(local, ClientWrote, 1, &peer, &reply) == 0);
    for (unsigned i = 0; i < SurfaceCount; ++i) {
        CHECK(read_pixels(surfaces[i], 2 + 10 * i) == 0);
        // The client's two uses must not change this wrapper's one local use.
        CHECK(usage_is(surfaces[i], 1, 1));
        IOSurfaceDecrementUseCount(surfaces[i]);
        CHECK(usage_is(surfaces[i], 0, 1));
        CHECK(write_pixels(surfaces[i], 3 + 10 * i) == 0);
    }
    CHECK(send_stage(reply, MACH_PORT_NULL, ClientWrote, self) == 0);
    CHECK(receive_stage(local, ClientRead, 1, &peer, &reply) == 0);
    struct move_message moved = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof(moved), .msgh_remote_port = reply, .msgh_id = MessageBase + ClientRead},
        .body = {.msgh_descriptor_count = SurfaceCount}, .sender = self
    };
    for (unsigned i = 0; i < SurfaceCount; ++i) {
        CHECK(usage_is(surfaces[i], 0, 1) && send_refs(exports[i], 1));
        moved.surfaces[i] = (mach_msg_port_descriptor_t){
            .name = exports[i], .disposition = MACH_MSG_TYPE_MOVE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR};
        moved.ids[i] = ids[i];
    }
    CHECK(mach_msg(&moved.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(moved),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    for (unsigned i = 0; i < SurfaceCount; ++i) CHECK(name_is_absent(exports[i]));

    // The client releases all of its early IOSurface wrappers before this
    // request. Once our wrappers below are gone, only the transferred export
    // rights retain the shared objects.
    CHECK(receive_stage(local, ExitOwner, 1, &peer, &reply) == 0);
    for (unsigned i = 0; i < SurfaceCount; ++i) {
        CHECK(read_pixels(surfaces[i], 3 + 10 * i) == 0);
        CHECK(check_pixel_mapping(original_addresses[i], 1) == 0);
        CFRelease(surfaces[i]);
        surfaces[i] = NULL;
        CHECK(check_pixel_mapping(original_addresses[i], 0) == 0);
    }
    CHECK(send_stage(reply, MACH_PORT_NULL, ExitOwner, self) == 0);
    printf("surface port pair server: pid=%u peer=%u COPY/MOVE and bidirectional pixels verified; source mappings released\n",
           self.val[5], peer.val[5]);
    fflush(stdout);
    // Normal exit owns the remaining bootstrap registration.
    // The client observes our identity token becoming stale before importing.
    return 0;
}

static int call(mach_port_t bootstrap, audit_token_t self) {
    const task_t task = mach_task_self();
    mach_port_t remote = MACH_PORT_NULL, local = MACH_PORT_NULL;
    int status = 1102; // bootstrap.h BOOTSTRAP_UNKNOWN_SERVICE
    for (unsigned attempt = 0; attempt < 1000 && status == 1102; ++attempt) {
        status = bootstrap_look_up(bootstrap, service, &remote);
        if (status == 1102) usleep(10000);
    }
    CHECK(status == KERN_SUCCESS && remote != MACH_PORT_NULL);
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &local) == KERN_SUCCESS);
    CHECK(send_stage(remote, local, Hello, self) == 0);
    struct { struct offer_message message; mach_msg_audit_trailer_t trailer; } received = {0};
    CHECK(mach_msg(&received.message.header, receive_audit, 0, sizeof(received),
                   local, 10000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    const struct offer_message *offer = &received.message;
    CHECK(offer->header.msgh_size == sizeof(*offer) && offer->header.msgh_id == MessageBase + Hello &&
          offer->header.msgh_local_port == local && (offer->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
          MACH_MSGH_BITS_REMOTE(offer->header.msgh_bits) == 0);
    CHECK(offer->body.msgh_descriptor_count == SurfaceCount + 1 && same_peer(offer->sender, &received.trailer));
    audit_token_t peer = offer->sender;
    CHECK(offer->owner_token.type == MACH_MSG_PORT_DESCRIPTOR &&
          offer->owner_token.disposition == MACH_MSG_TYPE_PORT_SEND && send_refs(offer->owner_token.name, 1));
    const mach_port_t owner_token = offer->owner_token.name;
    IOSurfaceRef identity_probe = create_surface(0);
    CHECK(identity_probe && geometry_is(identity_probe, IOSurfaceGetID(identity_probe), 0));
    CHECK(check_owner_alive(identity_probe, owner_token) == 0);
    IOSurfaceRef surfaces[SurfaceCount] = {0};
    mach_port_t exports[SurfaceCount] = {0};
    uint32_t ids[SurfaceCount] = {0};
    for (unsigned i = 0; i < SurfaceCount; ++i) {
        CHECK(offer->surfaces[i].type == MACH_MSG_PORT_DESCRIPTOR &&
              offer->surfaces[i].disposition == MACH_MSG_TYPE_PORT_SEND &&
              offer->modes[i] == cache_modes[i]);
        exports[i] = offer->surfaces[i].name;
        ids[i] = offer->ids[i];
        CHECK(send_refs(exports[i], 1));
        surfaces[i] = IOSurfaceLookupFromMachPort(exports[i]);
        CHECK(geometry_is(surfaces[i], ids[i], cache_modes[i]));
        CHECK(read_pixels(surfaces[i], 1 + 10 * i) == 0 && send_refs(exports[i], 1));
        CHECK(usage_is(surfaces[i], 0, 1));
        IOSurfaceIncrementUseCount(surfaces[i]);
        IOSurfaceIncrementUseCount(surfaces[i]);
        CHECK(usage_is(surfaces[i], 2, 1));
        CHECK(write_pixels(surfaces[i], 2 + 10 * i) == 0);
    }
    CHECK(ids[0] != ids[1] && exports[0] != exports[1]);
    CHECK(send_stage(remote, local, ClientWrote, self) == 0);
    CHECK(receive_stage(local, ClientWrote, 0, &peer, NULL) == 0);
    for (unsigned i = 0; i < SurfaceCount; ++i) {
        CHECK(read_pixels(surfaces[i], 3 + 10 * i) == 0);
        CHECK(usage_is(surfaces[i], 2, 1));
        IOSurfaceDecrementUseCount(surfaces[i]);
        CHECK(usage_is(surfaces[i], 1, 1));
        IOSurfaceDecrementUseCount(surfaces[i]);
        CHECK(usage_is(surfaces[i], 0, 1));
    }
    CHECK(send_stage(remote, local, ClientRead, self) == 0);
    struct { struct move_message message; mach_msg_audit_trailer_t trailer; } transferred = {0};
    CHECK(mach_msg(&transferred.message.header, receive_audit, 0, sizeof(transferred),
                   local, 10000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    const struct move_message *moved = &transferred.message;
    CHECK(moved->header.msgh_size == sizeof(*moved) && moved->header.msgh_id == MessageBase + ClientRead &&
          moved->header.msgh_local_port == local && (moved->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
          MACH_MSGH_BITS_REMOTE(moved->header.msgh_bits) == 0);
    CHECK(moved->body.msgh_descriptor_count == SurfaceCount && same_peer(moved->sender, &transferred.trailer) &&
          !memcmp(&peer, &moved->sender, sizeof(peer)));
    for (unsigned i = 0; i < SurfaceCount; ++i) {
        CHECK(moved->surfaces[i].type == MACH_MSG_PORT_DESCRIPTOR &&
              moved->surfaces[i].disposition == MACH_MSG_TYPE_PORT_SEND &&
              moved->surfaces[i].name == exports[i] && moved->ids[i] == ids[i]);
        CHECK(send_refs(exports[i], 2));
        CFRelease(surfaces[i]);
        surfaces[i] = NULL;
    }
    CHECK(check_owner_alive(identity_probe, owner_token) == 0);
    CHECK(send_stage(remote, local, ExitOwner, self) == 0);
    CHECK(receive_stage(local, ExitOwner, 0, &peer, NULL) == 0);
    CHECK(wait_for_owner_exit(identity_probe, owner_token) == 0);
    puts("surface port pair: creator identity expired before independent late lookup");
    fflush(stdout);

    for (unsigned i = 0; i < SurfaceCount; ++i) {
        CHECK(send_refs(exports[i], 2));
        surfaces[i] = IOSurfaceLookupFromMachPort(exports[i]);
        CHECK(geometry_is(surfaces[i], ids[i], cache_modes[i]));
        CHECK(usage_is(surfaces[i], 0, 1));
        CHECK(read_pixels(surfaces[i], 3 + 10 * i) == 0);
        CHECK(write_pixels(surfaces[i], 4 + 10 * i) == 0);
        CHECK(read_pixels(surfaces[i], 4 + 10 * i) == 0 && send_refs(exports[i], 2));
        CHECK(mach_port_deallocate(task, exports[i]) == KERN_SUCCESS && send_refs(exports[i], 1));
        CHECK(usage_is(surfaces[i], 0, 1));
        CHECK(mach_port_deallocate(task, exports[i]) == KERN_SUCCESS && name_is_absent(exports[i]));
        CHECK(usage_is(surfaces[i], 0, 0));
        CHECK(read_pixels(surfaces[i], 4 + 10 * i) == 0);
        CHECK(write_pixels(surfaces[i], 5 + 10 * i) == 0);
        CHECK(read_pixels(surfaces[i], 5 + 10 * i) == 0);
        IOSurfaceIncrementUseCount(surfaces[i]);
        CHECK(usage_is(surfaces[i], 1, 1));
        IOSurfaceDecrementUseCount(surfaces[i]);
        CHECK(usage_is(surfaces[i], 0, 0));
        CFRelease(surfaces[i]);
        surfaces[i] = NULL;
        printf("surface port pair: cache=0x%x ID=%u late import and last-port pixel lifetime verified\n",
               cache_modes[i], ids[i]);
    }
    CHECK(send_refs(owner_token, 1));
    CHECK(mach_port_deallocate(task, owner_token) == KERN_SUCCESS && name_is_absent(owner_token));
    CFRelease(identity_probe);
    CHECK(mach_port_destroy(task, local) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, remote) == KERN_SUCCESS);
    printf("surface port pair client: pid=%u peer=%u audit and independent local use counts verified\n",
           self.val[5], peer.val[5]);
    puts("surface port pair: cached/WC COPY_SEND, MOVE_SEND, bidirectional pixels and creator-exit lifetime verified; PASS exit=0");
    return 0;
}

int main(int argc, char **argv) {
    mach_port_t bootstrap = MACH_PORT_NULL;
    audit_token_t self;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    CHECK(task_get_bootstrap_port(mach_task_self(), &bootstrap) == KERN_SUCCESS);
    CHECK(task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&self, &count) == KERN_SUCCESS &&
          count == TASK_AUDIT_TOKEN_COUNT && self.val[5] == (unsigned)getpid());
    const int result = argc == 2 && !strcmp(argv[1], "serve") ? serve(bootstrap, self) : call(bootstrap, self);
    CHECK(mach_port_deallocate(mach_task_self(), bootstrap) == KERN_SUCCESS);
    return result;
}
