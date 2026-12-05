// chflags/fchflags of the writable data volume (xnu-10002.81.5 vfs_syscalls.c).
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    const char *home = getenv("HOME");
    char path[512], link_path[512];
    if (!home) return 1;
    snprintf(path, sizeof path, "%s/tmp/flags", home);
    snprintf(link_path, sizeof link_path, "%s/tmp/missing", home);
    int fd = open(path, O_CREAT | O_RDWR, 0600);
    struct stat before, after;
    if (fd < 0 || fstat(fd, &before) || before.st_flags) return 2;
    usleep(2000);
    if (chflags(path, 0) || stat(path, &after) || after.st_flags) return 3;
    if (after.st_ctimespec.tv_sec == before.st_ctimespec.tv_sec && after.st_ctimespec.tv_nsec == before.st_ctimespec.tv_nsec) return 4;
    if (fchflags(fd, 0)) return 5;
    if (!chflags(link_path, 0) || errno != ENOENT) return 6;
    if (!chflags("/System/Library/CoreServices/SystemVersion.plist", 0) || errno != EROFS) return 7;
    if (!fchflags(99, 0) || errno != EBADF) return 8;
    puts("file flags cleared, ctime advanced, read-only volume and missing vnode rejected");
    return 0;
}
