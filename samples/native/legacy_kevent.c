#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>

extern int kevent_qos(int, const void *, int, void *, int, void *, size_t *, unsigned);
#define CHECK(expr) do { if (!(expr)) { printf("line %d errno=%d\n", __LINE__, errno); return 1; } } while (0)

int main(void) {
    _Static_assert(sizeof(struct kevent) == 32, "Darwin LP64 kevent layout");
    int fd = kqueue(), modern = kqueue();
    struct kevent changes[2], output[3];
    struct timespec poll = {0}, short_wait = {0, 5000000}, invalid = {0,1000000001};
    CHECK(fd >= 0 && modern >= 0);
    CHECK(kevent(-1, NULL, 0, NULL, 0, &invalid) == -1 && errno == EINVAL);
    CHECK(kevent(-1, NULL, 0, NULL, 0, &poll) == -1 && errno == EBADF);
    for (int i = 0; i != 2; ++i)
        EV_SET(&changes[i], UINT64_C(0x1234567800000000)+i, EVFILT_USER,
               EV_ADD | EV_CLEAR | EV_RECEIPT, 0, 0, (void *)(uintptr_t)(0xfffff0000ULL+i));
    memset(output,0xef,sizeof(output));
    CHECK(kevent(fd, changes, 2, output, 2, NULL) == 2);
    for (int i = 0; i != 2; ++i) {
        CHECK(output[i].ident == changes[i].ident && output[i].udata == changes[i].udata);
        CHECK(output[i].flags & EV_ERROR && output[i].data == 0);
        changes[i].flags = 0;
        changes[i].fflags = NOTE_TRIGGER;
    }
    CHECK(kevent(fd, changes, 2, NULL, 0, NULL) == 0);
    CHECK(kevent(fd, NULL, 0, output, 2, &poll) == 2 && output[0].ident != output[1].ident);
    for (int i = 0; i != 2; ++i) {
        unsigned slot = output[i].ident & 1;
        CHECK(output[i].ident == changes[slot].ident && output[i].udata == changes[slot].udata);
        CHECK(output[i].filter == EVFILT_USER && !(output[i].flags & EV_ERROR));
    }
    const unsigned char *sentinel = (const unsigned char *)&output[2];
    for (size_t i = 0; i != sizeof(output[2]); ++i) CHECK(sentinel[i] == 0xef);
    uint64_t before = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
    CHECK(kevent(fd, NULL, 0, output, 2, &short_wait) == 0);
    CHECK(clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - before >= 5000000);
    CHECK(kevent_qos(fd, NULL, 0, NULL, 0, NULL, NULL, 1) == -1 && errno == EINVAL);
    CHECK(kevent_qos(modern, NULL, 0, NULL, 0, NULL, NULL, 1) == 0);
    CHECK(kevent(modern, NULL, 0, NULL, 0, NULL) == -1 && errno == EINVAL);
    CHECK(close(fd) == 0 && close(modern) == 0);
    puts("legacy kevent receipts, 64-bit fields, deadlines and ABI isolation verified");
    return 0;
}
