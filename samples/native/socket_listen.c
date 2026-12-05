// xnu-10002.81.5 uipc_socket.c solisten and uipc_syscalls.c accept_nocancel.
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { printf("line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
struct Client {
    struct sockaddr_in destination;
    struct sockaddr_in local;
    int fd;
    socklen_t accept_capacity;
};

// XNU syscalls.master: 30 accept, 404 accept_nocancel. Exercise the
// noncancel entry explicitly regardless of the system libc wrapper.
static int accept_nocancel(int fd, void *address, socklen_t *size) {
    register intptr_t x0 __asm("x0") = fd;
    register void *x1 __asm("x1") = address;
    register socklen_t *x2 __asm("x2") = size;
    register intptr_t x16 __asm("x16") = 404;
    unsigned failed;
    __asm volatile("svc #0x80\n cset %w[failed], cs"
                   : "+r"(x0), [failed]"=r"(failed)
                   : "r"(x1), "r"(x2), "r"(x16) : "memory", "cc");
    if (failed) { errno = (int)x0; return -1; }
    return (int)x0;
}

static void *connect_later(void *argument) {
    struct Client *client = argument;
    usleep(100000);
    __atomic_store_n(&client->accept_capacity, sizeof client->local, __ATOMIC_RELEASE);
    socklen_t length = sizeof client->local;
    if (connect(client->fd, (struct sockaddr *)&client->destination, length) ||
        getsockname(client->fd, (struct sockaddr *)&client->local, &length))
        return (void *)1;
    return NULL;
}

static int blocking_ipv4(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct Client client = {0};
    client.destination.sin_len = sizeof client.destination;
    client.destination.sin_family = AF_INET;
    client.destination.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    socklen_t length = sizeof client.destination;
    CHECK(fd >= 0 && bind(fd, (struct sockaddr *)&client.destination, length) == 0);
    CHECK(listen(fd, 4) == 0 && getsockname(fd, (struct sockaddr *)&client.destination, &length) == 0);
    struct timeval receive_timeout = {0, 10000};
    CHECK(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &receive_timeout, sizeof receive_timeout) == 0);
    int quiet = 1;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &quiet, sizeof quiet) == 0);
    CHECK(fcntl(fd, F_SETFD, FD_CLOEXEC) == 0);
    client.fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(client.fd >= 0);
    client.accept_capacity = 2;
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, connect_later, &client) == 0);
    struct sockaddr_in peer;
    memset(&peer, 0xaa, sizeof peer);
    int accepted = accept(fd, (struct sockaddr *)&peer, &client.accept_capacity);
    void *result = NULL;
    CHECK(pthread_join(thread, &result) == 0 && !result && accepted >= 0);
    CHECK(client.accept_capacity == sizeof peer && peer.sin_len == sizeof peer && peer.sin_family == AF_INET);
    for (size_t i = 2; i < sizeof peer; ++i) CHECK(((unsigned char *)&peer)[i] == 0xaa);
    length = sizeof peer;
    CHECK(getpeername(accepted, (struct sockaddr *)&peer, &length) == 0 && length == sizeof peer);
    CHECK(peer.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && peer.sin_port == client.local.sin_port);
    CHECK(fcntl(accepted, F_GETFD) == 0 && !(fcntl(accepted, F_GETFL) & O_NONBLOCK));
    quiet = 0; length = sizeof quiet;
    CHECK(getsockopt(accepted, SOL_SOCKET, SO_NOSIGPIPE, &quiet, &length) == 0 && quiet);
    CHECK(close(accepted) == 0 && close(client.fd) == 0 && close(fd) == 0);
    return 0;
}

static int ipv6(void) {
    struct sockaddr_in6 address = {0}, peer = {0}, local = {0};
    address.sin6_len = sizeof address;
    address.sin6_family = AF_INET6;
    address.sin6_addr = in6addr_loopback;
    socklen_t length = sizeof address;
    int listener = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(listener >= 0 && bind(listener, (struct sockaddr *)&address, length) == 0);
    CHECK(listen(listener, 1) == 0 && getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    int client = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(client >= 0 && connect(client, (struct sockaddr *)&address, length) == 0);
    CHECK(getsockname(client, (struct sockaddr *)&local, &length) == 0);
    int accepted = accept(listener, (struct sockaddr *)&peer, &length);
    CHECK(accepted >= 0 && length == sizeof peer && peer.sin6_len == length && peer.sin6_family == AF_INET6);
    CHECK(IN6_IS_ADDR_LOOPBACK(&peer.sin6_addr) && peer.sin6_port == local.sin6_port);
    CHECK(close(accepted) == 0 && close(client) == 0 && close(listener) == 0);
    puts("IPv6 TCP loopback peer verified");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "ipv6")) return ipv6();
    CHECK(listen(-1, 1) == -1 && errno == EBADF);
    char scratch[16];
    CHECK(accept_nocancel(-1, scratch, NULL) == -1 && errno == EFAULT);
    CHECK(accept_nocancel(-1, NULL, NULL) == -1 && errno == EBADF);
    int pipefd[2]; CHECK(pipe(pipefd) == 0);
    CHECK(listen(pipefd[0], 1) == -1 && errno == ENOTSOCK);
    close(pipefd[0]); close(pipefd[1]);
    int udp = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(udp >= 0 && listen(udp, 1) == -1 && errno == EOPNOTSUPP);
    CHECK(accept(udp, NULL, NULL) == -1 && errno == EOPNOTSUPP);
    CHECK(close(udp) == 0);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0 && accept(fd, NULL, NULL) == -1 && errno == EINVAL);
    struct sockaddr_in address = {0};
    address.sin_len = sizeof address;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(fd, (struct sockaddr *)&address, sizeof address) == 0);
    CHECK(listen(fd, 1024) == 0); // clamps to somaxconn
    CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
    CHECK(accept(fd, NULL, NULL) == -1 && errno == EAGAIN);
    int yes = 0; socklen_t length = sizeof yes;
    CHECK(getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &yes, &length) == 0 && yes);
    length = sizeof address;
    CHECK(getsockname(fd, (struct sockaddr *)&address, &length) == 0 && address.sin_port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int client = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(client >= 0 && connect(client, (struct sockaddr *)&address, length) == 0);
    int queue = kqueue(); CHECK(queue >= 0);
    struct kevent ev, result;
    int second = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(second >= 0 && connect(second, (struct sockaddr *)&address, length) == 0);
    EV_SET(&ev, fd, EVFILT_READ, EV_ADD, NOTE_LOWAT, 16, NULL);
    struct timespec timeout = {2, 0};
    CHECK(kevent(queue, &ev, 1, &result, 1, &timeout) == 1);
    CHECK(result.ident == fd && result.filter == EVFILT_READ && result.data == 2);
    int bytes_available = -1;
    CHECK(ioctl(fd, FIONREAD, &bytes_available) == 0 && bytes_available == 0);
    unsigned char truncated[3] = {0, 0, 0xff};
    length = 2;
    CHECK(accept_nocancel(fd, truncated, NULL) == -1 && errno == EFAULT);
    int peer = accept_nocancel(fd, truncated, &length); CHECK(peer >= 0);
    CHECK(length == sizeof address && truncated[0] == length && truncated[1] == AF_INET && truncated[2] == 0xff);
    CHECK(kevent(queue, NULL, 0, &result, 1, &timeout) == 1 && result.data == 1);
    int other = accept(fd, NULL, NULL);
    CHECK(other >= 0 && close(other) == 0 && close(second) == 0);
    // accept_nocancel drops the dequeued connection when falloc hits EMFILE.
    int denied = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(denied >= 0 && connect(denied, (struct sockaddr *)&address, sizeof address) == 0);
    other = dup(fd);
    CHECK(other >= 0 && close(other) == 0);
    struct rlimit original;
    CHECK(getrlimit(RLIMIT_NOFILE, &original) == 0);
    struct rlimit limited = original;
    limited.rlim_cur = other;
    CHECK(setrlimit(RLIMIT_NOFILE, &limited) == 0);
    CHECK(accept(fd, NULL, NULL) == -1 && errno == EMFILE);
    CHECK(setrlimit(RLIMIT_NOFILE, &original) == 0);
    CHECK(accept(fd, NULL, NULL) == -1 && errno == EAGAIN);
    CHECK(close(denied) == 0);
    CHECK(fcntl(peer, F_GETFL, 0) & O_NONBLOCK);
    CHECK(listen(client, 1) == -1 && errno == EINVAL);
    char bytes[4]; CHECK(write(client, "ping", 4) == 4);
    EV_SET(&ev, peer, EVFILT_READ, EV_ADD, 0, 0, NULL);
    CHECK(kevent(queue, &ev, 1, &result, 1, &timeout) == 1);
    CHECK(read(peer, bytes, 4) == 4 && !memcmp(bytes, "ping", 4));
    CHECK(write(peer, "pong", 4) == 4 && read(client, bytes, 4) == 4 && !memcmp(bytes, "pong", 4));
    CHECK(close(peer) == 0 && close(client) == 0 && close(fd) == 0 && close(queue) == 0);
    CHECK(blocking_ipv4() == 0);
    puts("TCP listen/accept: IPv4, blocking wakeup, backlog counts, truncated peer, inherited flags, errors and bidirectional bytes verified");
    return 0;
}
