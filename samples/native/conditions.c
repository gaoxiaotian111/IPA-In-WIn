#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t progress = PTHREAD_COND_INITIALIZER, gate = PTHREAD_COND_INITIALIZER;
static int waiting, allowed[3], done;

static void *consume(void *index) {
    pthread_mutex_lock(&lock);
    ++waiting;
    pthread_cond_signal(&progress);
    while (!allowed[(long)index]) pthread_cond_wait(&gate, &lock);
    ++done;
    pthread_cond_signal(&progress);
    pthread_mutex_unlock(&lock);
    return NULL;
}

int main(void) {
    pthread_t threads[3];
    pthread_mutex_lock(&lock);
    for (int i = 0; i < 3; ++i)
        if (pthread_create(&threads[i], NULL, consume, (void *)(long)i)) return 1;
    while (waiting != 3) pthread_cond_wait(&progress, &lock);
    allowed[1] = 1;
    if (pthread_cond_signal_thread_np(&gate, threads[1])) return 2;
    while (!done) pthread_cond_wait(&progress, &lock);
    if (done != 1) return 2;
    allowed[0] = allowed[2] = 1;
    pthread_cond_broadcast(&gate);
    pthread_mutex_unlock(&lock);
    for (int i = 0; i < 3; ++i)
        if (pthread_join(threads[i], NULL)) return 3;
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline)) return 4;
    deadline.tv_nsec += 20000000;
    deadline.tv_sec += deadline.tv_nsec / 1000000000;
    deadline.tv_nsec %= 1000000000;
    pthread_mutex_lock(&lock);
    int timeout = pthread_cond_timedwait(&gate, &lock, &deadline);
    pthread_mutex_unlock(&lock);
    if (pthread_cond_destroy(&gate) || pthread_cond_destroy(&progress) || pthread_mutex_destroy(&lock)) return 5;
    printf("cond waiters=%d signalled=1 broadcast=%d timeout=%d\n", waiting, done - 1, timeout);
    return done == 3 && timeout == ETIMEDOUT ? 0 : 6;
}
