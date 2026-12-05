// libpthread-519 src/pthread.c _pthread_terminate and kern/kern_support.c
// _bsdthread_terminate. A surviving thread inspects the initial stack mapping.
#include <errno.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

static uintptr_t stack_bottom;
static pthread_t initial_thread;
static semaphore_t timer;
static int mode;

// xnu-10002.81.5 bsd/kern/syscalls.master #116. Use kernel copyout so a
// protection failure is observable as EFAULT on the still-running thread.
static int probe_page(void) {
    register uintptr_t x0 __asm("x0") = stack_bottom;
    register uintptr_t x1 __asm("x1") = 0, x2 __asm("x2") = 0, number __asm("x16") = 116;
    int carry;
    __asm volatile("svc #0x80\n cset %w[err], cs" : "+r"(x0), "+r"(x1), [err]"=r"(carry)
                   : "r"(x2), "r"(number) : "memory", "cc");
    return carry ? (int)x0 : 0;
}

static void *survivor(void *unused) {
    void *value = NULL;
    if (pthread_join(initial_thread, &value) || value != (void*)73) _exit(81);
    // The real join can finish before bsdthread_terminate protects the stack.
    for (unsigned tries = 0; tries < 500; ++tries) {
        int err = probe_page();
        if (err == EFAULT) break;
        if (err || tries == 499 ||
            semaphore_timedwait(timer, (mach_timespec_t){0, 10000000}) != KERN_OPERATION_TIMED_OUT) _exit(82);
    }
    if (mprotect((void*)stack_bottom, 16384, PROT_READ | PROT_WRITE) || probe_page()) _exit(83);
    puts("survivor joined=73 stack=protected,reopened");
    fflush(stdout);
    if (mode == 1) exit(23);
    if (mode == 2) __builtin_trap();
    return NULL;
}

int main(int argc, char **argv) {
    if (argc == 2) mode = !strcmp(argv[1], "status") ? 1 : 2;
    initial_thread = pthread_self();
    stack_bottom = (uintptr_t)pthread_get_stackaddr_np(initial_thread) - pthread_get_stacksize_np(initial_thread);
    if (probe_page() || semaphore_create(mach_task_self(), &timer, SYNC_POLICY_FIFO, 0)) return 1;
    pthread_t worker;
    if (pthread_create(&worker, NULL, survivor, NULL)) return 2;
    pthread_exit((void*)73);
}
