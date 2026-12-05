// xnu-10002.81.5 bsd/kern/kern_memorystatus_freeze.c:
// memorystatus_{set,get}_process_is_freezable and get_process_is_frozen.
// kern_memorystatus.c: memorystatus_control and memorystatus_add. These
// independent jobs have no RunningBoard SET_PROCESS_IS_MANAGED request.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

enum { set_freezable = 18, get_freezable = 19, get_frozen = 24 };
#define CHECK(test) do { if (!(test)) { printf("freeze preference check failed at line %d\n", __LINE__); return 1; } } while (0)

static int control(unsigned command, int32_t pid, uint32_t flags, void *buffer, size_t size) {
    return (int)syscall(440, command, pid, flags, buffer, size);
}

static int error_is(unsigned command, int32_t pid, uint32_t flags,
                    void *buffer, size_t size, int expected) {
    errno = 0;
    int result = control(command, pid, flags, buffer, size);
    if (result == -1 && errno == expected) return 1;
    printf("freeze command=%u pid=%d flags=%u size=%zu result=%d errno=%d expected=%d\n",
           command, pid, flags, size, result, errno, expected);
    return 0;
}

static int state_is(int32_t pid, int freezable) {
    // Query values come back in the syscall return register, not a buffer.
    return control(get_freezable, pid, 0, NULL, 0) == freezable &&
           control(get_frozen, pid, 0, NULL, 0) == 0;
}

int main(int argc, char **argv) {
    const int authorized = argc == 2 && !strcmp(argv[1], "authorized");
    if (argc != 1 && !authorized) return 2;
    const int32_t self = (int32_t)getpid();

    // First reach command 18, matching the original service's missing entry.
    // This invalid PID leaves the initial preference untouched for the query.
    CHECK(error_is(set_freezable, 0, 0, NULL, 0, EINVAL));
    // forkproc's zero state goes through memorystatus_add, which disables
    // freezing for unmanaged jobs. No preference is inherited from a parent.
    CHECK(state_is(self, 0));

    // The common size check precedes the command-specific PID checks.
    const unsigned commands[] = {set_freezable, get_freezable, get_frozen};
    for (unsigned i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        CHECK(error_is(commands[i], 0, UINT32_MAX, (void *)(uintptr_t)1, 65537, EINVAL));
        CHECK(error_is(commands[i], self, 0, NULL, 65537, EINVAL));
        CHECK(error_is(commands[i], 0, 0, NULL, 0, EINVAL));
    }

    // GET19 finds the target before restricting access; GET24 only compares
    // its PID to the caller and therefore never returns ESRCH for another PID.
    CHECK(error_is(get_freezable, -1, UINT32_MAX, (void *)(uintptr_t)1, 16, ESRCH));
    CHECK(error_is(get_frozen, -1, UINT32_MAX, (void *)(uintptr_t)1, 16, EPERM));
    CHECK(error_is(set_freezable, -1, 0, NULL, 0, ESRCH));
    CHECK(error_is(set_freezable, -1, 1, NULL, 0, authorized ? ESRCH : EPERM));

    // These operations ignore buffer and query flags, including invalid
    // addresses and accepted lengths larger than this sentinel allocation.
    unsigned char sentinel[32];
    memset(sentinel, 0xa5, sizeof(sentinel));
    CHECK(control(get_freezable, self, UINT32_MAX, sentinel, 65536) == 0);
    CHECK(control(get_frozen, self, UINT32_MAX, sentinel, sizeof(sentinel)) == 0);
    CHECK(control(set_freezable, self, 0, sentinel, sizeof(sentinel)) == 0);
    for (unsigned i = 0; i < sizeof(sentinel); ++i) CHECK(sentinel[i] == 0xa5);
    CHECK(control(get_freezable, self, 7, (void *)(uintptr_t)1, 16) == 0);
    CHECK(control(get_frozen, self, 7, (void *)(uintptr_t)1, 65536) == 0);
    CHECK(control(set_freezable, self, 0, (void *)(uintptr_t)1, 65536) == 0);
    CHECK(control(set_freezable, self, 0, NULL, 0) == 0 && state_is(self, 0));

    if (authorized) {
        // Every nonzero 32-bit flags value enables the preference. Enabling
        // is not a request to freeze this task and must leave FROZEN false.
        const uint32_t enable_flags[] = {1, 2, UINT32_MAX};
        for (unsigned i = 0; i < sizeof(enable_flags) / sizeof(enable_flags[0]); ++i) {
            CHECK(control(set_freezable, self, enable_flags[i], (void *)(uintptr_t)1, 16) == 0);
            CHECK(state_is(self, 1));
        }
        CHECK(control(get_freezable, self, UINT32_MAX, NULL, 65536) == 1);
        CHECK(control(set_freezable, self, 0, NULL, 0) == 0 && state_is(self, 0));
        CHECK(control(set_freezable, self, 0, NULL, 0) == 0 && state_is(self, 0));
        puts("freeze preference authorized: enable/disable, return values, buffers and errors verified; never frozen");
    } else {
        CHECK(error_is(set_freezable, self, 1, NULL, 0, EPERM));
        CHECK(error_is(set_freezable, self, 2, NULL, 0, EPERM));
        CHECK(error_is(set_freezable, self, UINT32_MAX, (void *)(uintptr_t)1, 16, EPERM));
        CHECK(state_is(self, 0));
        puts("freeze preference ordinary: default disabled, self opt-out, enable denied, buffers and errors verified");
    }
    return 0;
}
