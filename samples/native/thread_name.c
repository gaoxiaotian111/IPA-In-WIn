// xnu-10002.81.5 bsd/kern/proc_info.c proc_setcontrol and
// libpthread-519 src/pthread.c pthread_{set,get}name_np.
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int __proc_info(int, int, int, uint64_t, void *, int);

static void *worker(void *unused) {
    char out[64] = {0};
    if (pthread_setname_np("worker") || pthread_getname_np(pthread_self(), out, sizeof(out)) ||
        strcmp(out, "worker")) return (void *)1;
    return NULL;
}

int main(void) {
    char name[65], out[64] = {0};
    memset(name, 'x', sizeof(name));
    name[63] = 0;
    if (pthread_setname_np(name)) return 1;
    pthread_t t;
    void *result;
    if (pthread_create(&t, NULL, worker, NULL) || pthread_join(t, &result) || result) return 2;
    name[63] = 'x';
    name[64] = 0;
    if (!pthread_setname_np(name) || errno != ENAMETOOLONG) return 3;
    name[63] = 0;
    if (pthread_getname_np(pthread_self(), out, sizeof(out)) || strcmp(out, name)) return 4;
    if (__proc_info(5, getpid() + 1, 2, 0, name, 1) != -1 || errno != EINVAL) return 5;
    if (__proc_info(5, getpid(), 2, 0, (void *)1, 1) != -1 || errno != EFAULT) return 6;
    if (pthread_setname_np("") || pthread_getname_np(pthread_self(), out, sizeof(out)) || out[0]) return 7;
    puts("pthread names main=63 worker=6 cleared=0 errors=63,22,14");
    return 0;
}
