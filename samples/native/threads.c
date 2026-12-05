// Multithreaded correctness: guest threads on separate host threads update
// shared counters with exclusive load/store loops (LDAXR/STLXR), CAS loops
// and a pthread mutex. Totals must be exact.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>

#define THREADS 8
#define ITERATIONS 200000

static _Atomic long atomic_counter;
static _Atomic long cas_counter;
static long mutex_counter;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void* worker(void* arg) {
    long id = (long)arg;
    for (long i = 0; i < ITERATIONS; i++) atomic_fetch_add_explicit(&atomic_counter, 1, memory_order_relaxed);
    for (long i = 0; i < ITERATIONS / 4; i++) {
        long v = atomic_load_explicit(&cas_counter, memory_order_relaxed);
        while (!atomic_compare_exchange_weak_explicit(&cas_counter, &v, v + 1, memory_order_acq_rel,
                                                      memory_order_relaxed)) {
        }
    }
    for (long i = 0; i < ITERATIONS / 20; i++) {
        pthread_mutex_lock(&lock);
        mutex_counter++;
        pthread_mutex_unlock(&lock);
    }
    return (void*)(id * 2 + 1);
}

int main(void) {
    pthread_t threads[THREADS];
    for (long i = 0; i < THREADS; i++) {
        if (pthread_create(&threads[i], NULL, worker, (void*)i) != 0) {
            printf("pthread_create failed\n");
            return 2;
        }
    }
    long returned = 0;
    for (int i = 0; i < THREADS; i++) {
        void* r = NULL;
        pthread_join(threads[i], &r);
        returned += (long)r;
    }
    const long expect_atomic = (long)THREADS * ITERATIONS;
    const long expect_cas = (long)THREADS * (ITERATIONS / 4);
    const long expect_mutex = (long)THREADS * (ITERATIONS / 20);
    printf("atomic=%ld/%ld cas=%ld/%ld mutex=%ld/%ld returned=%ld\n", (long)atomic_counter, expect_atomic,
           (long)cas_counter, expect_cas, mutex_counter, expect_mutex, returned);
    const int ok = atomic_counter == expect_atomic && cas_counter == expect_cas && mutex_counter == expect_mutex &&
                   returned == THREADS * THREADS;
    printf(ok ? "threads ok\n" : "threads MISMATCH\n");
    return ok ? 0 : 1;
}
