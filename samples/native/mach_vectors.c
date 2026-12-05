// xnu-10002.81.5 mach/message.h mach_msg_vector_t; libsyscall/mach/mach_msg.c.
#include <dlfcn.h>
#include <mach/mach.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>

struct vector { void *data, *receive; uint32_t send_size, receive_size; };
struct event { uint64_t ident; int16_t filter; uint16_t flags; int32_t qos; uint64_t udata;
               uint32_t fflags, xflags; int64_t data; uint64_t ext[4]; };
extern int kevent_qos(int, const struct event *, int, struct event *, int, void *, size_t *, unsigned);
static mach_msg_return_t (*msg2)(void *, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, uint64_t);
static const uint64_t vector = 1ull << 32, mq = 4ull << 32;
static mach_port_t port;

static int send_message(struct vector v[2], unsigned count) {
    return msg2(v, vector | mq | MACH_SEND_MSG, ((uint64_t)count << 32) | MACH_MSG_TYPE_MAKE_SEND,
                port, 501ull << 32, 0, 0, 0);
}

static int receive(struct vector v[2], unsigned count, unsigned flags) {
    return msg2(v, vector | MACH_RCV_MSG | MACH_RCV_TIMEOUT | flags, 0, 0, 0, (uint64_t)port << 32, count, 0);
}

int main(int argc, char **argv) {
    msg2 = dlsym(RTLD_DEFAULT, "mach_msg2_internal");
    if (!msg2 || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port)) return 1;
    struct { mach_msg_header_t h; uint32_t data; } msg = {.data = 1234};
    uint32_t payload[] = {0xaaaaaaaa, 0xbbbbbbbb, 0x12345678};
    uint32_t copied[4] = {0, 0, 0, 0xcafecafe};
    union { uint32_t words[32]; mach_msg_header_t header; } out = {0};
    struct vector v[2] = {{&msg, &out, sizeof(msg), sizeof(out)},
                          {payload, copied, sizeof(payload), sizeof(copied)}};
    if (argc == 2 && !strcmp(argv[1], "wrong-destination")) {
        // ipc_kmsg_option_check: a queue-call vector cannot target a kobject.
        return msg2(v, vector | mq | MACH_SEND_MSG, (1ull << 32) | MACH_MSG_TYPE_COPY_SEND,
                    mach_task_self(), 501ull << 32, 0, 0, 0) ? 14 : 15;
    }
    if (send_message(v, 0) != MACH_SEND_MSG_TOO_SMALL || send_message(v, 3) != MACH_SEND_INVALID_DATA ||
        receive(v, 0, 0) != 0x10004013 || receive(v, 3, 0) != 0x10004013) return 2;
    v[1].send_size = 4;
    if (send_message(v, 2) != 0x10000018) return 3;
    v[1].send_size = 1025;
    if (send_message(v, 2) != 0x10000019) return 4;
    v[1].send_size = sizeof(payload);
    if (send_message(v, 2)) return 5;
    v[1].receive_size = 8;
    if (receive(v, 2, MACH_RCV_LARGE | MACH_RCV_LARGE_IDENTITY) != MACH_RCV_TOO_LARGE ||
        out.header.msgh_size != sizeof(msg) || out.header.msgh_local_port != port || copied[0] != sizeof(payload)) return 6;
    v[1].receive_size = sizeof(copied);
    if (receive(v, 2, 0) || out.header.msgh_id != 501 || out.words[6] != msg.data ||
        copied[0] != sizeof(payload) || copied[1] || copied[2] != payload[2] || copied[3] != 0xcafecafe) return 7;
    // Omitted send aux with a receive aux buffer produces an empty header.
    if (send_message(v, 1) || receive(v, 2, 0) || copied[0] || copied[1] || copied[2] != payload[2]) return 8;
    // Combined trap: receive validation happens after the message was queued.
    v[1].receive_size = 7;
    if (msg2(v, vector | mq | MACH_SEND_MSG | MACH_RCV_MSG | MACH_RCV_TIMEOUT,
             (2ull << 32) | MACH_MSG_TYPE_MAKE_SEND, port, 501ull << 32, (uint64_t)port << 32, 2, 0) != 0x10004013) return 9;
    if (mach_msg(&out.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(out), port, 0, 0) ||
        out.header.msgh_id != 501 || out.words[6] != msg.data) return 10;
    // No LARGE: a short auxiliary buffer consumes the oversized message.
    v[1].receive_size = 8;
    if (send_message(v, 2) || receive(v, 2, 0) != MACH_RCV_TOO_LARGE ||
        out.header.msgh_size != sizeof(mach_msg_header_t) || copied[0] != 8 || copied[1] ||
        receive(v, 2, 0) != MACH_RCV_TIMED_OUT) return 11;
    int fd = kqueue();
    struct event e = {.ident=port, .filter=EVFILT_MACHPORT, .flags=EV_ADD,
        .fflags=MACH_RCV_MSG | MACH_RCV_LARGE, .ext={(uintptr_t)&out, sizeof(out)}}, delivered;
    if (fd < 0 || kevent_qos(fd, &e, 1, NULL, 0, NULL, NULL, 0) || send_message(v, 2) ||
        kevent_qos(fd, NULL, 0, &delivered, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE) != 1) return 12;
    size_t proper = sizeof(msg) + sizeof(mach_msg_trailer_t);
    if (delivered.fflags || delivered.ext[1] != proper || delivered.ext[3] != sizeof(payload) ||
        out.words[proper/4] != sizeof(payload) || out.words[proper/4+1] || out.words[proper/4+2] != payload[2]) return 13;
    puts("vector body=1234 aux=12345678 retry=12 EOF=0 kevent=36+12");
    return close(fd) != 0;
}
