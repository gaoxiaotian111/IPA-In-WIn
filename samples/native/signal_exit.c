// xnu-10002.81.5 bsd/kern/kern_sig.c psignal_internal and postsig_locked: a
// signal whose default action is to terminate ends every thread of its process.
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void *sender(void *number) {
    kill(getpid(), (int)(long)number);
    _exit(83);
}

static void at_exit(void) { puts("atexit ran"); fflush(stdout); }

int main(int argc, char **argv) {
    const int number = argc == 2 && !strcmp(argv[1], "term") ? SIGTERM : SIGKILL;
    sigset_t all;
    sigfillset(&all);
    // SIGKILL can be neither blocked nor given another action.
    if (number == SIGKILL && (sigprocmask(SIG_SETMASK, &all, NULL) ||
                              signal(SIGKILL, SIG_IGN) != SIG_ERR || errno != EINVAL)) return 81;
    atexit(at_exit);
    puts("sending");
    fflush(stdout);
    pthread_t worker;
    if (pthread_create(&worker, NULL, sender, (void*)(long)number)) return 82;
    for (;;) pause();
}
