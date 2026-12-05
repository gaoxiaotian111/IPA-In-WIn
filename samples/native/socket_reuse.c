// XNU 10002.81.5 uipc_socket.c::sosetoptlock/sogetoptlock: a nonzero
// integer sets the option and getsockopt returns the option mask. Exercise
// actual UDP delivery, dup sharing and the explicitly unsupported shared bind.
#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static int option(int fd, int expected) {
    int value = -1;
    socklen_t size = sizeof value;
    return getsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &value, &size) ||
           size != sizeof value || value != expected;
}

int main(int argc, char **argv) {
    int a = socket(AF_INET, SOCK_DGRAM, 0), b = socket(AF_INET, SOCK_DGRAM, 0);
    if (a < 0 || b < 0 || option(a, 0)) return 1;
    int alias = dup(a), value = -7;
    if (alias < 0 || setsockopt(alias, SOL_SOCKET, SO_REUSEPORT, &value, sizeof value) ||
        option(a, SO_REUSEPORT) || option(b, 0)) return 2;
    errno = 0;
    if (setsockopt(a, SOL_SOCKET, SO_REUSEPORT, &value, 3) != -1 || errno != EINVAL ||
        option(alias, SO_REUSEPORT)) return 3;
    struct sockaddr_in address = {0};
    address.sin_len = sizeof address;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(a, (struct sockaddr *)&address, sizeof address)) return 4;
    socklen_t size = sizeof address;
    if (getsockname(a, (struct sockaddr *)&address, &size) || !address.sin_port) return 5;
    struct timeval timeout = {2, 0};
    if (setsockopt(a, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout)) return 6;
    const char payload[] = "reuse-port single binding";
    char received[sizeof payload] = {0};
    if (sendto(b, payload, sizeof payload, 0, (struct sockaddr *)&address, size) != sizeof payload ||
        recvfrom(alias, received, sizeof received, 0, NULL, NULL) != sizeof payload ||
        memcmp(payload, received, sizeof payload)) return 7;
    value = 0;
    if (setsockopt(alias, SOL_SOCKET, SO_REUSEPORT, &value, sizeof value) || option(a, 0)) return 8;
    value = 1;
    if (setsockopt(a, SOL_SOCKET, SO_REUSEPORT, &value, sizeof value)) return 9;
    if (argc == 2 && !strcmp(argv[1], "shared")) {
        close(b); // sendto assigned b an ephemeral port; use an unbound peer.
        b = socket(AF_INET, SOCK_DGRAM, 0);
        if (b < 0) return 10;
        if (setsockopt(b, SOL_SOCKET, SO_REUSEPORT, &value, sizeof value)) return 10;
        puts("requesting shared binding");
        fflush(stdout);
        bind(b, (struct sockaddr *)&address, size);
        return 11; // This boundary must stop explicitly, never fake success.
    }
    int c = socket(AF_INET, SOCK_DGRAM, 0);
    if (c < 0) return 12;
    errno = 0;
    if (bind(c, (struct sockaddr *)&address, size) != -1 || errno != EADDRINUSE) return 13;
    close(c); close(alias); close(a); close(b);
    puts("SO_REUSEPORT: bit mask, dup, invalid length, isolated socket, UDP payload and exclusive bind verified");
    return 0;
}
