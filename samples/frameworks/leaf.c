#include <pthread.h>

long long ProbeLeafState;
long long AuditCoalesced = 29;
long long *volatile ProbeLeafPointer = &ProbeLeafState;

__attribute__((constructor))
static void initializeLeaf(void) {
    pthread_mutexattr_t attr;
    pthread_mutex_t mutex;
    int error = pthread_mutexattr_init(&attr);
    error |= pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    error |= pthread_mutex_init(&mutex, &attr);
    error |= pthread_mutex_lock(&mutex);
    error |= pthread_mutex_lock(&mutex);
    error |= pthread_mutex_unlock(&mutex);
    error |= pthread_mutex_unlock(&mutex);
    error |= pthread_mutex_destroy(&mutex);
    error |= pthread_mutexattr_destroy(&attr);
    ProbeLeafState = error ? -100 : 7;
}

long long ProbeLeafCompute(long long input) {
    return input * 3 + *ProbeLeafPointer;
}
