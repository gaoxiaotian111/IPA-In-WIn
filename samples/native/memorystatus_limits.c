// xnu-10002.81.5 bsd/kern/kern_memorystatus.c:
// memorystatus_control and memorystatus_cmd_get_memlimit_properties.
// With no configured Jetsam limits, task.c task_convert_phys_footprint_limit
// converts LEDGER_LIMIT_INFINITY to int32_t -1. No limit setters run here.
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

// kern_memorystatus.h: GET=8; v1 is four words and v2 is six words.
enum { get_memlimits = 8, v1_size = 16, v2_size = 24, guard_byte = 0xa5 };
struct guarded_output {
    uint64_t before;
    unsigned char bytes[v2_size];
    uint64_t after;
};

static int query(int32_t pid, uint32_t flags, void *buffer, size_t size) {
    return (int)syscall(440, get_memlimits, pid, flags, buffer, size);
}

static int unchanged(const void *buffer, size_t size) {
    const unsigned char *bytes = buffer;
    for (size_t i = 0; i < size; ++i)
        if (bytes[i] != guard_byte) return 0;
    return 1;
}

static int expect_error(int32_t pid, uint32_t flags, void *buffer, size_t size,
                        int expected) {
    errno = 0;
    int result = query(pid, flags, buffer, size);
    if (result == -1 && errno == expected) return 1;
    printf("memorystatus error: size=%zu result=%d errno=%d expected=%d\n",
           size, result, errno, expected);
    return 0;
}

static int guarded_error(int32_t pid, size_t size, int expected) {
    struct guarded_output out;
    memset(&out, guard_byte, sizeof(out));
    if (!expect_error(pid, UINT32_MAX, out.bytes, size, expected)) return 0;
    if (unchanged(&out, sizeof(out))) return 1;
    puts("memorystatus error changed the output buffer");
    return 0;
}

static int query_unlimited(int32_t pid, size_t size, uint32_t flags) {
    // No host-side Jetsam limit was installed for these independent tasks.
    // Release XNU leaves the two v2 increase fields zero.
    const int32_t expected[] = {-1, 0, -1, 0, 0, 0};
    struct guarded_output out;
    memset(&out, guard_byte, sizeof(out));
    if (query(pid, flags, out.bytes, size) != 0) {
        printf("memorystatus query: size=%zu errno=%d\n", size, errno);
        return 0;
    }
    if (!unchanged(&out.before, sizeof(out.before)) ||
        !unchanged(&out.after, sizeof(out.after)) ||
        !unchanged(out.bytes + size, sizeof(out.bytes) - size)) {
        puts("memorystatus query overwrote a sentinel");
        return 0;
    }
    if (!memcmp(out.bytes, expected, size)) return 1;
    int32_t words[6];
    memcpy(words, out.bytes, sizeof(words));
    printf("memorystatus limits: %d/%d %d/%d %d/%d\n",
           words[0], words[1], words[2], words[3], words[4], words[5]);
    return 0;
}

static int denied(void) {
    if (!guarded_error((int32_t)getpid(), v1_size, EPERM) ||
        !guarded_error(-1, v2_size, EPERM) ||
        !guarded_error(0, 65537, EPERM) ||
        !expect_error(0, UINT32_MAX, NULL, 0, EPERM) ||
        !expect_error((int32_t)getpid(), 0, (void *)(uintptr_t)1, v1_size, EPERM))
        return 1;
    puts("memorystatus denied: EPERM before argument validation");
    return 0;
}

static int authorized(int32_t peer) {
    const int32_t self = (int32_t)getpid();
    if (!query_unlimited(self, v1_size, 0) ||
        !query_unlimited(self, v2_size, 0) ||
        !query_unlimited(self, v1_size, UINT32_MAX) ||
        !query_unlimited(self, v2_size, UINT32_MAX)) return 1;

    const size_t invalid_sizes[] = {0, 1, 15, 17, 23, 25, 65537};
    for (size_t i = 0; i < sizeof(invalid_sizes) / sizeof(invalid_sizes[0]); ++i)
        if (!guarded_error(self, invalid_sizes[i], EINVAL)) return 1;
    if (!guarded_error(0, v1_size, EINVAL) ||
        !guarded_error(-1, v1_size, ESRCH) ||
        !guarded_error(-1, 65537, EINVAL) ||
        !expect_error(self, 0, NULL, v1_size, EINVAL) ||
        !expect_error(-1, 0, (void *)(uintptr_t)1, v1_size, ESRCH) ||
        !expect_error(self, 0, (void *)(uintptr_t)1, v1_size, EFAULT)) return 1;

    const size_t page = (size_t)getpagesize();
    unsigned char *readonly = mmap(NULL, page, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (readonly == MAP_FAILED) { puts("memorystatus probe mmap failed"); return 1; }
    memset(readonly, guard_byte, page);
    if (mprotect(readonly, page, PROT_READ)) {
        munmap(readonly, page);
        puts("memorystatus probe mprotect failed");
        return 1;
    }
    int read_only_ok = expect_error(self, 0, readonly, v2_size, EFAULT) &&
                       unchanged(readonly, page);
    int unmapped = munmap(readonly, page) == 0;
    if (!read_only_ok || !unmapped) return 1;

    puts("memorystatus authorized: unlimited 16/24 bytes, flags, errors and copyout verified");
    if (peer) {
        if (!query_unlimited(peer, v1_size, 0) ||
            !query_unlimited(peer, v2_size, UINT32_MAX)) return 1;
        puts("memorystatus peer: active=-1/0 inactive=-1/0 increase=0/0");
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 1) return denied();
    // authorized [peer-pid], or a peer PID alone for an authorized test build.
    int first_pid = !strcmp(argv[1], "authorized") ? 2 : 1;
    int32_t peer = 0;
    if (argc > first_pid + 1) return 2;
    if (argc > first_pid) {
        char *end;
        errno = 0;
        long value = strtol(argv[first_pid], &end, 10);
        if (errno || *end || value <= 0 || value > INT32_MAX) return 2;
        peer = (int32_t)value;
    }
    return authorized(peer);
}
