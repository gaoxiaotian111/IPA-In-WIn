// XNU-10002.81.5 osfmk/mach/task.defs: task_create_identity_token (MIG 3457).
// osfmk/kern/task_ident.c creates a distinct identity object and exports one
// send right. Its final no-senders notification releases the token object.
// Keep creation first so the unimplemented MIG call is the baseline stop.
#include <mach/mach.h>
#include <mach/mig_errors.h>
#include <mach/ndr.h>
#include <stdio.h>

extern kern_return_t task_create_identity_token(task_t, mach_port_t *);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "task identity token line %d: %s\n", __LINE__, #x); return 1; \
} } while (0)

static int send_refs(mach_port_t token, mach_port_urefs_t expected) {
    mach_port_urefs_t count = 0;
    return mach_port_get_refs(mach_task_self(), token, MACH_PORT_RIGHT_SEND, &count) == KERN_SUCCESS &&
           count == expected;
}

struct token_message {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t token;
};
_Static_assert(sizeof(struct token_message) == 40, "MIG 3457 success reply has one port descriptor");

struct token_error_reply {
    mach_msg_header_t header;
    NDR_record_t ndr;
    kern_return_t result;
};
_Static_assert(sizeof(struct token_error_reply) == 36, "MIG error reply is NDR plus RetCode");

struct port_snapshot {
    mach_port_name_array_t names;
    mach_port_type_array_t types;
    mach_msg_type_number_t name_count, type_count;
};

static int snapshot_ports(task_t task, struct port_snapshot *snapshot) {
    CHECK(mach_port_names(task, &snapshot->names, &snapshot->name_count,
                          &snapshot->types, &snapshot->type_count) == KERN_SUCCESS);
    CHECK(snapshot->name_count == snapshot->type_count);
    return 0;
}

static int release_snapshot(task_t task, struct port_snapshot *snapshot) {
    if (snapshot->name_count)
        CHECK(vm_deallocate(task, (vm_address_t)snapshot->names,
                            snapshot->name_count * sizeof(*snapshot->names)) == KERN_SUCCESS);
    if (snapshot->type_count)
        CHECK(vm_deallocate(task, (vm_address_t)snapshot->types,
                            snapshot->type_count * sizeof(*snapshot->types)) == KERN_SUCCESS);
    return 0;
}

static int unchanged_ports(task_t task, const struct port_snapshot *before) {
    struct port_snapshot after = {0};
    CHECK(snapshot_ports(task, &after) == 0);
    int same = before->name_count == after.name_count;
    // mach_port_names has no ordering guarantee. Compare name/type pairs.
    for (mach_msg_type_number_t i = 0; i < before->name_count && same; ++i) {
        int found = 0;
        for (mach_msg_type_number_t j = 0; j < after.name_count; ++j)
            if (before->names[i] == after.names[j] && before->types[i] == after.types[j]) {
                found = 1;
                break;
            }
        same = found;
    }
    if (!same)
        fprintf(stderr, "task identity token: port names changed, before=%u after=%u\n",
                before->name_count, after.name_count);
    CHECK(release_snapshot(task, &after) == 0);
    CHECK(same);
    return 0;
}

static int send_create(task_t task, mach_port_t reply, int malformed) {
    struct {
        mach_msg_header_t header;
        uint32_t unwanted_argument;
    } request = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE),
                   .msgh_remote_port = task, .msgh_local_port = reply, .msgh_id = 3457},
        .unwanted_argument = 0x12345678
    };
    request.header.msgh_size = sizeof(mach_msg_header_t) + (malformed ? sizeof(uint32_t) : 0);
    CHECK(mach_msg(&request.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, request.header.msgh_size,
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    return 0;
}

static int raw_reply_lifetime(task_t task) {
    struct port_snapshot before = {0};
    CHECK(snapshot_ports(task, &before) == 0);
    mach_port_t reply = MACH_PORT_NULL;

    // send-only: the generated token remains in the queued MIG response and
    // has no user-space name. Destroying the reply queue must discard it.
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
    CHECK(send_create(task, reply, 0) == 0);
    CHECK(mach_port_destroy(task, reply) == KERN_SUCCESS);
    CHECK(unchanged_ports(task, &before) == 0);

    // Check the exact successful MIG layout separately from the client stub.
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
    CHECK(send_create(task, reply, 0) == 0);
    union {
        struct token_message success;
        struct token_error_reply error;
        unsigned char bytes[256];
    } response = {0};
    CHECK(mach_msg(&response.success.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                   sizeof(response), reply, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(response.success.header.msgh_size == 40 && response.success.header.msgh_id == 3557 &&
          response.success.header.msgh_local_port == reply &&
          (response.success.header.msgh_bits & MACH_MSGH_BITS_COMPLEX));
    CHECK(response.success.body.msgh_descriptor_count == 1 &&
          response.success.token.type == MACH_MSG_PORT_DESCRIPTOR &&
          response.success.token.disposition == MACH_MSG_TYPE_PORT_SEND &&
          send_refs(response.success.token.name, 1));
    CHECK(mach_port_deallocate(task, response.success.token.name) == KERN_SUCCESS);
    CHECK(mach_port_destroy(task, reply) == KERN_SUCCESS);
    CHECK(unchanged_ports(task, &before) == 0);

    // Without MACH_RCV_LARGE the too-small receive consumes the message. Its
    // unretrieved descriptor must not leave a token name in the task space.
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
    CHECK(send_create(task, reply, 0) == 0);
    mach_msg_header_t small = {0};
    CHECK(mach_msg(&small, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(small),
                   reply, 1000, MACH_PORT_NULL) == MACH_RCV_TOO_LARGE);
    CHECK(mach_msg(&response.success.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                   sizeof(response), reply, 0, MACH_PORT_NULL) == MACH_RCV_TIMED_OUT);
    CHECK(mach_port_destroy(task, reply) == KERN_SUCCESS);
    CHECK(unchanged_ports(task, &before) == 0);

    // 3457 has a 24-byte header-only request. An extra word must produce the
    // standard 36-byte simple error response, without creating a token.
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
    CHECK(send_create(task, reply, 1) == 0);
    CHECK(mach_msg(&response.error.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                   sizeof(response), reply, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(response.error.header.msgh_size == 36 && response.error.header.msgh_id == 3557 &&
          response.error.header.msgh_local_port == reply &&
          !(response.error.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
          response.error.result == MIG_BAD_ARGUMENTS);
    CHECK(mach_port_destroy(task, reply) == KERN_SUCCESS);
    CHECK(unchanged_ports(task, &before) == 0);

    // A complex request is also invalid for header-only 3457. The server
    // must destroy the copied request descriptor while preserving our right.
    mach_port_t copied_token = MACH_PORT_NULL;
    CHECK(task_create_identity_token(task, &copied_token) == KERN_SUCCESS && send_refs(copied_token, 1));
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply) == KERN_SUCCESS);
    struct port_snapshot with_token = {0};
    CHECK(snapshot_ports(task, &with_token) == 0);
    struct token_message malformed = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE) |
                                    MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof(malformed), .msgh_remote_port = task,
                   .msgh_local_port = reply, .msgh_id = 3457},
        .body = {.msgh_descriptor_count = 1},
        .token = {.name = copied_token, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR}
    };
    CHECK(mach_msg(&malformed.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(malformed),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(mach_msg(&response.error.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                   sizeof(response), reply, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(response.error.header.msgh_size == 36 && response.error.header.msgh_id == 3557 &&
          response.error.header.msgh_local_port == reply &&
          !(response.error.header.msgh_bits & MACH_MSGH_BITS_COMPLEX) &&
          response.error.result == MIG_BAD_ARGUMENTS && send_refs(copied_token, 1));
    CHECK(unchanged_ports(task, &with_token) == 0);
    CHECK(release_snapshot(task, &with_token) == 0);
    CHECK(mach_port_deallocate(task, copied_token) == KERN_SUCCESS);
    CHECK(mach_port_destroy(task, reply) == KERN_SUCCESS);
    CHECK(unchanged_ports(task, &before) == 0);
    CHECK(release_snapshot(task, &before) == 0);
    puts("task identity token: raw 40-byte replies, discarded replies and 36-byte argument errors leave no names");
    puts("task identity token: malformed complex request releases its copied descriptor");
    return 0;
}

static int queue_token(mach_port_t queue, mach_port_t token, mach_msg_type_name_t disposition, int message_id) {
    struct token_message message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof(message), .msgh_remote_port = queue, .msgh_id = message_id},
        .body = {.msgh_descriptor_count = 1},
        .token = {.name = token, .disposition = disposition, .type = MACH_MSG_PORT_DESCRIPTOR}
    };
    CHECK(mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(message),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    return 0;
}

static int receive_token(mach_port_t queue, int message_id, mach_port_t *token) {
    struct { struct token_message message; mach_msg_trailer_t trailer; } received = {0};
    CHECK(mach_msg(&received.message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                   sizeof(received), queue, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(received.message.header.msgh_size == sizeof(received.message) &&
          received.message.header.msgh_id == message_id && received.message.header.msgh_local_port == queue &&
          (received.message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX));
    CHECK(received.message.body.msgh_descriptor_count == 1 &&
          received.message.token.type == MACH_MSG_PORT_DESCRIPTOR &&
          received.message.token.disposition == MACH_MSG_TYPE_PORT_SEND);
    *token = received.message.token.name;
    CHECK(*token != MACH_PORT_NULL && *token != MACH_PORT_DEAD);
    mach_port_type_t type = 0;
    CHECK(mach_port_type(mach_task_self(), *token, &type) == KERN_SUCCESS && type == MACH_PORT_TYPE_SEND);
    return 0;
}

static int in_transit_lifetime(task_t task) {
    mach_port_t queue = MACH_PORT_NULL, token = MACH_PORT_NULL, received = MACH_PORT_NULL;
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &queue) == KERN_SUCCESS);
    CHECK(task_create_identity_token(task, &token) == KERN_SUCCESS && send_refs(token, 1));
    CHECK(queue_token(queue, token, MACH_MSG_TYPE_MOVE_SEND, 601) == 0);
    mach_port_type_t type = 0;
    CHECK(mach_port_type(task, token, &type) == KERN_INVALID_NAME);
    // No task name holds this token while it waits in the receive queue.
    // The message's in-transit send right must keep its object alive.
    CHECK(receive_token(queue, 601, &received) == 0 && send_refs(received, 1));
    CHECK(mach_port_deallocate(task, received) == KERN_SUCCESS);
    CHECK(mach_port_type(task, received, &type) == KERN_INVALID_NAME);

    CHECK(task_create_identity_token(task, &token) == KERN_SUCCESS && send_refs(token, 1));
    CHECK(queue_token(queue, token, MACH_MSG_TYPE_COPY_SEND, 602) == 0);
    CHECK(send_refs(token, 1));
    CHECK(receive_token(queue, 602, &received) == 0 && received == token && send_refs(token, 2));
    CHECK(mach_port_deallocate(task, received) == KERN_SUCCESS && send_refs(token, 1));
    CHECK(mach_port_deallocate(task, token) == KERN_SUCCESS);
    CHECK(mach_port_type(task, token, &type) == KERN_INVALID_NAME);
    CHECK(mach_port_destroy(task, queue) == KERN_SUCCESS);
    puts("task identity token: in-transit MOVE_SEND lifetime and COPY_SEND coalescing verified");

    struct port_snapshot before = {0};
    CHECK(snapshot_ports(task, &before) == 0);
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &queue) == KERN_SUCCESS);
    CHECK(task_create_identity_token(task, &token) == KERN_SUCCESS && send_refs(token, 1));
    CHECK(queue_token(queue, token, MACH_MSG_TYPE_MOVE_SEND, 603) == 0);
    CHECK(mach_port_type(task, token, &type) == KERN_INVALID_NAME);
    CHECK(mach_port_destroy(task, queue) == KERN_SUCCESS);
    CHECK(mach_port_type(task, token, &type) == KERN_INVALID_NAME);
    CHECK(unchanged_ports(task, &before) == 0);
    CHECK(release_snapshot(task, &before) == 0);
    puts("task identity token: destroying an unread MOVE_SEND queue leaves no names");
    return 0;
}

static int undeliverable_replies_and_copyin_failure(task_t task) {
    mach_port_t token = MACH_PORT_NULL;
    CHECK(task_create_identity_token(task, &token) == KERN_SUCCESS && send_refs(token, 1));
    mach_port_urefs_t task_refs = 0;
    CHECK(mach_port_get_refs(task, task, MACH_PORT_RIGHT_SEND, &task_refs) == KERN_SUCCESS);
    struct port_snapshot before = {0};
    CHECK(snapshot_ports(task, &before) == 0);

    // The MIG reply cannot be delivered to these destinations: no reply
    // right, or a kernel-owned task/token port rather than a user queue.
    // Each original request is still a valid successful send. Any newly
    // created token in the discarded reply must have no user-space name.
    const mach_port_t destinations[] = {MACH_PORT_NULL, task, token};
    for (unsigned i = 0; i < sizeof(destinations) / sizeof(*destinations); ++i) {
        mach_msg_header_t request = {
            .msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,
                                       destinations[i] ? MACH_MSG_TYPE_COPY_SEND : 0),
            .msgh_size = sizeof(request), .msgh_remote_port = task,
            .msgh_local_port = destinations[i], .msgh_id = 3457
        };
        CHECK(mach_msg(&request, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(request),
                       0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
        CHECK(send_refs(token, 1) && send_refs(task, task_refs));
        CHECK(unchanged_ports(task, &before) == 0);
    }

    // Descriptor copyin must release an earlier acquired right when a later
    // descriptor fails validation; it must not increment the sender's urefs.
    mach_port_t stale = MACH_PORT_NULL;
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &stale) == KERN_SUCCESS);
    CHECK(mach_port_destroy(task, stale) == KERN_SUCCESS);
    mach_port_type_t type = 0;
    CHECK(mach_port_type(task, stale, &type) == KERN_INVALID_NAME);
    struct {
        mach_msg_header_t header;
        mach_msg_body_t body;
        mach_msg_port_descriptor_t tokens[2];
    } malformed = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof(malformed), .msgh_remote_port = task, .msgh_id = 3457},
        .body = {.msgh_descriptor_count = 2},
        .tokens = {
            {.name = token, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
            {.name = stale, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR}
        }
    };
    CHECK(mach_msg(&malformed.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(malformed),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_SEND_INVALID_RIGHT);
    CHECK(send_refs(token, 1) && send_refs(task, task_refs));
    CHECK(unchanged_ports(task, &before) == 0);
    CHECK(release_snapshot(task, &before) == 0);
    CHECK(mach_port_deallocate(task, token) == KERN_SUCCESS);
    CHECK(mach_port_type(task, token, &type) == KERN_INVALID_NAME);
    return 0;
}

int main(void) {
    const task_t task = mach_task_self();
    mach_port_t first = MACH_PORT_NULL, second = MACH_PORT_NULL;
    CHECK(task_create_identity_token(task, &first) == KERN_SUCCESS);
    CHECK(first != MACH_PORT_NULL && first != MACH_PORT_DEAD && send_refs(first, 1));
    mach_port_type_t type = 0;
    CHECK(mach_port_type(task, first, &type) == KERN_SUCCESS && type == MACH_PORT_TYPE_SEND);

    // Each create gets a separate token object, even for the same live task.
    CHECK(task_create_identity_token(task, &second) == KERN_SUCCESS);
    CHECK(second != MACH_PORT_NULL && second != MACH_PORT_DEAD && second != first && send_refs(second, 1));
    CHECK(mach_port_mod_refs(task, first, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS && send_refs(first, 2));
    CHECK(mach_port_deallocate(task, first) == KERN_SUCCESS && send_refs(first, 1));
    CHECK(send_refs(second, 1));
    CHECK(mach_port_deallocate(task, first) == KERN_SUCCESS);
    CHECK(mach_port_type(task, first, &type) == KERN_INVALID_NAME);
    CHECK(send_refs(second, 1));
    CHECK(mach_port_deallocate(task, second) == KERN_SUCCESS);
    CHECK(mach_port_type(task, second, &type) == KERN_INVALID_NAME);
    puts("task identity token: creation, distinct objects and send-right lifetime verified");
    CHECK(in_transit_lifetime(task) == 0);
    CHECK(raw_reply_lifetime(task) == 0);
    CHECK(undeliverable_replies_and_copyin_failure(task) == 0);
    puts("task identity token: creation, transit, reply discard and failed copyin preserve rights and names");
    return 0;
}
