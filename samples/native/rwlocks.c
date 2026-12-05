#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

enum { readers = 3, writers = 2, rounds = 200 };
static pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int attempted_reads, holding_reads, attempted_writes, release_reads;
static _Atomic int active_readers, active_writers, updates, mirror, errors;

static void read_pair(void) {
    atomic_fetch_add(&active_readers, 1);
    if (atomic_load(&active_writers) || atomic_load(&updates) != atomic_load(&mirror))
        atomic_fetch_add(&errors, 1);
    atomic_fetch_sub(&active_readers, 1);
}

static void *reader(void *unused) {
    if (pthread_rwlock_tryrdlock(&rw) != EBUSY) return (void *)1;
    pthread_mutex_lock(&gate);
    ++attempted_reads;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&gate);
    if (pthread_rwlock_rdlock(&rw)) return (void *)2;
    pthread_mutex_lock(&gate);
    ++holding_reads;
    pthread_cond_broadcast(&changed);
    while (!release_reads) pthread_cond_wait(&changed, &gate);
    pthread_mutex_unlock(&gate);
    read_pair();
    if (pthread_rwlock_unlock(&rw)) return (void *)3;
    for (int i = 0; i < rounds; ++i) {
        if (pthread_rwlock_rdlock(&rw)) return (void *)4;
        read_pair();
        if (pthread_rwlock_unlock(&rw)) return (void *)5;
    }
    return NULL;
}

static void *writer(void *unused) {
    if (pthread_rwlock_trywrlock(&rw) != EBUSY) return (void *)1;
    pthread_mutex_lock(&gate);
    ++attempted_writes;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&gate);
    for (int i = 0; i < rounds; ++i) {
        if (pthread_rwlock_wrlock(&rw)) return (void *)2;
        if (atomic_fetch_add(&active_writers, 1) || atomic_load(&active_readers)) atomic_fetch_add(&errors, 1);
        atomic_store(&mirror, atomic_fetch_add(&updates, 1) + 1);
        atomic_fetch_sub(&active_writers, 1);
        if (pthread_rwlock_unlock(&rw)) return (void *)3;
    }
    return NULL;
}

int main(void) {
    pthread_t threads[readers + writers];
    if (pthread_rwlock_wrlock(&rw)) return 1;
    for (int i = 0; i < readers; ++i)
        if (pthread_create(&threads[i], NULL, reader, NULL)) return 2;
    pthread_mutex_lock(&gate);
    while (attempted_reads != readers) pthread_cond_wait(&changed, &gate);
    if (pthread_rwlock_unlock(&rw)) return 3;
    while (holding_reads != readers) pthread_cond_wait(&changed, &gate);
    for (int i = readers; i < readers + writers; ++i)
        if (pthread_create(&threads[i], NULL, writer, NULL)) return 4;
    while (attempted_writes != writers) pthread_cond_wait(&changed, &gate);
    release_reads = 1;
    pthread_cond_broadcast(&changed);
    pthread_mutex_unlock(&gate);
    for (int i = 0; i < readers + writers; ++i) {
        void *result = NULL;
        if (pthread_join(threads[i], &result) || result) return 5;
    }
    if (pthread_rwlock_destroy(&rw)) return 6;
    printf("rwlock concurrent_readers=%d writes=%d mirror=%d conflicts=%d\n",
           holding_reads, (int)updates, (int)mirror, (int)errors);
    return updates == writers * rounds && updates == mirror && errors == 0 ? 0 : 7;
}
