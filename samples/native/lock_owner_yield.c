#include <mach/mach.h>
#include <mach/thread_switch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>

static atomic_int enabled, progressed;
enum { oslock_depress = 4 }; // xnu-10002.81.5 osfmk/mach/thread_switch.h

static void *work(void *unused) {
    while (!atomic_load(&enabled)) thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0);
    atomic_store(&progressed, 1);
    return NULL;
}

int main(void) {
    pthread_t worker;
    if (pthread_create(&worker, NULL, work, NULL)) return 1;
    mach_port_t owner = pthread_mach_thread_np(worker);
    if (!owner) return 2;
    atomic_store(&enabled, 1);
    if (thread_switch(owner, oslock_depress, 1) ||
        thread_switch(mach_thread_self(), oslock_depress, 0) ||
        thread_switch(MACH_PORT_DEAD, oslock_depress, 1) ||
        thread_switch(mach_task_self(), SWITCH_OPTION_NONE, 0) ||
        pthread_join(worker, NULL) || !atomic_load(&progressed)) return 3;
    puts("lock owner made progress; self, stale and non-thread handoff hints verified");
    return 0;
}
