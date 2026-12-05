#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int expect_error(int fd, int how, int expected) {
    errno = 0;
    if (shutdown(fd, how) == -1 && errno == expected) return 1;
    printf("shutdown fd=%d how=%d errno=%d expected=%d\n", fd, how, errno, expected);
    return 0;
}

int main(void) {
    const int domains[] = {AF_INET, AF_LOCAL, AF_LOCAL};
    const int types[] = {SOCK_STREAM, SOCK_STREAM, SOCK_DGRAM};
    for (int i = 0; i < 3; ++i) {
        int fd = socket(domains[i], types[i], 0);
        int alias = dup(fd);
        if (fd < 0 || alias < 0 || close(fd) != 0) return 1;
        if (!expect_error(fd, -1, EBADF) || !expect_error(alias, -1, EINVAL) ||
            !expect_error(alias, 3, EINVAL)) return 2;
        if (!expect_error(alias, SHUT_RD, ENOTCONN) ||
            !expect_error(alias, SHUT_WR, ENOTCONN) ||
            !expect_error(alias, SHUT_RDWR, ENOTCONN) || close(alias) != 0) return 3;
    }
    int file = open("/var/tmp", O_RDONLY);
    if (file < 0 || !expect_error(file, -1, ENOTSOCK) || close(file) != 0) return 4;
    puts("shutdown descriptor, mode and disconnected socket errors verified");
    return 0;
}
