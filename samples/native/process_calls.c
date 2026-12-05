// The working directory, file creation mask, file calls by descriptor, process
// identity, and the proc_info queries for regions and threads.
#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s errno=%d\n", __LINE__, #x, errno); return 1; } } while (0)
extern int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int size);
extern int proc_regionfilename(int pid, uint64_t address, void *buffer, uint32_t size);
extern int fdatasync(int fd);
extern int pthread_fchdir_np(int fd);
extern int ptrace(int request, pid_t pid, caddr_t address, int data);

static char cwd[1024];
static const char *here(void) { return getcwd(cwd, sizeof cwd) ? cwd : "?"; }

static int directories(const char *home) {
    char base[1024], path[1100];
    struct stat st;
    CHECK(!strcmp(here(), "/"));
    snprintf(base, sizeof base, "%s/tmp/process-calls", home);
    mkdir(base, 0755);
    CHECK(realpath(base, path) && !chdir(path) && !strcmp(here(), path));
    CHECK(!mkdir("inner", 0777) || errno == EEXIST);
    const mode_t old = umask(077);
    CHECK(old == 022);
    unlink("file");
    const int fd = open("file", O_RDWR | O_CREAT, 0666);
    CHECK(fd >= 0 && !fstat(fd, &st) && (st.st_mode & 0777) == 0600 && umask(old) == 077);

    const int inner = open("inner", O_RDONLY | O_DIRECTORY);
    CHECK(inner >= 0 && !fchdir(inner) && strlen(here()) == strlen(path) + 6 && !access("../file", R_OK) && !chdir(".."));
    CHECK(chdir("file") == -1 && errno == ENOTDIR && chdir("missing") == -1 && errno == ENOENT && fchdir(fd) == -1 && errno == ENOTDIR);
    CHECK(!pthread_fchdir_np(inner) && access("file", F_OK) == -1 && !access("../file", F_OK) && !pthread_fchdir_np(-1) && !access("file", F_OK));

    uint8_t old_stat[120];
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CHECK(!syscall(188, "file", old_stat) && *(uint16_t *)(old_stat + 8) == st.st_mode && *(uint32_t *)(old_stat + 4) == (uint32_t)st.st_ino);
    CHECK(*(int64_t *)(old_stat + 72) == st.st_size && *(int64_t *)(old_stat + 40) == st.st_mtimespec.tv_sec && *(uint32_t *)(old_stat + 12) == getuid());

    struct iovec out[2] = {{"hello ", 6}, {"world", 5}};
    CHECK(pwritev(fd, out, 2, 3) == 11 && !fstat(fd, &st) && st.st_size == 14 && lseek(fd, 0, SEEK_CUR) == 0);
    char a[4] = "", b[32] = "";
    struct iovec in[2] = {{a, 4}, {b, sizeof b}};
    CHECK(preadv(fd, in, 2, 3) == 11 && !memcmp(a, "hell", 4) && !memcmp(b, "o world", 7));
    CHECK(!fdatasync(fd) && !truncate("file", 5) && !fstat(fd, &st) && st.st_size == 5);
    CHECK(fpathconf(fd, _PC_NAME_MAX) == 255 && pathconf("file", _PC_PATH_MAX) == 1024);

    unlink("copy");
    CHECK(clonefile("file", "copy", 0) == -1 && errno == ENOTSUP && clonefile("missing", "copy", 0) == -1 && errno == ENOENT);
    CHECK(!copyfile("file", "copy", NULL, COPYFILE_ALL | COPYFILE_CLONE) && !stat("copy", &st) && st.st_size == 5);
    CHECK(!fchown(fd, getuid(), -1) && !lchown("file", -1, getgid()) && chown("file", 0, 0) == -1 && errno == EPERM);
    struct stat original;
    CHECK(!stat("file", &original) && original.st_mtimespec.tv_sec == st.st_mtimespec.tv_sec && original.st_mode == st.st_mode);
    CHECK(clonefile("file", "copy", 0) == -1 && errno == EEXIST);

    fstore_t store = {F_ALLOCATEALL, F_PEOFPOSMODE, 0, 100000, 0};
    CHECK(!fcntl(fd, F_NOCACHE, 1) && !fcntl(fd, F_RDAHEAD, 0) && !fcntl(fd, F_PREALLOCATE, &store) && store.fst_bytesalloc >= 100000);
    CHECK(!fstat(fd, &st) && st.st_size == 5);
    int ends[2];
    CHECK(!pipe(ends) && !close(ends[0]) && !fcntl(ends[1], F_SETNOSIGPIPE, 1) && fcntl(ends[1], F_GETNOSIGPIPE) == 1);
    CHECK(write(ends[1], "x", 1) == -1 && errno == EPIPE && !close(ends[1]));

    struct attrlist list = {.bitmapcount = ATTR_BIT_MAP_COUNT, .fileattr = ATTR_FILE_DATALENGTH};
    struct { uint32_t size; off_t length; } __attribute__((packed, aligned(4))) found = {0};
    const int parent = open(".", O_RDONLY);
    CHECK(!getattrlistat(parent, "copy", &list, &found, sizeof found, 0) && found.length == 5);
    close(parent);
    close(inner);
    CHECK(!unlink("copy") && !unlink("file") && !rmdir("inner") && !chdir("/") && !rmdir(base));
    return 0;
}

static int identity(void) {
    CHECK(fork() == -1 && errno == EPERM);
    int status;
    CHECK(waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
    CHECK(!setuid(getuid()) && setuid(0) == -1 && errno == EPERM && !setgid(getgid()));
    gid_t groups[16];
    CHECK(getgroups(0, NULL) >= 1 && getgroups(16, groups) >= 1 && groups[0] == getgid());
    CHECK(getpgrp() == getpgid(0) && getsid(0) >= 0);
    CHECK(getdtablesize() >= 256);
    errno = 0;
    CHECK(getpriority(PRIO_PROCESS, 0) == 0 && !errno && !setpriority(PRIO_PROCESS, 0, 5) && getpriority(PRIO_PROCESS, 0) == 5);
    CHECK(setpriority(PRIO_PROCESS, 0, 0) == -1 && errno == EACCES);
    struct itimerval timer, zero = {0};
    CHECK(!getitimer(ITIMER_REAL, &timer) && !timer.it_value.tv_sec && !setitimer(ITIMER_REAL, &zero, NULL));
    CHECK(!ptrace(31, 0, NULL, 0)); // PT_DENY_ATTACH
    // Lists of processes: an App sees itself.
    struct kinfo_proc found[8];
    const int lists[][4] = {{CTL_KERN, KERN_PROC, KERN_PROC_ALL, 0}, {CTL_KERN, KERN_PROC, KERN_PROC_UID, (int)getuid()},
                            {CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid()}, {CTL_KERN, KERN_PROC, KERN_PROC_PGRP, getpgrp()}};
    size_t size;
    for (int i = 0; i < 4; ++i) {
        int query[4];
        memcpy(query, lists[i], sizeof query);
        CHECK(!sysctl(query, 4, NULL, &size, NULL, 0) && size == 6 * sizeof found[0]);
        CHECK(!sysctl(query, 4, found, &size, NULL, 0) && size == sizeof found[0] && found[0].kp_proc.p_pid == getpid());
        size = 10;
        CHECK(sysctl(query, 4, found, &size, NULL, 0) == -1 && errno == ENOMEM);
    }
    size = sizeof found;
    CHECK(!sysctlbyname("kern.proc.all", found, &size, NULL, 0) && size == sizeof found[0]);
    int nobody[4] = {CTL_KERN, KERN_PROC, KERN_PROC_UID, 0}, session[4] = {CTL_KERN, KERN_PROC, KERN_PROC_SESSION, 0};
    size = sizeof found;
    CHECK(!sysctl(nobody, 4, found, &size, NULL, 0) && !size);
    CHECK(sysctl(session, 4, found, &size, NULL, 0) == -1 && errno == ENOENT);
    sigset_t pending;
    CHECK(!sigpending(&pending) && !pending);
    return 0;
}

static int queries(const char *program, const char *home) {
    const pid_t pid = getpid();
    char path[1100], real[1024];
    CHECK(realpath(program, real) != NULL);
    CHECK(proc_regionfilename(pid, (uintptr_t)&here, path, sizeof path) > 0);
    const char *name = strrchr(real, '/');
    CHECK(strstr(path, name));

    struct { uint64_t start, size; char path[1024]; } region;
    CHECK(proc_pidinfo(pid, 31, (uintptr_t)&here, &region, sizeof region) == sizeof region);
    CHECK(region.start <= (uintptr_t)&here && (uintptr_t)&here < region.start + region.size && strstr(region.path, name));
    CHECK(proc_pidinfo(pid, 31, 0, &region, 8) <= 0 && errno == ENOMEM);

    // A mapped file after an address is found, with the private memory in between.
    snprintf(path, sizeof path, "%s/tmp/mapped", home);
    const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 16384));
    void *map = mmap(NULL, 16384, PROT_READ, MAP_PRIVATE, fd, 0);
    CHECK(map != MAP_FAILED && proc_pidinfo(pid, 31, (uintptr_t)map, &region, sizeof region) == sizeof region);
    CHECK(region.start == (uintptr_t)map && region.size == 16384 && strstr(region.path, "/tmp/mapped"));
    CHECK(!munmap(map, 16384) && !close(fd) && !unlink(path));

    uint64_t threads[64];
    const int bytes = proc_pidinfo(pid, 28, 0, threads, sizeof threads); // PROC_PIDLISTTHREADIDS
    uint64_t self;
    CHECK(bytes >= 8 && !pthread_threadid_np(NULL, &self) && threads[0] == self);
    struct { uint64_t user, system; int32_t usage, policy, state, flags, sleep, current, priority, maximum; char name[64]; } info;
    pthread_setname_np("first");
    CHECK(proc_pidinfo(pid, 15, self, &info, sizeof info) == sizeof info && !strcmp(info.name, "first") && info.state == TH_STATE_RUNNING);
    uint32_t platform = 0;
    CHECK(proc_pidinfo(pid, 30, 0, &platform, sizeof platform) == 4 && platform == 2);
    uint8_t directory[2352];
    CHECK(proc_pidinfo(pid, 9, 0, directory, sizeof directory) == sizeof directory && !strcmp((char *)directory + 152, "/"));
    return 0;
}

int main(int argc, char **argv) {
    (void)argc;
    const char *home = getenv("HOME");
    if (!home || directories(home) || queries(argv[0], home) || identity()) return 1;
    puts("process calls OK");
    return 0;
}
