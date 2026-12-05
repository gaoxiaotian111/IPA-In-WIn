// xnu-10002.81.5 kern_sig.c sigsuspend, sigsuspend_nocancel and sigcontinue.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

extern int __sigsuspend(sigset_t);
extern int __sigsuspend_nocancel(sigset_t);
static semaphore_t ready, finished;

static void note_exit(void *unused) { semaphore_signal(finished); }

static void *observer(void *arg) {
    sigset_t initial = sigmask(SIGUSR1), mask = sigmask(SIGUSR2) | sigmask(SIGKILL) | sigmask(SIGSTOP);
    if (pthread_sigmask(SIG_SETMASK, &initial, NULL) || semaphore_signal(ready)) return (void*)1;
    pthread_cleanup_push(note_exit, NULL);
    int rc = arg ? __sigsuspend_nocancel(mask) : __sigsuspend(mask);
    if (rc == -1 && errno == EINTR && !arg) pthread_testcancel();
    pthread_cleanup_pop(1);
    return (void*)2;
}

int main(void) {
    struct sigaction ignore = {.sa_handler = SIG_IGN};
    if (sigaction(SIGUSR1, &ignore, NULL) || semaphore_create(mach_task_self(), &ready, SYNC_POLICY_FIFO, 0) ||
        semaphore_create(mach_task_self(), &finished, SYNC_POLICY_FIFO, 0)) return 1;
    for (uintptr_t nocancel = 0; nocancel <= 1; ++nocancel) {
        pthread_t worker;
        if (pthread_create(&worker, NULL, observer, (void*)nocancel) ||
            semaphore_timedwait(ready, (mach_timespec_t){5, 0})) return 2;
        if (kill(getpid(), SIGUSR1) ||
            semaphore_timedwait(finished, (mach_timespec_t){0, 50000000}) != KERN_OPERATION_TIMED_OUT ||
            pthread_cancel(worker)) return 3;
        if (!nocancel) {
            void *result;
            if (semaphore_timedwait(finished, (mach_timespec_t){5, 0}) ||
                pthread_join(worker, &result) || result != PTHREAD_CANCELED) return 4;
        } else if (semaphore_timedwait(finished, (mach_timespec_t){0, 50000000}) != KERN_OPERATION_TIMED_OUT) {
            return 5;
        }
    }
    puts("sigsuspend ignored=asleep cancel=joined nocancel=asleep");
    return 0;
}
