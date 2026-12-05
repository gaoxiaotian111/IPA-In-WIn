#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

// xnu-10002.81.5 bsd/sys/resource.h and 21D61 libsystem_kernel's syscall 446.
extern int proc_rlimit_control(pid_t, int, void *);
int main(void) {
    struct { uint32_t flags; int32_t rate; } state = {7, 99};
    if (proc_rlimit_control(-1, 1, &state) || state.flags != 2 || state.rate != -1) return 1;
    state.rate = 31;
    if (proc_rlimit_control(getpid(), 1, &state) || state.flags != 2 || state.rate != 31) return 2;
    state.flags = 4;
    if (proc_rlimit_control(getpid(), 1, &state) || state.flags != 2 || state.rate != -1) return 3;
    if (proc_rlimit_control(-1, 1, NULL) != -1 || errno != EFAULT) return 4;
    if (proc_rlimit_control(0x7ffffffe, 0, NULL) != -1 || errno != ESRCH) return 5;
    if (proc_rlimit_control(-1, 99, NULL) != -1 || errno != EINVAL) return 6;
    state.flags = 1; state.rate = 0;
    if (proc_rlimit_control(-1, 1, &state) != -1 || errno != EINVAL) return 7;
    puts("wakeups monitor disabled, query precedence, ESRCH/EFAULT/EINVAL verified");
    return 0;
}
