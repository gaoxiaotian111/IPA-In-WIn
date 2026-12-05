// xnu-10002.81.5 mach/notify.defs, ipc/ipc_right.c and mach/message.h.
#include <mach/mach.h>
#include <mach/notify.h>
#include <stdio.h>

static mach_port_t task, target, notify, previous;

static int request(unsigned sync, mach_port_t destination) {
    previous = MACH_PORT_DEAD;
    return mach_port_request_notification(task, target, MACH_NOTIFY_SEND_POSSIBLE, sync,
        destination, MACH_MSG_TYPE_MAKE_SEND_ONCE, &previous);
}

static int send_to(mach_port_t name, unsigned disposition, unsigned flags, int id) {
    mach_msg_header_t h = { .msgh_bits = disposition, .msgh_remote_port = name, .msgh_id = id };
    return mach_msg(&h, MACH_SEND_MSG | MACH_SEND_TIMEOUT | flags, sizeof(h), 0, 0, 0, 0);
}

static int receive(mach_port_t port, int id) {
    union { mach_msg_header_t h; unsigned words[24]; } msg = {0};
    int result = mach_msg(&msg.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), port, 0, 0);
    if (!id) return result == MACH_RCV_TIMED_OUT;
    if (result || msg.h.msgh_local_port != port || msg.h.msgh_id != id) return 0;
    return id >= 1000 || (msg.h.msgh_size == 36 && msg.words[8] == target);
}

static int has_type(mach_port_t name, unsigned expected) {
    mach_port_type_t type = 0;
    return !mach_port_type(task, name, &type) && type == expected;
}

int main(void) {
    task = mach_task_self();
    const unsigned rights = MACH_PORT_TYPE_SEND | MACH_PORT_TYPE_RECEIVE;
    const unsigned armed = MACH_PORT_TYPE_DNREQUEST | MACH_PORT_TYPE_SPREQUEST;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &target) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &notify) ||
        mach_port_insert_right(task, target, target, MACH_MSG_TYPE_MAKE_SEND)) return 1;
    if (request(1, notify) || previous || !receive(notify, 66) || !receive(notify, 0)) return 2;
    if (request(0, notify) || previous || request(0, notify) ||
        !has_type(previous, MACH_PORT_TYPE_SEND_ONCE) ||
        send_to(previous, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 1001) || !receive(notify, 1001)) return 3;
    if (request(0, MACH_PORT_NULL) || !has_type(previous, MACH_PORT_TYPE_SEND_ONCE) ||
        send_to(previous, MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, 1002) || !receive(notify, 1002) ||
        !has_type(target, rights) || request(0, MACH_PORT_NULL) || previous) return 4;
    if (request(0, notify) || previous || !has_type(target, rights | armed | MACH_PORT_TYPE_SPREQUEST_DELAYED)) return 5;
    for (unsigned i = 0; i < MACH_PORT_QLIMIT_DEFAULT; ++i)
        if (send_to(target, MACH_MSG_TYPE_COPY_SEND, 0, 1003)) return 6;
    if (send_to(target, MACH_MSG_TYPE_COPY_SEND, MACH_SEND_NOTIFY, 1004) != MACH_SEND_TIMED_OUT ||
        !has_type(target, rights | armed) || !receive(notify, 0) || !receive(target, 1003) ||
        !receive(notify, 66) || !has_type(target, rights) || !receive(notify, 0)) return 7;
    // The timeout pseudo-receive above returned a second send uref.
    if (request(0, notify) || previous || mach_port_destruct(task, target, -1, 0) ||
        !receive(notify, 72) || !has_type(target, MACH_PORT_TYPE_DEAD_NAME) ||
        mach_port_mod_refs(task, target, MACH_PORT_RIGHT_DEAD_NAME, -2)) return 8;
    mach_port_type_t type;
    if (mach_port_type(task, target, &type) != KERN_INVALID_NAME) return 9;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &target) || request(0, notify) ||
        previous || mach_port_mod_refs(task, target, MACH_PORT_RIGHT_RECEIVE, -1) ||
        !receive(notify, 65) || !receive(notify, 0)) return 10;
    puts("send-possible immediate=66 delayed=66 replaced=1001 cancelled=1002 dead=72 refs=2 deleted=65");
    return 0;
}
