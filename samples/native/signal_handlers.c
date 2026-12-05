// Signal handlers: arguments, the alternate stack, nesting, masks, and the
// registers and vectors that the interrupted code sees afterwards.
#include <errno.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/ucontext.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d %s errno=%d\n", __FILE__, __LINE__, #x, errno); return 1; } } while (0)

static volatile int calls, number, code, nested, order;
static volatile pid_t sender;
static volatile uintptr_t stack_at, saved_pc, saved_sp;
static volatile sigset_t mask_inside;

static void plain(int s) { number = s; ++calls; }
static void detailed(int s, siginfo_t *info, void *context) {
    const ucontext_t *u = context;
    number = s; code = info->si_code; sender = info->si_pid;
    stack_at = (uintptr_t)&u;
    saved_pc = (uintptr_t)__darwin_arm_thread_state64_get_pc(u->uc_mcontext->__ss);
    saved_sp = (uintptr_t)__darwin_arm_thread_state64_get_sp(u->uc_mcontext->__ss);
    sigset_t now;
    pthread_sigmask(SIG_BLOCK, NULL, &now);
    mask_inside = now;
    ++calls;
    // Vector and integer registers are the handler's to use.
    __asm__ volatile("movi v0.16b, #0x11\n movi v9.16b, #0x22\n movi v31.16b, #0x33\n mov x9, #7\n mov x17, #8" ::: "v0", "v9", "v31", "x9", "x17");
}
static void inner(int s) { nested = s; order = order * 10 + 2; }
static void outer(int s) { (void)s; order = order * 10 + 1; raise(SIGUSR2); order = order * 10 + 3; }

static int install(int s, void (*handler)(int), int flags) {
    struct sigaction a = {.sa_flags = flags};
    a.sa_handler = handler;
    sigemptyset(&a.sa_mask);
    return sigaction(s, &a, NULL);
}

static sigjmp_buf jump;
static void leave(int s) { siglongjmp(jump, s); }

static int registers(void) {
    // kill(getpid(), SIGUSR1) as a bare system call between known register values.
    uint64_t in[4] = {0x1111, 0x2222, 0x3333, 0x4444}, out[4] = {0}, vectors[4] = {0}, result = 1, flags = 1;
    const uint64_t process = (uint64_t)getpid();
    __asm__ volatile(
        "ldp x9, x10, [%[in]]\n ldp x11, x12, [%[in], #16]\n"
        "dup v9.2d, x9\n dup v31.2d, x10\n"
        "mov x0, %[process]\n mov x1, %[signal]\n mov x2, #1\n mov x16, #37\n svc #0x80\n"
        "cset %[flags], cs\n mov %[result], x0\n"
        "stp x9, x10, [%[out]]\n stp x11, x12, [%[out], #16]\n"
        "stp d9, d31, [%[vectors]]\n mov x9, v9.d[1]\n mov x10, v31.d[1]\n stp x9, x10, [%[vectors], #16]\n"
        : [flags] "=&r"(flags), [result] "=&r"(result)
        : [in] "r"(in), [out] "r"(out), [vectors] "r"(vectors), [process] "r"(process), [signal] "r"((uint64_t)SIGUSR1)
        : "x0", "x1", "x2", "x9", "x10", "x11", "x12", "x16", "x17", "v9", "v31", "cc", "memory");
    CHECK(!flags && !result);
    CHECK(!memcmp(in, out, sizeof in));
    CHECK(vectors[0] == 0x1111 && vectors[1] == 0x2222 && vectors[2] == 0x1111 && vectors[3] == 0x2222);
    return 0;
}

int main(void) {
    CHECK(!install(SIGUSR1, plain, 0));
    CHECK(!raise(SIGUSR1) && calls == 1 && number == SIGUSR1);
    CHECK(!kill(getpid(), SIGUSR1) && calls == 2);

    struct sigaction a = {.sa_flags = SA_SIGINFO | SA_ONSTACK};
    a.sa_sigaction = detailed;
    sigemptyset(&a.sa_mask);
    sigaddset(&a.sa_mask, SIGUSR2);
    CHECK(!sigaction(SIGUSR1, &a, NULL));
    const uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    CHECK(!kill(getpid(), SIGUSR1) && calls == 3 && number == SIGUSR1);
    CHECK(sender == getpid() && saved_pc && saved_sp <= here && here - saved_sp < 65536 && stack_at < saved_sp);
    sigset_t inside = mask_inside, after;
    CHECK(sigismember(&inside, SIGUSR1) && sigismember(&inside, SIGUSR2) && !sigismember(&inside, SIGTERM));
    CHECK(!pthread_sigmask(SIG_BLOCK, NULL, &after) && !sigismember(&after, SIGUSR1) && !sigismember(&after, SIGUSR2));
    CHECK(!registers());

    static char alternate[65536];
    stack_t stack = {.ss_sp = alternate, .ss_size = sizeof alternate}, old;
    CHECK(!sigaltstack(&stack, NULL));
    CHECK(!raise(SIGUSR1) && stack_at > (uintptr_t)alternate && stack_at < (uintptr_t)alternate + sizeof alternate);
    CHECK(!sigaltstack(NULL, &old) && old.ss_sp == alternate && !(old.ss_flags & SS_ONSTACK));
    CHECK(!registers());

    CHECK(!install(SIGUSR1, outer, 0) && !install(SIGUSR2, inner, 0));
    CHECK(!raise(SIGUSR1) && order == 123 && nested == SIGUSR2);

    CHECK(!install(SIGUSR1, plain, SA_RESETHAND));
    calls = 0;
    CHECK(!raise(SIGUSR1) && calls == 1);
    CHECK(!sigaction(SIGUSR1, NULL, &a) && a.sa_handler == SIG_DFL);

    CHECK(!install(SIGUSR1, leave, 0));
    const int left = sigsetjmp(jump, 1);
    if (!left) { raise(SIGUSR1); CHECK(!"the handler returned"); }
    CHECK(left == SIGUSR1);
    CHECK(!pthread_sigmask(SIG_BLOCK, NULL, &after) && !sigismember(&after, SIGUSR1));

    // A closed pipe or socket: EPIPE, with the signal first.
    int ends[2], pair[2];
    CHECK(!pipe(ends) && !close(ends[0]) && !socketpair(AF_UNIX, SOCK_STREAM, 0, pair) && !close(pair[0]));
    CHECK(!install(SIGPIPE, plain, 0));
    calls = 0;
    CHECK(write(ends[1], "x", 1) == -1 && errno == EPIPE && calls == 1 && number == SIGPIPE);
    CHECK(write(pair[1], "x", 1) == -1 && errno == EPIPE && calls == 2);
    CHECK(signal(SIGPIPE, SIG_IGN) == plain);
    CHECK(write(ends[1], "x", 1) == -1 && errno == EPIPE && calls == 2);

    // The same values by name and by number, and names that arm64 does not have.
    int by_name = 0, by_number = 0, query[2] = {CTL_HW, HW_NCPU};
    size_t size = sizeof by_name;
    CHECK(!sysctlbyname("hw.logicalcpu", &by_name, &size, NULL, 0) && size == 4 && by_name > 0);
    CHECK(!sysctl(query, 2, &by_number, &size, NULL, 0) && by_name == by_number);
    int64_t line = 0;
    size = sizeof line;
    CHECK(!sysctlbyname("hw.cachelinesize", &line, &size, NULL, 0) && line == 128 && size == 8);
    CHECK(sysctlbyname("hw.cpufrequency", NULL, &size, NULL, 0) == -1 && errno == ENOENT);
    int atomics = 0, native = 0;
    size = 4;
    CHECK(!sysctlbyname("hw.optional.arm.FEAT_LSE", &atomics, &size, NULL, 0) && atomics == 1);
    CHECK(!sysctlbyname("sysctl.proc_native", &native, &size, NULL, 0) && native == 1);
    const char name[] = "hw.logicalcpu";
    size = 4;
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    CHECK(!syscall(274, name, strlen(name), &by_number, &size, NULL, (size_t)0) && by_number == by_name);
    puts("signal handlers OK");
    return 0;
}
