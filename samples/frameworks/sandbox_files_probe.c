#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

const unsigned long ProbeSandboxFilesLayout[] = {
    O_RDONLY, O_WRONLY, O_RDWR, O_CREAT, O_EXCL, O_TRUNC, O_APPEND, O_DIRECTORY,
    ENOENT, EACCES, EBADF, EISDIR, ENOTDIR, EROFS, EINVAL, EFAULT, EEXIST, ENOTEMPTY, EXDEV,
    sizeof(struct stat), offsetof(struct stat, st_mode), offsetof(struct stat, st_size),
    offsetof(struct stat, st_ino), S_IFREG, S_IFDIR
};
static unsigned char buffer[8192];
static struct stat metadata;

int ProbeSandboxFilesOpen(const char *path, int flags) { errno = 0; return open(path, flags, 0600); }
ssize_t ProbeSandboxFilesWrite(int fd, const void *bytes, size_t count) { errno = 0; return write(fd, bytes, count); }
ssize_t ProbeSandboxFilesRead(int fd, size_t count) { errno = 0; return read(fd, buffer, count); }
ssize_t ProbeSandboxFilesPread(int fd, size_t count, off_t offset) { errno = 0; return pread(fd, buffer, count, offset); }
off_t ProbeSandboxFilesSeek(int fd, off_t offset, int whence) { errno = 0; return lseek(fd, offset, whence); }
int ProbeSandboxFilesClose(int fd) { errno = 0; return close(fd); }
int ProbeSandboxFilesStat(const char *path) { errno = 0; return stat(path, &metadata); }
int ProbeSandboxFilesFstat(int fd) { errno = 0; return fstat(fd, &metadata); }
int ProbeSandboxFilesAccess(const char *path, int mode) { errno = 0; return access(path, mode); }
int ProbeSandboxFilesMkdir(const char *path) { errno = 0; return mkdir(path, 0700); }
int ProbeSandboxFilesUnlink(const char *path) { errno = 0; return unlink(path); }
int ProbeSandboxFilesRename(const char *from, const char *to) { errno = 0; return rename(from, to); }
int ProbeSandboxFilesRmdir(const char *path) { errno = 0; return rmdir(path); }
int ProbeSandboxFilesErrno(void) { return errno; }
const unsigned char *ProbeSandboxFilesBuffer(void) { return buffer; }
const struct stat *ProbeSandboxFilesMetadata(void) { return &metadata; }
