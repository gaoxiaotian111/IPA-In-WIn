// 21D61 libsystem_sandbox: sandbox_enable_state_flag at 0x1f1e2bffc.
// Matching Sandbox policy call 65: 0xfffffff02a15fd4c..0xfffffff02a15ff5c.
// The request is copied before its string, then PID/version are looked up.
// A target without a Seatbelt label returns EINVAL before entitlement checks.
#include <dlfcn.h>
#include <errno.h>
#include <mach/mach.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#pragma clang diagnostic ignored "-Wdeprecated-declarations"

struct state_request { uint64_t pid, version, name; };
_Static_assert(sizeof(struct state_request) == 24, "Sandbox call 65 wire size");

static int expect_error(const void *request, int expected) {
    errno = 0;
    int result = (int)syscall(381, "Sandbox", 65, request);
    if (result == -1 && errno == expected) return 1;
    printf("sandbox state error: result=%d errno=%d expected=%d\n", result, errno, expected);
    return 0;
}

static int check_request(struct state_request request, int expected) {
    struct state_request before = request;
    if (!expect_error(&request, expected)) return 0;
    if (!memcmp(&request, &before, sizeof(request))) return 1;
    puts("sandbox state call changed its input request");
    return 0;
}

static int copyin_edges(struct state_request valid) {
    const size_t page = (size_t)getpagesize();
    unsigned char *area = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANON, -1, 0);
    if (area == MAP_FAILED) return 0;
    struct state_request *last = (void *)(area + page - sizeof(*last));
    *last = valid;
    int ok = !mprotect(area + page, page, PROT_NONE) &&
             !mprotect(area, page, PROT_READ);
    if (ok) {
        // The complete read-only request is accepted; an eight-byte shift
        // leaves only 16 readable bytes and must fail before parsing fields.
        ok = expect_error(last, EINVAL) && !memcmp(last, &valid, sizeof(valid)) &&
             expect_error((const unsigned char *)last + 8, EFAULT);
    }
    return munmap(area, 2 * page) == 0 && ok;
}

int main(void) {
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count) ||
        count != TASK_AUDIT_TOKEN_COUNT || token.val[5] != (uint32_t)getpid()) return 1;
    char name[] = "ProbeUnconfiguredStateFlag";
    struct state_request valid = {token.val[5], token.val[7], (uintptr_t)name};
    if (!check_request(valid, EINVAL) || !check_request(valid, EINVAL) ||
        strcmp(name, "ProbeUnconfiguredStateFlag")) return 2;

    struct state_request request = valid;
    request.version ^= UINT64_C(1) << 32;
    if (!check_request(request, ESRCH)) return 3; // full-width PID version check
    request = valid;
    request.pid |= UINT64_C(1) << 32;
    if (!check_request(request, ESRCH)) return 4; // no silent PID truncation
    request = valid;
    request.pid = 0;
    if (!check_request(request, ESRCH)) return 5;
    request.pid = UINT64_MAX;
    if (!check_request(request, ESRCH)) return 6;

    // The flag name is copied before any PID lookup or label/entitlement check.
    request.name = 0;
    if (!check_request(request, EINVAL)) return 7;
    request.name = 1;
    if (!check_request(request, EFAULT)) return 8;
    request = valid;
    request.name = 0;
    if (!check_request(request, EINVAL)) return 9;
    request.name = 1;
    if (!check_request(request, EFAULT)) return 10;

    char bounds[256];
    memset(bounds, 'x', sizeof(bounds));
    bounds[254] = 0;
    request = valid;
    request.name = (uintptr_t)bounds;
    if (!check_request(request, EINVAL)) return 11; // 254 characters plus NUL fit
    bounds[254] = 'x';
    bounds[255] = 0;
    if (!check_request(request, ENAMETOOLONG)) return 12; // max copy length 255
    request.pid = 0;
    if (!check_request(request, ENAMETOOLONG)) return 13;
    request = valid;
    request.name = (uintptr_t)"";
    if (!check_request(request, EINVAL)) return 14;

    if (!expect_error(NULL, EFAULT) ||
        !expect_error((void *)(uintptr_t)1, EFAULT) || !copyin_edges(valid)) return 15;

    // Call the unmodified system wrapper too: it converts a failed mac_syscall
    // to false, and leaves errno available to its caller.
    bool (*enable)(const char *, audit_token_t) =
        (bool (*)(const char *, audit_token_t))dlsym(RTLD_DEFAULT, "sandbox_enable_state_flag");
    if (!enable) { puts("sandbox state wrapper symbol missing"); return 16; }
    errno = 0;
    if (enable(name, token) || errno != EINVAL) return 17;
    puts("sandbox state flags: no-label EINVAL, PID/version, string bounds, copyin and original wrapper verified");
    return 0;
}
