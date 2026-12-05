// The guest clock must include the CPU time of busy and terminated workers,
// but exclude intervals in which the whole task is asleep.
#include <mach/mach.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

static clock_t worker_start, worker_end;
static void* burn_cpu(void* unused) {
    worker_start = clock();
    volatile unsigned value = 1;
    for (unsigned i = 0; i < 80000000; ++i) value = value * 33 + i;
    worker_end = clock();
    return NULL;
}

int main(void) {
    semaphore_t timer;
    if (semaphore_create(mach_task_self(), &timer, SYNC_POLICY_FIFO, 0)) return 1;
    clock_t before = clock();
    if (semaphore_timedwait(timer, (mach_timespec_t){0, 500000000}) != KERN_OPERATION_TIMED_OUT) return 2;
    clock_t after = clock();
    pthread_t worker;
    if (pthread_create(&worker, NULL, burn_cpu, NULL) || pthread_join(worker, NULL)) return 3;
    clock_t joined = clock();
    printf("sleep_cpu_us=%lu worker_cpu_us=%lu task_after_join_us=%lu\n",
           after - before, worker_end - worker_start, joined);
    return !(before != (clock_t)-1 && after >= before && after - before < 250000 &&
             worker_start >= after && worker_end > worker_start && joined >= worker_end);
}
