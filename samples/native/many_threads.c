// More threads at the same time than a small table holds, all with exclusive stores.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
enum { kThreads = 600, kRounds = 200 };
static atomic_int started, go, total;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static long counter;
static void *work(void *arg) {
    (void)arg;
    atomic_fetch_add(&started, 1);
    while (!atomic_load(&go)) pthread_yield_np();
    for (int i = 0; i < kRounds; ++i) {
        atomic_fetch_add(&total, 1);
        pthread_mutex_lock(&lock);
        ++counter;
        pthread_mutex_unlock(&lock);
    }
    return NULL;
}
int main(void) {
    static pthread_t threads[kThreads];
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 65536);
    for (int round = 0; round < 2; ++round) { // identifiers are used again
        started = go = total = 0;
        counter = 0;
        for (int i = 0; i < kThreads; ++i) {
            const int error = pthread_create(&threads[i], &attributes, work, NULL);
            if (error) { printf("thread %d: error %d\n", i, error); return 1; }
        }
        while (atomic_load(&started) != kThreads) pthread_yield_np();
        atomic_store(&go, 1);
        for (int i = 0; i < kThreads; ++i) pthread_join(threads[i], NULL);
        if (total != kThreads * kRounds || counter != kThreads * kRounds) { printf("counts %d %ld\n", total, counter); return 1; }
    }
    puts("many threads OK");
    return 0;
}
