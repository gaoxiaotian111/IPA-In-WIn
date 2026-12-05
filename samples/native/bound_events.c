// libpthread-519 workqueue_private.h and xnu-10002.81.5 bsd/sys/event_private.h.
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>

struct event {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
};
extern int kevent_id(uint64_t, const struct event*, int, struct event*, int, void*, size_t*, unsigned);
typedef int (*setup_fn)(void (*)(unsigned long), void (*)(void**, int*),
                        void (*)(uint64_t*, void**, int*), int, int);
static pthread_cond_t done = PTHREAD_COND_INITIALIZER;
// xnu-10002.81.5 event_private.h and kern_event.c filt_wlattach/touch/drop.
static int sync_change(unsigned command, unsigned flags, unsigned calls, unsigned outputs) {
    struct event e = {.ident=0x33, .filter=-17, .flags=flags, .qos=0x20ff, .fflags=command};
    struct event out = {0};
    int n = kevent_id(0x77, &e, 1, &out, outputs, NULL, NULL, calls | 0x400);
    if (n < 0) return errno;
    if (!n) return 0;
    return n == 1 && out.flags & EV_ERROR ? (int)out.data : -99;
}
static void *sync_waiter(void *unused) {
    return (void *)(intptr_t)sync_change(4, EV_ADD | EV_DISABLE | EV_RECEIPT, 2, 1);
}
static int test_sync(void) {
    const unsigned add_disabled = EV_ADD | EV_DISABLE;
    if (sync_change(8, add_disabled, 0, 0) || sync_change(4, add_disabled, 2, 1) ||
        sync_change(8, EV_DELETE, 0, 0)) return 31;
    for (int pass = 0; pass < 2; ++pass) {
        pthread_t t;
        if (pthread_create(&t, NULL, sync_waiter, NULL)) return 32;
        // A lookup with MUST_EXIST cannot create a note. Once this returns
        // success, the waiter published the loop under the kernel's IPC lock.
        int rc;
        do {
            rc = kevent_id(0x77, NULL, 0, NULL, 0, NULL, NULL, 0x20400);
            if (rc < 0 && errno != ENOENT) return 33;
            if (rc < 0) usleep(1000);
        } while (rc < 0);
        if (sync_change(4, add_disabled, 2, 1) != EXDEV ||
            sync_change(8, pass ? EV_DELETE : add_disabled, 0, 0)) return 34;
        void *value;
        if (pthread_join(t, &value) || value) return 35;
        if (!pass && sync_change(8, EV_DELETE, 0, 0)) return 36;
    }
    puts("workloop sync early=1 blocked=2 duplicate=EXDEV wake=1 delete=1");
    return 0;
}
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static int completed, errors;
static pthread_t bound;
static void unexpected_worker(unsigned long priority) { __builtin_trap(); }
static void unexpected_event(void **events, int *n) { __builtin_trap(); }
static void process_events(uint64_t *id, void **events, int *n) {
    struct event *ev = *events;
    pthread_mutex_lock(&mutex);
    if (!id || *id != 71 || !ev || *n != 1 || pthread_main_np() ||
        ev->ident != 42 || ev->filter != EVFILT_USER || ev->udata != 19) ++errors;
    if (!completed) bound = pthread_self();
    if (!pthread_equal(bound, pthread_self())) ++errors;
    // pthread_workqueue.c::bsdthread_set_self rejects manual WQ unbind
    // for a dynamic workloop; its existing binding must remain intact.
    int (*ctl)(unsigned long,unsigned long,unsigned long,unsigned long)=dlsym(RTLD_DEFAULT,"__bsdthread_ctl");
    errno=0;
    if(!ctl || ctl(0x100,0,0,0x10)!=-1 || errno!=EINVAL) ++errors;
    if (completed == 1) {
        if (!(ev->flags & EV_ERROR) || ev->data != 0) ++errors;
    } else if (ev->data != (completed ? 2 : 1) || ev->fflags != 7) ++errors;
    ++completed;
    if (completed == 1) {
        // Leave a triggered note plus a receipt on the parking changelist.
        // kern_event.c kevent_internal returns the receipt ahead of scanning.
        ev->flags = EV_RECEIPT;
        ev->fflags = NOTE_FFCOPY | NOTE_TRIGGER | 7;
        ev->data = 2;
        *n = 1;
    } else *n = 0;
    pthread_cond_signal(&done);
    pthread_mutex_unlock(&mutex);
}
// xnu-10002.81.5 bsd/sys/event_private.h NOTE_WL_THREAD_REQUEST,
// NOTE_WL_UPDATE_QOS, NOTE_WL_IGNORE_ESTALE and EV_EXTIDX_WL_*.
static uint64_t queue_state = 0x121;
static void requested_worker(uint64_t *id, void **events, int *n) {
    struct event *ev = *events;
    pthread_mutex_lock(&mutex);
    if (!id || *id != 72 || !ev || *n != 1 || pthread_main_np() || ev->filter != -17 ||
        ev->ident != *id || !(ev->flags & EV_CLEAR) || ev->fflags != 0x111 ||
        ev->data || ev->udata != 31 || ev->ext[1] != (uintptr_t)&queue_state || ev->ext[3] != 0x21) ++errors;
    ++completed;
    *n = 0;
    pthread_cond_signal(&done);
    pthread_mutex_unlock(&mutex);
}

static int run_request(setup_fn setup) {
    if (setup(unexpected_worker, unexpected_event, requested_worker, 0, 0)) return 11;
    const unsigned loop = 0x400, must_exist = 0x20000;
    struct event ev = {.ident=72, .filter=-17, .flags=EV_ADD | EV_ENABLE, .qos=0x8ff,
                       .udata=31, .fflags=0x11, .ext={0, (uintptr_t)&queue_state, 0xff, 0x20}};
    if (kevent_id(72, &ev, 1, NULL, 0, NULL, NULL, loop) != -1 || errno != ESTALE) return 12;
    ev.fflags |= 0x100;
    if (kevent_id(72, &ev, 1, NULL, 0, NULL, NULL, loop) ||
        kevent_id(72, NULL, 0, NULL, 0, NULL, NULL, loop | must_exist) != -1 || errno != ENOENT) return 13;
    ev.ext[1] += 1;
    if (kevent_id(72, &ev, 1, NULL, 0, NULL, NULL, loop) != -1 || errno != EINVAL) return 14;
    ev.ext[1] = 0x80000;
    if (kevent_id(72, &ev, 1, NULL, 0, NULL, NULL, loop) != -1 || errno != EFAULT) return 15;
    ev.ext[1] = (uintptr_t)&queue_state;
    ev.ext[3] = 0x21;
    pthread_mutex_lock(&mutex);
    if (kevent_id(72, &ev, 1, NULL, 0, NULL, NULL, loop)) return 16;
    while (!completed) pthread_cond_wait(&done, &mutex);
    ev.flags = EV_DELETE;
    ev.fflags = 0x101;
    ev.ext[3] = 0x20;
    if (kevent_id(72, &ev, 1, NULL, 0, NULL, NULL, loop)) return 17;
    ev.ext[3] = 0x21;
    if (kevent_id(72, &ev, 1, NULL, 0, NULL, NULL, loop)) return 18;
    pthread_mutex_unlock(&mutex);
    printf("workloop request events=%d errors=%d\n", completed, errors);
    return completed != 1 || errors;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "sync")) return test_sync();
    setup_fn setup = (setup_fn)dlsym(RTLD_DEFAULT, "_pthread_workqueue_init_with_workloop");
    if (setup && argc == 2 && !strcmp(argv[1], "request")) return run_request(setup);
    if (!setup || setup(unexpected_worker, unexpected_event, process_events, 0, 0)) return 1;
    const unsigned loop = 0x400;
    struct event ev = {.ident=42, .filter=EVFILT_USER, .flags=EV_ADD | EV_CLEAR, .qos=0x8ff, .udata=19};
    if (kevent_id(71, &ev, 1, NULL, 0, NULL, NULL, loop)) return 2;
    ev.flags = 0;
    ev.fflags = NOTE_FFCOPY | NOTE_TRIGGER | 7;
    ev.data = 1;
    pthread_mutex_lock(&mutex);
    if (kevent_id(71, &ev, 1, NULL, 0, NULL, NULL, loop)) return 3;
    while (completed < 3) pthread_cond_wait(&done, &mutex);
    pthread_mutex_unlock(&mutex);
    ev.flags = EV_DELETE;
    if (kevent_id(71, &ev, 1, NULL, 0, NULL, NULL, loop)) return 4;
    printf("workloop id=71 events=%d errors=%d\n", completed, errors);
    return errors != 0;
}
