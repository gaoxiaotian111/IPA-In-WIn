#include <dispatch/dispatch.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>

static dispatch_semaphore_t done;
static dispatch_source_t timer;
static _Atomic unsigned fired, on_main;
static dispatch_time_t deadline;
static _Atomic unsigned early;

static void tick(void *unused) {
    ++fired;
    early = dispatch_time(DISPATCH_TIME_NOW, 0) < deadline;
    on_main = pthread_main_np();
    dispatch_source_cancel(timer);
}

static void cancelled(void *unused) {
    dispatch_semaphore_signal(done);
}

int main(int argc, char **argv) {
    done = dispatch_semaphore_create(0);
    timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0,
                                   dispatch_get_global_queue(DISPATCH_QUEUE_PRIORITY_DEFAULT, 0));
    if (!timer || !done) return 1;
    dispatch_source_set_event_handler_f(timer, tick);
    dispatch_source_set_cancel_handler_f(timer, cancelled);
    deadline = dispatch_time(DISPATCH_TIME_NOW, argc > 1 ? 500000000 : 10000000);
    dispatch_source_set_timer(timer, deadline, DISPATCH_TIME_FOREVER, 0);
    dispatch_resume(timer);
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 2000000000))) return 2;
    printf("timer fired=%u on_main=%u\n", (unsigned)fired, (unsigned)on_main);
    dispatch_release(timer);
    dispatch_release(done);
    return fired == 1 && !on_main && !early ? 0 : 3;
}
