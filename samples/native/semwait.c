// xnu-10002.81.5 bsd/kern/kern_sig.c __semwait_signal{,_nocancel},
// osfmk/kern/sync_sema.c semaphore_wait_internal.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/time.h>

extern int __semwait_signal(int, int, int, int, int64_t, int32_t);
extern int __semwait_signal_nocancel(int, int, int, int, int64_t, int32_t);

static semaphore_t condition, armed;
enum mode { WAKE, DESTROY, CANCEL, NOCANCEL, TRUNCATED };

static void *waiter(void *argument) {
    enum mode mode = (enum mode)(uintptr_t)argument;
    int rc;
    if (mode == CANCEL)
        rc = __semwait_signal(condition, armed, 1, 1, 5, 0);
    else
        rc = __semwait_signal_nocancel(condition, armed, 1, 1, mode == TRUNCATED ? INT64_C(1)<<34 : 5, 0);
    int error = rc < 0 ? errno : 0;
    if (mode == CANCEL && error == EINTR) pthread_testcancel();
    if (mode == NOCANCEL && rc == 0) pthread_testcancel();
    return (void*)(uintptr_t)error;
}

static int paired_wait(enum mode mode) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, waiter, (void*)(uintptr_t)mode) ||
        semaphore_timedwait(armed, (mach_timespec_t){5, 0})) return 1;
    if ((mode == CANCEL || mode == NOCANCEL) && pthread_cancel(thread)) return 2;
    if (mode == DESTROY) {
        if (semaphore_destroy(mach_task_self(), condition)) return 3;
    } else if (mode != CANCEL && semaphore_signal(condition)) return 4;
    void *result;
    if (pthread_join(thread, &result)) return 5;
    if (mode == CANCEL || mode == NOCANCEL) return result != PTHREAD_CANCELED;
    return (uintptr_t)result != (mode == DESTROY ? EINVAL : 0);
}

int main(void) {
    mach_port_t task = mach_task_self();
    if (semaphore_create(task, &condition, SYNC_POLICY_FIFO, 0) ||
        semaphore_create(task, &armed, SYNC_POLICY_FIFO, 0)) return 1;
    if (__semwait_signal_nocancel(condition, condition, 1, 1, 0, 0) != -1 || errno != ETIMEDOUT ||
        __semwait_signal_nocancel(condition, 0, 1, 1, 0, 0)) return 2;
    if (__semwait_signal_nocancel(condition, 0, 1, 1, 0, -1) != -1 || errno != EINVAL ||
        __semwait_signal_nocancel(task, 0, 1, 1, 0, 0) != -1 || errno != EINVAL ||
        __semwait_signal_nocancel(condition, task, 1, 1, 0, 0) != -1 || errno != EINVAL) return 3;
    if (semaphore_signal(condition) ||
        __semwait_signal_nocancel(condition, 0, 1, 1, INT64_C(1)<<34, 0) != -1 || errno != EINTR ||
        __semwait_signal_nocancel(condition, 0, 1, 0, 1, 0) != -1 || errno != ETIMEDOUT) return 4;
    // Both real-time and relative waits must sleep until the requested deadline.
    for (int absolute = 0; absolute < 2; ++absolute) {
        struct timeval before, after;
        if (gettimeofday(&before, NULL)) return 5;
        int64_t start = (int64_t)before.tv_sec * 1000000 + before.tv_usec;
        int64_t deadline = (absolute ? start : 0) + 30000;
        if (__semwait_signal_nocancel(condition, 0, 1, !absolute, deadline/1000000,
                (int32_t)(deadline%1000000)*1000) != -1 || errno != ETIMEDOUT ||
            gettimeofday(&after, NULL) || (int64_t)after.tv_sec*1000000 + after.tv_usec < start + 30000)
            return 6;
    }
    if (semaphore_signal_all(condition) ||
        semaphore_timedwait(condition, (mach_timespec_t){0, 0}) != KERN_OPERATION_TIMED_OUT ||
        __semwait_signal_nocancel(condition, condition, 0, 0, 0, 0)) return 7;
    if (paired_wait(WAKE) || paired_wait(TRUNCATED) || paired_wait(CANCEL) ||
        paired_wait(NOCANCEL) || paired_wait(DESTROY)) return 8;
    if (semaphore_destroy(task, armed)) return 9;
    puts("semwait relative absolute paired truncated cancel nocancel destroy");
    return 0;
}
