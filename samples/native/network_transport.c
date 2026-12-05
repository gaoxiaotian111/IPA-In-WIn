// Independent Darwin client. The test driver supplies real loopback endpoints.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/select.h>
#include <sys/sysctl.h>
#include <sys/uio.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { printf("line %d errno %d\n", __LINE__, errno); return 1; } } while (0)

struct message { struct msghdr header; size_t length; }; // struct msghdr_x
extern ssize_t sendmsg_x(int fd, const struct message* messages, unsigned count, int flags);
extern ssize_t recvmsg_x(int fd, const struct message* messages, unsigned count, int flags);

static void* pipe_writer(void* context) {
    const int fd = *(int*)context;
    usleep(20000);
    const int ok = write(fd, "pipe", 4) == 4 && close(fd) == 0;
    return (void*)(long)!ok;
}

int main(int argc, char** argv) {
    CHECK(argc == 5);
    if (!strcmp(argv[4], "pipe-poll")) {
        int fds[2]; pthread_t writer;
        CHECK(pipe(fds) == 0 && pthread_create(&writer, NULL, pipe_writer, &fds[1]) == 0);
        struct pollfd ready = {fds[0], POLLIN, 0};
        CHECK(poll(&ready, 1, 2000) == 1 && (ready.revents & POLLIN));
        char bytes[4]; CHECK(read(fds[0], bytes, 4) == 4 && !memcmp(bytes, "pipe", 4));
        fd_set reads; FD_ZERO(&reads); FD_SET(fds[0], &reads);
        struct timeval timeout = {2, 0};
        CHECK(select(fds[0] + 1, &reads, NULL, NULL, &timeout) == 1);
        CHECK(read(fds[0], bytes, 4) == 0 && close(fds[0]) == 0);
        void* result; CHECK(pthread_join(writer, &result) == 0 && !result);
        puts("pipe poll/select arrival and EOF notifications verified"); return 0;
    }
    if (!strcmp(argv[4], "interface")) {
        const int mib[] = {4, 17, 0, 0, 3, 0};
        size_t bytes = 0;
        CHECK(sysctl((int*)mib, 6, NULL, &bytes, NULL, 0) == 0 && bytes >= 112);
        puts("online interface query verified");
        return 0;
    }
    const int family = atoi(argv[1]) == 6 ? AF_INET6 : AF_INET;
    struct sockaddr_storage storage = {0};
    struct sockaddr* address = (struct sockaddr*)&storage;
    socklen_t length;
    if (family == AF_INET) {
        struct sockaddr_in* ip = (struct sockaddr_in*)address;
        length = ip->sin_len = sizeof(*ip); ip->sin_family = family;
        ip->sin_addr.s_addr = htonl(INADDR_LOOPBACK); ip->sin_port = htons(atoi(argv[2]));
    } else {
        struct sockaddr_in6* ip = (struct sockaddr_in6*)address;
        length = ip->sin6_len = sizeof(*ip); ip->sin6_family = family;
        ip->sin6_addr = in6addr_loopback; ip->sin6_port = htons(atoi(argv[2]));
    }
    int fd = socket(family, SOCK_STREAM, 0);
    CHECK(fd >= 0);
    if (strcmp(argv[4], "offline")) {
        int mss = -1;
        socklen_t len = sizeof mss;
        CHECK(!getsockopt(fd, IPPROTO_TCP, 2, &mss, &len) && len == sizeof mss);
        CHECK(mss == (family == AF_INET ? 512 : 1024));
        CHECK(!setsockopt(fd, IPPROTO_TCP, 2, &mss, sizeof mss));
        int invalid = mss + 1;
        CHECK(setsockopt(fd, IPPROTO_TCP, 2, &invalid, sizeof invalid) == -1 && errno == EINVAL);
        invalid = 175;
        CHECK(setsockopt(fd, IPPROTO_TCP, 2, &invalid, sizeof invalid) == -1 && errno == EINVAL);
        int lower = mss - 1;
        int rc = setsockopt(fd, IPPROTO_TCP, 2, &lower, sizeof lower);
        CHECK(!rc || errno == ENOPROTOOPT);
        CHECK(!getsockopt(fd, IPPROTO_TCP, 2, &invalid, &len) && invalid == (rc ? mss : lower));
    }
    struct stat status;
    int send_buffer = 0; socklen_t send_buffer_size = sizeof send_buffer;
    CHECK(!getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send_buffer, &send_buffer_size));
    CHECK(!fstat(fd, &status) && status.st_mode == (S_IFSOCK | 0666) && !status.st_size);
    CHECK(status.st_uid == geteuid() && status.st_gid == getegid() && status.st_blksize == send_buffer);
    CHECK(fcntl(fd,F_GETOWN,0)==0 && fcntl(fd,F_SETOWN,0)==0);
    CHECK(fcntl(fd,F_SETFL,O_NONBLOCK|O_ASYNC)==0);
    CHECK((fcntl(fd,F_GETFL,0)&(O_NONBLOCK|O_ASYNC))==(O_NONBLOCK|O_ASYNC));
    CHECK(fcntl(fd,F_SETFL,0)==0 && !(fcntl(fd,F_GETFL,0)&O_ASYNC));
    if (!strcmp(argv[4], "offline")) {
        CHECK(connect(fd, address, length) == -1 && errno == EADDRNOTAVAIL);
        CHECK(close(fd) == 0);
        puts("network disabled by default verified"); return 0;
    }
    CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
    int aliases[80], alias_count = 0;
    while (fd < 70) {
        CHECK(alias_count < 80); aliases[alias_count++] = fd;
        fd = dup(fd); CHECK(fd >= 0);
    }
    for (int i = 0; i < alias_count; ++i) CHECK(close(aliases[i]) == 0);
    int connected = connect(fd, address, length);
    CHECK(connected == 0 || (connected == -1 && errno == EINPROGRESS));
    struct pollfd poller = {fd, POLLOUT, 0};
    CHECK(poll(&poller, 1, 2000) == 1 && (poller.revents & POLLOUT));
    fd_set writes; FD_ZERO(&writes); FD_SET(fd, &writes);
    struct timeval connect_timeout = {2, 0};
    CHECK(select(fd + 1, NULL, &writes, NULL, &connect_timeout) == 1 && FD_ISSET(fd, &writes));
    int error = -1; socklen_t option_size = sizeof error;
    CHECK(getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &option_size) == 0);
    if (!strcmp(argv[4], "denied")) {
        CHECK(error == ECONNREFUSED);
        CHECK(close(fd) == 0);
        puts("host access denial reported as a refused connection verified"); return 0;
    }
    if (error) printf("connect error %d\n", error);
    CHECK(error == 0);
    struct sockaddr_storage peer = {0}; socklen_t peer_size = sizeof peer;
    CHECK(getpeername(fd, (struct sockaddr*)&peer, &peer_size) == 0 && peer_size == length);
    CHECK(memcmp(&peer, address, length) == 0);
    peer_size = 2;
    CHECK(getsockname(fd, (struct sockaddr*)&peer, &peer_size) == 0 && peer_size == length);
    int alias = dup(fd); CHECK(alias >= 0);
    CHECK(close(fd) == 0); fd = alias;
    CHECK(fcntl(fd, F_SETFL, 0) == 0);
    int no_sigpipe = 1;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &no_sigpipe, sizeof no_sigpipe) == 0);
    struct timeval timeout = {0, 30000};
    CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0);
    char bytes[32] = {0};
    CHECK(read(fd, bytes, sizeof bytes) == -1 && errno == EAGAIN);
    timeout.tv_sec = 2; timeout.tv_usec = 0;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0);
    int queue = kqueue(); CHECK(queue >= 0);
    struct kevent note, event;
    EV_SET(&note, fd, EVFILT_READ, EV_ADD | EV_CLEAR, 0, 0, NULL);
    CHECK(kevent(queue, &note, 1, NULL, 0, NULL) == 0);
    struct iovec output[] = {{"he", 2}, {NULL, 0}, {"llo", 3}};
    CHECK(writev(fd, output, 3) == 5);
    struct timespec wait = {2, 0}, immediate = {0, 0};
    CHECK(kevent(queue, NULL, 0, &event, 1, &wait) == 1 && event.data == 5);
    CHECK(kevent(queue, NULL, 0, &event, 1, &immediate) == 0);
    int available = 0;
    CHECK(ioctl(fd, FIONREAD, &available) == 0 && available == 5);
    CHECK(!fstat(fd, &status) && status.st_size == available);
    CHECK(recv(fd, bytes, 5, MSG_PEEK) == 5 && !memcmp(bytes, "hello", 5));
    struct iovec input[] = {{bytes, 1}, {NULL, 0}, {bytes + 1, 4}};
    CHECK(readv(fd, input, 3) == 5 && !memcmp(bytes, "hello", 5));
    CHECK(write(fd, "again", 5) == 5);
    CHECK(kevent(queue, NULL, 0, &event, 1, &wait) == 1 && event.data == 5);
    CHECK(read(fd, bytes, 5) == 5 && !memcmp(bytes, "again", 5));
    CHECK(write(fd, "select", 6) == 6);
    fd_set reads; FD_ZERO(&reads); FD_SET(fd, &reads);
    struct timeval select_timeout = {2, 0};
    CHECK(select(fd + 1, &reads, NULL, NULL, &select_timeout) == 1 && FD_ISSET(fd, &reads));
    CHECK(read(fd, bytes, 6) == 6 && !memcmp(bytes, "select", 6));
    CHECK(shutdown(fd, SHUT_WR) == 0);
    CHECK(write(fd, "x", 1) == -1 && errno == EPIPE);
    CHECK(read(fd, bytes, 5) == 0);
    CHECK(close(fd) == 0 && close(queue) == 0);

    fd = socket(family, SOCK_DGRAM, 0); CHECK(fd >= 0);
    CHECK(recvfrom(fd, bytes, sizeof bytes, MSG_DONTWAIT, NULL, NULL) == -1 && errno == EAGAIN);
    if (family == AF_INET) ((struct sockaddr_in*)address)->sin_port = htons(atoi(argv[3]));
    else ((struct sockaddr_in6*)address)->sin6_port = htons(atoi(argv[3]));
    CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0);
    CHECK(sendto(fd, "udp", 3, 0, address, length) == 3);
    peer_size = sizeof peer;
    CHECK(recvfrom(fd, bytes, sizeof bytes, 0, (struct sockaddr*)&peer, &peer_size) == 3);
    CHECK(!memcmp(bytes, "udp", 3) && peer_size == length && !memcmp(&peer, address, length));
    CHECK(sendto(fd, "truncate", 8, 0, address, length) == 8);
    CHECK(recvfrom(fd, bytes, 3, 0, NULL, NULL) == 3 && !memcmp(bytes, "tru", 3));
    CHECK(sendto(fd, "", 0, 0, address, length) == 0);
    CHECK(recvfrom(fd, bytes, sizeof bytes, 0, NULL, NULL) == 0);

    // Several datagrams in one call.
    char out[3][8] = {"first", "second", "third"}, in[4][16] = {{0}};
    struct iovec vectors[7];
    struct message messages[4] = {{{0}}};
    for (int i = 0; i < 3; i++) {
        vectors[i] = (struct iovec){out[i], strlen(out[i])};
        messages[i].header = (struct msghdr){.msg_name = address, .msg_namelen = length, .msg_iov = &vectors[i], .msg_iovlen = 1};
    }
    CHECK(sendmsg_x(fd, messages, 3, 0) == 3);
    for (int received = 0; received < 3;) {
        struct message incoming[4] = {{{0}}};
        for (int i = 0; i < 4; i++) {
            vectors[3 + i] = (struct iovec){in[i], sizeof in[i]};
            incoming[i].header = (struct msghdr){.msg_iov = &vectors[3 + i], .msg_iovlen = 1};
        }
        const ssize_t got = recvmsg_x(fd, incoming, 4, 0);
        CHECK(got > 0 && received + got <= 3);
        for (int i = 0; i < got; i++, received++)
            CHECK(incoming[i].length == strlen(out[received]) && !memcmp(in[i], out[received], incoming[i].length));
    }
    CHECK(recvmsg_x(fd, messages, 4, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    CHECK(close(fd) == 0);
    puts("real TCP/UDP bytes, IPv4/IPv6 address ABI, dup, timeout, kqueue, half-close verified");
    return 0;
}
