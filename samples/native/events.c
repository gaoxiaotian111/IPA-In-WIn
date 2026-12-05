// xnu-10002.81.5 sys/event_private.h kevent_qos_s, kevent_qos and kevent_id.
#include <errno.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>

struct qos_event {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
};
extern int kevent_qos(int, const struct qos_event*, int, struct qos_event*, int, void*, size_t*, unsigned);
extern int kevent_id(uint64_t, const struct qos_event*, int, struct qos_event*, int, void*, size_t*, unsigned);
static void* trigger_event(void* arg) {
    struct qos_event ev = {.ident = 42, .filter = EVFILT_USER, .udata = 17, .data = 23,
                           .fflags = NOTE_FFCOPY | NOTE_TRIGGER | 7};
    return (void*)(intptr_t)kevent_qos((int)(intptr_t)arg, &ev, 1, NULL, 0, NULL, NULL, 0);
}

// xnu-10002.81.5 bsd/sys/event_private.h and kern_event.c kevent_register /
// knote_process. Test MSL registration with the same key on a second filter.
static int test_msl(int fd) {
    const int memory_status = -14;
    const unsigned dispatch2 = 0x180, specific = 0x100;
    struct qos_event ev = {.ident=42, .filter=memory_status, .udata=19,
                           .flags=EV_ADD | EV_DISABLE | dispatch2, .fflags=0xf0000000};
    struct qos_event out = {0};
    if (kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0)) return 1;
    if (kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE)) return 2;
    ev.flags = EV_DELETE | specific;
    if (kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0) != -1 || errno != EINPROGRESS) return 3;
    ev.flags = EV_ENABLE | specific;
    if (kevent_qos(fd, &ev, 1, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE) != 1 ||
        out.filter != memory_status || out.ident != 42 || out.udata != 19 || out.fflags || out.data ||
        out.flags != (dispatch2 | EV_ONESHOT | EV_DELETE)) return 4;
    ev.flags = EV_DELETE | specific;
    if (kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0) != -1 || errno != ENOENT) return 5;
    ev.flags = EV_ADD;
    ev.fflags = 0x400; // outside EVFILT_MEMORYSTATUS_ALL_MASK
    if (kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0) != -1 || errno != ENOTSUP) return 6;
    ev.fflags = 0xf0000000;
    if (kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0)) return 7;
    ev.flags = EV_DELETE;
    return kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0) != 0;
}

static int test_absolute_timer(int fd) {
    // xnu-10002.81.5 kern_event.c filt_timerattach/touch/process.
    struct qos_event ev = {.ident=51, .filter=EVFILT_TIMER, .flags=EV_ADD,
                           .fflags=NOTE_ABSOLUTE | NOTE_MACHTIME | NOTE_LEEWAY,
                           .udata=52, .ext={0, 24}}, out = {0};
    // Replace an already expired arm before anyone scans it.
    if (kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0)) return 1;
    ev.data = INT64_MAX;
    if (kevent_qos(fd, &ev, 1, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE)) return 2;
    ev.flags = EV_DELETE;
    if (kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0)) return 3;
    if (kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0) != -1 || errno != ENOENT) return 4;
    ev.flags = EV_ADD;
    ev.data = mach_absolute_time() + 240000; // 10 ms on 21D61's 24 MHz clock
    if (kevent_qos(fd, &ev, 1, &out, 1, NULL, NULL, 0) != 1 || mach_absolute_time() < ev.data ||
        out.data != 1 || out.ident != ev.ident || out.filter != EVFILT_TIMER || out.udata != ev.udata ||
        out.ext[0] || out.ext[1] != 24 || out.fflags || !(out.flags & EV_ONESHOT) || !(out.flags & EV_CLEAR)) return 5;
    ev.flags = EV_DELETE;
    return kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0) != -1 || errno != ENOENT;
}

static void* post_signal(void* arg) {
    (void)arg;
    return (void*)(intptr_t)kill(getpid(), SIGUSR1);
}

static int test_signal(void) {
    // xnu-10002.81.5 kern_sig.c psignal_internal and filt_sigattach/touch/process.
    struct sigaction action = {.sa_handler = SIG_IGN};
    int fd = kqueue(), second = kqueue();
    if (fd < 0 || second < 0 || sigaction(SIGUSR1, &action, NULL)) return 1;
    if (kill(getpid(), SIGUSR1) || kill(getpid(), 0)) return 2;
    struct qos_event ev = {.ident=SIGUSR1, .filter=EVFILT_SIGNAL, .flags=EV_ADD | EV_DISABLE,
                           .data=99, .fflags=7, .udata=41}, out;
    if (kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0)) return 3;
    if (kill(getpid(), SIGUSR1)) return 4;
    ev.flags = EV_ADD;
    if (kevent_qos(second, &ev, 1, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE)) return 5;
    if (kill(getpid(), SIGUSR1) || kill(getpid(), SIGURG)) return 6;
    if (kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE)) return 7;
    ev.flags = EV_ENABLE;
    ev.udata = 42;
    if (kevent_qos(fd, &ev, 1, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE) != 1 ||
        out.ident != SIGUSR1 || out.filter != EVFILT_SIGNAL || !(out.flags & EV_CLEAR) ||
        out.data != 2 || out.fflags || out.udata != 42) return 8;
    if (kevent_qos(second, NULL, 0, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE) != 1 ||
        out.data != 1 || out.udata != 41) return 9;
    if (kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE)) return 10;
    pthread_t producer;
    void* rc;
    if (pthread_create(&producer, NULL, post_signal, NULL) ||
        kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, 0) != 1 || out.data != 1 ||
        pthread_join(producer, &rc) || rc) return 11;
    if (kill(getpid(), 32) != -1 || errno != EINVAL || kill(getpid() + 1, 0) != -1 || errno != ESRCH) return 12;
    if (close(fd) || close(second)) return 13;
    puts("signal counts=2,1 cleared=1 pthread=1");
    return 0;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "signal")) return test_signal();
    int fd = kqueue();
    if (argc == 2 && !strcmp(argv[1], "filesystem")) {
        // 21D61 dispatch uses EV_DISPATCH2 with a udata-specific EVFILT_FS.
        const unsigned specific = 0x100, dispatch2 = 0x180;
        struct qos_event change = {.filter=-9, .flags=EV_ADD | EV_ENABLE | dispatch2,
                                   .fflags=0x118, .udata=43, .data=91}, event;
        if (fd < 0 || kevent_qos(fd, &change, 1, &event, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE)) return 41;
        change.flags = specific | EV_DISABLE;
        change.fflags = 0xffff;
        if (kevent_qos(fd, &change, 1, NULL, 0, NULL, NULL, 0)) return 42;
        change.flags = specific | EV_DELETE;
        if (kevent_qos(fd, &change, 1, NULL, 0, NULL, NULL, 0) != -1 || errno != EINPROGRESS) return 43;
        change.flags = specific | EV_ENABLE;
        if (kevent_qos(fd, &change, 1, &event, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE) != 1 ||
            event.filter != -9 || event.flags != (dispatch2 | EV_ONESHOT | EV_DELETE) ||
            event.udata != 43 || event.fflags || event.data) return 44;
        if (kevent_qos(fd, NULL, 0, &event, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE)) return 45;
        puts("filesystem subscription: initial=0 replacement=1 delete=1 final=0");
        return close(fd) != 0;
    }
    struct qos_event ev = {.ident = 42, .filter = EVFILT_USER, .flags = EV_ADD | EV_CLEAR}, out = {0};
    if (fd < 0 || kevent_qos(fd, &ev, 1, NULL, 0, NULL, NULL, 0)) return 1;
    int msl_error = test_msl(fd);
    if (msl_error) return 10 + msl_error;
    int timer_error = test_absolute_timer(fd);
    if (timer_error) return 20 + timer_error;
    pthread_t producer;
    if (pthread_create(&producer, NULL, trigger_event, (void*)(intptr_t)fd)) return 2;
    if (kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, 0) != 1 ||
        out.ident != 42 || out.udata != 17 || out.data != 23 || out.fflags != 7) return 3;
    void* ret;
    if (pthread_join(producer, &ret) || ret ||
        kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE) != 0) return 4;
    if (close(fd) || kevent_qos(fd, NULL, 0, NULL, 0, NULL, NULL, 0) != -1 || errno != EBADF) return 5;
    // An unbound caller may register a disabled knote and receive a receipt.
    // The knote holds the workloop alive between syscalls until EV_DELETE.
    const unsigned loop = 0x400, exists = 0x20000;
    ev.flags = EV_ADD | EV_DISABLE | EV_RECEIPT;
    if (kevent_id(71, &ev, 1, &out, 1, NULL, NULL, loop | KEVENT_FLAG_ERROR_EVENTS) != 1 ||
        !(out.flags & EV_ERROR) || out.data) return 6;
    if (kevent_id(71, NULL, 0, &out, 1, NULL, NULL, loop) != -1 || errno != EXDEV) return 7;
    ev.flags = EV_DELETE;
    if (kevent_id(71, &ev, 1, NULL, 0, NULL, NULL, loop | exists)) return 8;
    if (kevent_id(71, NULL, 0, NULL, 0, NULL, NULL, loop | exists) != -1 || errno != ENOENT) return 9;
    puts("kevent: user event 42 data=23 flags=7; workloop released");
    return 0;
}
