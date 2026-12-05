// xnu-10002.81.5 bsd/sys/proc_info.h proc_bsdinfo (the local device SDK
// exports proc_pidinfo but does not ship this private header).
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

extern int proc_pidinfo(int, int, uint64_t, void *, int);
struct bsd_info {
    uint32_t flags, status, xstatus, pid, ppid, uid, gid, ruid, rgid, svuid, svgid, reserved;
    char comm[16], name[32];
    uint32_t nfiles, pgid, jobc, tdev, tpgid;
    int32_t nice;
    uint64_t sec, usec;
};
_Static_assert(sizeof(struct bsd_info) == 136, "arm64 proc_bsdinfo");
struct task_info {
    uint64_t virtual_size, resident_size, user, system, threads_user, threads_system;
    int32_t policy, faults, pageins, cow, sent, received, mach, unix_calls, csw, threads, runnable, priority;
};
struct task_all { struct bsd_info bsd; struct task_info task; };
_Static_assert(sizeof(struct task_all) == 232, "arm64 proc_taskallinfo");

int main(void) {
    struct bsd_info a = {0}, b = {0};
    int pid = getpid();
    struct timeval now;
    if (gettimeofday(&now, NULL) || proc_pidinfo(pid, 3, 0, &a, sizeof a) != sizeof a ||
        a.pid != (unsigned)pid || a.uid != getuid() || a.gid != getgid() ||
        a.status != 2 || a.flags != 0x4010 || a.tdev != UINT32_MAX ||
        strcmp(a.comm, "NativeProcessBs") || strcmp(a.name, "NativeProcessBsdInfo") ||
        !a.sec || a.usec >= 1000000 || a.sec > (uint64_t)now.tv_sec ||
        (a.sec == (uint64_t)now.tv_sec && a.usec > (uint64_t)now.tv_usec)) return 1;
    if (a.nfiles != 25) return 2;
    int fds[26];
    for (unsigned i = 0; i < 26; ++i)
        if ((fds[i] = kqueue()) < 0) return 3;
    if (proc_pidinfo(pid, 3, 0, &b, sizeof b) != sizeof b || b.nfiles != 50) return 4;
    for (unsigned i = 0; i < 26; ++i) if (close(fds[i])) return 5;
    if (proc_pidinfo(pid, 3, 0, &b, sizeof b) != sizeof b || b.nfiles != 50 ||
        a.sec != b.sec || a.usec != b.usec) return 6;
    if (proc_pidinfo(pid, 3, 0, &b, sizeof b - 1) != 0 || errno != ENOMEM ||
        proc_pidinfo(pid + 1, 3, 0, &b, sizeof b) != 0 || errno != ESRCH ||
        proc_pidinfo(pid, 3, 0, (void *)1, sizeof b) != 0 || errno != EFAULT) return 7;
    struct task_all all = {0};
    if (proc_pidinfo(pid, 2, 0, &all, sizeof all) != sizeof all || all.bsd.pid != (unsigned)pid ||
        all.bsd.sec != a.sec || !all.task.virtual_size || !all.task.resident_size ||
        all.task.user < all.task.threads_user || all.task.system < all.task.threads_system ||
        all.task.policy != 1 || all.task.priority != 31 || all.task.threads < 1 ||
        all.task.runnable < 1 || all.task.runnable > all.task.threads || !all.task.unix_calls) return 8;
    if (proc_pidinfo(pid, 2, 0, &all, sizeof all - 1) != 0 || errno != ENOMEM ||
        proc_pidinfo(pid + 1, 2, 0, &all, sizeof all) != 0 || errno != ESRCH) return 9;
    puts("proc_bsdinfo size=136 names=15/20 fd-capacity=25/50/50 errors=12,3,14");
    return 0;
}
