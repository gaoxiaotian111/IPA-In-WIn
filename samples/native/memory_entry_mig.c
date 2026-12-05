// XNU-10002.81.5 mach/mach_vm.defs: mach_vm_map (4811) and
// mach_make_memory_entry_64 (4817). A rejected MIG request still releases
// every copied-in send descriptor (kern/ipc_kobject.c ipc_kobject_server).
// Build raw messages so only the request shape is invalid, not its rights.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern kern_return_t mach_make_memory_entry_64(mach_port_t, memory_object_size_t *,
                                               memory_object_offset_t, vm_prot_t,
                                               mach_port_t *, mach_port_t);
extern kern_return_t mach_vm_allocate(mach_port_t, mach_vm_address_t *, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(mach_port_t, mach_vm_address_t, mach_vm_size_t);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "memory entry MIG line %d: %s\n", __LINE__, #x); return 1; \
} } while (0)

enum { MapId = 4811, MakeEntryId = 4817, BadArguments = -304, Share = 0x400000 };
union wire_message {
    mach_msg_header_t header;
    uint64_t alignment;
    unsigned char bytes[256];
};
_Static_assert(sizeof(mach_msg_header_t) == 24, "Mach LP64 wire header");
_Static_assert(sizeof(mach_msg_port_descriptor_t) == 12, "Mach wire port descriptor");

static void put32(union wire_message *message, unsigned offset, uint32_t value) {
    memcpy(message->bytes + offset, &value, sizeof(value));
}

static void put64(union wire_message *message, unsigned offset, uint64_t value) {
    memcpy(message->bytes + offset, &value, sizeof(value));
}

static int one_send_ref(mach_port_t entry) {
    mach_port_urefs_t count = 0;
    kern_return_t result = mach_port_get_refs(mach_task_self(), entry, MACH_PORT_RIGHT_SEND, &count);
    if (result != KERN_SUCCESS || count != 1) {
        fprintf(stderr, "memory entry MIG: get_refs result=%d count=%u, expected one send uref\n",
                result, (unsigned)count);
        return 0;
    }
    return 1;
}

static void port_descriptor(union wire_message *message, unsigned offset, mach_port_t entry) {
    // mach_msg_port_descriptor_t: name at 0, disposition at 10, type at 11.
    put32(message, offset, entry);
    message->bytes[offset + 10] = MACH_MSG_TYPE_COPY_SEND;
    message->bytes[offset + 11] = MACH_MSG_PORT_DESCRIPTOR;
}

static int rejected_request(mach_port_t task, mach_port_t entry, mach_vm_address_t source,
                            mach_vm_size_t page, int id, int two_descriptors) {
    CHECK(one_send_ref(entry));
    mach_port_t reply_port = MACH_PORT_NULL;
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply_port) == KERN_SUCCESS);

    union wire_message request = {0}, reply = {0};
    request.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE)
                               | MACH_MSGH_BITS_COMPLEX;
    request.header.msgh_remote_port = task;
    request.header.msgh_local_port = reply_port;
    request.header.msgh_id = id;
    put32(&request, 24, two_descriptors ? 2 : 1);
    port_descriptor(&request, 28, entry);

    if (two_descriptors) {
        // Both descriptors are legal COPY_SEND rights to the same object.
        // The 56-byte port-only body is invalid for either MIG routine.
        port_descriptor(&request, 40, entry);
        put32(&request, 52, 0x4d494732);
        request.header.msgh_size = 56;
    } else {
        put64(&request, 40, UINT64_C(1) << 32); // NDR_record, little-endian int_rep
        if (id == MapId) {
            // MIG aligns inline uint64_t values to four bytes: offset is 76.
            put64(&request, 48, 0); // address
            put64(&request, 56, page);
            put64(&request, 64, 0); // mask
            put32(&request, 72, VM_FLAGS_ANYWHERE);
            put64(&request, 76, 0); // object offset
            put32(&request, 84, FALSE);
            put32(&request, 88, VM_PROT_DEFAULT);
            put32(&request, 92, VM_PROT_DEFAULT);
            put32(&request, 96, VM_INHERIT_NONE);
            put32(&request, 100, 0x4d494731); // invalid trailing word
            request.header.msgh_size = 104;
        } else {
            put64(&request, 48, page);
            put64(&request, 56, source);
            put32(&request, 64, Share | VM_PROT_DEFAULT);
            put32(&request, 68, 0x4d494731); // invalid trailing word
            request.header.msgh_size = 72;
        }
    }

    printf("memory entry MIG: id=%d size=%u copied send descriptors=%d\n",
           id, request.header.msgh_size, two_descriptors ? 2 : 1);
    fflush(stdout);
    CHECK(mach_msg(&request.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT,
                   request.header.msgh_size, 0, MACH_PORT_NULL, 10000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(mach_msg(&reply.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(reply),
                   reply_port, 10000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(reply.header.msgh_size == 36 && reply.header.msgh_id == id + 100 &&
          reply.header.msgh_local_port == reply_port && !(reply.header.msgh_bits & MACH_MSGH_BITS_COMPLEX));
    int32_t result = 0;
    memcpy(&result, reply.bytes + 32, sizeof(result));
    if (result != BadArguments)
        fprintf(stderr, "memory entry MIG: id=%d returned %d, expected %d\n", id, result, BadArguments);
    CHECK(result == BadArguments);
    CHECK(one_send_ref(entry));
    CHECK(mach_port_destroy(task, reply_port) == KERN_SUCCESS);
    return 0;
}

int main(void) {
    const mach_port_t task = mach_task_self();
    const mach_vm_size_t page = vm_page_size;
    mach_vm_address_t source = 0;
    CHECK(mach_vm_allocate(task, &source, page, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    memset((void *)source, 0x53, page);
    memory_object_size_t size = page;
    mach_port_t entry = MACH_PORT_NULL;
    CHECK(mach_make_memory_entry_64(task, &size, source, Share | VM_PROT_DEFAULT,
                                    &entry, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(MACH_PORT_VALID(entry) && size == page && one_send_ref(entry));
    CHECK(rejected_request(task, entry, source, page, MapId, 0) == 0);
    CHECK(rejected_request(task, entry, source, page, MakeEntryId, 0) == 0);
    CHECK(rejected_request(task, entry, source, page, MapId, 1) == 0);
    CHECK(rejected_request(task, entry, source, page, MakeEntryId, 1) == 0);
    CHECK(*(const unsigned char *)source == 0x53);
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task, source, page) == KERN_SUCCESS);
    puts("memory entry MIG: malformed request refs verified");
    return 0;
}
