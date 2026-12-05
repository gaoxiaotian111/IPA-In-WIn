#include <dispatch/dispatch.h>
#include <stdint.h>
#include <time.h>
#include <mach/mach_time.h>

static long long executions;
static long long signal_result;

const uint64_t ProbeSemaphoreConstants[] = {DISPATCH_TIME_NOW, DISPATCH_TIME_FOREVER, DISPATCH_WALLTIME_NOW};
uintptr_t ProbeSemaphoreCreate(long long value) { return (uintptr_t)dispatch_semaphore_create(value); }
long long ProbeSemaphoreSignal(dispatch_semaphore_t semaphore) { return dispatch_semaphore_signal(semaphore); }
long long ProbeSemaphoreWait(dispatch_semaphore_t semaphore, uint64_t timeout) {
    return dispatch_semaphore_wait(semaphore, timeout);
}
uint64_t ProbeSemaphoreTime(uint64_t when, int64_t delta) { return dispatch_time(when, delta); }
uint64_t ProbeSemaphoreWall(int64_t seconds, int64_t nanoseconds, int64_t delta, int current) {
    struct timespec when = {.tv_sec = seconds, .tv_nsec = nanoseconds};
    return dispatch_walltime(current ? NULL : &when, delta);
}
void ProbeSemaphoreRetain(dispatch_semaphore_t semaphore) { dispatch_retain(semaphore); }
void ProbeSemaphoreRelease(dispatch_semaphore_t semaphore) { dispatch_release(semaphore); }

uintptr_t ProbeSemaphoreEnqueue(dispatch_semaphore_t semaphore, int route) {
    dispatch_queue_t queue;
    if (route == 1) queue = dispatch_get_main_queue();
    else if (route == 2) queue = dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0);
    else {
        queue = dispatch_queue_create("probe.semaphore", DISPATCH_QUEUE_SERIAL);
        if (route == 3) dispatch_set_target_queue(queue, dispatch_get_main_queue());
    }
    dispatch_async(queue, ^{
        ++executions;
        signal_result = dispatch_semaphore_signal(semaphore);
    });
    return (uintptr_t)queue;
}
long long ProbeSemaphoreExecutions(void) { return executions; }
long long ProbeSemaphoreSignalResult(void) { return signal_result; }

void ProbeSemaphoreNestedSerial(void) {
    dispatch_queue_t queue = dispatch_queue_create("probe.semaphore.nested", DISPATCH_QUEUE_SERIAL);
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    dispatch_sync(queue, ^{
        dispatch_async(queue, ^{ dispatch_semaphore_signal(semaphore); });
        dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
    });
    dispatch_release(semaphore);
    dispatch_release(queue);
}

long long ProbeSemaphoreDuplicateSignal(void) {
    dispatch_semaphore_t semaphore = dispatch_semaphore_create(0);
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        signal_result = dispatch_semaphore_signal(semaphore) * 10;
        signal_result += dispatch_semaphore_signal(semaphore);
    });
    long long result = dispatch_semaphore_wait(semaphore, DISPATCH_TIME_FOREVER);
    result += 10 * dispatch_semaphore_wait(semaphore, DISPATCH_TIME_NOW);
    result += 100 * (dispatch_semaphore_wait(semaphore, DISPATCH_TIME_NOW) != 0);
    result += 1000 * signal_result;
    dispatch_release(semaphore);
    return result;
}

void ProbeSemaphoreEnqueueDelayed(dispatch_semaphore_t semaphore) {
    dispatch_async(dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0), ^{
        mach_timebase_info_data_t timebase;
        mach_timebase_info(&timebase);
        uint64_t start = mach_absolute_time();
        uint64_t ticks = 30000000ull * timebase.denom / timebase.numer;
        while (mach_absolute_time() - start < ticks) {}
        signal_result = dispatch_semaphore_signal(semaphore);
    });
}
