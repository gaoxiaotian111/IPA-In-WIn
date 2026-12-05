#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

// xnu-10002.81.5 bsd/sys/socket.h private SOL_SOCKET options.
enum { defunct_ok = 0x1100, is_defunct = 0x1101 };

#define CHECK(expr) do { if (!(expr)) { printf("line %d errno %d\n", __LINE__, errno); return 1; } } while (0)

static int option(int fd, int level, int name) {
    int value = -1;
    socklen_t size = sizeof(value);
    if (getsockopt(fd, level, name, &value, &size) || size != sizeof(value)) return -1;
    return value;
}

int main(void) {
    int fd = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    int fresh = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(fd >= 0 && fresh >= 0 && fd != fresh);
    int other = dup(fd);
    CHECK(other >= 0 && option(fd, SOL_SOCKET, SO_TYPE) == SOCK_STREAM);
    int enabled = 1;
    CHECK(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) == 0);
    CHECK(option(other, SOL_SOCKET, SO_REUSEADDR) == SO_REUSEADDR);
    CHECK(option(fresh, SOL_SOCKET, SO_REUSEADDR) == 0);
    CHECK(setsockopt(other, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) == 0);
    CHECK(option(fd, IPPROTO_TCP, TCP_NODELAY) == 4);
    CHECK(setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)) == 0);
    CHECK(option(other, SOL_SOCKET, SO_NOSIGPIPE) == 1);
    CHECK(option(fd, IPPROTO_IP, IP_TTL) == 64 && option(fd, IPPROTO_IP, IP_TOS) == 0);
    int traffic_class = 184, invalid_ttl = 256;
    CHECK(setsockopt(fd, IPPROTO_IP, IP_TOS, &traffic_class, sizeof(traffic_class)) == 0);
    CHECK(option(other, IPPROTO_IP, IP_TOS) == 184 && option(fresh, IPPROTO_IP, IP_TOS) == 0);
    CHECK(setsockopt(fd, IPPROTO_IP, IP_TTL, &invalid_ttl, sizeof(invalid_ttl)) == -1 && errno == EINVAL);
    CHECK(setsockopt(fd, IPPROTO_IP, IP_DONTFRAG, &enabled, sizeof(enabled)) == 0);
    CHECK(option(other, IPPROTO_IP, IP_DONTFRAG) == 1 && option(fresh, IPPROTO_IP, IP_DONTFRAG) == 0);
    socklen_t size = 1;
    unsigned char bytes[2] = {0xff, 0xff};
    CHECK(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, bytes, &size) == 0 && size == 1 && bytes[0] == 4 && bytes[1] == 0xff);
    CHECK(setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, 1) == -1 && errno == EINVAL);
    CHECK(ioctl(other, FIONBIO, &enabled) == 0 && (fcntl(fd, F_GETFL) & O_NONBLOCK));
    CHECK(fcntl(fd, F_SETFL, 0) == 0 && fcntl(other, F_GETFL) == O_RDWR);
    CHECK(close(fd) == 0);

    struct sockaddr_in address = { .sin_len = sizeof(address), .sin_family = AF_INET,
                                   .sin_port = htons(443), .sin_addr.s_addr = htonl(0xc0000201) };
    CHECK(connect(other, (struct sockaddr *)&address, sizeof(address)) == -1 && errno == EADDRNOTAVAIL);
    CHECK(bind(other, (struct sockaddr *)&address, sizeof(address)) == -1 && errno == EADDRNOTAVAIL);
    address.sin_addr.s_addr = htonl(0xe0000001);
    CHECK(connect(other, (struct sockaddr *)&address, sizeof(address)) == -1 && errno == EAFNOSUPPORT);
    address.sin_addr.s_addr = htonl(0xffffffff);
    CHECK(bind(other, (struct sockaddr *)&address, sizeof(address)) == -1 && errno == EAFNOSUPPORT);
    size = sizeof(address);
    CHECK(getpeername(other, (struct sockaddr *)&address, &size) == -1 && errno == ENOTCONN);
    memset(&address, 0xab, sizeof(address));
    size = 2;
    CHECK(getsockname(other, (struct sockaddr *)&address, &size) == 0 && size == sizeof(address));
    CHECK(address.sin_len == sizeof(address) && address.sin_family == AF_INET && address.sin_port == 0xabab);
    CHECK(getsockname(other, (struct sockaddr *)&address, &size) == 0 && !address.sin_port && !address.sin_addr.s_addr);
    CHECK(option(other, SOL_SOCKET, SO_ERROR) == 0);
    CHECK(close(other) == 0 && close(fresh) == 0);
    CHECK(option(other, SOL_SOCKET, SO_TYPE) == -1 && errno == EBADF);
    int local = socket(AF_LOCAL, SOCK_STREAM, 0), dgram = socket(AF_LOCAL, SOCK_DGRAM, 0);
    CHECK(local >= 0 && dgram >= 0);
    CHECK(option(local,SOL_SOCKET,defunct_ok) == 0 && option(local,SOL_SOCKET,is_defunct) == 0);
    CHECK(setsockopt(local,SOL_SOCKET,defunct_ok,&enabled,sizeof(enabled)) == 0);
    int disabled = 0;
    CHECK(setsockopt(local,SOL_SOCKET,defunct_ok,&disabled,sizeof(disabled)) == -1 && errno == EPERM);
    CHECK(option(local,SOL_SOCKET,defunct_ok) == 1 && option(dgram,SOL_SOCKET,defunct_ok) == 0);
    CHECK(option(local, SOL_SOCKET, SO_TYPE) == SOCK_STREAM && option(dgram, SOL_SOCKET, SO_TYPE) == SOCK_DGRAM);
    CHECK(setsockopt(local,SOL_SOCKET,SO_NOSIGPIPE,&enabled,sizeof(enabled)) == 0);
    CHECK(option(local,SOL_SOCKET,SO_NOSIGPIPE) && !option(dgram,SOL_SOCKET,SO_NOSIGPIPE));
    struct sockaddr_un path = { .sun_family = AF_LOCAL };
    strcpy(path.sun_path, "/var/tmp/absent-native-test-socket");
    size = SUN_LEN(&path);
    CHECK(connect(local,(struct sockaddr *)&path,size) == -1 && errno == ENOENT);
    strcpy(path.sun_path,"/var/tmp");
    CHECK(connect(dgram,(struct sockaddr *)&path,SUN_LEN(&path)) == -1 && errno == ENOTSOCK);
    size = sizeof(path);
    CHECK(getsockname(local,(struct sockaddr *)&path,&size) == 0 && size == sizeof(struct sockaddr));
    CHECK(path.sun_family == AF_LOCAL && path.sun_len == size && path.sun_path[0] == 0);
    CHECK(getpeername(local,(struct sockaddr *)&path,&size) == -1 && errno == ENOTCONN);
    CHECK(close(local) == 0 && close(dgram) == 0);
    puts("TCP options, duplicate lifetime, unbound address and offline errors verified");
    return 0;
}
