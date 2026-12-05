// XNU-10002.81.5 vm/vm_user.c::mach_make_memory_entry_internal and
// vm/vm_map.c::vm_map_enter_mem_object retain the exported VM object across
// task ports and source-map removal. vm/vm_object.c keeps purgeable state on
// that object, so aliases in separate tasks observe the same state and data.
// Build this source twice and run the server with --client-app CLIENT -- serve.
#include <mach/mach.h>
#include <mach/vm_purgable.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern kern_return_t bootstrap_register(mach_port_t, char *, mach_port_t);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
extern kern_return_t mach_make_memory_entry_64(mach_port_t, memory_object_size_t *,
                                               memory_object_offset_t, vm_prot_t,
                                               mach_port_t *, mach_port_t);
extern kern_return_t mach_vm_allocate(mach_port_t, mach_vm_address_t *, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(mach_port_t, mach_vm_address_t, mach_vm_size_t);
extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mach_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "memory entry pair pid=%d line %d: %s\n", getpid(), __LINE__, #x); \
    return 1; \
} } while (0)

enum { AllocatePurgable = 2, SharedDataMaskRW = 0x500043, MessageBase = 740 };
enum { Hello = 1, ClientWrote = 2, ClientRead = 3, ClientRestored = 4 };
static char service[] = "dev.ipaworkbench.memory-entry-pair";
static const mach_msg_option_t receive_audit = MACH_RCV_MSG | MACH_RCV_TIMEOUT |
    MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);

struct stage_message {
    mach_msg_header_t h;
    audit_token_t sender;
};
struct entry_message {
    mach_msg_header_t h;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t entry;
    uint64_t span;
    audit_token_t sender;
};

static int same_peer(audit_token_t payload, const mach_msg_audit_trailer_t *trailer) {
    return trailer->msgh_trailer_size == sizeof(*trailer) &&
           payload.val[5] != (unsigned)getpid() &&
           !memcmp(&payload, &trailer->msgh_audit, sizeof(payload));
}

static int state_is(mach_vm_address_t address, int expected) {
    int state = -1;
    return vm_purgable_control(mach_task_self(), (vm_address_t)address,
                              VM_PURGABLE_GET_STATE, &state) == KERN_SUCCESS && state == expected;
}

static int change_state(mach_vm_address_t address, int requested, int expected_old) {
    return vm_purgable_control(mach_task_self(), (vm_address_t)address,
                              VM_PURGABLE_SET_STATE, &requested) == KERN_SUCCESS &&
           requested == expected_old;
}

static int one_send_ref(mach_port_t port) {
    mach_port_urefs_t count = 0;
    return mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, &count) == KERN_SUCCESS && count == 1;
}

static unsigned char pattern(mach_vm_size_t index) {
    return (unsigned char)(index * 29 + index / 257);
}

static int initial_bytes(mach_vm_address_t address, mach_vm_size_t span) {
    const volatile unsigned char *bytes = (const volatile unsigned char *)address;
    for (mach_vm_size_t i = 0; i < span; ++i)
        if (bytes[i] != pattern(i)) return 0;
    return 1;
}

static int uniform_bytes(mach_vm_address_t address, mach_vm_size_t span, unsigned char value) {
    const volatile unsigned char *bytes = (const volatile unsigned char *)address;
    for (mach_vm_size_t i = 0; i < span; ++i)
        if (bytes[i] != value) return 0;
    return 1;
}

static void write_markers(mach_vm_address_t address, mach_vm_size_t page, unsigned char seed) {
    volatile unsigned char *bytes = (volatile unsigned char *)address;
    bytes[17] = seed;
    bytes[page + 23] = seed + 1;
    bytes[2 * page + 29] = seed + 2;
}

static int markers_are(mach_vm_address_t address, mach_vm_size_t page, unsigned char seed) {
    const volatile unsigned char *bytes = (const volatile unsigned char *)address;
    return bytes[17] == seed && bytes[page + 23] == seed + 1 && bytes[2 * page + 29] == seed + 2;
}

static int send_stage(mach_port_t remote, mach_port_t local, int phase, audit_token_t self) {
    struct stage_message message = {
        .h = {.msgh_bits = MACH_MSGH_BITS(local ? MACH_MSG_TYPE_COPY_SEND : MACH_MSG_TYPE_MOVE_SEND_ONCE,
                                        local ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0),
              .msgh_size = sizeof(message), .msgh_remote_port = remote,
              .msgh_local_port = local, .msgh_id = MessageBase + phase},
        .sender = self
    };
    CHECK(mach_msg(&message.h, MACH_SEND_MSG, sizeof(message), 0, 0, 0, 0) == MACH_MSG_SUCCESS);
    return 0;
}

static int receive_stage(mach_port_t local, int phase, int wants_reply,
                         audit_token_t *peer, mach_port_t *reply) {
    struct { struct stage_message message; mach_msg_audit_trailer_t trailer; } received = {0};
    CHECK(mach_msg(&received.message.h, receive_audit, 0, sizeof(received), local, 10000, 0) == MACH_MSG_SUCCESS);
    const struct stage_message *message = &received.message;
    CHECK(message->h.msgh_size == sizeof(*message) && message->h.msgh_id == MessageBase + phase &&
          message->h.msgh_local_port == local && !(message->h.msgh_bits & MACH_MSGH_BITS_COMPLEX));
    CHECK(MACH_MSGH_BITS_REMOTE(message->h.msgh_bits) == (wants_reply ? MACH_MSG_TYPE_PORT_SEND_ONCE : 0));
    CHECK(same_peer(message->sender, &received.trailer));
    CHECK(!peer->val[5] || !memcmp(peer, &message->sender, sizeof(*peer)));
    *peer = message->sender;
    if (reply) *reply = message->h.msgh_remote_port;
    return 0;
}

static int serve(mach_port_t bootstrap, audit_token_t self) {
    const mach_port_t task = mach_task_self();
    const mach_vm_size_t page = vm_page_size, span = 3 * page;
    CHECK(page > 29);
    mach_vm_address_t source = 0, alias = 0;
    CHECK(mach_vm_allocate(task, &source, span, VM_FLAGS_ANYWHERE | AllocatePurgable) == KERN_SUCCESS);
    for (mach_vm_size_t i = 0; i < span; ++i) ((unsigned char *)source)[i] = pattern(i);
    memory_object_size_t size = span;
    mach_port_t entry = MACH_PORT_NULL;
    puts("memory entry pair: exporting purgeable object with permission 0x500043"); fflush(stdout);
    CHECK(mach_make_memory_entry_64(task, &size, source, SharedDataMaskRW,
                                    &entry, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(entry != MACH_PORT_NULL && size == span && one_send_ref(entry));
    CHECK(mach_vm_map(task, &alias, span, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                     VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(initial_bytes(alias, span) && state_is(alias, VM_PURGABLE_NONVOLATILE) && one_send_ref(entry));

    // Reuse the old source VA before another process imports the entry. An
    // implementation that saves only that VA will import unrelated 0xcc data.
    CHECK(mach_vm_deallocate(task, source, span) == KERN_SUCCESS);
    mach_vm_address_t replacement = source;
    CHECK(mach_vm_allocate(task, &replacement, span, VM_FLAGS_FIXED) == KERN_SUCCESS && replacement == source);
    memset((void *)replacement, 0xcc, span);
    CHECK(initial_bytes(alias, span));

    mach_port_t local = MACH_PORT_NULL;
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &local) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(task, local, local, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK(bootstrap_register(bootstrap, service, local) == KERN_SUCCESS);
    audit_token_t peer = {0};
    mach_port_t reply = MACH_PORT_NULL;
    CHECK(receive_stage(local, Hello, 1, &peer, &reply) == 0);
    struct entry_message message = {
        .h = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX,
              .msgh_size = sizeof(message), .msgh_remote_port = reply, .msgh_id = MessageBase + Hello},
        .body = {1},
        .entry = {.name = entry, .disposition = MACH_MSG_TYPE_MOVE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
        .span = span, .sender = self
    };
    CHECK(mach_msg(&message.h, MACH_SEND_MSG, sizeof(message), 0, 0, 0, 0) == MACH_MSG_SUCCESS);
    // MOVE_SEND released our last entry right. The server now owns only alias.
    entry = MACH_PORT_NULL;

    CHECK(receive_stage(local, ClientWrote, 1, &peer, &reply) == 0);
    CHECK(markers_are(alias, page, 0x31) && state_is(alias, VM_PURGABLE_VOLATILE));
    CHECK(uniform_bytes(replacement, span, 0xcc));
    write_markers(alias, page, 0x61);
    CHECK(change_state(alias, VM_PURGABLE_NONVOLATILE, VM_PURGABLE_VOLATILE));
    CHECK(send_stage(reply, MACH_PORT_NULL, ClientWrote, self) == 0);

    CHECK(receive_stage(local, ClientRead, 1, &peer, &reply) == 0);
    CHECK(change_state(alias, VM_PURGABLE_EMPTY, VM_PURGABLE_NONVOLATILE));
    CHECK(uniform_bytes(alias, span, 0) && uniform_bytes(replacement, span, 0xcc));
    CHECK(send_stage(reply, MACH_PORT_NULL, ClientRead, self) == 0);

    CHECK(receive_stage(local, ClientRestored, 1, &peer, &reply) == 0);
    CHECK(markers_are(alias, page, 0x91) && state_is(alias, VM_PURGABLE_NONVOLATILE));
    CHECK(uniform_bytes(replacement, span, 0xcc));
    CHECK(mach_vm_deallocate(task, alias, span) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task, replacement, span) == KERN_SUCCESS);
    CHECK(send_stage(reply, MACH_PORT_NULL, ClientRestored, self) == 0);
    CHECK(mach_port_destroy(task, local) == KERN_SUCCESS);
    printf("memory entry pair server: pid=%u peer=%u shared writes, purgeable state and source reuse verified\n",
           self.val[5], peer.val[5]);
    return 0;
}

static int call(mach_port_t bootstrap, audit_token_t self) {
    const mach_port_t task = mach_task_self();
    const mach_vm_size_t page = vm_page_size;
    mach_port_t remote = MACH_PORT_NULL, local = MACH_PORT_NULL;
    int status = 1102; // bootstrap.h BOOTSTRAP_UNKNOWN_SERVICE
    for (int i = 0; i < 1000 && status == 1102; ++i) {
        status = bootstrap_look_up(bootstrap, service, &remote);
        if (status == 1102) usleep(10000);
    }
    CHECK(status == KERN_SUCCESS && remote != MACH_PORT_NULL);
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &local) == KERN_SUCCESS);
    CHECK(send_stage(remote, local, Hello, self) == 0);
    struct { struct entry_message message; mach_msg_audit_trailer_t trailer; } received = {0};
    CHECK(mach_msg(&received.message.h, receive_audit, 0, sizeof(received), local, 10000, 0) == MACH_MSG_SUCCESS);
    const struct entry_message *message = &received.message;
    CHECK(message->h.msgh_size == sizeof(*message) && message->h.msgh_id == MessageBase + Hello &&
          message->h.msgh_local_port == local && (message->h.msgh_bits & MACH_MSGH_BITS_COMPLEX));
    CHECK(message->body.msgh_descriptor_count == 1 && message->entry.type == MACH_MSG_PORT_DESCRIPTOR &&
          message->entry.disposition == MACH_MSG_TYPE_PORT_SEND && message->entry.name != MACH_PORT_NULL);
    CHECK(same_peer(message->sender, &received.trailer) && message->span == 3 * page);
    audit_token_t peer = message->sender;
    const mach_vm_size_t span = message->span;
    mach_vm_address_t alias = 0;
    CHECK(one_send_ref(message->entry.name));
    CHECK(mach_vm_map(task, &alias, span, 0, VM_FLAGS_ANYWHERE, message->entry.name, 0, FALSE,
                     VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(initial_bytes(alias, span) && state_is(alias, VM_PURGABLE_NONVOLATILE) && one_send_ref(message->entry.name));
    CHECK(mach_port_deallocate(task, message->entry.name) == KERN_SUCCESS);
    // All subsequent synchronization uses the mappings, after both tasks have
    // released their memory-entry rights.
    write_markers(alias, page, 0x31);
    CHECK(change_state(alias, VM_PURGABLE_VOLATILE, VM_PURGABLE_NONVOLATILE));
    CHECK(send_stage(remote, local, ClientWrote, self) == 0);
    CHECK(receive_stage(local, ClientWrote, 0, &peer, NULL) == 0);
    CHECK(markers_are(alias, page, 0x61) && state_is(alias, VM_PURGABLE_NONVOLATILE));

    CHECK(send_stage(remote, local, ClientRead, self) == 0);
    CHECK(receive_stage(local, ClientRead, 0, &peer, NULL) == 0);
    CHECK(uniform_bytes(alias, span, 0) && state_is(alias, VM_PURGABLE_EMPTY));
    CHECK(change_state(alias, VM_PURGABLE_NONVOLATILE, VM_PURGABLE_EMPTY));
    write_markers(alias, page, 0x91);
    CHECK(send_stage(remote, local, ClientRestored, self) == 0);
    CHECK(receive_stage(local, ClientRestored, 0, &peer, NULL) == 0);
    // The server has unmapped its alias before replying. This remaining map
    // must still retain the object and its current purgeable state.
    CHECK(markers_are(alias, page, 0x91) && state_is(alias, VM_PURGABLE_NONVOLATILE));
    CHECK(mach_vm_deallocate(task, alias, span) == KERN_SUCCESS);
    CHECK(mach_port_destroy(task, local) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, remote) == KERN_SUCCESS);
    printf("memory entry pair client: pid=%u peer=%u cross-process backing lifetime verified\n",
           self.val[5], peer.val[5]);
    return 0;
}

int main(int argc, char **argv) {
    mach_port_t bootstrap = MACH_PORT_NULL;
    audit_token_t self;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    CHECK(task_get_bootstrap_port(mach_task_self(), &bootstrap) == KERN_SUCCESS);
    CHECK(task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&self, &count) == KERN_SUCCESS &&
          count == TASK_AUDIT_TOKEN_COUNT && self.val[5] == (unsigned)getpid());
    int result = argc == 2 && !strcmp(argv[1], "serve") ? serve(bootstrap, self) : call(bootstrap, self);
    CHECK(mach_port_deallocate(mach_task_self(), bootstrap) == KERN_SUCCESS);
    return result;
}
