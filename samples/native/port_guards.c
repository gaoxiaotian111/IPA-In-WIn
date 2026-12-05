// xnu-10002.81.5 ipc/mach_port.c, ipc/ipc_right.c, mach/port.h.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    const mach_port_context_t key = UINT64_C(0x73746174656b6579);
    mach_port_t task = mach_task_self(), port;
    mach_port_context_t value;
    mach_port_options_t options = {.flags = MPO_CONTEXT_AS_GUARD | MPO_STRICT | MPO_INSERT_SEND_RIGHT};
    if (mach_port_construct(task, &options, key, &port)) return 1;
    if (argc == 2) {
        if (!strcmp(argv[1], "destroy")) mach_port_destruct(task, port, -1, key ^ 1);
        else if (!strcmp(argv[1], "mod-refs")) mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, -1);
        else if (!strcmp(argv[1], "set-context")) mach_port_set_context(task, port, key);
        else if (!strcmp(argv[1], "mismatch")) mach_port_unguard(task, port, key ^ 1);
        else if (!strcmp(argv[1], "unguarded")) {
            if (mach_port_unguard(task, port, key)) return 2;
            mach_port_unguard(task, port, 0);
        }
        return 3;
    }
    if (mach_port_get_context(task, port, &value) || value ||
        mach_port_guard(task, port, 1, 0) != KERN_INVALID_ARGUMENT ||
        mach_port_mod_refs(task, port, MACH_PORT_RIGHT_RECEIVE, 0) ||
        mach_port_unguard(task, port, key)) return 4;
    if (mach_port_set_context(task, port, key) ||
        mach_port_guard(task, port, key, 1) != KERN_INVALID_ARGUMENT ||
        mach_port_set_context(task, port, 0)) return 5;
    // guard_locked tests ip_context, even when ip_guarded is already true.
    if (mach_port_guard(task, port, 0, 1) || mach_port_guard(task, port, key, 0) ||
        mach_port_get_context(task, port, &value) || value != key ||
        mach_port_set_context(task, port, key + 1) ||
        mach_port_destruct(task, port, -1, key + 1)) return 6;
    puts("port guard strict=hidden zero=replaced nonstrict=updated destruct=matched");
    return 0;
}
