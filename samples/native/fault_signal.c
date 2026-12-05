// xnu-10002.81.5 bsd/uxkern/ux_exception.c: protection faults become SIGBUS;
// bsd/dev/arm/unix_signal.c supplies BUS_ADRALN, si_addr and the saved FAR/PC.
#include <signal.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <unistd.h>

static sigjmp_buf recovery;
static volatile unsigned char *page, *expected;
static volatile sig_atomic_t leave, calls, failed;
static uintptr_t fault_pc;
static uint32_t write_bit;

static void caught(int number, siginfo_t *info, void *context) {
    ucontext_t *u = context;
    ++calls;
    if (info->si_addr != (void *)expected || u->uc_mcontext->__es.__far != (uintptr_t)expected ||
        (u->uc_mcontext->__es.__esr >> 26) != 0x24 || (u->uc_mcontext->__es.__esr & 64) != write_bit ||
        !__darwin_arm_thread_state64_get_pc(u->uc_mcontext->__ss)) failed = 1;
    if (!leave) {
        if (number != SIGBUS || info->si_code != BUS_ADRALN ||
            __darwin_arm_thread_state64_get_pc(u->uc_mcontext->__ss) != fault_pc ||
            mprotect((void *)expected, getpagesize(), PROT_READ | PROT_WRITE)) failed = 1;
        // returning must retry the faulting instruction, not skip it.
    } else {
        if (number != SIGSEGV || info->si_code != SEGV_ACCERR) failed = 1;
        siglongjmp(recovery, 1);
    }
}

static int forbid(volatile unsigned char *address, uint32_t write) {
    expected = address;
    write_bit = write;
    return mprotect((void *)address, getpagesize(), PROT_NONE);
}

int main(void) {
    const size_t size = getpagesize();
    struct sigaction action = {.sa_sigaction = caught, .sa_flags = SA_SIGINFO};
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGBUS, &action, NULL) || sigaction(SIGSEGV, &action, NULL)) return 1;
    page = mmap(NULL, 2 * size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (page == MAP_FAILED) return 2;
    uint64_t value = UINT64_MAX;
    if (forbid(page, 0)) return 3;
    __asm__ volatile("adr x9, 1f\n str x9, [%[pc]]\n 1: ldrb %w[value], [%[page]]"
                     : [value] "=&r"(value)
                     : [pc] "r"(&fault_pc), [page] "r"(page) : "x9", "memory");
    if (failed || calls != 1 || value != 0) return 4;

    // The base register of a post-indexed store changes once.
    volatile unsigned char *cursor = page;
    if (forbid(page, 64)) return 5;
    __asm__ volatile("adr x9, 1f\n str x9, [%[pc]]\n mov w10, #41\n 1: str w10, [%[at]], #4"
                     : [at] "+&r"(cursor) : [pc] "r"(&fault_pc) : "x9", "x10", "memory");
    if (failed || calls != 2 || cursor != page + 4 || *(volatile uint32_t *)page != 41) return 6;

    // An atomic addition happens once. Its read is what fails.
    if (forbid(page, 0)) return 7;
    __asm__ volatile(".arch_extension lse\n adr x9, 1f\n str x9, [%[pc]]\n mov w10, #1\n 1: ldaddal w10, %w[value], [%[page]]"
                     : [value] "=&r"(value)
                     : [pc] "r"(&fault_pc), [page] "r"(page) : "x9", "x10", "memory");
    if (failed || calls != 3 || value != 41 || *(volatile uint32_t *)page != 42) return 8;

    // Only the second page of this load is missing.
    *(volatile uint32_t *)(page + size - 4) = 7;
    if (forbid(page + size, 0)) return 9;
    __asm__ volatile("adr x9, 1f\n str x9, [%[pc]]\n 1: ldr %[value], [%[at]]"
                     : [value] "=&r"(value)
                     : [pc] "r"(&fault_pc), [at] "r"(page + size - 4) : "x9", "memory");
    if (failed || calls != 4 || value != 7) return 10;

    expected = page;
    write_bit = 0;
    leave = 1;
    if (munmap((void *)page, 2 * size)) return 11;
    if (!sigsetjmp(recovery, 1)) {
        __asm__ volatile("ldrb wzr, [%0]" :: "r"(page) : "memory");
        return 12;
    }
    if (failed || calls != 5) return 13;
    puts("fault signals: SIGBUS retry, SIGSEGV recovery, FAR and saved PC verified");
    return 0;
}