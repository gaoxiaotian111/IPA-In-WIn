// XNU 10002.81.5 uipc_syscalls.c::sendit/sendto: MSG_NOSIGNAL suppresses
// SIGPIPE per call, while EPIPE remains visible. SO_NOSIGPIPE is independent.
#include <arpa/inet.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0x80000
#endif
#define CHECK(test) do { if (!(test)) { printf("line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
static volatile sig_atomic_t signals;
static void caught(int number) { if (number == SIGPIPE) ++signals; }

static int exercise(int sender, int receiver) {
    char byte = 'q', got = 0;
    struct iovec vector = {&byte, 1};
    struct msghdr message = {0};
    message.msg_iov = &vector;
    message.msg_iovlen = 1;
    CHECK(send(sender, &byte, 1, MSG_NOSIGNAL) == 1);
    CHECK(read(receiver, &got, 1) == 1 && got == byte);
    CHECK(sendmsg(sender, &message, MSG_NOSIGNAL) == 1);
    CHECK(read(receiver, &got, 1) == 1 && got == byte);
    CHECK(!shutdown(sender, SHUT_WR));
    signals = 0;
    CHECK(send(sender, &byte, 1, MSG_NOSIGNAL) == -1 && errno == EPIPE && signals == 0);
    CHECK(sendmsg(sender, &message, MSG_NOSIGNAL) == -1 && errno == EPIPE && signals == 0);
    CHECK(send(sender, &byte, 1, 0) == -1 && errno == EPIPE && signals == 1);
    int quiet = 1;
    CHECK(!setsockopt(sender, SOL_SOCKET, SO_NOSIGPIPE, &quiet, sizeof quiet));
    CHECK(send(sender, &byte, 1, 0) == -1 && errno == EPIPE && signals == 1);
    quiet = 0;
    CHECK(!setsockopt(sender, SOL_SOCKET, SO_NOSIGPIPE, &quiet, sizeof quiet));
    CHECK(write(sender, &byte, 1) == -1 && errno == EPIPE && signals == 2);
    return 0;
}
int main(void) {
    struct sigaction action = {0};
    action.sa_handler = caught;
    sigemptyset(&action.sa_mask);
    CHECK(!sigaction(SIGPIPE, &action, NULL));
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    CHECK(!exercise(pair[0], pair[1]));
    close(pair[0]); close(pair[1]);
    int listener = socket(AF_INET, SOCK_STREAM, 0), sender = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(listener >= 0 && sender >= 0);
    struct sockaddr_in address = {0};
    address.sin_len = sizeof address;
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(!bind(listener, (struct sockaddr *)&address, sizeof address) && !listen(listener, 1));
    socklen_t size = sizeof address;
    CHECK(!getsockname(listener, (struct sockaddr *)&address, &size));
    CHECK(!connect(sender, (struct sockaddr *)&address, size));
    int receiver = accept(listener, NULL, NULL);
    CHECK(receiver >= 0 && !exercise(sender, receiver));
    close(sender); close(receiver); close(listener);
    puts("MSG_NOSIGNAL: local and TCP payloads, send/sendmsg EPIPE, per-call SIGPIPE and socket option verified");
    return 0;
}
