#include <mach/mach.h>
#include <mach/notify.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static mach_msg_return_t read_port(mach_msg_header_t *h, mach_msg_size_t size, mach_port_t port) {
    return mach_msg(h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, size, port, 1000, MACH_PORT_NULL);
}

static int drop_transfer(int circular) {
    mach_port_t task = mach_task_self(), source, dest, backup, previous;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &source) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &backup) ||
        mach_port_insert_right(task, source, source, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_port_request_notification(task, source, MACH_NOTIFY_PORT_DESTROYED, 0, backup,
                                       MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous)) return 10;
    if (circular) dest = source;
    else if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &dest)) return 11;
    mach_port_destroyed_notification_t transfer = {
        .not_header = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0),
                       .msgh_size = offsetof(mach_port_destroyed_notification_t, trailer),
                       .msgh_remote_port = dest, .msgh_id = 402},
        .not_body = {1}, .not_port = {.name = source, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE,
                                      .type = MACH_MSG_PORT_DESCRIPTOR}};
    // ikm_check_descriptors runs before header copyin. A malformed body must
    // leave both the destination send right and the descriptor receiver intact.
    mach_port_destroyed_notification_t malformed = transfer;
    malformed.not_header.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND, 0);
    malformed.not_header.msgh_remote_port = source;
    malformed.not_port.type = 255;
    if (mach_msg(&malformed.not_header, MACH_SEND_MSG, malformed.not_header.msgh_size, 0, 0, 0, 0)
        != MACH_SEND_INVALID_TYPE) return 15;
    malformed = transfer;
    malformed.not_header.msgh_remote_port = source;
    malformed.not_header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0);
    malformed.not_header.msgh_size = sizeof(mach_msg_header_t);
    if (mach_msg(&malformed.not_header, MACH_SEND_MSG, malformed.not_header.msgh_size, 0, 0, 0, 0) ||
        read_port(&malformed.not_header, sizeof(malformed), source)) return 16;
    if (mach_msg(&transfer.not_header, MACH_SEND_MSG, transfer.not_header.msgh_size, 0, 0, 0, 0)) return 12;
    if (!circular) {
        mach_msg_header_t small = {0};
        if (read_port(&small, sizeof(small), dest) != MACH_RCV_TOO_LARGE) return 13;
    }
    if (read_port(&transfer.not_header, sizeof(transfer), backup) ||
        transfer.not_header.msgh_id != MACH_NOTIFY_PORT_DESTROYED ||
        transfer.not_port.disposition != MACH_MSG_TYPE_PORT_RECEIVE || transfer.not_port.name != source ||
        mach_port_mod_refs(task, source, MACH_PORT_RIGHT_RECEIVE, -1)) return 14;
    puts(circular ? "circular send dropped; backup recovered receiver" : "short receive dropped; backup recovered receiver");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "circular")) return drop_transfer(1);
    if (argc == 2 && !strcmp(argv[1], "short")) return drop_transfer(0);
    mach_port_t task = mach_task_self(), source, backup, previous = MACH_PORT_DEAD;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &source) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &backup) ||
        mach_port_insert_right(task, source, source, MACH_MSG_TYPE_MAKE_SEND)) return 1;
    if (mach_port_request_notification(task, source, MACH_NOTIFY_PORT_DESTROYED, 1, backup,
                                       MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) != KERN_INVALID_VALUE) return 2;
    mach_send_once_notification_t unused = {0};
    if (read_port(&unused.not_header, sizeof(unused), backup) ||
        unused.not_header.msgh_id != MACH_NOTIFY_SEND_ONCE) return 3;
    mach_msg_header_t payload = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
        .msgh_size = sizeof(payload), .msgh_id = 401, .msgh_remote_port = source};
    if (mach_msg(&payload, MACH_SEND_MSG, sizeof(payload), 0, 0, 0, 0) ||
        mach_port_request_notification(task, source, MACH_NOTIFY_PORT_DESTROYED, 0, backup,
                                       MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) || previous) return 4;
    if (mach_port_request_notification(task, source, MACH_NOTIFY_PORT_DESTROYED, 0, backup,
                                       MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous) != KERN_FAILURE ||
        read_port(&unused.not_header, sizeof(unused), backup) ||
        unused.not_header.msgh_id != MACH_NOTIFY_SEND_ONCE) return 5;
    if (mach_port_guard(task, source, 12345, 1) || mach_port_destruct(task, source, 0, 12345)) return 6;
    mach_port_destroyed_notification_t msg = {0};
    if (read_port(&msg.not_header, sizeof(msg), backup) || msg.not_header.msgh_id != MACH_NOTIFY_PORT_DESTROYED ||
        msg.not_body.msgh_descriptor_count != 1 || msg.not_port.disposition != MACH_MSG_TYPE_PORT_RECEIVE ||
        msg.not_port.name != source || msg.not_header.msgh_local_port != backup) return 7;
    mach_port_context_t context = 1;
    if (mach_port_get_context(task, source, &context) || context) return 8;
    struct { mach_msg_header_t h; mach_msg_trailer_t trailer; } body = {0};
    if (read_port(&body.h, sizeof(body), source) || body.h.msgh_id != 401 ||
        mach_port_mod_refs(task, source, MACH_PORT_RIGHT_RECEIVE, -1)) return 9;
    puts("port-destroyed id=69 receive restored queued=401 context=0");
    return 0;
}
