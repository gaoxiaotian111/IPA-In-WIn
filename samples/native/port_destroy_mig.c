// XNU-10002.81.5 mach/mach_port.defs: 3205 destroys all rights at a name;
// 3207 queries urefs. ipc/ipc_right.c::ipc_right_destroy defines cleanup,
// guard checks, PORT_DELETED and SEND_ONCE notifications. No window needed.
#include <mach/mach.h>
#include <mach/notify.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "port destroy MIG line %d: %s\n", __LINE__, #x); return 1; \
} } while (0)

static int refs(mach_port_t port, mach_port_right_t right, unsigned expected) {
    mach_port_urefs_t count = UINT32_MAX;
    return mach_port_get_refs(mach_task_self(), port, right, &count) == KERN_SUCCESS && count == expected;
}

static int gone(mach_port_t name) {
    mach_port_type_t type = 0x12345678;
    mach_port_urefs_t count = 0x87654321;
    return mach_port_type(mach_task_self(), name, &type) == KERN_INVALID_NAME && type == 0x12345678 &&
           mach_port_get_refs(mach_task_self(), name, MACH_PORT_RIGHT_SEND, &count) == KERN_INVALID_NAME &&
           count == 0x87654321;
}

static int send_to(mach_port_t name, int id) {
    mach_msg_header_t msg = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
        .msgh_size = sizeof(msg), .msgh_remote_port = name, .msgh_id = id};
    return mach_msg(&msg, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(msg), 0, 0, 0, 0);
}

static int receive_id(mach_port_t port, int id, mach_port_t name) {
    union { mach_msg_header_t header; uint32_t words[64]; } msg = {0};
    int result = mach_msg(&msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), port, 0, 0);
    if (!id) return result == MACH_RCV_TIMED_OUT;
    if (result || msg.header.msgh_id != id || msg.header.msgh_local_port != port) return 0;
    return !name || (msg.header.msgh_size == 36 && msg.words[8] == name);
}

static int malformed_destroy(mach_port_t name) {
    struct request { mach_msg_header_t header; uint32_t ndr[2], name, extra; } request = {0};
    union { mach_msg_header_t header; uint32_t words[64]; } response = {0};
    mach_port_t reply;
    CHECK(mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
    request.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE);
    request.header.msgh_size = sizeof(request);
    request.header.msgh_remote_port = mach_task_self();
    request.header.msgh_local_port = reply;
    request.header.msgh_id = 3205;
    request.ndr[1] = 1;
    request.name = name;
    request.extra = 0x11223344;
    CHECK(mach_msg(&request.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(request), 0, 0, 0, 0) == MACH_MSG_SUCCESS);
    CHECK(mach_msg(&response.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(response), reply, 1000, 0) == MACH_MSG_SUCCESS);
    CHECK(response.header.msgh_id == 3305 && response.header.msgh_size == 36 &&
          (int32_t)response.words[8] == -304 && refs(name, MACH_PORT_RIGHT_RECEIVE, 1));
    CHECK(mach_port_mod_refs(mach_task_self(), reply, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS);
    return 0;
}

static int destroyed_backup(void) {
    const mach_port_t task = mach_task_self();
    mach_port_t source, backup, previous;
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &source) == KERN_SUCCESS);
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &backup) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(task, source, source, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK(mach_port_mod_refs(task, source, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS);
    CHECK(send_to(source, 8842) == MACH_MSG_SUCCESS);
    CHECK(mach_port_request_notification(task, source, MACH_NOTIFY_PORT_DESTROYED, 0,
          backup, MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) == KERN_SUCCESS && previous == MACH_PORT_NULL);
    CHECK(mach_port_destroy(task, source) == KERN_SUCCESS && gone(source));
    mach_port_destroyed_notification_t msg = {0};
    CHECK(mach_msg(&msg.not_header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), backup, 1000, 0) == MACH_MSG_SUCCESS);
    CHECK(msg.not_header.msgh_id == MACH_NOTIFY_PORT_DESTROYED && msg.not_body.msgh_descriptor_count == 1 &&
          msg.not_port.disposition == MACH_MSG_TYPE_PORT_RECEIVE && msg.not_port.name != source);
    CHECK(refs(msg.not_port.name, MACH_PORT_RIGHT_RECEIVE, 1) && refs(msg.not_port.name, MACH_PORT_RIGHT_SEND, 0));
    CHECK(receive_id(msg.not_port.name, 8842, 0));
    CHECK(mach_port_destroy(task, msg.not_port.name) == KERN_SUCCESS);
    CHECK(mach_port_destroy(task, backup) == KERN_SUCCESS);
    return 0;
}

int main(int argc, char **argv) {
    const mach_port_t task = mach_task_self();
    mach_port_t source, set, notify, previous;
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &source) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(task, source, source, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK(mach_port_mod_refs(task, source, MACH_PORT_RIGHT_SEND, 2) == KERN_SUCCESS);
    CHECK(refs(source, MACH_PORT_RIGHT_RECEIVE, 1) && refs(source, MACH_PORT_RIGHT_SEND, 3));
    if (argc == 2 && !strcmp(argv[1], "guard")) {
        CHECK(mach_port_guard(task, source, UINT64_C(0x13579bdf), 1) == KERN_SUCCESS);
        puts("port destroy MIG: expecting EXC_GUARD MACH_PORT flavor=1"); fflush(stdout);
        mach_port_destroy(task, source);
        return 2;
    }
    // The first 3205 is the same cleanup call seen after memory-entry tests.
    puts("port destroy MIG: destroying receive plus three send urefs"); fflush(stdout);
    CHECK(mach_port_destroy(task, source) == KERN_SUCCESS && gone(source));
    CHECK(mach_port_destroy(task, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(mach_port_destroy(task, MACH_PORT_DEAD) == KERN_SUCCESS);

    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &source) == KERN_SUCCESS);
    CHECK(malformed_destroy(source) == 0);
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_PORT_SET, &set) == KERN_SUCCESS);
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &notify) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(task, source, source, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK(mach_port_insert_member(task, source, set) == KERN_SUCCESS);
    CHECK(send_to(source, 8841) == MACH_MSG_SUCCESS);
    CHECK(mach_port_request_notification(task, source, MACH_NOTIFY_SEND_POSSIBLE, 0,
          notify, MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) == KERN_SUCCESS && previous == MACH_PORT_NULL);
    CHECK(mach_port_destroy(task, source) == KERN_SUCCESS && gone(source));
    CHECK(receive_id(notify, MACH_NOTIFY_PORT_DELETED, source) && receive_id(notify, 0, 0));
    CHECK(receive_id(set, 0, 0));

    // Destroying a set unlinks, without consuming, its member's queued message.
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &source) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(task, source, source, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK(mach_port_insert_member(task, source, set) == KERN_SUCCESS);
    CHECK(send_to(source, 8843) == MACH_MSG_SUCCESS);
    CHECK(mach_port_destroy(task, set) == KERN_SUCCESS && gone(set));
    CHECK(receive_id(source, 8843, 0));

    // An unused send-once right sends exactly one SEND_ONCE notification.
    mach_port_t once;
    mach_msg_type_name_t type;
    CHECK(mach_port_extract_right(task, source, MACH_MSG_TYPE_MAKE_SEND_ONCE, &once, &type) == KERN_SUCCESS);
    CHECK(type == MACH_MSG_TYPE_PORT_SEND_ONCE && refs(once, MACH_PORT_RIGHT_SEND_ONCE, 1));
    CHECK(mach_port_destroy(task, once) == KERN_SUCCESS && gone(once));
    CHECK(receive_id(source, MACH_NOTIFY_SEND_ONCE, 0) && receive_id(source, 0, 0));

    // Destroying a dead name removes all of its user references at once.
    CHECK(mach_port_mod_refs(task, source, MACH_PORT_RIGHT_SEND, 2) == KERN_SUCCESS);
    CHECK(mach_port_mod_refs(task, source, MACH_PORT_RIGHT_RECEIVE, -1) == KERN_SUCCESS);
    CHECK(refs(source, MACH_PORT_RIGHT_DEAD_NAME, 3) && refs(source, MACH_PORT_RIGHT_SEND, 0));
    CHECK(mach_port_destroy(task, source) == KERN_SUCCESS && gone(source));
    CHECK(mach_port_destroy(task, notify) == KERN_SUCCESS);

    // Context zero is allowed even for a guarded receive right.
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &source) == KERN_SUCCESS);
    CHECK(mach_port_guard(task, source, 0, 1) == KERN_SUCCESS);
    CHECK(mach_port_destroy(task, source) == KERN_SUCCESS && gone(source));
    CHECK(destroyed_backup() == 0);
    puts("port destroy MIG: all urefs, malformed request, sets, notifications, dead names and backup verified");
    return 0;
}
