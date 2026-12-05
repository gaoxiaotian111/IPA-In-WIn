// mach_port_extract_right: every kind of send right comes back to the caller.
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)

static mach_port_urefs_t refs(mach_port_t port, mach_port_right_t right) {
    mach_port_urefs_t count = 0;
    return mach_port_get_refs(mach_task_self(), port, right, &count) ? 1000 : count;
}

static int deliver(mach_port_t to, mach_msg_type_name_t disposition, mach_port_t from, int id) {
    struct { mach_msg_header_t head; mach_msg_trailer_t trailer; } message = {0};
    message.head.msgh_bits = MACH_MSGH_BITS(disposition, 0);
    message.head.msgh_size = sizeof message.head;
    message.head.msgh_remote_port = to;
    message.head.msgh_id = id;
    CHECK(!mach_msg(&message.head, MACH_SEND_MSG, sizeof message.head, 0, 0, 1000, 0));
    memset(&message, 0, sizeof message);
    CHECK(!mach_msg(&message.head, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof message, from, 1000, 0) && message.head.msgh_id == id);
    return 0;
}

int main(void) {
    const mach_port_t task = mach_task_self();
    mach_port_t port, right = 0, again = 0;
    mach_msg_type_name_t type = 0;
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(mach_port_extract_right(task, port, MACH_MSG_TYPE_COPY_SEND, &right, &type) == KERN_INVALID_RIGHT);
    CHECK(mach_port_extract_right(task, port, 3, &right, &type) == KERN_INVALID_VALUE);
    CHECK(mach_port_extract_right(task, MACH_PORT_NULL, MACH_MSG_TYPE_MAKE_SEND, &right, &type) == KERN_INVALID_RIGHT);
    CHECK(mach_port_extract_right(task, 0xabcdef03, MACH_MSG_TYPE_MAKE_SEND, &right, &type) == KERN_INVALID_NAME);

    CHECK(!mach_port_extract_right(task, port, MACH_MSG_TYPE_MAKE_SEND_ONCE, &right, &type));
    CHECK(right && right != port && type == MACH_MSG_TYPE_PORT_SEND_ONCE && refs(right, MACH_PORT_RIGHT_SEND_ONCE) == 1);
    CHECK(!mach_port_extract_right(task, right, MACH_MSG_TYPE_MOVE_SEND_ONCE, &again, &type) && again && type == MACH_MSG_TYPE_PORT_SEND_ONCE);
    if (deliver(again, MACH_MSG_TYPE_MOVE_SEND_ONCE, port, 77)) return 1;
    mach_port_type_t kind;
    CHECK(mach_port_type(task, again, &kind) == KERN_INVALID_NAME);

    CHECK(!mach_port_extract_right(task, port, MACH_MSG_TYPE_MAKE_SEND, &right, &type) && right == port && type == MACH_MSG_TYPE_PORT_SEND);
    CHECK(refs(port, MACH_PORT_RIGHT_SEND) == 1);
    CHECK(!mach_port_extract_right(task, port, MACH_MSG_TYPE_COPY_SEND, &right, &type) && right == port && refs(port, MACH_PORT_RIGHT_SEND) == 2);
    CHECK(!mach_port_extract_right(task, port, MACH_MSG_TYPE_MOVE_SEND, &right, &type) && right == port && refs(port, MACH_PORT_RIGHT_SEND) == 2);
    if (deliver(port, MACH_MSG_TYPE_COPY_SEND, port, 78)) return 1;
    CHECK(!mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1));
    puts("extract right OK");
    return 0;
}
