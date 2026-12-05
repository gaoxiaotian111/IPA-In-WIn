// Exported functions called directly with `ipa-runner --call`:
// performance workloads and explicit failure paths.
#include <stdint.h>
#include <unistd.h>

// Same workload as samples/main.m ProbeLoop (Python runtime benchmark).
__attribute__((used, noinline, visibility("default")))
unsigned long long ProbeLoop(unsigned long long count, unsigned long long seed) {
    volatile unsigned long long state = seed;
    for (unsigned long long index = 0; index < count; index++) state = state * 1664525ULL + 1013904223ULL;
    return state;
}

// Register-only variant: measures JIT code quality without the volatile
// stack round trip.
__attribute__((used, noinline, visibility("default")))
unsigned long long ProbeLoopRegister(unsigned long long count, unsigned long long seed) {
    unsigned long long state = seed;
    for (unsigned long long index = 0; index < count; index++) {
        state = state * 6364136223846793005ULL + index;
        state ^= state >> 29;
    }
    return state;
}

// count host-function round trips (svc -> host -> ret).
__attribute__((used, noinline, visibility("default")))
unsigned long long ProbeHostCalls(unsigned long long count) {
    unsigned long long sum = 0;
    for (unsigned long long i = 0; i < count; i++) sum += (unsigned long long)getpid();
    return sum;
}

// Explicit failure paths.
__attribute__((used, noinline, visibility("default")))
int ProbeNullRead(void) { return *(volatile int*)(uintptr_t)0x10; }

extern void CFRelease(const void*);  // system symbol the runner does not provide
__attribute__((used, noinline, visibility("default")))
int ProbeMissingSymbol(void) {
    CFRelease((const void*)0x1234);
    return 1;
}

__attribute__((used, noinline, visibility("default")))
int ProbeTrap(void) {
    __builtin_trap();
}
