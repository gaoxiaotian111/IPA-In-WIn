// xnu-10002.81.5 bsd/pthread/pthread_workqueue.c and bsd/kern/syscalls.master.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

static int ctl(unsigned cmd, mach_port_t port, uint64_t arg2, uint64_t arg3) {
    register uint64_t x0 __asm("x0") = cmd, x1 __asm("x1") = port;
    register uint64_t x2 __asm("x2") = arg2, x3 __asm("x3") = arg3, x16 __asm("x16") = 478;
    unsigned failed;
    __asm volatile("svc #0x80\n cset %w[failed], cs"
                   : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), [failed] "=r"(failed)
                   : "r"(x16) : "memory", "cc");
    return failed ? (int)x0 : 0;
}
extern int __ulock_wait(uint32_t, void *, uint64_t, uint32_t);
extern int __ulock_wake(uint32_t, void *, uint64_t);
static uint32_t gate;
static _Atomic int ready, first;
struct worker { int id, remaining; mach_port_t port; };
static void *waiter(void *arg) {
    struct worker *w = arg;
    if (pthread_set_qos_class_self_np(w->id == 1 ? QOS_CLASS_UTILITY : QOS_CLASS_DEFAULT, 0))
        return (void *)1;
    w->port = pthread_mach_thread_np(pthread_self());
    atomic_fetch_add(&ready, 1);
    w->remaining = __ulock_wait(1, &gate, 0, 3000000);
    int zero = 0;
    atomic_compare_exchange_strong(&first, &zero, w->id);
    return NULL;
}
static int test(int remove_all) {
    struct worker w[2] = {{.id=1}, {.id=2}};
    pthread_t th[2];
    atomic_store(&ready, 0);
    atomic_store(&first, 0);
    for (int i=0; i<2; ++i) if (pthread_create(th+i, NULL, waiter, w+i)) return 1;
    for (int i=0; i<1000 && atomic_load(&ready)!=2; ++i) usleep(1000);
    if (atomic_load(&ready)!=2) return 2;
    usleep(40000);
    mach_port_t port = w[0].port;
    if (ctl(0x40, port, 0x20ff, 11) || ctl(0x40, port, 0x04ff, 11) ||
        ctl(0x40, port, 0x10ff, 12) || ctl(0x80, port, UINT64_MAX, 0) ||
        (remove_all && ctl(0x80, port, 11, 0)) || ctl(0x80, port, 123, 0)) return 3;
    if (__ulock_wake(1, &gate, 0)) return 4;
    for (int i=0; i<1000 && !atomic_load(&first); ++i) usleep(1000);
    if (atomic_load(&first) != (remove_all ? 2 : 1) || __ulock_wake(0x101, &gate, 0)) return 5;
    for (int i=0; i<2; ++i) {
        void *result;
        if (pthread_join(th[i], &result) || result) return 6;
    }
    if (w[remove_all ? 1 : 0].remaining != 1 || w[remove_all ? 0 : 1].remaining != 0) return 7;
    return 0;
}
int main(void) {
    mach_port_t self = pthread_mach_thread_np(pthread_self());
    if (ctl(0x80, self, 42, 0) || ctl(0x80, self, 42, 1) != EINVAL ||
        ctl(0x40, MACH_PORT_NULL, 0, 1) != EINVAL ||
        ctl(0x40, MACH_PORT_NULL, 0x20ff, 1) != ESRCH ||
        ctl(0x80, mach_task_self(), 42, 0) != ESRCH) return 10;
    int err = test(0);
    if (err) { printf("override enabled test %d\n", err); return 10+err; }
    err = test(1);
    if (err) { printf("override removed test %d\n", err); return 20+err; }
    puts("explicit QoS: peak retained first=utility, last release first=default, queued=2");
    return 0;
}
