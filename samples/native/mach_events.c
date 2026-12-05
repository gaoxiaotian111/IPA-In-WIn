// xnu-10002.81.5 bsd/sys/event_private.h, osfmk/ipc/ipc_pset.c.
#include <errno.h>
#include <dlfcn.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>

struct event { uint64_t ident; int16_t filter; uint16_t flags; int32_t qos; uint64_t udata;
               uint32_t fflags, xflags; int64_t data; uint64_t ext[4]; };
extern int kevent_qos(int, const struct event*, int, struct event*, int, void*, size_t*, unsigned);
struct message { mach_msg_header_t h; uint32_t payload; };

// libpthread-519 private/pthread/workqueue_private.h: libpthread hands
// these callbacks the xnu workqueue's stack buffers and event count.
typedef int (*setup_fn)(void (*)(unsigned long), void (*)(void**,int*), int, int);
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static unsigned callbacks, errors;
static mach_port_t source;
static void unexpected(unsigned long priority) { __builtin_trap(); }
static void consume(void **list, int *count) {
    pthread_mutex_lock(&gate);
    struct event *e = *list;
    if (*count != 1 || !e || pthread_main_np() || e->ident != source || e->udata != 45) ++errors;
    else if (callbacks == 0) {
        if (e->fflags || !e->ext[0] || e->ext[1] != sizeof(struct message)+sizeof(mach_msg_seqno_trailer_t)) ++errors;
        else {
            struct message *m = (void*)(uintptr_t)e->ext[0];
            mach_msg_seqno_trailer_t *tr = (void*)(m+1);
            if (m->h.msgh_id != 87 || m->payload != 314159 || tr->msgh_seqno != 0) ++errors;
        }
    } else if (e->flags != (0x180 | 0x200 | EV_ONESHOT) || e->data || e->fflags) ++errors;
    *count = 0;
    ++callbacks;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&gate);
}

static int workq_receive(mach_port_t task, struct message *msg) {
    setup_fn setup = (setup_fn)dlsym(RTLD_DEFAULT, "_pthread_workqueue_init_with_kevent");
    if (!setup || setup(unexpected,consume,0,0) || mach_port_allocate(task,MACH_PORT_RIGHT_RECEIVE,&source)) return 1;
    const unsigned workq = 0x20;
    struct event e = {.ident=source, .filter=EVFILT_MACHPORT, .flags=0x385, .udata=45, .qos=0x8ff,
        .fflags=MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_SEQNO)};
    if (kevent_qos(-1,&e,1,NULL,0,NULL,NULL,workq)) return 2;
    msg->h.msgh_remote_port = source;
    if (mach_msg(&msg->h,MACH_SEND_MSG,sizeof(*msg),0,0,0,0)) return 3;
    pthread_mutex_lock(&gate);
    while (!callbacks) pthread_cond_wait(&changed,&gate);
    pthread_mutex_unlock(&gate);
    // EV_DISPATCH2 disables after delivery. Re-enable before destroying the
    // receive right, then wait for the terminal EV_VANISHED event.
    e.flags = EV_ENABLE | 0x100;
    if (kevent_qos(-1,&e,1,NULL,0,NULL,NULL,workq) ||
        mach_port_mod_refs(task,source,MACH_PORT_RIGHT_RECEIVE,-1)) return 4;
    pthread_mutex_lock(&gate);
    while (callbacks < 2) pthread_cond_wait(&changed,&gate);
    pthread_mutex_unlock(&gate);
    return errors != 0;
}

static int strict_receive(int with_voucher) {
    mach_port_t task = mach_task_self(), dest, reply, voucher = MACH_PORT_NULL;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &dest) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &reply)) return 1;
    if (with_voucher) {
        // xnu-10002.81.5 bank/bank_types.h BANK_CREATE, mach_voucher_types.h.
        const uint32_t recipe[] = {MACH_VOUCHER_ATTR_KEY_BANK, 610, 0, 0};
        if (host_create_mach_voucher(mach_host_self(), (uint8_t*)recipe, sizeof(recipe), &voucher) ||
            !MACH_PORT_VALID(voucher)) return 2;
    }
    int fd = kqueue();
    struct event e = {.ident=dest, .filter=EVFILT_MACHPORT, .flags=0x385, .udata=45,
        .fflags=MACH_MSG_STRICT_REPLY | MACH_RCV_VOUCHER | MACH_RCV_MSG | MACH_RCV_LARGE |
            MACH_RCV_LARGE_IDENTITY | MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AV)};
    uint32_t buffer[64] = {0};
    e.ext[0] = (uintptr_t)buffer;
    e.ext[1] = sizeof(buffer);
    if (fd < 0 || kevent_qos(fd, &e, 1, NULL, 0, NULL, NULL, 0)) return 3;
    mach_msg_header_t m = {.msgh_bits=MACH_MSGH_BITS_SET(MACH_MSG_TYPE_MAKE_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE,
            MACH_MSG_TYPE_COPY_SEND, 0), .msgh_remote_port=dest, .msgh_local_port=reply,
        .msgh_voucher_port=voucher, .msgh_size=sizeof(m), .msgh_id=49};
    if (mach_msg(&m, MACH_SEND_MSG | MACH_MSG_STRICT_REPLY, sizeof(m), 0, 0, 0, 0)) return 4;
    struct event out;
    if (kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE) != 1 || out.fflags ||
        out.ext[0] != (uintptr_t)buffer || out.ext[1] != sizeof(m) + 64 || out.ext[3]) return 5;
    memcpy(&m, buffer, sizeof(m));
    if (m.msgh_id != 49 || m.msgh_local_port != dest || !MACH_PORT_VALID(m.msgh_remote_port) ||
        MACH_MSGH_BITS_REMOTE(m.msgh_bits) != MACH_MSG_TYPE_MOVE_SEND_ONCE ||
        MACH_MSGH_BITS_VOUCHER(m.msgh_bits) != MACH_MSG_TYPE_MOVE_SEND || m.msgh_voucher_port != voucher) return 6;
    if (with_voucher && mach_port_deallocate(task, m.msgh_voucher_port)) return 9;
    m.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0);
    m.msgh_local_port = 0;
    m.msgh_id = 50;
    if (mach_msg(&m, MACH_SEND_MSG, sizeof(m), 0, 0, 0, 0) ||
        mach_msg((mach_msg_header_t*)buffer, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(buffer), reply, 0, 0)) return 7;
    memcpy(&m, buffer, sizeof(m));
    if (m.msgh_id != 50 || m.msgh_local_port != reply) return 8;
    if (with_voucher) {
        // Our one original uref survives COPY_SEND and the separate received
        // reference. MOVE_SEND consumes it even when the receiver opts out.
        m = (mach_msg_header_t){.msgh_bits=MACH_MSGH_BITS_SET(MACH_MSG_TYPE_MAKE_SEND,0,MACH_MSG_TYPE_MOVE_SEND,0),
            .msgh_remote_port=dest, .msgh_voucher_port=voucher, .msgh_size=sizeof(m), .msgh_id=51};
        if (mach_msg(&m, MACH_SEND_MSG, sizeof(m), 0, 0, 0, 0) ||
            mach_msg((mach_msg_header_t*)buffer, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(buffer), dest, 0, 0)) return 10;
        memcpy(&m, buffer, sizeof(m));
        if (m.msgh_id != 51 || m.msgh_voucher_port || MACH_MSGH_BITS_VOUCHER(m.msgh_bits) ||
            mach_port_deallocate(task, voucher) != KERN_INVALID_NAME) return 11;
    }
    printf("strict receive request=49 reply=50 voucher=%s\n", with_voucher ? "bank" : "null");
    return 0;
}

// A busy refresh port and an input port share a run-loop port set. Check
// prepost order and independent rotations when ports belong to two sets.
static int verify_set_rotation(void) {
    mach_port_t task = mach_task_self(), ports[2], sets[2];
    for (unsigned i=0; i<2; ++i)
        if (mach_port_allocate(task,MACH_PORT_RIGHT_RECEIVE,&ports[i]) ||
            mach_port_allocate(task,MACH_PORT_RIGHT_PORT_SET,&sets[i])) return 1;
    for (unsigned i=0; i<2; ++i)
        for (unsigned j=0; j<2; ++j)
            if (mach_port_insert_member(task,ports[i],sets[j])) return 2;
    const unsigned sent[] = {1,1,1,0,0,0};
    for (unsigned i=0; i<6; ++i) {
        mach_msg_header_t msg = {.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND,0),
            .msgh_size=sizeof(msg), .msgh_remote_port=ports[sent[i]], .msgh_id=(int)i};
        if (mach_msg(&msg,MACH_SEND_MSG,sizeof(msg),0,0,0,0)) return 3;
    }
    const unsigned from[] = {0,1,0,1,0,1};
    const unsigned ids[] = {0,1,3,4,2,5};
    for (unsigned i=0; i<6; ++i) {
        struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } rx = {};
        if (mach_msg(&rx.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof(rx),sets[from[i]],0,0) ||
            rx.h.msgh_id != ids[i] || rx.h.msgh_local_port != ports[sent[ids[i]]]) {
            printf("port set selection %u got %d expected %u\n",i,rx.h.msgh_id,ids[i]); return 4;
        }
    }
    const unsigned pending[] = {1,1,0};
    for (unsigned i=0; i<3; ++i) {
        mach_msg_header_t msg = {.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND,0),
            .msgh_size=sizeof(msg), .msgh_remote_port=ports[pending[i]], .msgh_id=90+(int)i};
        if (mach_msg(&msg,MACH_SEND_MSG,sizeof(msg),0,0,0,0)) return 5;
    }
    if (mach_port_extract_member(task,ports[1],sets[0]) ||
        mach_port_insert_member(task,ports[1],sets[0]) ||
        mach_port_move_member(task,ports[0],sets[0])) return 6;
    const mach_port_t receive_from[] = {ports[1],sets[0],sets[1]};
    const int expected[] = {90,92,91};
    struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } rx = {};
    for (unsigned i=0; i<3; ++i)
        if (mach_msg(&rx.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof(rx),receive_from[i],0,0) ||
            rx.h.msgh_id != expected[i]) return 7;
    if (mach_msg(&rx.h,MACH_RCV_MSG|MACH_RCV_TIMEOUT,0,sizeof(rx),sets[0],0,0) != MACH_RCV_TIMED_OUT) return 8;
    puts("Mach port sets delivered both sources in independent ready order, including membership changes");
    return 0;
}

static int verify_port_peek(void) {
    mach_port_t task = mach_task_self(), port;
    if (mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port)) return 1;
    mach_msg_audit_trailer_t trailer = {0};
    mach_msg_type_number_t capacity = sizeof trailer;
    mach_port_seqno_t seq = 0;
    mach_msg_size_t size = 0;
    mach_msg_id_t id = 0;
    const unsigned options = MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);
    if (mach_port_peek(task, port, options, &seq, &size, &id, (char *)&trailer, &capacity) != KERN_FAILURE) return 2;
    mach_msg_header_t h = {.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND,0), .msgh_remote_port=port};
    for (int i = 0; i < 2; ++i) {
        h.msgh_id = 39+i;
        if (mach_msg(&h, MACH_SEND_MSG, sizeof h, 0, 0, 0, 0)) return 3;
    }
    seq = 1;
    capacity = sizeof trailer;
    if (mach_port_peek(task, port, options, &seq, &size, &id, (char *)&trailer, &capacity) ||
        seq != 1 || id != 40 || size != sizeof h + 8 || capacity != sizeof trailer ||
        trailer.msgh_seqno != 1 || trailer.msgh_trailer_size != 8 || trailer.msgh_audit.val[5] != getpid()) return 4;
    struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } rx;
    for (int i = 0; i < 2; ++i) {
        seq = 0;
        capacity = sizeof trailer;
        if (mach_port_peek(task, port, 0, &seq, &size, &id, (char *)&trailer, &capacity) ||
            seq != (unsigned)i || id != 39+i || capacity != 8) return 5;
        if (mach_msg(&rx.h, MACH_RCV_MSG|MACH_RCV_TIMEOUT, 0, sizeof rx, port, 0, 0) || rx.h.msgh_id != id) return 6;
    }
    puts("port peek verified empty queue, sequence, kernel header size, sender audit and FIFO receive");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "port-peek")) return verify_port_peek();
    if (argc == 2 && !strcmp(argv[1], "port-set-order")) return verify_set_rotation();
    if (argc == 2) return strict_receive(!strcmp(argv[1], "bank-voucher"));
    mach_port_name_t port, set, task = mach_task_self();
    int fd = kqueue();
    if (fd < 0 || mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &port) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_PORT_SET, &set) ||
        mach_port_insert_member(task, port, set)) return 1;
    struct event ev = {.ident=set, .filter=EVFILT_MACHPORT, .flags=EV_ADD, .udata=29}, out;
    if (kevent_qos(fd,&ev,1,NULL,0,NULL,NULL,0) ||
        kevent_qos(fd,NULL,0,&out,1,NULL,NULL,KEVENT_FLAG_IMMEDIATE)) return 2;
    struct message msg = {.h={.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND,0),
        .msgh_size=sizeof(msg), .msgh_remote_port=port, .msgh_id=87}, .payload=314159};
    if (mach_msg(&msg.h,MACH_SEND_MSG,sizeof(msg),0,0,0,0)) return 3;
    if (kevent_qos(fd,NULL,0,&out,1,NULL,NULL,KEVENT_FLAG_IMMEDIATE) != 1 ||
        out.data != port || out.ident != set || out.fflags || out.udata != 29) return 4;
    ev.flags = EV_DELETE;
    if (kevent_qos(fd,&ev,1,NULL,0,NULL,NULL,0)) return 5;
    ev.flags = EV_ADD;
    ev.fflags = MACH_RCV_MSG | MACH_RCV_LARGE | MACH_RCV_LARGE_IDENTITY |
                MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_SEQNO);
    uint32_t short_buf[4] = {0};
    ev.ext[0] = (uintptr_t)short_buf;
    ev.ext[1] = sizeof(short_buf);
    if (kevent_qos(fd,&ev,1,&out,1,NULL,NULL,KEVENT_FLAG_IMMEDIATE) != 1 ||
        out.fflags != MACH_RCV_TOO_LARGE || out.data != port || out.ext[1] != sizeof(msg) ||
        short_buf[1] != sizeof(msg) || short_buf[3] != port) return 6;
    uint32_t buffer[64];
    size_t remain = sizeof(buffer);
    ev.flags = EV_ENABLE;
    ev.ext[0] = ev.ext[1] = 0;
    if (kevent_qos(fd,&ev,1,&out,1,buffer,&remain,KEVENT_FLAG_IMMEDIATE) != 1 ||
        out.fflags || out.ext[0] != (uintptr_t)buffer || out.ext[1] != sizeof(msg)+sizeof(mach_msg_seqno_trailer_t) ||
        remain != sizeof(buffer)-out.ext[1]) return 7;
    struct message *rx = (void*)buffer;
    mach_msg_seqno_trailer_t *tr = (void*)(rx+1);
    if (rx->h.msgh_id != 87 || rx->h.msgh_local_port != port || rx->payload != 314159 ||
        tr->msgh_trailer_size != sizeof(*tr) || tr->msgh_seqno != 0 ||
        kevent_qos(fd,NULL,0,&out,1,NULL,NULL,KEVENT_FLAG_IMMEDIATE)) return 8;
    if (mach_port_mod_refs(task,set,MACH_PORT_RIGHT_PORT_SET,-1) ||
        kevent_qos(fd,NULL,0,&out,1,NULL,NULL,KEVENT_FLAG_IMMEDIATE) != 1 ||
        !(out.flags & EV_EOF) || !(out.flags & EV_ONESHOT) ||
        kevent_qos(fd,NULL,0,&out,1,NULL,NULL,KEVENT_FLAG_IMMEDIATE)) return 9;
    if (close(fd) || mach_port_mod_refs(task,port,MACH_PORT_RIGHT_RECEIVE,-1)) return 10;
    if (workq_receive(task,&msg)) return 11;
    puts("machport peek=87 retry=314159 seqno=0 eof=1");
    return 0;
}
