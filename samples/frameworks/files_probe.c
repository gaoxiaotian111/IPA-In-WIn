#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <objc/runtime.h>
#include <objc/message.h>

#define OFFSET(field) offsetof(struct stat, field)
const unsigned long ProbeFilesLayout[] = {
    sizeof(struct stat), OFFSET(st_dev), OFFSET(st_mode), OFFSET(st_nlink),
    OFFSET(st_ino), OFFSET(st_uid), OFFSET(st_gid), OFFSET(st_rdev),
    OFFSET(st_atimespec), OFFSET(st_mtimespec), OFFSET(st_ctimespec), OFFSET(st_birthtimespec),
    OFFSET(st_size), OFFSET(st_blocks), OFFSET(st_blksize), OFFSET(st_flags),
    O_RDONLY, O_WRONLY, O_CREAT, O_NOFOLLOW, O_DIRECTORY, O_CLOEXEC,
    ENOENT, EACCES, EBADF, EISDIR, ENOTDIR, EROFS, ELOOP, EINVAL, EFAULT,
    S_IFREG, S_IFDIR, S_IFLNK
};
static unsigned char buffer[4096];
static struct stat metadata;

const char *ProbeFilesBundlePath(void) {
    id bundle = ((id (*)(id, SEL))objc_msgSend)((id)objc_getClass("NSBundle"), sel_registerName("mainBundle"));
    id path = ((id (*)(id, SEL))objc_msgSend)(bundle, sel_registerName("bundlePath"));
    return ((const char *(*)(id, SEL))objc_msgSend)(path, sel_registerName("UTF8String"));
}
int ProbeFilesOpen(const char *path, int flags) { errno = 0; return open(path, flags, 0600); }
ssize_t ProbeFilesRead(int fd, size_t count) { errno = 0; return read(fd, buffer, count); }
ssize_t ProbeFilesPread(int fd, size_t count, off_t offset) { errno = 0; return pread(fd, buffer, count, offset); }
off_t ProbeFilesSeek(int fd, off_t offset, int whence) { errno = 0; return lseek(fd, offset, whence); }
int ProbeFilesClose(int fd) { errno = 0; return close(fd); }
int ProbeFilesFstat(int fd) { errno = 0; return fstat(fd, &metadata); }
int ProbeFilesStat(const char *path, int follow) { errno = 0; return follow ? stat(path, &metadata) : lstat(path, &metadata); }
int ProbeFilesAccess(const char *path, int mode) { errno = 0; return access(path, mode); }
ssize_t ProbeFilesReadlink(const char *path, size_t count) { errno = 0; return readlink(path, (char *)buffer, count); }
int ProbeFilesErrno(void) { return errno; }
const unsigned char *ProbeFilesBuffer(void) { return buffer; }
const struct stat *ProbeFilesMetadata(void) { return &metadata; }
