// xnu-10002.81.5 socketpair, uipc_send and soreceive on AF_LOCAL/SOCK_DGRAM.
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/event.h>
#include <unistd.h>
#include <poll.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { printf("line %d errno %d\n", __LINE__, errno); return 1; } } while (0)

int main(void) {
    int pair[2];
    CHECK(socketpair(AF_LOCAL, SOCK_DGRAM, 0, pair) == 0);
    int type = 0;
    socklen_t length = sizeof(type);
    CHECK(!getsockopt(pair[0], SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_DGRAM);
    CHECK(send(pair[0], "abcdef", 6, 0) == 6 && write(pair[0], "XY", 2) == 2);
    char data[16] = {0};
    struct iovec iov = {data, 3};
    struct sockaddr addr;
    struct msghdr msg = {0};
    msg.msg_iov = &iov; msg.msg_iovlen = 1;
    msg.msg_name = &addr; msg.msg_namelen = sizeof(addr);
    CHECK(recvmsg(pair[1], &msg, MSG_PEEK) == 3 && (msg.msg_flags & MSG_TRUNC) && !memcmp(data, "abc", 3));
    CHECK(msg.msg_namelen == sizeof(addr) && addr.sa_family == AF_LOCAL);
    msg.msg_namelen = 2;
    CHECK(recvmsg(pair[1], &msg, 0) == 3 && (msg.msg_flags & MSG_TRUNC) && msg.msg_namelen == sizeof(addr));
    CHECK(recv(pair[1], data, sizeof(data), MSG_WAITALL) == 2 && !memcmp(data, "XY", 2));
    int queue = kqueue();
    struct kevent change, ready;
    const struct timespec now = {0};
    EV_SET(&change, pair[0], EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
    CHECK(queue >= 0 && kevent(queue, &change, 1, &ready, 1, &now) == 0);
    CHECK(send(pair[1], "", 0, 0) == 0);
    CHECK(kevent(queue, NULL, 0, &ready, 1, &now) == 1 && ready.data == 0);
    struct pollfd pfd = {pair[0], POLLIN, 0};
    CHECK(poll(&pfd, 1, 0) == 1 && (pfd.revents & POLLIN));
    int bytes = 0;
    CHECK(!ioctl(pair[0], FIONREAD, &bytes) && bytes == sizeof(struct sockaddr));
    CHECK(recv(pair[0], data, sizeof(data), MSG_PEEK) == 0);
    CHECK(read(pair[0], data, sizeof(data)) == 0);
    CHECK(recv(pair[0], data, sizeof(data), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    char oversized[2049] = {0};
    CHECK(send(pair[0], oversized, sizeof(oversized), 0) == -1 && errno == EMSGSIZE);
    CHECK(send(pair[0], oversized, 2048, 0) == 2048);
    CHECK(send(pair[0], oversized, 2048, MSG_DONTWAIT) == -1 && errno == ENOBUFS);
    CHECK(read(pair[1], oversized, sizeof(oversized)) == 2048);
    CHECK(!shutdown(pair[0], SHUT_WR));
    CHECK(recv(pair[1], data, sizeof(data), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(write(pair[1], "wake", 4) == 4 && read(pair[0], data, sizeof(data)) == 4 && !memcmp(data, "wake", 4));
    CHECK(!close(pair[0]));
    int error = 0;
    length = sizeof(error);
    CHECK(!getsockopt(pair[1], SOL_SOCKET, SO_ERROR, &error, &length) && error == ECONNRESET);
    CHECK(send(pair[1], "x", 1, 0) == -1 && errno == EDESTADDRREQ);
    CHECK(!close(pair[1]) && !close(queue));
    puts("local datagram record boundaries, peek, truncation, empty packet, limits and bidirectional wake verified");
    return 0;
}
