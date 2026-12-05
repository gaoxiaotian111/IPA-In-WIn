#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>

static NSOperationQueue *queue;
static long long state, capturedResult, matchedQueue;

long long ProbeOperationsSetup(void) {
    state = capturedResult = matchedQueue = 0;
    queue = [NSOperationQueue new];
    queue.name = @"probe.operations";
    queue.maxConcurrentOperationCount = 1;
    dispatch_queue_t underlying = dispatch_queue_create("probe.underlying", DISPATCH_QUEUE_SERIAL);
    queue.underlyingQueue = underlying;
    long long result = [queue.name isEqualToString:@"probe.operations"];
    result |= (queue.maxConcurrentOperationCount == 1) << 1;
    result |= (queue.underlyingQueue == underlying) << 2;
    dispatch_release(underlying);
    return result;
}

void ProbeOperationsEnqueue(void) {
    __block long long capture = 10;
    [queue addOperationWithBlock:^{ state = state * 10 + 1; capture += 1; }];
    [queue addOperationWithBlock:^{ state = state * 10 + 2; capture += 2; }];
    [queue addOperationWithBlock:^{
        state = state * 10 + 3;
        capture += 3;
        capturedResult = capture;
        matchedQueue = [NSOperationQueue currentQueue] == queue;
    }];
}

long long ProbeOperationsState(void) { return state; }
long long ProbeOperationsCapture(void) { return capturedResult; }
long long ProbeOperationsCurrentMatched(void) { return matchedQueue; }
long long ProbeOperationsCount(void) { return queue.operationCount; }
long long ProbeOperationsIsMain(void) { return [NSOperationQueue currentQueue] == [NSOperationQueue mainQueue]; }

void ProbeOperationsEnqueueMain(void) {
    [[NSOperationQueue mainQueue] addOperationWithBlock:^{
        state = 77;
        matchedQueue = [NSOperationQueue currentQueue] == [NSOperationQueue mainQueue];
    }];
}

void ProbeOperationsBadLimit(void) { queue.maxConcurrentOperationCount = -2; }
void ProbeOperationsChangeBusyQueue(void) { queue.underlyingQueue = dispatch_get_main_queue(); }
void ProbeOperationsUnsupported(void) { [queue cancelAllOperations]; }
void ProbeOperationsEnqueueFailure(void) { [queue addOperationWithBlock:^{ __builtin_trap(); }]; }
void ProbeOperationsSuspend(void) { queue.suspended = YES; }
void ProbeOperationsResume(void) { queue.suspended = NO; }
long long ProbeOperationsSuspended(void) { return queue.isSuspended; }
void ProbeOperationsZeroLimit(void) { queue.maxConcurrentOperationCount = 0; }
void ProbeOperationsRestoreLimit(void) { queue.maxConcurrentOperationCount = 1; }
