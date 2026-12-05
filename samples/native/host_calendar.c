#include <mach/mach.h>
#include <mach/host_notify.h>
#include <mach/notify.h>
#include <stdio.h>
#include <unistd.h>

static int receive_id(mach_port_t port, mach_msg_id_t id, mach_msg_timeout_t timeout) {
    struct { mach_msg_header_t header; mach_msg_max_trailer_t trailer; } reply = {0};
    kern_return_t result = mach_msg(&reply.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                                    sizeof(reply), port, timeout, MACH_PORT_NULL);
    if (id == 0) return result == MACH_RCV_TIMED_OUT;
    return result == KERN_SUCCESS && reply.header.msgh_size == sizeof(mach_msg_header_t) &&
           reply.header.msgh_id == id && reply.header.msgh_local_port == port;
}

int main(void) {
    mach_port_t task = mach_task_self(), host = mach_host_self();
    mach_port_t change, set, discarded;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &change) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &set) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &discarded)) return 1;
    if (host_request_notification(host, HOST_NOTIFY_CALENDAR_CHANGE, MACH_PORT_NULL) != KERN_INVALID_CAPABILITY ||
        host_request_notification(host, 2, change) != KERN_INVALID_ARGUMENT ||
        !receive_id(change, MACH_NOTIFY_SEND_ONCE, 1000)) return 2;
    for (int i = 0; i < 2; ++i)
        if (host_request_notification(host, HOST_NOTIFY_CALENDAR_CHANGE, change)) return 3;
    if (host_request_notification(host, HOST_NOTIFY_CALENDAR_SET, set) ||
        host_request_notification(host, HOST_NOTIFY_CALENDAR_CHANGE, discarded) ||
        mach_port_mod_refs(task, discarded, MACH_PORT_RIGHT_RECEIVE, -1)) return 4;
    if (!receive_id(change, 0, 0) || !receive_id(set, 0, 0)) return 5;
    // The driver posts only to this runner's invisible clock listener.
    const char resume[] = "calendar ready for resume\n";
    write(STDOUT_FILENO, resume, sizeof(resume)-1);
    if (!receive_id(change, HOST_CALENDAR_CHANGED_REPLYID, 10000) ||
        !receive_id(change, HOST_CALENDAR_CHANGED_REPLYID, 10000) ||
        !receive_id(change, 0, 0) || !receive_id(set, 0, 0)) return 6;
    if (host_request_notification(host, HOST_NOTIFY_CALENDAR_CHANGE, change)) return 7;
    const char setting[] = "calendar ready for time change\n";
    write(STDOUT_FILENO, setting, sizeof(setting)-1);
    if (!receive_id(change, HOST_CALENDAR_CHANGED_REPLYID, 10000) ||
        !receive_id(set, HOST_CALENDAR_SET_REPLYID, 10000) ||
        !receive_id(set, 0, 0) || !receive_id(change, 0, 0)) return 8;
    puts("host calendar duplicate registrations, cancellation, resume and time set verified");
    return 0;
}
