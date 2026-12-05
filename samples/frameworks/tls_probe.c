#include <pthread.h>
#include <stdint.h>
#include <errno.h>

static uintptr_t *tsd(void) {
    uintptr_t value;
    __asm__ volatile("mrs %0, tpidrro_el0" : "=r"(value));
    return (uintptr_t *)(value & ~(uintptr_t)7);
}
uintptr_t ProbeTLSBase(void) { return (uintptr_t)tsd(); }
uintptr_t ProbeTLSSelf(void) { return (uintptr_t)pthread_self(); }
uintptr_t ProbeTLSDirectSelf(void) { return tsd()[0]; }
uintptr_t ProbeTLSErrno(void) { return (uintptr_t)&errno; }
uintptr_t ProbeTLSDirectErrno(void) { return tsd()[1]; }
uintptr_t ProbeTLSCreate(void) {
    pthread_key_t key = (pthread_key_t)-1;
    if (pthread_key_create(&key, 0)) return (uintptr_t)-1;
    return key;
}
int ProbeTLSDelete(uintptr_t key) { return pthread_key_delete(key); }
int ProbeTLSSet(uintptr_t key, uintptr_t value) { return pthread_setspecific(key, (void *)value); }
uintptr_t ProbeTLSGet(uintptr_t key) { return (uintptr_t)pthread_getspecific(key); }
uintptr_t ProbeTLSDirectGet(uintptr_t key) { return tsd()[key]; }
void ProbeTLSDirectSet(uintptr_t key, uintptr_t value) { tsd()[key] = value; }
void ProbeTLSDirectSetErrno(int value) { *(int *)tsd()[1] = value; }
int ProbeTLSReadErrno(void) { return errno; }
