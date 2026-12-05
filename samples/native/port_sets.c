#include <mach/mach.h>
#include <stdio.h>

#define CHECK(expr) do { if (!(expr)) { printf("line %d\n", __LINE__); return 1; } } while (0)

static int send_id(mach_port_t port, int id) {
    mach_msg_header_t header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
        .msgh_size = sizeof(header), .msgh_remote_port = port, .msgh_id = id};
    return mach_msg(&header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(header), 0, 0, 0, 0);
}

static int receive_id(mach_port_t set, int expected) {
    struct { mach_msg_header_t header; mach_msg_max_trailer_t trailer; } msg = {0};
    int kr = mach_msg(&msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg), set, 0, 0);
    return expected ? kr == KERN_SUCCESS && msg.header.msgh_id == expected : kr == MACH_RCV_TIMED_OUT;
}

int main(void) {
    mach_port_t task = mach_task_self(), port, a, b;
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(!mach_port_insert_right(task, port, port, MACH_MSG_TYPE_MAKE_SEND));
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_PORT_SET, &a));
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_PORT_SET, &b));
    mach_port_name_array_t names;
    mach_port_type_array_t types;
    mach_msg_type_number_t n, t;
    CHECK(!mach_port_names(task,&names,&n,&types,&t) && n == t);
    unsigned found = 0;
    for (unsigned i=0; i<n; ++i) {
        if (names[i] != port && names[i] != a && names[i] != b) continue;
        mach_port_type_t type = 0;
        CHECK(!mach_port_type(task,names[i],&type) && type == types[i]);
        if (names[i] == port) CHECK(type == (MACH_PORT_TYPE_RECEIVE | MACH_PORT_TYPE_SEND));
        else CHECK(type == MACH_PORT_TYPE_PORT_SET);
        ++found;
    }
    CHECK(found == 3);
    CHECK(!vm_deallocate(task,(vm_address_t)names,n*sizeof(*names)));
    CHECK(!vm_deallocate(task,(vm_address_t)types,t*sizeof(*types)));
    puts("port name and type arrays matched three live rights");
    CHECK(!mach_port_insert_member(task, port, a) && !mach_port_insert_member(task, port, b));
    CHECK(mach_port_insert_member(task, port, a) == KERN_ALREADY_IN_SET);
    CHECK(!send_id(port, 71) && receive_id(a, 71) && receive_id(b, 0));
    CHECK(!send_id(port, 72) && receive_id(b, 72) && receive_id(a, 0));
    CHECK(!mach_port_extract_member(task, port, b));
    CHECK(mach_port_extract_member(task, port, b) == KERN_NOT_IN_SET);
    CHECK(!send_id(port, 73) && receive_id(b, 0) && receive_id(a, 73));
    CHECK(!mach_port_insert_member(task, port, b) && !mach_port_move_member(task, port, b));
    CHECK(!send_id(port, 74) && receive_id(a, 0) && receive_id(b, 74));
    CHECK(!mach_port_insert_member(task, port, a) && !mach_port_deallocate(task, b));
    CHECK(!send_id(port, 75) && receive_id(a, 75));
    CHECK(!mach_port_move_member(task, port, MACH_PORT_NULL));
    CHECK(mach_port_move_member(task, port, MACH_PORT_NULL) == KERN_NOT_IN_SET);
    CHECK(!mach_port_insert_member(task, port, a));
    CHECK(!mach_port_mod_refs(task, a, MACH_PORT_RIGHT_PORT_SET, -1));
    CHECK(!send_id(port, 76) && receive_id(port, 76));
    CHECK(!mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1));
    CHECK(!mach_port_deallocate(task, port));
    puts("two sets share one queue; extract, move and destruction verified");
    return 0;
}
