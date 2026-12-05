#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { printf("random line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
int main(void) {
    unsigned char first[1025], second[1025];
    int fd = open("/dev/urandom", O_RDONLY | O_NOCTTY | O_NONBLOCK); CHECK(fd >= 0);
    struct stat st; CHECK(fstat(fd, &st) == 0 && S_ISCHR(st.st_mode) && (st.st_mode & 0777) == 0666);
    CHECK(read(fd, first, sizeof first) == sizeof first);
    CHECK(read(fd, second, sizeof second) == sizeof second);
    CHECK(memcmp(first, second, sizeof first) != 0); // smoke check, not an entropy estimate
    CHECK(read(fd, NULL, 0) == 0);
    CHECK(read(fd, (void*)1, 1) == -1 && errno == EFAULT);
    int yes = 1; CHECK(ioctl(fd, FIONBIO, &yes) == 0);
    CHECK(read(fd, second, sizeof second) == sizeof second);
    CHECK(close(fd) == 0);
    fd = open("/dev/random", O_RDONLY); CHECK(fd >= 0);
    CHECK(fstat(fd, &st) == 0 && S_ISCHR(st.st_mode));
    CHECK(read(fd, second, sizeof second) == sizeof second && close(fd) == 0);
    fd = open("/dev/urandom", O_WRONLY); CHECK(fd >= 0);
    CHECK(read(fd, second, 1) == -1 && errno == EBADF);
    CHECK(write(fd, first, 1) == -1 && errno == EPERM && close(fd) == 0);
    fd = open("/dev/random", O_RDWR); CHECK(fd >= 0);
    struct iovec parts[2] = {{first, 100}, {second, 24}};
    CHECK(write(fd, first, sizeof first) == sizeof first && writev(fd, parts, 2) == 124 && write(fd, NULL, 0) == 0);
    CHECK(write(fd, (void*)1, 1) == -1 && errno == EFAULT && read(fd, second, 16) == 16 && close(fd) == 0);
    puts("random character devices, independent reads, flags and errors verified");
    return 0;
}
