// Exercise the real libIOSurface API and ordinary Mach messages in one task.
// 21D61 IOSurfaceCreateMachPortWithOptions forwards the low 32-bit options to
// IOSurfaceRootUserClient selector 35. Bit 1 skips the export's use-count hold;
// bits above 1 are ignored. Bit 0 requests a wired export and is not used here.
// 21D61 IOSurfaceClientGetUseCount (0x1a9bffe4c) sums the two local uint32_t
// counters at client+8. IOSurfaceClientIsInUse (0x1a9bffec8) reads the shared
// global counter at state+0x18. Export holds affect IsInUse, not GetUseCount.
// Mach COPY_SEND/MOVE_SEND semantics follow XNU-10002.81.5 ipc/ipc_right.c and
// ipc/ipc_kmsg.c; destroying a receive right disposes its unread descriptors.
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern mach_port_t IOSurfaceCreateMachPortWithOptions(IOSurfaceRef, uint32_t);

#define CHECK(label, expression) do { \
    const int passed = !!(expression); \
    printf("surface port: %s line %d: %s\n", passed ? "PASS" : "FAIL", __LINE__, label); \
    fflush(stdout); \
    if (!passed) { \
        fprintf(stderr, "surface port: failed expression: %s\n", #expression); \
        return 1; \
    } \
} while (0)

enum { Width = 37, Height = 19, PixelBytes = 4, RowBytes = 256, AllocBytes = 16384 };
enum { CopyMessage = 761, MoveMessage = 762, LastMoveMessage = 763, UnreadMessage = 764 };

struct surface_message {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t surface;
};

struct port_snapshot {
    mach_port_name_array_t names;
    mach_port_type_array_t types;
    mach_msg_type_number_t count, type_count;
};

static IOSurfaceRef create_surface(void) {
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
                         kIOSurfaceBytesPerRow, kIOSurfaceAllocSize, kIOSurfacePixelFormat};
    const int64_t values[] = {Width, Height, PixelBytes, RowBytes, AllocBytes, 0x42475241};
    CFMutableDictionaryRef properties = CFDictionaryCreateMutable(NULL, 6,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (!properties) return NULL;
    for (unsigned i = 0; i < 6; ++i) {
        CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt64Type, &values[i]);
        if (!number) { CFRelease(properties); return NULL; }
        CFDictionarySetValue(properties, keys[i], number);
        CFRelease(number);
    }
    IOSurfaceRef surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    return surface;
}

static int geometry_is_valid(IOSurfaceRef surface) {
    return IOSurfaceGetID(surface) != 0 && IOSurfaceGetWidth(surface) == Width &&
           IOSurfaceGetHeight(surface) == Height && IOSurfaceGetBytesPerElement(surface) == PixelBytes &&
           IOSurfaceGetBytesPerRow(surface) == RowBytes && IOSurfaceGetAllocSize(surface) >= AllocBytes &&
           IOSurfaceGetPixelFormat(surface) == 0x42475241;
}

static uint8_t pixel_byte(size_t x, size_t y, size_t channel, unsigned pass) {
    return channel == 3 ? 255 : (uint8_t)(x * 7 + y * 19 + channel * 43 + pass * 31);
}

static int write_pixels(IOSurfaceRef surface, unsigned pass) {
    CHECK("lock pixels for writing", IOSurfaceLock(surface, 0, NULL) == KERN_SUCCESS);
    uint8_t *bytes = IOSurfaceGetBaseAddress(surface);
    if (!bytes) IOSurfaceUnlock(surface, 0, NULL);
    CHECK("writable pixels have a base address", bytes != NULL);
    memset(bytes, 0xcc, AllocBytes);
    for (size_t y = 0; y < Height; ++y)
        for (size_t x = 0; x < Width; ++x)
            for (size_t channel = 0; channel < PixelBytes; ++channel)
                bytes[y * RowBytes + x * PixelBytes + channel] = pixel_byte(x, y, channel, pass);
    CHECK("unlock written pixels", IOSurfaceUnlock(surface, 0, NULL) == KERN_SUCCESS);
    return 0;
}

static int read_pixels(IOSurfaceRef surface, unsigned pass) {
    CHECK("lock imported pixels for reading",
          IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == KERN_SUCCESS);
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
    CHECK("all BGRA pixels and padding match the written pattern", matches);
    CHECK("unlock imported pixels", unlocked == KERN_SUCCESS);
    return 0;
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

static int usage_is(IOSurfaceRef surface, int32_t expected_local, int expected_in_use) {
    // no-senders processing may finish after mach_port_deallocate returns.
    // Wait for the public in-use state; do not assume synchronous destruction.
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        if (IOSurfaceGetUseCount(surface) == expected_local &&
            !!IOSurfaceIsInUse(surface) == !!expected_in_use)
            return 1;
        usleep(1000);
    }
    fprintf(stderr, "surface port: local use count=%d expected=%d, in use=%d expected=%d\n",
            IOSurfaceGetUseCount(surface), expected_local,
            !!IOSurfaceIsInUse(surface), !!expected_in_use);
    return 0;
}

static int send_surface(mach_port_t queue, mach_port_t surface,
                        mach_msg_type_name_t disposition, int id) {
    struct surface_message message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof(message), .msgh_remote_port = queue, .msgh_id = id},
        .body = {.msgh_descriptor_count = 1},
        .surface = {.name = surface, .disposition = disposition, .type = MACH_MSG_PORT_DESCRIPTOR}
    };
    CHECK("send an IOSurface descriptor",
          mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(message),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    return 0;
}

static int receive_surface(mach_port_t queue, mach_port_t *surface, int id) {
    struct { struct surface_message message; mach_msg_trailer_t trailer; } received = {0};
    CHECK("receive an IOSurface descriptor",
          mach_msg(&received.message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                   sizeof(received), queue, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    const struct surface_message *message = &received.message;
    const int valid = message->header.msgh_size == sizeof(*message) &&
        message->header.msgh_local_port == queue && message->header.msgh_id == id &&
        (message->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
        MACH_MSGH_BITS_REMOTE(message->header.msgh_bits) == 0 &&
        message->body.msgh_descriptor_count == 1 && message->surface.type == MACH_MSG_PORT_DESCRIPTOR &&
        message->surface.disposition == MACH_MSG_TYPE_PORT_SEND &&
        message->surface.name != MACH_PORT_NULL && message->surface.name != MACH_PORT_DEAD;
    if (!valid) mach_msg_destroy(&received.message.header);
    CHECK("received exactly one send right with the expected message identity", valid);
    // Ownership of the descriptor's one send uref passes to the caller. The
    // message carries no reply right, and its local receive name is borrowed.
    *surface = message->surface.name;
    return 0;
}

static int lookup_same_surface(mach_port_t port, IOSurfaceRef original, unsigned pass) {
    IOSurfaceRef imported = IOSurfaceLookupFromMachPort(port);
    CHECK("lookup produces a retained IOSurface", imported != NULL);
    // 21D61 IOSurfaceLookupFromMachPort constructs an ObjC wrapper around
    // the retained client. The surface ID and mapped address identify it.
    CHECK("same-connection lookup preserves the surface ID and mapping",
          IOSurfaceGetID(imported) == IOSurfaceGetID(original) &&
          IOSurfaceGetBaseAddress(imported) == IOSurfaceGetBaseAddress(original));
    CHECK("lookup preserves geometry", geometry_is_valid(imported));
    CHECK("lookup sees real shared pixels", read_pixels(imported, pass) == 0);
    CFRelease(imported);
    return 0;
}

static int transfer_and_identity(void) {
    const task_t task = mach_task_self();
    IOSurfaceRef surface = create_surface();
    CHECK("create a surface with valid geometry", surface && geometry_is_valid(surface));
    CHECK("a new surface is unused", usage_is(surface, 0, 0));
    IOSurfaceIncrementUseCount(surface);
    CHECK("one explicit local use is visible and keeps the surface in use", usage_is(surface, 1, 1));
    IOSurfaceIncrementUseCount(surface);
    CHECK("two explicit local uses report two", usage_is(surface, 2, 1));
    IOSurfaceDecrementUseCount(surface);
    CHECK("one local decrement leaves the remaining use", usage_is(surface, 1, 1));
    IOSurfaceDecrementUseCount(surface);
    CHECK("the last local decrement returns the surface to unused", usage_is(surface, 0, 0));
    CHECK("write the initial pixel pattern", write_pixels(surface, 1) == 0);
    puts("surface port: exporting through IOSurfaceCreateMachPort"); fflush(stdout);
    mach_port_t first = IOSurfaceCreateMachPort(surface);
    CHECK("public export owns one pure send right", send_refs(first, 1));
    CHECK("ordinary export is in use without changing the local count", usage_is(surface, 0, 1));
    mach_port_t second = IOSurfaceCreateMachPort(surface);
    // Mach coalesces send rights for the same port into a single task name,
    // so these distinct live names also distinguish the two export objects.
    CHECK("independent export has a distinct Mach name and one send right",
          first != second && send_refs(first, 1) && send_refs(second, 1));
    CHECK("two independent exports remain in use without local uses", usage_is(surface, 0, 1));
    CHECK("first export imports the original object", lookup_same_surface(first, surface, 1) == 0);
    CHECK("second export imports the original object", lookup_same_surface(second, surface, 1) == 0);
    CHECK("lookups do not consume either export", send_refs(first, 1) && send_refs(second, 1));
    printf("surface port: surface ID=%u independent ports=%u,%u\n",
           IOSurfaceGetID(surface), first, second);

    mach_port_t queue = MACH_PORT_NULL, received = MACH_PORT_NULL;
    CHECK("allocate the local transfer queue",
          mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &queue) == KERN_SUCCESS);
    CHECK("queue a COPY_SEND", send_surface(queue, first, MACH_MSG_TYPE_COPY_SEND, CopyMessage) == 0);
    CHECK("queued COPY_SEND leaves the sender's uref unchanged", send_refs(first, 1));
    CHECK("receive the COPY_SEND", receive_surface(queue, &received, CopyMessage) == 0);
    CHECK("COPY_SEND merges into the same name with one extra uref", received == first && send_refs(first, 2));
    CHECK("copied right imports the same pixel object", lookup_same_surface(received, surface, 1) == 0);

    CHECK("queue one of two urefs with MOVE_SEND", send_surface(queue, first, MACH_MSG_TYPE_MOVE_SEND, MoveMessage) == 0);
    CHECK("MOVE_SEND consumes exactly one sender uref", send_refs(first, 1));
    CHECK("receive that MOVE_SEND", receive_surface(queue, &received, MoveMessage) == 0);
    CHECK("MOVE_SEND preserves identity and rejoins the retained name", received == first && send_refs(first, 2));
    CHECK("moved right imports the same pixel object", lookup_same_surface(received, surface, 1) == 0);
    CHECK("release the copied uref", mach_port_deallocate(task, first) == KERN_SUCCESS && send_refs(first, 1));
    CHECK("release the first export's last uref", mach_port_deallocate(task, first) == KERN_SUCCESS && name_is_absent(first));
    CHECK("the independent second export still holds the surface in use", usage_is(surface, 0, 1));

    const mach_port_t old_second = second;
    CHECK("move the second export's last send right into the queue",
          send_surface(queue, second, MACH_MSG_TYPE_MOVE_SEND, LastMoveMessage) == 0);
    CHECK("moving the last uref removes its local name", name_is_absent(old_second));
    CHECK("the unread moved descriptor keeps the use-count hold", usage_is(surface, 0, 1));
    CHECK("receive the last moved send right", receive_surface(queue, &second, LastMoveMessage) == 0);
    CHECK("the received export owns exactly one send right", send_refs(second, 1));
    IOSurfaceRef imported = IOSurfaceLookupFromMachPort(second);
    CHECK("last-right transfer preserves the original surface ID and mapping",
          imported && IOSurfaceGetID(imported) == IOSurfaceGetID(surface) &&
          IOSurfaceGetBaseAddress(imported) == IOSurfaceGetBaseAddress(surface));
    CHECK("write pixels through the imported object", write_pixels(imported, 2) == 0);
    CHECK("the original observes the imported write", read_pixels(surface, 2) == 0);
    CHECK("release the final export send right",
          mach_port_deallocate(task, second) == KERN_SUCCESS && name_is_absent(second));
    CHECK("last export release restores the unused state", usage_is(imported, 0, 0));
    CHECK("an imported object retains pixels after all send rights are gone", read_pixels(imported, 2) == 0);
    CHECK("the surviving imported object remains writable", write_pixels(imported, 3) == 0);
    CHECK("the original observes writes after last-send release", read_pixels(surface, 3) == 0);
    CFRelease(imported);
    CHECK("destroy the empty transfer queue", mach_port_destroy(task, queue) == KERN_SUCCESS);
    CFRelease(surface);
    return 0;
}

static int option_lifetime(uint32_t options, int expected_in_use) {
    printf("surface port: options=0x%08x expected in-use state=%d\n", options, expected_in_use);
    CHECK("this case never requests the unsupported wired option", (options & 1) == 0);
    IOSurfaceRef surface = create_surface();
    CHECK("create the option-test surface", surface && geometry_is_valid(surface));
    CHECK("option-test surface starts unused", usage_is(surface, 0, 0));
    CHECK("write option-test pixels", write_pixels(surface, 4) == 0);
    mach_port_t port = IOSurfaceCreateMachPortWithOptions(surface, options);
    CHECK("private options export owns one send right", send_refs(port, 1));
    CHECK("option bits select the global hold without changing local use count",
          usage_is(surface, 0, expected_in_use));
    CHECK("options export preserves object identity and pixels", lookup_same_surface(port, surface, 4) == 0);
    CHECK("options lookup leaves the send reference intact", send_refs(port, 1));
    CHECK("release the options export", mach_port_deallocate(mach_task_self(), port) == KERN_SUCCESS && name_is_absent(port));
    CHECK("options export release restores the initial unused state", usage_is(surface, 0, 0));
    CFRelease(surface);
    return 0;
}

static int release_original_before_lookup(void) {
    IOSurfaceRef original = create_surface();
    CHECK("create the export-retention surface", original && geometry_is_valid(original));
    CHECK("write pixels before releasing the original object", write_pixels(original, 5) == 0);
    const IOSurfaceID id = IOSurfaceGetID(original);
    mach_port_t port = IOSurfaceCreateMachPort(original);
    CHECK("retained export owns a send reference", send_refs(port, 1));
    CHECK("retained export holds the surface in use", usage_is(original, 0, 1));
    CFRelease(original);
    original = NULL;
    IOSurfaceRef imported = IOSurfaceLookupFromMachPort(port);
    CHECK("export survives CFRelease of the original IOSurface",
          imported && IOSurfaceGetID(imported) == id && geometry_is_valid(imported));
    CHECK("late import preserves pixels from the released object", read_pixels(imported, 5) == 0);
    CHECK("late import remains writable", write_pixels(imported, 6) == 0);
    CHECK("late import reads its own updated pixels", read_pixels(imported, 6) == 0);
    CHECK("late lookup did not consume the export right", send_refs(port, 1));
    CHECK("release the late import's export right",
          mach_port_deallocate(mach_task_self(), port) == KERN_SUCCESS && name_is_absent(port));
    CHECK("late import survives without the export use-count hold", usage_is(imported, 0, 0));
    CHECK("late import still reads pixels after the export dies", read_pixels(imported, 6) == 0);
    CHECK("late import still writes after the export dies", write_pixels(imported, 7) == 0);
    CHECK("late import retains the final pixels", read_pixels(imported, 7) == 0);
    CFRelease(imported);
    return 0;
}

static int lookup_is_rejected(mach_port_t port) {
    IOSurfaceRef surface = IOSurfaceLookupFromMachPort(port);
    if (surface) CFRelease(surface);
    return surface == NULL;
}

static int invalid_ports(void) {
    const task_t task = mach_task_self();
    CHECK("null port cannot import a surface", lookup_is_rejected(MACH_PORT_NULL));
    CHECK("dead-name sentinel cannot import a surface", lookup_is_rejected(MACH_PORT_DEAD));
    mach_port_urefs_t task_refs_before = 0, task_refs_after = 0;
    CHECK("read the task port's starting send refs",
          mach_port_get_refs(task, task, MACH_PORT_RIGHT_SEND, &task_refs_before) == KERN_SUCCESS);
    CHECK("a task port is not an IOSurface export", lookup_is_rejected(task));
    CHECK("wrong-kind task lookup preserves its send refs",
          mach_port_get_refs(task, task, MACH_PORT_RIGHT_SEND, &task_refs_after) == KERN_SUCCESS &&
          task_refs_after == task_refs_before);
    mach_port_t ordinary = MACH_PORT_NULL;
    CHECK("allocate an ordinary receive right",
          mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &ordinary) == KERN_SUCCESS);
    CHECK("receive-only port cannot import a surface", lookup_is_rejected(ordinary));
    CHECK("make an ordinary send right",
          mach_port_insert_right(task, ordinary, ordinary, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK("ordinary send right is not an IOSurface export", lookup_is_rejected(ordinary));
    mach_port_urefs_t refs = 0;
    CHECK("wrong-kind lookup preserves the ordinary send ref",
          mach_port_get_refs(task, ordinary, MACH_PORT_RIGHT_SEND, &refs) == KERN_SUCCESS && refs == 1);
    CHECK("destroy the ordinary receive and send rights", mach_port_destroy(task, ordinary) == KERN_SUCCESS);
    CHECK("destroyed ordinary name is absent", name_is_absent(ordinary));
    CHECK("a stale port name cannot import a surface", lookup_is_rejected(ordinary));
    CHECK("failed lookup does not resurrect the stale name", name_is_absent(ordinary));
    return 0;
}

static int snapshot_ports(struct port_snapshot *snapshot) {
    CHECK("snapshot task port names",
          mach_port_names(mach_task_self(), &snapshot->names, &snapshot->count,
                          &snapshot->types, &snapshot->type_count) == KERN_SUCCESS);
    CHECK("snapshot has one type per name", snapshot->count == snapshot->type_count);
    return 0;
}

static int release_snapshot(struct port_snapshot *snapshot) {
    if (snapshot->count)
        CHECK("release the snapshot name array",
              vm_deallocate(mach_task_self(), (vm_address_t)snapshot->names,
                            snapshot->count * sizeof(*snapshot->names)) == KERN_SUCCESS);
    if (snapshot->type_count)
        CHECK("release the snapshot type array",
              vm_deallocate(mach_task_self(), (vm_address_t)snapshot->types,
                            snapshot->type_count * sizeof(*snapshot->types)) == KERN_SUCCESS);
    return 0;
}

static int same_ports(const struct port_snapshot *before, const struct port_snapshot *after) {
    if (before->count != after->count) return 0;
    for (mach_msg_type_number_t i = 0; i < before->count; ++i) {
        int found = 0;
        for (mach_msg_type_number_t j = 0; j < after->count; ++j)
            if (before->names[i] == after->names[j] && before->types[i] == after->types[j]) {
                found = 1;
                break;
            }
        if (!found) return 0;
    }
    return 1;
}

static int destroy_unread_queue(void) {
    const task_t task = mach_task_self();
    IOSurfaceRef surface = create_surface();
    CHECK("create the unread-queue surface", surface && geometry_is_valid(surface));
    CHECK("write unread-queue pixels", write_pixels(surface, 8) == 0);
    CHECK("unread-queue surface starts unused", usage_is(surface, 0, 0));
    struct port_snapshot before = {0}, after = {0};
    CHECK("record ports before creating the queue and export", snapshot_ports(&before) == 0);
    mach_port_t queue = MACH_PORT_NULL;
    CHECK("allocate the unread queue", mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &queue) == KERN_SUCCESS);
    mach_port_t port = IOSurfaceCreateMachPort(surface);
    CHECK("unread export owns one send ref", send_refs(port, 1));
    CHECK("unread export holds the surface in use", usage_is(surface, 0, 1));
    CHECK("move the export into an unread descriptor",
          send_surface(queue, port, MACH_MSG_TYPE_MOVE_SEND, UnreadMessage) == 0);
    CHECK("the moved export name is absent", name_is_absent(port));
    CHECK("the queued descriptor retains the export's use-count hold", usage_is(surface, 0, 1));
    CHECK("destroy the queue without receiving its descriptor", mach_port_destroy(task, queue) == KERN_SUCCESS);
    CHECK("destroyed queue name is absent", name_is_absent(queue));
    CHECK("unread descriptor disposal releases the final export hold", usage_is(surface, 0, 0));
    CHECK("disposing the unread export preserves retained surface pixels", read_pixels(surface, 8) == 0);
    CHECK("record ports after unread descriptor disposal", snapshot_ports(&after) == 0);
    const int unchanged = same_ports(&before, &after);
    CHECK("release the initial port snapshot", release_snapshot(&before) == 0);
    CHECK("release the final port snapshot", release_snapshot(&after) == 0);
    CHECK("unread queue destruction leaves no added Mach rights", unchanged);
    CFRelease(surface);
    return 0;
}

int main(void) {
    if (transfer_and_identity() ||
        option_lifetime(0, 1) || option_lifetime(2, 0) ||
        option_lifetime(UINT32_C(0xfffffffc), 1) || option_lifetime(UINT32_C(0xfffffffe), 0) ||
        release_original_before_lookup() || invalid_ports() || destroy_unread_queue()) {
        fputs("surface port: FAIL exit=1\n", stderr);
        return 1;
    }
    puts("surface port: identity, COPY/MOVE refs, options, pixels and export lifetimes verified; PASS exit=0");
    return 0;
}
