#import <UIKit/UIKit.h>
#import <dispatch/dispatch.h>

static long long state;

long long ProbeDispatchState(void) { return state; }

long long ProbeDispatchFIFO(void) {
    dispatch_queue_t queue = dispatch_queue_create("probe.fifo", DISPATCH_QUEUE_SERIAL);
    state = 0;
    __block long long captured = 10;
    dispatch_async(queue, ^{ state = state * 10 + 1; captured += 5; });
    dispatch_async(queue, ^{ state = state * 10 + 2; captured += 2; });
    dispatch_sync(queue, ^{ state = state * 10 + 3; });
    dispatch_release(queue);
    return state * 100 + captured;
}

void ProbeDispatchEnqueue(long long count) {
    dispatch_queue_t queue = dispatch_queue_create("probe.async", DISPATCH_QUEUE_SERIAL);
    state = 0;
    for (long long index = 1; index <= count; ++index) {
        dispatch_async(queue, ^{ state += index; });
    }
    dispatch_release(queue);
}

void ProbeDispatchEnqueueUI(UILabel *label, long long count) {
    state = 0;
    for (long long index = 1; index <= count; ++index) {
        dispatch_async(dispatch_get_main_queue(), ^{ state += index; });
    }
    dispatch_async(dispatch_get_main_queue(), ^{ label.text = @"Async callbacks completed"; });
}

void ProbeDispatchDeadlock(void) {
    dispatch_sync(dispatch_get_main_queue(), ^{ state = -1; });
}

void ProbeDispatchTargetDeadlock(void) {
    dispatch_queue_t queue = dispatch_queue_create("probe.target", DISPATCH_QUEUE_SERIAL);
    dispatch_set_target_queue(queue, dispatch_get_main_queue());
    dispatch_sync(queue, ^{ state = -2; });
}

void ProbeDispatchNestedTargetDeadlock(void) {
    dispatch_queue_t parent = dispatch_queue_create("probe.parent", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t child = dispatch_queue_create("probe.child", DISPATCH_QUEUE_SERIAL);
    dispatch_set_target_queue(child, parent);
    dispatch_sync(parent, ^{ dispatch_sync(child, ^{ state = -3; }); });
}

void ProbeDispatchTargetCycle(void) {
    dispatch_queue_t first = dispatch_queue_create("probe.cycle.first", DISPATCH_QUEUE_SERIAL);
    dispatch_queue_t second = dispatch_queue_create("probe.cycle.second", DISPATCH_QUEUE_SERIAL);
    dispatch_set_target_queue(first, second);
    dispatch_set_target_queue(second, first);
}

void ProbeDispatchEnqueueFailure(void) {
    dispatch_async(dispatch_get_main_queue(), ^{ __builtin_trap(); });
}
