// Link with CoreFoundation, IOSurface and IOKit. No window or GPU is needed.
// XNU-10002.81.5 mach/mach_host.defs: host_get_io_main (205).
// device/device.defs: registry path lookup (2809), io_service_open_extended
// (2862), io_service_close (2816).
// IOUserClient.cpp::iokit_client_died handles IKOT_IOKIT_CONNECT no-senders
// by calling clientDied/clientClose. Connections are immovable send rights;
// this test only adds urefs at their existing name, never transfers them.
// 21D61 IOKit 0x190825650..568c packs the 80-byte open request below.
// IOSurface selector 34 imports a port with a 0xa68-byte description: pixel,
// state and client-state addresses at +0/+8/+0x10, surface ID at +0x18.
// IOSurface user-client trap 0 takes (surface ID, use category) to increment
// that connection's use depth (21D61 driver 0xfffffff029d0ec70).
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <mach/ndr.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

// Exact SDK IOKitLib.h prototypes, declared here because the SDK annotates
// IOConnectTrap2 unavailable to public iOS clients, despite its real export.
extern kern_return_t IOConnectCallMethod(mach_port_t, uint32_t, const uint64_t *, uint32_t,
                                         const void *, size_t, uint64_t *, uint32_t *, void *, size_t *);
extern kern_return_t IOConnectTrap2(mach_port_t, uint32_t, uintptr_t, uintptr_t);
extern mach_port_t IOSurfaceCreateMachPortWithOptions(IOSurfaceRef, uint32_t);

#define CHECK(label, expression) do { \
    const int passed = !!(expression); \
    printf("surface port MIG: %s line %d: %s\n", passed ? "PASS" : "FAIL", __LINE__, label); \
    fflush(stdout); \
    if (!passed) { \
        fprintf(stderr, "surface port MIG: failed expression: %s\n", #expression); \
        return 1; \
    } \
} while (0)

enum { PixelBytes = 16384, DescriptionBytes = 0xa68, DiscardRounds = 12 };

#pragma pack(push, 4)
struct open_request {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t task;
    mach_msg_ool_descriptor_t properties;
    NDR_record_t ndr;
    uint32_t type;
    NDR_record_t caller_ndr;
    uint32_t property_count;
};
struct port_reply {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t port;
};
struct open_reply {
    struct port_reply port;
    NDR_record_t ndr;
    kern_return_t result;
};
struct status_reply {
    mach_msg_header_t header;
    NDR_record_t ndr;
    kern_return_t result;
};
#pragma pack(pop)

_Static_assert(sizeof(struct open_request) == 80, "LP64 IOKit MIG open request");
_Static_assert(offsetof(struct open_request, ndr) == 56, "open request NDR offset");
_Static_assert(offsetof(struct open_request, type) == 64, "open request type offset");
_Static_assert(sizeof(struct open_reply) == 52, "IOKit successful open reply");
_Static_assert(sizeof(struct port_reply) == 40, "MIG single-port reply");

struct mapping { uint64_t pixels, state, client_state; uint32_t id; };
struct port_snapshot {
    mach_port_name_array_t names;
    mach_port_type_array_t types;
    mach_msg_type_number_t count, type_count;
};

static int send_refs(mach_port_t name, mach_port_urefs_t expected) {
    mach_port_urefs_t refs = 0;
    mach_port_type_t type = 0;
    return mach_port_get_refs(mach_task_self(), name, MACH_PORT_RIGHT_SEND, &refs) == KERN_SUCCESS &&
           refs == expected && mach_port_type(mach_task_self(), name, &type) == KERN_SUCCESS &&
           type == MACH_PORT_TYPE_SEND;
}

static int absent(mach_port_t name) {
    mach_port_type_t type = 0;
    return mach_port_type(mach_task_self(), name, &type) == KERN_INVALID_NAME;
}

static int roundtrip(mach_port_t destination, int id, void *bytes,
                     mach_msg_size_t send_size, mach_msg_size_t capacity) {
    mach_port_t reply = MACH_PORT_NULL;
    CHECK("allocate a raw MIG reply port",
          mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
    mach_msg_header_t *header = bytes;
    *header = (mach_msg_header_t){
        .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
        .msgh_size = send_size, .msgh_remote_port = destination, .msgh_local_port = reply, .msgh_id = id
    };
    const mach_msg_return_t result = mach_msg(header, MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
        send_size, capacity, reply, 1000, MACH_PORT_NULL);
    CHECK("destroy the consumed raw MIG reply port", mach_port_destroy(mach_task_self(), reply) == KERN_SUCCESS);
    CHECK("complete the raw MIG request", result == MACH_MSG_SUCCESS);
    CHECK("raw MIG reply has the expected ID", header->msgh_id == id + 100);
    return 0;
}

static int service_port(mach_port_t *service) {
    union { mach_msg_header_t header; struct port_reply port; uint8_t bytes[256]; } message = {0};
    mach_port_t host = mach_host_self();
    CHECK("request the IOKit main port", roundtrip(host, 205, &message, 24, sizeof(message)) == 0);
    CHECK("release the host send reference", mach_port_deallocate(mach_task_self(), host) == KERN_SUCCESS);
    CHECK("main-port reply carries a single send right",
          message.header.msgh_size == 40 && (message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
          message.port.body.msgh_descriptor_count == 1 &&
          message.port.port.type == MACH_MSG_PORT_DESCRIPTOR &&
          message.port.port.disposition == MACH_MSG_TYPE_PORT_SEND && MACH_PORT_VALID(message.port.port.name));
    const mach_port_t main_port = message.port.port.name;
    memset(&message, 0, sizeof(message));
    const char path[] = "IOService:/IOResources/IOCoreSurfaceRoot";
    const uint32_t offset = 0, length = sizeof(path);
    memcpy(message.bytes + 24, &NDR_record, sizeof(NDR_record));
    memcpy(message.bytes + 32, &offset, sizeof(offset));
    memcpy(message.bytes + 36, &length, sizeof(length));
    memcpy(message.bytes + 40, path, sizeof(path));
    CHECK("look up the published IOSurface root service",
          roundtrip(main_port, 2809, &message, 40 + ((length + 3) & ~3u), sizeof(message)) == 0);
    CHECK("release the IOKit main port", mach_port_deallocate(mach_task_self(), main_port) == KERN_SUCCESS);
    CHECK("registry lookup returns one IOSurface service send right",
          message.header.msgh_size == 40 && (message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
          message.port.body.msgh_descriptor_count == 1 &&
          message.port.port.type == MACH_MSG_PORT_DESCRIPTOR &&
          message.port.port.disposition == MACH_MSG_TYPE_PORT_SEND && MACH_PORT_VALID(message.port.port.name));
    *service = message.port.port.name;
    return 0;
}

static int send_open(mach_port_t service, mach_port_t reply) {
    struct open_request request = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) |
                               MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof(request), .msgh_remote_port = service,
                   .msgh_local_port = reply, .msgh_id = 2862},
        .body = {.msgh_descriptor_count = 2},
        .task = {.name = mach_task_self(), .disposition = MACH_MSG_TYPE_COPY_SEND,
                 .type = MACH_MSG_PORT_DESCRIPTOR},
        .properties = {.address = NULL, .size = 0, .deallocate = FALSE,
                       .copy = MACH_MSG_PHYSICAL_COPY, .type = MACH_MSG_OOL_DESCRIPTOR},
        .ndr = NDR_record, .type = 0, .caller_ndr = NDR_record, .property_count = 0
    };
    CHECK("send an IOSurface connection open request",
          mach_msg(&request.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(request),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    return 0;
}

static int open_connection(mach_port_t service, mach_port_t *connection) {
    mach_port_t reply = MACH_PORT_NULL;
    CHECK("allocate the connection-open reply port",
          mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
    CHECK("request a new independent connection", send_open(service, reply) == 0);
    struct { struct open_reply reply; mach_msg_trailer_t trailer; } message = {0};
    CHECK("receive the connection-open reply",
          mach_msg(&message.reply.port.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                   sizeof(message), reply, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK("destroy the consumed open reply port", mach_port_destroy(mach_task_self(), reply) == KERN_SUCCESS);
    CHECK("open succeeded with exactly one connection send right",
          message.reply.port.header.msgh_size == sizeof(struct open_reply) &&
          message.reply.port.header.msgh_id == 2962 &&
          (message.reply.port.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
          message.reply.port.body.msgh_descriptor_count == 1 &&
          message.reply.port.port.type == MACH_MSG_PORT_DESCRIPTOR &&
          message.reply.port.port.disposition == MACH_MSG_TYPE_PORT_SEND && message.reply.result == KERN_SUCCESS);
    *connection = message.reply.port.port.name;
    CHECK("new connection has one local send uref", send_refs(*connection, 1));
    return 0;
}

static int snapshot_ports(struct port_snapshot *snapshot) {
    CHECK("snapshot the task's Mach names",
          mach_port_names(mach_task_self(), &snapshot->names, &snapshot->count,
                          &snapshot->types, &snapshot->type_count) == KERN_SUCCESS);
    CHECK("snapshot contains one type per name", snapshot->count == snapshot->type_count);
    return 0;
}

static int release_snapshot(struct port_snapshot *snapshot) {
    if (snapshot->count)
        CHECK("release the snapshot name allocation",
              vm_deallocate(mach_task_self(), (vm_address_t)snapshot->names,
                            snapshot->count * sizeof(*snapshot->names)) == KERN_SUCCESS);
    if (snapshot->type_count)
        CHECK("release the snapshot type allocation",
              vm_deallocate(mach_task_self(), (vm_address_t)snapshot->types,
                            snapshot->type_count * sizeof(*snapshot->types)) == KERN_SUCCESS);
    return 0;
}

static int ports_unchanged(const struct port_snapshot *before) {
    struct port_snapshot after = {0};
    CHECK("take a comparison port snapshot", snapshot_ports(&after) == 0);
    int same = before->count == after.count;
    for (mach_msg_type_number_t i = 0; same && i < before->count; ++i) {
        int found = 0;
        for (mach_msg_type_number_t j = 0; j < after.count; ++j)
            if (before->names[i] == after.names[j] && before->types[i] == after.types[j]) {
                found = 1;
                break;
            }
        same = found;
    }
    CHECK("release the comparison snapshot", release_snapshot(&after) == 0);
    CHECK("connection cleanup restores the original Mach name set", same);
    return 0;
}

static int discard_open_replies(mach_port_t service) {
    struct port_snapshot before = {0};
    CHECK("record rights before repeated abandoned opens", snapshot_ports(&before) == 0);
    mach_port_urefs_t task_refs = 0, service_refs = 0;
    CHECK("record owning-task and service send urefs",
          mach_port_get_refs(mach_task_self(), mach_task_self(), MACH_PORT_RIGHT_SEND, &task_refs) == KERN_SUCCESS &&
          mach_port_get_refs(mach_task_self(), service, MACH_PORT_RIGHT_SEND, &service_refs) == KERN_SUCCESS);
    for (unsigned i = 0; i < DiscardRounds; ++i) {
        printf("surface port MIG: abandoned open %u/%u\n", i + 1, (unsigned)DiscardRounds);
        mach_port_t reply = MACH_PORT_NULL;
        CHECK("allocate the abandoned open's reply port",
              mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
        CHECK("send the open that will not be received", send_open(service, reply) == 0);
        mach_msg_header_t peek = {0};
        // MACH_RCV_LARGE leaves an oversized message queued. A 52-byte body
        // identifies a successful open; an ordinary MIG error is only 36.
        CHECK("observe a queued successful open without consuming it",
              mach_msg(&peek, MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_TIMEOUT, 0,
                       sizeof(peek), reply, 1000, MACH_PORT_NULL) == MACH_RCV_TOO_LARGE &&
              peek.msgh_size == sizeof(struct open_reply));
        CHECK("destroy the reply queue with the connection still in its descriptor",
              mach_port_destroy(mach_task_self(), reply) == KERN_SUCCESS && absent(reply));
        mach_port_urefs_t task_after = 0, service_after = 0;
        CHECK("abandoned open balances request-side task and service send references",
              mach_port_get_refs(mach_task_self(), mach_task_self(), MACH_PORT_RIGHT_SEND, &task_after) == KERN_SUCCESS &&
              mach_port_get_refs(mach_task_self(), service, MACH_PORT_RIGHT_SEND, &service_after) == KERN_SUCCESS &&
              task_after == task_refs && service_after == service_refs);
        CHECK("abandoned open leaves no connection name behind", ports_unchanged(&before) == 0);
    }
    CHECK("release the abandoned-open baseline", release_snapshot(&before) == 0);
    return 0;
}

static IOSurfaceRef create_surface(void) {
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
                         kIOSurfaceBytesPerRow, kIOSurfaceAllocSize};
    const int64_t values[] = {37, 19, 4, 256, PixelBytes};
    CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 5,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!properties) return NULL;
    for (unsigned i = 0; i < 5; ++i) {
        CFNumberRef value = CFNumberCreate(NULL, kCFNumberSInt64Type, &values[i]);
        if (!value) { CFRelease(properties); return NULL; }
        CFDictionarySetValue(properties, keys[i], value);
        CFRelease(value);
    }
    IOSurfaceRef surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    return surface;
}

static uint8_t pattern(size_t i, unsigned pass) { return (uint8_t)(i * 17 + i / 257 + pass * 29); }

static int raw_pixels_are(uint64_t address, unsigned pass) {
    const uint8_t *pixels = (const uint8_t *)(uintptr_t)address;
    for (size_t i = 0; i < PixelBytes; ++i) if (pixels[i] != pattern(i, pass)) return 0;
    return 1;
}

static int public_pixels_are(IOSurfaceRef surface, unsigned pass) {
    CHECK("lock the public surface for pixel verification",
          IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == KERN_SUCCESS);
    const uint64_t address = (uintptr_t)IOSurfaceGetBaseAddress(surface);
    const int matches = address && raw_pixels_are(address, pass);
    const kern_return_t unlocked = IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    CHECK("the public surface sees the expected shared pixels", matches);
    CHECK("unlock the public surface", unlocked == KERN_SUCCESS);
    return 0;
}

static int mapped(uint64_t address, size_t length) {
    vm_address_t start = (vm_address_t)address;
    vm_size_t size = 0;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t info;
    mach_msg_type_number_t count = VM_REGION_SUBMAP_INFO_COUNT_64;
    const kern_return_t result = vm_region_recurse_64(mach_task_self(), &start, &size, &depth,
        (vm_region_recurse_info_t)&info, &count);
    if (result == KERN_INVALID_ADDRESS) return 0;
    if (result != KERN_SUCCESS || info.is_submap) return -1;
    return start <= address && address - start < size && length <= size - (address - start);
}

static int mappings_are(const struct mapping *mapping, int present) {
    return mapped(mapping->pixels, PixelBytes) == present &&
           mapped(mapping->state, 1) == present && mapped(mapping->client_state, 1) == present;
}

static int wait_released(IOSurfaceRef surface, const struct mapping *mapping) {
    for (unsigned i = 0; i < 1000; ++i) {
        if (!IOSurfaceIsInUse(surface) && mappings_are(mapping, 0)) return 1;
        usleep(1000);
    }
    return 0;
}

static int binding_lifetime(mach_port_t service, mach_port_t exported,
                            IOSurfaceRef surface, int explicit_close, unsigned *pass) {
    printf("surface port MIG: connection cleanup via %s\n", explicit_close ? "close then deallocate" : "last send only");
    struct port_snapshot before = {0};
    CHECK("record rights before the binding test", snapshot_ports(&before) == 0);
    mach_port_t connection = MACH_PORT_NULL;
    CHECK("open an independent IOSurface connection", open_connection(service, &connection) == 0);
    uint8_t description[DescriptionBytes] = {0};
    size_t description_size = sizeof(description);
    const uint64_t input = exported;
    CHECK("import the export into the independent connection",
          IOConnectCallMethod(connection, 34, &input, 1, NULL, 0, NULL, NULL,
                              description, &description_size) == KERN_SUCCESS &&
          description_size == sizeof(description));
    struct mapping mapping;
    memcpy(&mapping.pixels, description, 8);
    memcpy(&mapping.state, description + 8, 8);
    memcpy(&mapping.client_state, description + 16, 8);
    memcpy(&mapping.id, description + 24, 4);
    CHECK("import maps the exported surface ID",
          mapping.id == IOSurfaceGetID(surface) && mapping.pixels && mapping.state && mapping.client_state);
    CHECK("all three independent connection mappings are present", mappings_are(&mapping, 1));
    CHECK("import maps the real existing pixels", raw_pixels_are(mapping.pixels, *pass));
    CHECK("import borrows the export send reference", send_refs(exported, 1));
    CHECK("skip-count export and plain import do not hold the surface in use",
          !IOSurfaceIsInUse(surface) && IOSurfaceGetUseCount(surface) == 0);
    CHECK("explicitly increment the independent binding's use depth",
          IOConnectTrap2(connection, 0, mapping.id, 0) == KERN_SUCCESS);
    CHECK("independent binding use is visible through the original public surface",
          IOSurfaceIsInUse(surface) && IOSurfaceGetUseCount(surface) == 0);
    ++*pass;
    for (size_t i = 0; i < PixelBytes; ++i)
        ((uint8_t *)(uintptr_t)mapping.pixels)[i] = pattern(i, *pass);
    CHECK("the public object sees writes through the independent mapping", public_pixels_are(surface, *pass) == 0);

    if (explicit_close) {
        union { struct status_reply reply; uint8_t bytes[64]; } message = {0};
        CHECK("close the connection through raw io_service_close",
              roundtrip(connection, 2816, &message, 24, sizeof(message)) == 0);
        CHECK("raw close succeeds without consuming the connection send right",
              message.reply.header.msgh_size == sizeof(struct status_reply) &&
              !(message.reply.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
              message.reply.result == KERN_SUCCESS && send_refs(connection, 1));
        CHECK("explicit close releases the binding use and mappings", wait_released(surface, &mapping));
    } else {
        CHECK("retain a second uref at the connection's existing name",
              mach_port_mod_refs(mach_task_self(), connection, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS &&
              send_refs(connection, 2));
        CHECK("dropping one uref leaves the connection alive",
              mach_port_deallocate(mach_task_self(), connection) == KERN_SUCCESS && send_refs(connection, 1));
        CHECK("remaining send uref retains the binding use and all mappings",
              IOSurfaceIsInUse(surface) && mappings_are(&mapping, 1));
    }
    CHECK("release the connection's final send uref",
          mach_port_deallocate(mach_task_self(), connection) == KERN_SUCCESS && absent(connection));
    CHECK("last-send cleanup releases use and all connection mappings", wait_released(surface, &mapping));
    CHECK("the public object's pixels survive independent connection cleanup", public_pixels_are(surface, *pass) == 0);
    CHECK("the global export still owns exactly one send reference", send_refs(exported, 1));
    CHECK("connection cleanup leaks no Mach names", ports_unchanged(&before) == 0);
    CHECK("release the binding-test baseline", release_snapshot(&before) == 0);
    return 0;
}

static int run(void) {
    IOSurfaceRef surface = create_surface();
    CHECK("create the public surface", surface && IOSurfaceGetAllocSize(surface) >= PixelBytes);
    CHECK("lock initial pixels for writing", IOSurfaceLock(surface, 0, NULL) == KERN_SUCCESS);
    uint8_t *pixels = IOSurfaceGetBaseAddress(surface);
    CHECK("initial pixels have a base address", pixels != NULL);
    unsigned pass = 1;
    for (size_t i = 0; i < PixelBytes; ++i) pixels[i] = pattern(i, pass);
    CHECK("unlock initial pixels", IOSurfaceUnlock(surface, 0, NULL) == KERN_SUCCESS);
    const IOSurfaceID id = IOSurfaceGetID(surface);
    // Bit 1 preserves the exported object without an automatic in-use hold,
    // so only the independent connection's explicit use is observed below.
    mach_port_t exported = IOSurfaceCreateMachPortWithOptions(surface, 2);
    CHECK("create a skip-use-count export", send_refs(exported, 1) && !IOSurfaceIsInUse(surface));
    mach_port_t service = MACH_PORT_NULL;
    CHECK("find the IOSurface root service", service_port(&service) == 0);
    CHECK("abandoned open replies are fully disposed", discard_open_replies(service) == 0);
    CHECK("last-send connection release closes its binding", binding_lifetime(service, exported, surface, 0, &pass) == 0);
    CHECK("explicit close plus final-send release is balanced", binding_lifetime(service, exported, surface, 1, &pass) == 0);
    CHECK("release the root service send right", mach_port_deallocate(mach_task_self(), service) == KERN_SUCCESS);
    CFRelease(surface);
    surface = IOSurfaceLookupFromMachPort(exported);
    CHECK("the export preserves the image after all prior clients close",
          surface && IOSurfaceGetID(surface) == id && !IOSurfaceIsInUse(surface));
    CHECK("the remaining export imports the last real pixel pattern", public_pixels_are(surface, pass) == 0);
    CHECK("release the surviving global export",
          mach_port_deallocate(mach_task_self(), exported) == KERN_SUCCESS && absent(exported));
    CHECK("the final imported public object retains its pixels", public_pixels_are(surface, pass) == 0);
    CFRelease(surface);
    return 0;
}

int main(void) {
    if (run()) {
        fputs("surface port MIG: FAIL exit=1\n", stderr);
        return 1;
    }
    puts("surface port MIG: unread opens, connection close, final-send use and mapping lifetime verified; PASS exit=0");
    return 0;
}
