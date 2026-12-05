// libpthread-519 kern/kern_support.c::_bsdthread_create, suspended start
// and the precedence policy used by xnu to select a waiter for one wake.
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/thread_switch.h>
#include <mach/thread_policy.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

extern int pthread_create_suspended_np(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
extern int __ulock_wait(uint32_t, void*, uint64_t, uint32_t);
extern int __ulock_wake(uint32_t, void*, uint64_t);
static unsigned gate;
static atomic_int ready, first;

static void* stack_in_child(void* ignored) {
    (void)ignored;
    stack_t status;
    if (sigaltstack(NULL, &status)) return (void*)1;
    if (status.ss_flags != SS_DISABLE) return (void*)2;
    return NULL;
}

static int alternate_signal_stack(void) {
    static unsigned char memory[SIGSTKSZ];
    stack_t installed = {.ss_sp = memory, .ss_size = sizeof memory};
    stack_t before, current;
    if (sigaltstack(&installed, &before) || before.ss_flags != SS_DISABLE ||
        before.ss_sp || before.ss_size) return 0;
    stack_t invalid = {.ss_sp = memory, .ss_size = sizeof memory, .ss_flags = SS_ONSTACK};
    if (sigaltstack(&invalid, NULL) != -1 || errno != EINVAL) return 0;
    invalid.ss_flags = 0;
    invalid.ss_size = 1;
    if (sigaltstack(&invalid, NULL) != -1 || errno != ENOMEM) return 0;
    pthread_t child;
    void* error;
    if (pthread_create(&child, NULL, stack_in_child, NULL)) return 0;
    const int join_error = pthread_join(child, &error);
    if (join_error || error) {
        fprintf(stderr, "alternate stack worker: join=%d returned=%lu\n", join_error,
                join_error ? 0ul : (unsigned long)(uintptr_t)error);
        return 0;
    }
    // The public libsystem_c wrapper checks the size even for SS_DISABLE.
    stack_t disabled = {.ss_size = sizeof memory, .ss_flags = SS_DISABLE};
    return !sigaltstack(&disabled, &current) && current.ss_sp == memory &&
           current.ss_size == sizeof memory && current.ss_flags == 0 &&
           !sigaltstack(NULL, &current) && current.ss_flags == SS_DISABLE;
}

static int check_timed_switch(int option, uint32_t interval) {
    struct timespec before, after;
    if (clock_gettime(CLOCK_MONOTONIC, &before) ||
        thread_switch(MACH_PORT_NULL, option, interval) ||
        clock_gettime(CLOCK_MONOTONIC, &after)) return 0;
    const int64_t elapsed = (after.tv_sec - before.tv_sec) * INT64_C(1000000000) +
                            after.tv_nsec - before.tv_nsec;
    return elapsed >= 19000000 && elapsed < 2000000000;
}

static void* wait_once(void* arg) {
    atomic_fetch_add(&ready, 1);
    int remaining = __ulock_wait(1, &gate, 0, 3000000);
    int expected = 0;
    atomic_compare_exchange_strong(&first, &expected, (int)(intptr_t)arg);
    return (void*)(intptr_t)remaining;
}
static int run_pair(int change_policy) {
    atomic_store(&ready, 0);
    atomic_store(&first, 0);
    pthread_t threads[2];
    for (int i = 0; i < 2; i++) {
        pthread_attr_t attr;
        struct sched_param param = {.sched_priority = i ? 40 : 20};
        if (pthread_attr_init(&attr) || pthread_attr_setschedpolicy(&attr, SCHED_FIFO) ||
            pthread_attr_setschedparam(&attr, &param) ||
            pthread_create_suspended_np(&threads[i], &attr, wait_once, (void*)(intptr_t)(1+i))) return 1;
        pthread_attr_destroy(&attr);
        mach_port_t port = pthread_mach_thread_np(threads[i]);
        arm_thread_state64_t state;
        mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
        if (thread_get_state(port, ARM_THREAD_STATE64, (thread_state_t)&state, &count) ||
            state.__x[0] != (uintptr_t)threads[i] || state.__x[1] != port ||
            state.__x[2] != (uintptr_t)wait_once || state.__x[3] != 1+i || state.__x[4] != state.__sp ||
            (state.__x[5] & 0x20000000) || (state.__x[5] & 0xffff) != param.sched_priority ||
            atomic_load(&ready) != i || thread_resume(port)) return 2;
        for (int j=0; j<2000 && atomic_load(&ready) != 1+i; ++j) usleep(1000);
        if (atomic_load(&ready) != 1+i) return 3;
        usleep(30000);
    }
    if (change_policy == 1) {
        struct sched_param param = {.sched_priority = 45};
        if (pthread_setschedparam(threads[0], SCHED_RR, &param)) return 7;
    } else if (change_policy == 2) {
        mach_port_t port = pthread_mach_thread_np(threads[0]);
        thread_extended_policy_data_t fixed = {.timeshare = FALSE};
        thread_precedence_policy_data_t priority = {.importance = 19};
        if (thread_policy_set(port, THREAD_EXTENDED_POLICY, (thread_policy_t)&fixed, THREAD_EXTENDED_POLICY_COUNT) ||
            thread_policy_set(port, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&priority, THREAD_PRECEDENCE_POLICY_COUNT))
            return 8;
    }
    if (__ulock_wake(1, &gate, 0)) return 4;
    for (int i=0; i<2000 && !atomic_load(&first); i++) usleep(1000);
    int expected = change_policy ? 1 : 2;
    if (atomic_load(&first) != expected || __ulock_wake(1, &gate, 0)) return 5;
    for (int i=0; i<2; ++i) {
        void* remaining;
        if (pthread_join(threads[i], &remaining) || (intptr_t)remaining != (i+1 == expected)) return 6;
    }
    return 0;
}
int main(void) {
    if (!alternate_signal_stack()) return 32;
    if (!check_timed_switch(3, 20000) || !check_timed_switch(SWITCH_OPTION_WAIT, 20)) return 33;
    puts("alternate stack thread isolation and microsecond contention wait verified");
    // xnu-10002.81.5 osfmk/kern/syscall_subr.c::thread_switch.
    if (thread_switch(MACH_PORT_NULL, -1, 0) != KERN_INVALID_ARGUMENT ||
        thread_switch(MACH_PORT_NULL, 6, 0) != KERN_INVALID_ARGUMENT ||
        thread_switch(MACH_PORT_NULL, SWITCH_OPTION_NONE, 0) ||
        thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 1) ||
        thread_switch(MACH_PORT_NULL, SWITCH_OPTION_DEPRESS, 0)) return 30;
    policy_rr_base_data_t rr = {.base_priority = 64};
    mach_port_t self = mach_thread_self();
    if (thread_policy(self, 8, (policy_base_t)&rr, 2, TRUE) != KERN_INVALID_POLICY ||
        thread_policy(self, POLICY_RR, (policy_base_t)&rr, 1, TRUE) != KERN_INVALID_ARGUMENT ||
        thread_policy(self, POLICY_RR, (policy_base_t)&rr, 2, FALSE) != KERN_POLICY_LIMIT) return 9;
    rr.base_priority = -1;
    if (thread_policy(self, POLICY_RR, (policy_base_t)&rr, 2, TRUE) != KERN_INVALID_ARGUMENT) return 10;
    int error = run_pair(0);
    if (error) return error;
    if ((error = run_pair(1))) return error + 10;
    puts("suspended-start x0-x5=verified priorities=20,40 first-woken=40 changed-first=45");
    if (thread_policy_set(self, THREAD_PRECEDENCE_POLICY, (thread_policy_t)&rr, 0) != KERN_INVALID_ARGUMENT ||
        thread_policy_set(self, THREAD_AFFINITY_POLICY, (thread_policy_t)&rr, 1) != KERN_INVALID_POLICY)
        return 31;
    if ((error = run_pair(2))) return error + 20;
    puts("thread_policy_set fixed and precedence changed-first=50");
    // mach_timebase_info gives nanoseconds per tick. The XNU admission
    // interval is inclusive at both 50 microseconds and 50 milliseconds.
    mach_timebase_info_data_t clock;
    if (mach_timebase_info(&clock) != KERN_SUCCESS) return 32;
    uint32_t minimum = (uint64_t)50000 * clock.denom / clock.numer;
    uint32_t maximum = (uint64_t)50000000 * clock.denom / clock.numer;
    thread_time_constraint_policy_data_t rt = {0, minimum, minimum, TRUE};
    if (thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&rt, 3) != KERN_INVALID_ARGUMENT) return 33;
    rt.computation = minimum - 1;
    if (thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&rt, 4) != KERN_INVALID_ARGUMENT) return 34;
    rt.constraint = rt.computation = maximum + 1;
    if (thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&rt, 4) != KERN_INVALID_ARGUMENT) return 35;
    rt.computation = minimum;
    rt.constraint = minimum - 1;
    if (thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&rt, 4) != KERN_INVALID_ARGUMENT) return 36;
    puts("real-time policy rejected short count and invalid computation bounds");
    rt.period = 8 * minimum;
    rt.computation = minimum;
    rt.constraint = 4 * minimum;
    rt.preemptible = FALSE;
    if (thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&rt, 4)) return 37;
    thread_time_constraint_policy_data_t actual = {0};
    mach_msg_type_number_t words = 4;
    boolean_t defaults = FALSE;
    if (thread_policy_get(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&actual, &words, &defaults) ||
        defaults || words != 4 || actual.period != rt.period || actual.computation != rt.constraint / 2 ||
        actual.constraint != rt.constraint || actual.preemptible) return 38;
    thread_extended_policy_data_t ordinary = {TRUE};
    if (thread_policy_set(self, THREAD_EXTENDED_POLICY, (thread_policy_t)&ordinary, 1)) return 39;
    words = 4;
    if (thread_policy_get(self, THREAD_TIME_CONSTRAINT_POLICY, (thread_policy_t)&actual, &words, &defaults) ||
        !defaults || actual.period || actual.computation * 2 != actual.constraint || !actual.preemptible) return 40;
    puts("real-time request, normalized computation and timeshare restoration verified");
    return 0;
}
