// Real libsystem_kernel named semaphore wrappers, including fd lifetime after
// unlink and a blocking wait on a different guest pthread.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <semaphore.h>
#include <stdio.h>
#include <unistd.h>

static void *wait_one(void *handle) {
    return sem_wait(handle) == 0 ? handle : NULL;
}

int main(void) {
    const char *name = "independent.semaphore";
    if (sem_open(name, 0) != SEM_FAILED || errno != ENOENT) return 1;
    sem_t *a = sem_open(name, O_CREAT | O_EXCL, 0600, 2);
    if (a == SEM_FAILED) return 2;
    if (sem_open(name, O_CREAT | O_EXCL, 0600, 1) != SEM_FAILED || errno != EEXIST) return 3;
    sem_t *b = sem_open(name, 0);
    if (b == SEM_FAILED || sem_trywait(a) || sem_trywait(b)) return 4;
    if (sem_trywait(a) != -1 || errno != EAGAIN || sem_unlink(name)) return 5;
    if (sem_open(name, 0) != SEM_FAILED || errno != ENOENT) return 6;
    sem_t *fresh = sem_open(name, O_CREAT | O_EXCL, 0600, 1);
    if (fresh == SEM_FAILED || sem_trywait(fresh)) return 7;
    pthread_t thread;
    void *result = NULL;
    if (pthread_create(&thread, NULL, wait_one, b)) return 8;
    if (sem_post(a) || pthread_join(thread, &result) || result != b) return 9;
    if (sem_trywait(fresh) != -1 || errno != EAGAIN) return 10;
    if (sem_close(a) || sem_close(b) || sem_close(fresh) || sem_unlink(name)) return 11;
    if (sem_trywait(a) != -1 || errno != EBADF) return 12;
    puts("initial grants 2, empty EAGAIN, unlinked handles shared 1 grant, new object independent");
    return 0;
}
