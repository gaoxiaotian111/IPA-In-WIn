// xnu-10002.81.5 bsd/sys/event_private.h and bsd/kern/kern_event.c::filt_wlupdate.
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <unistd.h>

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
static uint64_t state;
static _Atomic int delivered, release_started, early;
static int change(unsigned command, unsigned flags, uint64_t mask, uint64_t expected) {
    struct event ev={.ident=37, .filter=-17, .flags=flags, .fflags=command,
                     .ext={0,(uintptr_t)&state,mask,expected}};
    return kevent_id(76,&ev,1,NULL,0,NULL,NULL,0x400);
}
static void *release_other(void *unused) {
    return (void *)(intptr_t)change(0x28, EV_ADD|EV_DISABLE, 0, 0);
}
static void no_worker(unsigned long qos) { __builtin_trap(); }
static void no_events(void **events,int *n) { __builtin_trap(); }
static void callback(uint64_t *id, void **events, int *n) {
    struct event *ev=*events;
    if (!id || *id!=76 || *n!=1 || !ev || ev->filter!=EVFILT_USER ||
        ev->ident!=55 || ev->data!=73 || !atomic_load(&release_started)) atomic_store(&early,1);
    atomic_fetch_add(&delivered,1);
    *n=0;
}
int main(void) {
    typedef int (*setup_fn)(void (*)(unsigned long),void (*)(void**,int*),void (*)(uint64_t*,void**,int*),int,int);
    setup_fn setup=(setup_fn)dlsym(RTLD_DEFAULT,"_pthread_workqueue_init_with_workloop");
    if (!setup || setup(no_worker,no_events,callback,0,0)) return 1;
    state=mach_task_self();
    if (change(0x88,EV_ADD|EV_DISABLE,0,0)!=-1 || errno!=EOWNERDEAD) return 2;
    state=((uint64_t)0x1234<<32)|(pthread_mach_thread_np(pthread_self()) & ~3u)|2;
    if (change(0x88,EV_ADD|EV_DISABLE,~(uint64_t)0,state) ||
        change(0x88,EV_DELETE,0,0)!=-1 || errno!=EINVAL) return 3;
    struct event trigger={.ident=55,.filter=EVFILT_USER,.flags=EV_ADD|EV_ONESHOT,
                          .qos=0x8ff,.fflags=NOTE_TRIGGER,.data=73};
    if (kevent_id(76,&trigger,1,NULL,0,NULL,NULL,0x400)) return 4;
    pthread_t th;
    void *value;
    if (pthread_create(&th,NULL,release_other,NULL) || pthread_join(th,&value) || value) return 5;
    state=3; // a zero owner name leaves the main thread as owner
    if (change(0x88,EV_ADD|EV_DISABLE,0,0)) return 6;
    usleep(30000);
    if (atomic_load(&delivered)) return 7;
    atomic_store(&release_started,1);
    if (change(0x28,EV_ADD|EV_DISABLE,1,state^1)!=-1 || errno!=ESTALE) return 8;
    for (int i=0; i<1000 && !atomic_load(&delivered); ++i) usleep(1000);
    if (atomic_load(&delivered)!=1 || atomic_load(&early) || change(8,EV_DELETE,0,0)) return 9;
    puts("workloop owner: invalid=105 other-release=0 stale=70 deferred=1");
    return 0;
}
