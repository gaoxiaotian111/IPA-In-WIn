#include <sys/types.h>
#include <sys/sysctl.h>
#include <sys/proc.h>
#include <sys/time.h>
#include <mach/machine.h>
#include <stddef.h>
#include <unistd.h>
#include <errno.h>
#include <string.h>

/* Exercise dyld weak resolution as used by optional SDK system imports. */
extern int sysctl(int *, u_int, void *, size_t *, void *, size_t) __attribute__((weak_import));
extern int sysctlbyname(const char *, void *, size_t *, void *, size_t) __attribute__((weak_import));
extern uintptr_t __stack_chk_guard;
extern void __stack_chk_fail(void) __attribute__((noreturn));

uintptr_t ProbeSystemStackGuard(void) { return __stack_chk_guard; }
void ProbeSystemStackFailure(void) { __stack_chk_fail(); }
int ProbeSystemWeakAvailability(void) { return (sysctl != 0) | ((sysctlbyname != 0) << 1); }

#define OFFSET(field) offsetof(struct kinfo_proc, field)
const unsigned long ProbeSystemLayout[] = {
    sizeof(struct kinfo_proc), sizeof(struct extern_proc),
    OFFSET(kp_proc.p_starttime), OFFSET(kp_proc.p_flag), OFFSET(kp_proc.p_stat),
    OFFSET(kp_proc.p_pid), OFFSET(kp_proc.p_oppid), OFFSET(kp_proc.p_comm),
    sizeof(((struct kinfo_proc *)0)->kp_proc.p_comm),
    OFFSET(kp_eproc.e_ppid), OFFSET(kp_eproc.e_pgid), OFFSET(kp_eproc.e_tdev),
    OFFSET(kp_eproc.e_pcred.p_ruid), OFFSET(kp_eproc.e_pcred.p_svuid),
    OFFSET(kp_eproc.e_pcred.p_rgid), OFFSET(kp_eproc.e_pcred.p_svgid),
    OFFSET(kp_eproc.e_ucred.cr_ref), OFFSET(kp_eproc.e_ucred.cr_uid),
    OFFSET(kp_eproc.e_ucred.cr_ngroups), OFFSET(kp_eproc.e_ucred.cr_groups),
    P_LP64, P_TRACED, SRUN, ENOMEM, EINVAL, EFAULT, ENOENT, EPERM, ENOTSUP,
    CTL_KERN, KERN_PROC, KERN_PROC_PID, CPU_TYPE_ARM64
};

static struct kinfo_proc process;
static size_t returnedLength;

int ProbeSystemQuery(int pid, size_t capacity, int sizeOnly) {
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, pid < 0 ? getpid() : pid};
    returnedLength = capacity;
    memset(&process, 0xa5, sizeof(process));
    errno = 0;
    return sysctl(mib, 4, sizeOnly ? 0 : &process, &returnedLength, 0, 0);
}

const struct kinfo_proc *ProbeSystemProcess(void) { return &process; }
size_t ProbeSystemReturnedLength(void) { return returnedLength; }
int ProbeSystemErrno(void) { return errno; }
int ProbeSystemPID(void) { return getpid(); }
int ProbeSystemPPID(void) { return getppid(); }

int ProbeSystemCheckIdentity(void) {
    if (ProbeSystemQuery(-1, sizeof(process), 0)) return -1;
    int result = 0;
    if (process.kp_proc.p_pid == getpid()) result |= 1;
    if (process.kp_eproc.e_ppid == getppid()) result |= 2;
    if (process.kp_eproc.e_pcred.p_ruid == getuid()) result |= 4;
    if (process.kp_eproc.e_ucred.cr_uid == geteuid()) result |= 8;
    if (process.kp_eproc.e_pcred.p_rgid == getgid()) result |= 16;
    if (process.kp_eproc.e_ucred.cr_groups[0] == getegid()) result |= 32;
    if (process.kp_proc.p_stat == SRUN) result |= 64;
    if (process.kp_proc.p_flag & P_LP64) result |= 128;
    return result;
}

int ProbeSystemBadMIB(int which) {
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()};
    returnedLength = sizeof(process);
    errno = 0;
    if (which == 0) return sysctl(mib, 2, &process, &returnedLength, 0, 0);
    if (which == 1) { mib[2] = 999; return sysctl(mib, 4, &process, &returnedLength, 0, 0); }
    if (which == 2) return sysctl(mib, 4, &process, &returnedLength, &process, 1);
    if (which == 3) return sysctl(mib, 4, &process, 0, 0, 0);
    return sysctl(0, 4, &process, &returnedLength, 0, 0);
}

long long ProbeSystemHardware(int which, int byName) {
    const int ids[] = {HW_NCPU, HW_PAGESIZE, HW_MEMSIZE, HW_BYTEORDER};
    const char *names[] = {"hw.ncpu", "hw.pagesize", "hw.memsize", "hw.byteorder"};
    int mib[] = {CTL_HW, ids[which]};
    unsigned long long value = 0;
    size_t length = which == 2 ? 8 : 4;
    errno = 0;
    int status = byName ? sysctlbyname(names[which], &value, &length, 0, 0)
                        : sysctl(mib, 2, &value, &length, 0, 0);
    return status ? -errno : (long long)value;
}
