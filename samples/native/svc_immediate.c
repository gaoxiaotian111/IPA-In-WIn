// xnu-10002.81.5 osfmk/arm64/sleh.c: ESR_EC_SVC_64 calls handle_svc
// without examining ESR.ISS; get_saved_state_svc_number reads x16.
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <mach/mach.h>

struct result { uint64_t value; unsigned carry; };
#define DEFINE_SVC(name, immediate) \
static struct result name(int64_t number, uint64_t arg) { \
    register uint64_t x0 __asm("x0") = arg; \
    register int64_t x16 __asm("x16") = number; \
    unsigned carry; \
    __asm volatile("svc #" #immediate "\n cset %w1, cs" \
        : "+r"(x0), "=r"(carry) : "r"(x16) : "memory", "cc"); \
    return (struct result){x0, carry}; \
}
DEFINE_SVC(svc0, 0)
DEFINE_SVC(svc50, 0x50)
DEFINE_SVC(svc80, 0x80)
DEFINE_SVC(svcffff, 0xffff)

int main(void) {
    struct result (*calls[])(int64_t,uint64_t) = {svc0,svc50,svc80,svcffff};
    uint64_t pid = (uint64_t)getpid();
    mach_port_t host = mach_host_self();
    for (unsigned i=0;i<4;++i) {
        struct result r = calls[i](20,0); // syscalls.master: getpid
        if (r.carry || r.value != pid) return 1+i;
        r = calls[i](6,UINT64_MAX); // close(-1) -> EBADF, carry set
        if (!r.carry || r.value != 9) return 5+i;
        r = calls[i](-29,0); // host_self_trap, including its send reference
        if (r.value != host || mach_port_deallocate(mach_task_self(), (mach_port_t)r.value)) return 9+i;
    }
    if (mach_port_deallocate(mach_task_self(),host)) return 13;
    puts("SVC immediates 0/0x50/0x80/0xffff: BSD result, error carry and Mach port verified");
    return 0;
}
