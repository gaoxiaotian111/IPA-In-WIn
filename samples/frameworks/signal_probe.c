#include <signal.h>
#include <pthread.h>
#include <unistd.h>
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <string.h>

#undef sigemptyset
#undef sigfillset
#undef sigaddset
#undef sigdelset
#undef sigismember

static struct sigaction previous;
static sigset_t old_mask, pending;
static volatile sig_atomic_t calls, last_signal, nested_depth, max_depth;
static volatile sig_atomic_t self_blocked, peer_blocked, reraised;

const uint64_t ProbeSignalLayout[] = {
    sizeof(struct sigaction), offsetof(struct sigaction, sa_handler),
    offsetof(struct sigaction, sa_mask), offsetof(struct sigaction, sa_flags), sizeof(sigset_t),
    SIGPIPE, SIGKILL, SIGSTOP, SIGUSR1, SIGUSR2, SIG_BLOCK, SIG_UNBLOCK, SIG_SETMASK,
    SA_RESTART, SA_RESETHAND, SA_NODEFER, SA_SIGINFO, SA_ONSTACK, EINVAL, EFAULT, ESRCH, ENOTSUP,
    (uintptr_t)SIG_DFL, (uintptr_t)SIG_IGN, (uintptr_t)SIG_ERR
};

static void handler(int number) {
    sigset_t mask;
    ++calls;
    last_signal = number;
    ++nested_depth;
    if (nested_depth > max_depth) max_depth = nested_depth;
    sigprocmask(SIG_BLOCK, NULL, &mask);
    self_blocked = sigismember(&mask, number);
    peer_blocked = sigismember(&mask, SIGUSR2);
    if (reraised) {
        reraised = 0;
        raise(number);
    }
    --nested_depth;
}

uintptr_t ProbeSignalHandler(void) { return (uintptr_t)&handler; }
void ProbeSignalReset(void) { calls = last_signal = nested_depth = max_depth = self_blocked = peer_blocked = reraised = 0; }
long long ProbeSignalState(int field) {
    if (field == 0) return calls;
    if (field == 1) return last_signal;
    if (field == 2) return max_depth;
    if (field == 3) return self_blocked;
    return peer_blocked;
}
void ProbeSignalReraise(void) { reraised = 1; }
uintptr_t ProbeSignalSet(int number, uintptr_t pointer) {
    errno = 0;
    return (uintptr_t)signal(number, (void (*)(int))pointer);
}
long long ProbeSignalAction(int number, uintptr_t pointer, uint32_t mask, int flags, int query_only) {
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    memset(&previous, 0x55, sizeof(previous));
    action.sa_handler = (void (*)(int))pointer;
    action.sa_mask = mask;
    action.sa_flags = flags;
    errno = 0;
    return sigaction(number, query_only ? NULL : &action, &previous);
}
const struct sigaction *ProbeSignalPrevious(void) { return &previous; }
long long ProbeSignalRaise(int number) { errno = 0; return raise(number); }
long long ProbeSignalKill(int pid, int number) { errno = 0; return kill(pid, number); }
int ProbeSignalPid(void) { return getpid(); }
long long ProbeSignalMask(int how, uint32_t value, int thread, int query_only) {
    sigset_t mask = value;
    old_mask = 0x55555555;
    errno = 777;
    return thread ? pthread_sigmask(how, query_only ? NULL : &mask, &old_mask)
                  : sigprocmask(how, query_only ? NULL : &mask, &old_mask);
}
uint32_t ProbeSignalOldMask(void) { return old_mask; }
uint32_t ProbeSignalPending(void) { sigpending(&pending); return pending; }
long long ProbeSignalSetOperation(int operation, int number) {
    errno = 0;
    if (operation == 0) return sigemptyset(&pending);
    if (operation == 1) return sigfillset(&pending);
    if (operation == 2) return sigaddset(&pending, number);
    if (operation == 3) return sigdelset(&pending, number);
    return sigismember(&pending, number);
}
uint32_t ProbeSignalSetBits(void) { return pending; }
long long ProbeSignalBadPointer(int operation) {
    errno = 0;
    if (operation == 0) return sigaction(SIGUSR1, (void *)(uintptr_t)0x123, NULL);
    if (operation == 1) return sigaction(SIGUSR1, NULL, (void *)(uintptr_t)0x123);
    if (operation == 2) return sigprocmask(SIG_BLOCK, (void *)(uintptr_t)0x123, NULL);
    if (operation == 3) return pthread_sigmask(SIG_BLOCK, (void *)(uintptr_t)0x123, NULL);
    return sigpending((void *)(uintptr_t)0x123);
}
long long ProbeSignalErrno(void) { return errno; }
