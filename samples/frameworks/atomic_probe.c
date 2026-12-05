#include <stdint.h>
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define OSATOMIC_DEPRECATED 0
#define OSSPINLOCK_DEPRECATED 0
#include <libkern/OSAtomic.h>

int32_t ProbeAtomicAdd32(int32_t value, int32_t *p) { return OSAtomicAdd32(value, p); }
int64_t ProbeAtomicAdd64(int64_t value, int64_t *p) { return OSAtomicAdd64Barrier(value, p); }
int32_t ProbeAtomicIncrement(int32_t *p) { return OSAtomicIncrement32Barrier(p); }
int32_t ProbeAtomicDecrement(int32_t *p) { return OSAtomicDecrement32(p); }
int32_t ProbeAtomicOr(uint32_t value, uint32_t *p) { return OSAtomicOr32(value, p); }
int32_t ProbeAtomicAnd(uint32_t value, uint32_t *p) { return OSAtomicAnd32OrigBarrier(value, p); }
int32_t ProbeAtomicXor(uint32_t value, uint32_t *p) { return OSAtomicXor32Orig(value, p); }
int ProbeAtomicCAS32(int32_t old, int32_t value, int32_t *p) { return OSAtomicCompareAndSwapIntBarrier(old, value, p); }
int ProbeAtomicCAS64(int64_t old, int64_t value, int64_t *p) { return OSAtomicCompareAndSwap64(old, value, p); }
int ProbeAtomicCASPointer(void *old, void *value, void **p) { return OSAtomicCompareAndSwapPtrBarrier(old, value, p); }
int ProbeAtomicSet(uint32_t bit, void *p) { return OSAtomicTestAndSetBarrier(bit, p); }
int ProbeAtomicClear(uint32_t bit, void *p) { return OSAtomicTestAndClear(bit, p); }
int ProbeAtomicTry(OSSpinLock *p) { return OSSpinLockTry(p); }
void ProbeAtomicLock(OSSpinLock *p) { OSSpinLockLock(p); }
void ProbeAtomicUnlock(OSSpinLock *p) { OSSpinLockUnlock(p); }
void ProbeAtomicBarrier(void) { OSMemoryBarrier(); }
int32_t ProbeAtomicInline(int32_t *p) { return __atomic_add_fetch(p, 7, __ATOMIC_SEQ_CST); }
int64_t ProbeAtomicSigned32(int32_t *p) { return OSAtomicAdd32(-1, p); }
uint64_t ProbeAtomicLoop(uint32_t iterations, int32_t *p) {
    uint64_t total = 0;
    for (uint32_t index = 0; index < iterations; index++) total += (uint32_t)OSAtomicAdd32Barrier(1, p);
    return total;
}
