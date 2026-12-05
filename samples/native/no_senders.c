// xnu-10002.81.5 mach/notify.h and ipc/ipc_port.c ipc_port_nsrequest.
#include <mach/mach.h>
#include <mach/notify.h>
#include <stdio.h>

static mach_port_t task, target, notify;

static int request(unsigned sync, mach_port_t destination, mach_port_t *previous) {
    return mach_port_request_notification(task, target, MACH_NOTIFY_NO_SENDERS, sync,
                                          destination, MACH_MSG_TYPE_MAKE_SEND_ONCE, previous);
}

static int receive(mach_port_t port, int id, unsigned count) {
    union { mach_msg_header_t h; mach_no_senders_notification_t note; uint32_t words[32]; } msg = {0};
    mach_msg_return_t kr = mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), port, 0, 0);
    if (!id) return kr == MACH_RCV_TIMED_OUT;
    if (kr || msg.h.msgh_id != id || msg.h.msgh_local_port != port) return 0;
    return id != MACH_NOTIFY_NO_SENDERS || (msg.h.msgh_size == 36 && msg.note.not_count == count);
}

int main(void) {
    task = mach_task_self();
    mach_port_t previous = MACH_PORT_DEAD, channel;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &target) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &notify) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &channel)) return 1;
    if (request(0, notify, &previous) || previous || !receive(notify, 70, 0)) return 2;
    if (request(9, notify, &previous) || previous || !receive(notify, 0, 0) ||
        request(9, notify, &previous) || !MACH_PORT_VALID(previous) ||
        mach_port_deallocate(task, previous) || !receive(notify, 71, 0)) return 3;
    // The final named uref moves into a queued message's destination. Its
    // release on dequeue must emit even though the original sync was nine.
    if (mach_port_insert_right(task, target, target, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_port_insert_right(task, target, target, MACH_MSG_TYPE_COPY_SEND) ||
        mach_port_deallocate(task, target) || !receive(notify, 0, 0)) return 4;
    mach_msg_header_t ping = {.msgh_bits = MACH_MSG_TYPE_MOVE_SEND, .msgh_remote_port = target, .msgh_id = 803};
    if (mach_msg(&ping, MACH_SEND_MSG, sizeof(ping), 0, 0, 0, 0) || !receive(notify, 0, 0) ||
        !receive(target, 803, 0) || !receive(notify, 70, 1) || !receive(notify, 0, 0)) return 5;

    struct transfer { mach_msg_header_t h; mach_msg_body_t body; mach_msg_port_descriptor_t port; };
    struct transfer tx = {.h = {.msgh_bits = MACH_MSGH_BITS_COMPLEX | MACH_MSG_TYPE_MAKE_SEND,
        .msgh_remote_port = channel, .msgh_id = 804}, .body.msgh_descriptor_count = 1,
        .port = {.name = target, .disposition = MACH_MSG_TYPE_MAKE_SEND, .type = MACH_MSG_PORT_DESCRIPTOR}};
    if (mach_msg(&tx.h, MACH_SEND_MSG, sizeof(tx), 0, 0, 0, 0) ||
        request(0, notify, &previous) || previous || !receive(notify, 0, 0)) return 6;
    struct { struct transfer payload; mach_msg_max_trailer_t trailer; } rx = {0};
    if (mach_msg(&rx.payload.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(rx), channel, 0, 0) ||
        rx.payload.h.msgh_id != 804 || rx.payload.port.name != target || !receive(notify, 0, 0) ||
        mach_port_deallocate(task, rx.payload.port.name) || !receive(notify, 70, 2)) return 7;
    if (request(5, notify, &previous) || previous || request(0, MACH_PORT_NULL, &previous) ||
        !MACH_PORT_VALID(previous) || mach_port_deallocate(task, previous) || !receive(notify, 71, 0)) return 8;
    if (request(5, notify, &previous) || previous || mach_port_destruct(task, target, 0, 0) ||
        !receive(notify, 71, 0) || !receive(notify, 0, 0)) return 9;
    puts("no senders counts=0,1,2 destination and descriptor retained; replace,cancel,destroy=71");
    return 0;
}
