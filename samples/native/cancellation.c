#include <pthread.h>
#include <stdio.h>

static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t mutex;
static int ready, cleaned, release_disabled;

static void cleanup(void *unused) {
    if (pthread_mutex_unlock(&mutex) == 0) ++cleaned;
}

static void *worker(void *arg) {
    int old;
    if (arg && pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &old)) return (void *)1;
    pthread_mutex_lock(&mutex);
    pthread_cleanup_push(cleanup, NULL);
    ready = 1;
    pthread_cond_signal(&changed);
    while (!release_disabled) {
        if (pthread_cond_wait(&changed, &mutex)) break;
        pthread_testcancel();
    }
    if (arg) {
        pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &old);
        pthread_testcancel();
    }
    pthread_cleanup_pop(1);
    return NULL;
}

int main(void) {
    pthread_mutexattr_t attr;
    if (pthread_mutexattr_init(&attr) || pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK) ||
        pthread_mutex_init(&mutex, &attr) || pthread_mutexattr_destroy(&attr)) return 7;
    int joined = 0;
    for (int disabled = 0; disabled <= 1; ++disabled) {
        pthread_t thread;
        void *result = NULL;
        pthread_mutex_lock(&mutex);
        ready = release_disabled = 0;
        if (pthread_create(&thread, NULL, worker, disabled ? &joined : NULL)) return 1;
        while (!ready) pthread_cond_wait(&changed, &mutex);
        if (pthread_cancel(thread)) return 2;
        if (disabled) {
            release_disabled = 1;
            pthread_cond_signal(&changed);
        }
        pthread_mutex_unlock(&mutex);
        if (pthread_join(thread, &result) || result != PTHREAD_CANCELED) return 3;
        ++joined;
    }
    if (pthread_mutex_trylock(&mutex) || pthread_mutex_unlock(&mutex)) return 4;
    if (pthread_cond_destroy(&changed) || pthread_mutex_destroy(&mutex)) return 5;
    printf("cancel joined=%d cleanup=%d\n", joined, cleaned);
    return cleaned == 2 ? 0 : 6;
}
