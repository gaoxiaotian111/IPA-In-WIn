// xnu-10002.81.5 osfmk/kern/thread_act.c::thread_suspend/thread_resume.
// Observe a real worker's stores between two recursive suspends/resumes.
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static atomic_uint progress, finish;
static semaphore_t ready, timer, release;
static mach_port_t target;
static uintptr_t stack_low, stack_high;
static atomic_uint blocked_done;
static void* worker(void* unused) {
    target = mach_thread_self();
    stack_high = (uintptr_t)pthread_get_stackaddr_np(pthread_self());
    stack_low = stack_high - pthread_get_stacksize_np(pthread_self());
    if (semaphore_signal(ready)) return (void*)1;
    register uint64_t marker asm("x19") = UINT64_C(0xaa551234ba5eba11);
    while (!atomic_load(&finish)) {
        asm volatile("" : "+r"(marker));
        atomic_fetch_add_explicit(&progress, 1, memory_order_relaxed);
    }
    if (semaphore_signal(ready) || semaphore_wait(release)) return (void*)2;
    atomic_store(&blocked_done, 1);
    return NULL;
}
static int read_state(arm_thread_state64_t* state) {
    mach_msg_type_number_t count = ARM_THREAD_STATE64_COUNT;
    return thread_get_state(target, ARM_THREAD_STATE64, (thread_state_t)state, &count) ||
           count != ARM_THREAD_STATE64_COUNT || state->__sp < stack_low || state->__sp >= stack_high ||
           !state->__pc || (state->__pc & 3);
}
static int remains_stopped(unsigned observed) {
    return semaphore_timedwait(timer, (mach_timespec_t){0, 30000000}) == KERN_OPERATION_TIMED_OUT &&
           atomic_load(&progress) == observed;
}
int main(void) {
    if (semaphore_create(mach_task_self(), &ready, SYNC_POLICY_FIFO, 0) ||
        semaphore_create(mach_task_self(), &timer, SYNC_POLICY_FIFO, 0) ||
        semaphore_create(mach_task_self(), &release, SYNC_POLICY_FIFO, 0)) return 1;
    pthread_t thread;
    if (pthread_create(&thread, NULL, worker, NULL) || semaphore_wait(ready)) return 2;
    while (!atomic_load(&progress)) {}
    if (thread_resume(target) != KERN_FAILURE || thread_suspend(target) || thread_suspend(target)) return 3;
    unsigned observed = atomic_load(&progress);
    arm_thread_state64_t first, second;
    mach_msg_type_number_t short_count = ARM_THREAD_STATE64_COUNT - 1;
    if (thread_get_state(target, ARM_THREAD_STATE64, (thread_state_t)&first, &short_count) !=
        KERN_INVALID_ARGUMENT || read_state(&first) || read_state(&second) ||
        first.__x[19] != UINT64_C(0xaa551234ba5eba11) || memcmp(&first, &second, sizeof first)) return 7;
    if (!remains_stopped(observed) || thread_resume(target) || !remains_stopped(observed)) return 4;
    if (thread_resume(target)) return 5;
    while (atomic_load(&progress) == observed) {}
    atomic_store(&finish, 1);
    if (semaphore_wait(ready) || !remains_stopped(atomic_load(&progress)) ||
        thread_suspend(target) || read_state(&second) || semaphore_signal(release) ||
        !remains_stopped(atomic_load(&progress)) || atomic_load(&blocked_done) || thread_resume(target)) return 8;
    void* result;
    if (pthread_join(thread, &result) || result || !atomic_load(&blocked_done)) return 6;
    puts("suspend recursive=2 frozen=2 overresume=5 registers=68 x19=verified syscall-wait=held");
    return 0;
}
