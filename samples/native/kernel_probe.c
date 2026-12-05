// Raw ARM64 kernel ABI probes; no Apple-library replacement functions.
// xnu-10002.81.5: osfmk/arm64/sleh.c, bsd/kern/syscalls.master,
// osfmk/mach/{message.h,task.defs,task_info.h}, bsd/kern/proc_info.c.
#include <stdint.h>

struct result { uint64_t value; unsigned error; };
static struct result trap(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6) {
    register uint64_t x0 __asm("x0") = a0, x1 __asm("x1") = a1;
    register uint64_t x2 __asm("x2") = a2, x3 __asm("x3") = a3;
    register uint64_t x4 __asm("x4") = a4, x5 __asm("x5") = a5;
    register uint64_t x6 __asm("x6") = a6, x16 __asm("x16") = number;
    unsigned error;
    __asm volatile("svc #0x80\n cset %w[err], cs"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6),
          [err] "=r"(error)
        : "r"(x16) : "memory", "cc");
    return (struct result){x0, error};
}

static uint64_t tsd(void) {
    uint64_t value;
    __asm volatile("mrs %0, tpidrro_el0" : "=r"(value));
    return value;
}

uint64_t ProbeCurrentPersona(void) {
    uint32_t id = 0x76543210;
    struct result foreign = trap(494, 5, 0, 0, (uintptr_t)&id, 0, 0, 0);
    if (!foreign.error || foreign.value != 1) return 2;
    uint32_t none = 0;
    struct result absent = trap(494, 5, 0, 0, (uintptr_t)&none, 0, 0, 0);
    if (!absent.error || absent.value != 3) return 3;
    struct result valid = trap(494, 4, 0, 0, (uintptr_t)&id, 0, 0, 0);
    struct result nullp = trap(494, 4, 0, 0, 0, 0, 0, 0);
    return !valid.error || valid.value != 3 || id != 0x76543210 || !nullp.error || nullp.value != 3;
}

uint64_t ProbeTaggedMemory(void) {
    volatile uint64_t word = 7;
    uintptr_t base = (uintptr_t)&word;
    uintptr_t first = base | (UINT64_C(0xab) << 56);
    uintptr_t second = base | (UINT64_C(0x80) << 56);
    uint64_t before, after;
    uint32_t failed;
    __asm__ volatile("ldxr %0, [%3]\n add %1, %0, #1\n stxr %w2, %1, [%4]"
                     : "=&r"(before), "=&r"(after), "=&r"(failed) : "r"(first), "r"(second) : "memory");
    if (failed || before != 7 || word != 8) return 1;
    __asm__ volatile(".arch_extension lse\n ldadd %2, %0, [%1]"
                     : "=&r"(before) : "r"(first), "r"(UINT64_C(5)) : "memory");
    if (before != 8 || *(volatile uint64_t *)second != 13) return 2;
    __asm__ volatile("str %1, [%0], #8" : "+r"(first) : "r"(UINT64_C(21)) : "memory");
    return word == 21 && first == (base + 8 + (UINT64_C(0xab) << 56)) ? 0 : 3;
}

uint64_t ProbePlatformTsd(void) {
    uint64_t original = tsd(), cell = 0;
    uint64_t address = (uint64_t)&cell;
    trap(0x80000000, address, 0, 0, 2, 0, 0, 0);
    uint64_t observed = tsd();
    struct result get = trap(0x80000000, 0, 0, 0, 3, 0, 0, 0);
    trap(0x80000000, UINT64_MAX, 0, 0, 2, 0, 0, 0);
    uint64_t cleared = tsd();
    trap(0x80000000, original, 0, 0, 2, 0, 0, 0);
    return observed == address && get.value == address && !cleared && tsd() == original ? 0 : 1;
}

uint64_t ProbeSharedRegion(uint64_t expected_base) {
    uint64_t base = 0;
    struct result r = trap(294, (uint64_t)&base, 0, 0, 0, 0, 0, 0);
    if (r.error || r.value || base != expected_base) return 1;
    r = trap(294, 1, 0, 0, 0, 0, 0, 0); // copyout to an unmapped address
    if (!r.error || r.value != 14) return 2;
    r = trap(294, UINT64_MAX, 0, 0, 0, 0, 0, 0); // DYLD_VM_END_MWL
    if (r.error || r.value) return 3;
    r = trap(294, 0, 0, 0, 0, 0, 0, 0); // detach the region
    if (r.error || r.value) return 4;
    r = trap(294, (uint64_t)&base, 0, 0, 0, 0, 0, 0);
    return r.error && r.value == 22 ? 0 : 5;
}

// MIG request and reply words, copied as bytes to avoid host ABI dependencies.
static uint32_t msg[64];
static int task_info(uint32_t task, uint32_t reply, uint32_t count) {
    for (unsigned i = 0; i < 64; ++i) msg[i] = 0;
    msg[0] = 19 | (21 << 8); // COPY_SEND / MAKE_SEND_ONCE, mach/message.h
    msg[1] = 40;
    msg[2] = task;
    msg[3] = reply;
    msg[5] = 3405;           // task.defs task_info
    msg[7] = 1;              // NDR little endian int_rep
    msg[8] = 17;             // TASK_DYLD_INFO
    msg[9] = count;
    struct result r = trap((uint64_t)-31, (uint64_t)msg, 3, 40, sizeof msg, reply, 0, 0);
    if (r.value) return 100;
    return (int)msg[8];      // RetCode
}

static uint64_t word64(unsigned n) {
    return (uint64_t)msg[n] | ((uint64_t)msg[n + 1] << 32);
}

uint64_t ProbeDyldInfo(void) {
    uint64_t storage[46] = {0};
    uint64_t address = (uint64_t)storage;
    uint32_t task = (uint32_t)trap((uint64_t)-28, 0, 0, 0, 0, 0, 0, 0).value;
    uint32_t reply = (uint32_t)trap((uint64_t)-26, 0, 0, 0, 0, 0, 0, 0).value;
    uint64_t pid = trap(20, 0, 0, 0, 0, 0, 0, 0).value;
    if (task_info(task, reply, 5) || msg[9] != 5 || word64(10) || word64(12) || msg[14] != 1) return 1;
    if (task_info(task, reply, 3) != 4) return 2;
    struct result r = trap(336, 15, pid + 1, 0, 0, address, sizeof storage, 0);
    if (!r.error || r.value != 22) return 3;
    r = trap(336, 15, pid, 0, 0, UINT64_MAX - 3, 8, 0);
    if (!r.error || r.value != 22) return 4;
    r = trap(336, 15, pid, 0, 0, address, sizeof storage, 0);
    if (r.error || r.value) return 5;
    if (task_info(task, reply, 4) || msg[9] != 4 || word64(10) != address || word64(12) != sizeof storage) return 6;
    r = trap(336, 15, pid, 0, 0, address + 8, sizeof storage - 8, 0);
    if (r.error || r.value) return 7;
    r = trap(336, 15, pid, 0, 0, address, sizeof storage, 0);
    if (!r.error || r.value != 22) return 8; // final after nonzero -> nonzero
    if (task_info(task, reply, 5) || word64(10) != address + 8 || word64(12) != sizeof storage - 8) return 9;
    return 0;
}

uint64_t ProbeUnknownProcInfo(void) {
    return trap(336, 0xffff, 0, 0, 0, 0, 0, 0).value;
}

uint64_t ProbeUnsupportedUpdate(uint64_t number) {
    // bsd/kern/syscalls.master: setrlimit or bsdthread_ctl SET_SELF with
    // Unknown SET_SELF flag 0x20 (workqueue_internal.h has no such flag).
    if (number == 195) return trap(195, 3, 0, 0, 0, 0, 0, 0).value;
    return trap(478, 0x100, 0, 0, 0x20, 0, 0, 0).value;
}

uint64_t ProbeThreadControl(void) {
    // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c bsdthread_ctl.
    struct result r = trap(478, 0x10, 0, 0, 0, 0, 0, 0);
    if (!r.error || r.value != 45) return 1;
    r = trap(478, 0x1000, 1, 1, 0, 0, 0, 0);
    if (!r.error || r.value != 22) return 2;
    r = trap(478, 0x1000, 1, 0, 0, 0, 0, 0);
    if (r.error || r.value) return 3;
    r = trap(478, 0x800, 1, 4, 0, 0, 0, 0);
    if (!r.error || r.value != 45) return 4;
    r = trap(478, 0x800, 1, 2, 0, 0, 0, 0);
    if (!r.error || r.value != 22) return 5;
    r = trap(478, 0x800, 0, 2, 0, 0, 0, 0);
    if (r.error || r.value < 1 || r.value > 8) return 6;
    // bsdthread_set_self THREAD_EXTENDED_POLICY on a non-workqueue thread:
    // fixed priority (4), then back to timeshare (8), both succeed.
    r = trap(478, 0x100, 0, 0, 4, 0, 0, 0);
    if (r.error || r.value) return 30;
    r = trap(478, 0x100, 0, 0, 8, 0, 0, 0);
    if (r.error || r.value) return 31;
    const uint32_t invalid[] = {0, 0x2000, 0x08ef, 0x020008ff, 0x008048ff};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        r = trap(478, 0x100, invalid[i], 0, 1, 0, 0, 0);
        if (!r.error || r.value != 22) return 7 + i;
    }
    r = trap(478, 0x100, 0x08ff, 0, 1, 0, 0, 0);
    return !r.error || r.value != 1 ? 12 : 0; // no requested QoS in this bare --call thread
}

uint64_t ProbeObjcAssist(void) {
    // 21D61 sysent[535]: the calling App is not initproc (bsd_init.c).
    struct result r = trap(535, UINT64_MAX, UINT64_MAX, 0, 0, 0, 0, 0);
    return r.error && r.value == 5 ? 0 : 1;
}

uint64_t ProbeUnsignedStatus(void) {
    // xnu kern_proc.c CS_OPS_STATUS: usersize is ignored, copyout is optional.
    uint32_t flags[2] = {UINT32_MAX, UINT32_MAX};
    struct result r = trap(169, 0, 0, (uint64_t)flags, 0, 0, 0, 0);
    if (r.error || flags[0] || flags[1] != UINT32_MAX) return 1;
    r = trap(169, 4242, 0, 0, 0, 0, 0, 0);
    if (r.error) return 2;
    r = trap(169, 4242, 0, 1, 4, 0, 0, 0);
    if (!r.error || r.value != 14) return 3;
    r = trap(169, UINT32_MAX, 0, 1, 4, 0, 0, 0);
    if (!r.error || r.value != 3) return 4;
    uint32_t token[8] = {0,0,0,0,0,4242,0,1};
    r = trap(170, 0, 0, (uint64_t)flags, 4, 0, 0, 0);
    if (!r.error || r.value != 22) return 5;
    r = trap(170, 0, 0, (uint64_t)flags, 4, 1, 0, 0);
    if (!r.error || r.value != 14) return 6;
    r = trap(170, 0, 16, 0, 0, (uint64_t)token, 0, 0);
    if (!r.error || r.value != 22) return 7; // unsigned target
    ++token[7];
    r = trap(170, 0, 16, 0, 0, (uint64_t)token, 0, 0);
    if (!r.error || r.value != 3) return 8;
    --token[7];
    ++token[5];
    r = trap(170, 0, 0, 0, 0, (uint64_t)token, 0, 0);
    return r.error && r.value == 3 ? 0 : 9;
}

uint64_t ProbeMacPolicy(void) {
    // xnu security/mac_base.c: an unregistered policy returns ENOPOLICY.
    struct result r = trap(381, (uint64_t)"AMFI", 2, 1, 0, 0, 0, 0);
    if (!r.error || r.value != 103) return 1;
    r = trap(381, 0, 2, 0, 0, 0, 0, 0);
    if (!r.error || r.value != 14) return 2;
    r = trap(381, (uint64_t)"12345678901234567890123456789012", 2, 0, 0, 0, 0, 0);
    return r.error && r.value == 63 ? 0 : 3;
}

uint64_t ProbeSandboxQueries(void) {
    // 21D61 Sandbox 67: two optional uint64_t outputs for the process label.
    uint64_t expected = 77, assigned = 77;
    uint64_t outputs[] = {(uint64_t)&expected, (uint64_t)&assigned};
    struct result r = trap(381, (uint64_t)"Sandbox", 67, (uint64_t)outputs, 0, 0, 0, 0);
    if (r.error || expected || assigned) return 1;
    expected = 77;
    outputs[1] = 1;
    r = trap(381, (uint64_t)"Sandbox", 67, (uint64_t)outputs, 0, 0, 0, 0);
    if (!r.error || r.value != 14 || expected) return 2;
    // Sandbox 2: ESRCH goes through the result pointer for an absent target.
    uint64_t request[16] = {(uint64_t)&expected, 4242};
    expected = 77;
    r = trap(381, (uint64_t)"Sandbox", 2, (uint64_t)request, 0, 0, 0, 0);
    if (r.error || expected) return 3;
    request[1] = UINT64_MAX;
    r = trap(381, (uint64_t)"Sandbox", 2, (uint64_t)request, 0, 0, 0, 0);
    if (r.error || expected != 3) return 4;
    // The unprofiled PID branch returns before following filter arguments
    // (Sandbox 21D61 0xfffffff02a17a5ac). A valid result pointer is required.
    request[5] = 0x20000005;
    request[2] = request[7] = 1;
    r = trap(381, (uint64_t)"Sandbox", 2, (uint64_t)request, 0, 0, 0, 0);
    if (r.error || expected != 3) return 8;
    request[1] = 4242;
    r = trap(381, (uint64_t)"Sandbox", 2, (uint64_t)request, 0, 0, 0, 0);
    if (r.error || expected) return 9;
    request[0] = 1;
    r = trap(381, (uint64_t)"Sandbox", 2, (uint64_t)request, 0, 0, 0, 0);
    if (!r.error || r.value != 14) return 10;
    request[0] = (uint64_t)&expected;
    request[5] = 1u << 30;
    request[6] = 1;
    r = trap(381, (uint64_t)"Sandbox", 2, (uint64_t)request, 0, 0, 0, 0);
    if (r.error || expected) return 11;
    request[6] |= 1ull << 32;
    r = trap(381, (uint64_t)"Sandbox", 2, (uint64_t)request, 0, 0, 0, 0);
    if (r.error || expected != 3) return 12;
    expected = 3;
    uint64_t path[5] = {4242, 1, (uint64_t)&expected, sizeof expected, 1};
    r = trap(381, (uint64_t)"Sandbox", 4, (uint64_t)path, 0, 0, 0, 0);
    if (!r.error || r.value != 45 || expected != 3) return 5;
    path[1]++;
    r = trap(381, (uint64_t)"Sandbox", 4, (uint64_t)path, 0, 0, 0, 0);
    if (!r.error || r.value != 3) return 6;
    r = trap(381, (uint64_t)"Sandbox", 4, 1, 0, 0, 0, 0);
    if (!r.error || r.value != 14) return 7;
    // 21D61 Sandbox 5 checks the request and type before reading strings.
    uint64_t extension[7] = {1, UINT64_C(1) << 32, 1, 0, (uint64_t)&expected};
    r = trap(381, (uint64_t)"Sandbox", 5, 1, 0, 0, 0, 0);
    if (!r.error || r.value != 14) return 15;
    r = trap(381, (uint64_t)"Sandbox", 5, (uint64_t)extension, 0, 0, 0, 0);
    if (!r.error || r.value != 22) return 16;
    extension[1] = 0;
    r = trap(381, (uint64_t)"Sandbox", 5, (uint64_t)extension, 0, 0, 0, 0);
    if (!r.error || r.value != 14) return 17;
    extension[0] = (uint64_t)"test-class";
    extension[3] = 4;
    r = trap(381, (uint64_t)"Sandbox", 5, (uint64_t)extension, 0, 0, 0, 0);
    if (!r.error || r.value != 14) return 18;
    volatile char resource[1024]; // freestanding probe, without a libc memset
    for (unsigned i=0; i<sizeof(resource); ++i) resource[i] = 'x';
    extension[2] = (uint64_t)resource;
    r = trap(381, (uint64_t)"Sandbox", 5, (uint64_t)extension, 0, 0, 0, 0);
    if (!r.error || r.value != 63) return 19;
    resource[sizeof(resource)-1] = 0;
    r = trap(381, (uint64_t)"Sandbox", 5, (uint64_t)extension, 0, 0, 0, 0);
    if (!r.error || r.value != 45) return 20;
    extension[3] = 2;
    extension[2] = 0;
    r = trap(381, (uint64_t)"Sandbox", 5, (uint64_t)extension, 0, 0, 0, 0);
    if (!r.error || r.value != 22) return 21;
    extension[2] = (uint64_t)"/missing-sandbox-parent/child";
    r = trap(381, (uint64_t)"Sandbox", 5, (uint64_t)extension, 0, 0, 0, 0);
    if (!r.error || r.value != 2) return 22;
    extension[2] = (uint64_t)"/dev/random/child";
    r = trap(381, (uint64_t)"Sandbox", 5, (uint64_t)extension, 0, 0, 0, 0);
    if (!r.error || r.value != 20) return 23;
    extension[2] = (uint64_t)"/dev/./random";
    r = trap(381, (uint64_t)"Sandbox", 5, (uint64_t)extension, 0, 0, 0, 0);
    return r.error && r.value == 1 && expected == 3 ? 0 : 24;
}

uint64_t ProbeSandboxExtensions(void) {
    // libsystem_sandbox on 21D61 allocates 2048 bytes for a file token.
    volatile char token[2049];
    for (unsigned i = 0; i < sizeof token; ++i) token[i] = '!';
    const char path[] = "/dev/random";
    uint64_t issue[7] = {(uintptr_t)"com.apple.app-sandbox.read", 0, (uintptr_t)path,
                         2, (uintptr_t)token, 0, 0};
    struct result r = trap(381, (uintptr_t)"Sandbox", 5, (uintptr_t)issue, 0, 0, 0, 0);
    if (r.error || r.value || token[2048] != '!') return 1;
    for (unsigned i = 0; i < 64; ++i)
        if (!(token[i] >= '0' && token[i] <= '9') && !(token[i] >= 'a' && token[i] <= 'f')) return 2;
    unsigned length = 64;
    while (length < 2048 && token[length]) ++length;
    if (length < 65 + sizeof path || length >= 2048 || token[64] != ';') return 3;
    for (unsigned i = 0; i < sizeof path; ++i)
        if (token[length + 1 - sizeof path + i] != path[i]) return 4;
    if (token[length + 1] != '!') return 5;
    char first_digest[64];
    for (unsigned i = 0; i < sizeof first_digest; ++i) first_digest[i] = token[i];
    issue[2] = (uintptr_t)"/dev/./random";
    issue[3] = 0; // Resolve the alias without a caller-supplied canonical-path assertion.
    r = trap(381, (uintptr_t)"Sandbox", 5, (uintptr_t)issue, 0, 0, 0, 0);
    if (r.error) return 10;
    for (unsigned i = 0; i < sizeof first_digest; ++i)
        if (token[i] != first_digest[i]) return 11;
    issue[0] = (uintptr_t)"com.apple.app-sandbox.read-write";
    r = trap(381, (uintptr_t)"Sandbox", 5, (uintptr_t)issue, 0, 0, 0, 0);
    if (r.error) return 12;
    unsigned differences = 0;
    for (unsigned i = 0; i < sizeof first_digest; ++i) differences += token[i] != first_digest[i];
    if (!differences) return 13;
    length = 64;
    while (length < 2048 && token[length]) ++length;
    uint64_t handle = UINT64_MAX;
    uint64_t consume[3] = {(uintptr_t)token, length + 1, (uintptr_t)&handle};
    r = trap(381, (uintptr_t)"Sandbox", 6, (uintptr_t)consume, 0, 0, 0, 0);
    if (r.error || r.value || handle != 0) return 6;
    uint64_t release[3] = {handle, 0, 0};
    r = trap(381, (uintptr_t)"Sandbox", 7, (uintptr_t)release, 0, 0, 0, 0);
    if (r.error || r.value) return 7;
    issue[4] = 1;
    r = trap(381, (uintptr_t)"Sandbox", 5, (uintptr_t)issue, 0, 0, 0, 0);
    if (!r.error || r.value != 14) return 8;
    consume[2] = 1;
    r = trap(381, (uintptr_t)"Sandbox", 6, (uintptr_t)consume, 0, 0, 0, 0);
    if (!r.error || r.value != 14) return 9;
    // Without a label, consume only copies out its handle and release does
    // not copy in the request. Bad request pointers still fail on consume.
    r = trap(381, (uintptr_t)"Sandbox", 6, 1, 0, 0, 0, 0);
    if (!r.error || r.value != 14) return 14;
    handle = UINT64_MAX;
    consume[0] = 1;
    consume[1] = 0;
    consume[2] = (uintptr_t)&handle;
    r = trap(381, (uintptr_t)"Sandbox", 6, (uintptr_t)consume, 0, 0, 0, 0);
    if (r.error || r.value || handle) return 15;
    r = trap(381, (uintptr_t)"Sandbox", 7, 1, 0, 0, 0, 0);
    if (r.error || r.value) return 16;
    const char mach_class[] = "probe.mach";
    const char service[] = "dev.ipaworkbench.probe";
    issue[0] = (uintptr_t)mach_class;
    issue[1] = 1;
    issue[2] = 0;
    issue[3] = 0;
    issue[4] = (uintptr_t)token;
    r = trap(381, (uintptr_t)"Sandbox", 5, (uintptr_t)issue, 0, 0, 0, 0);
    if (!r.error || r.value != 22) return 17;
    issue[2] = (uintptr_t)service;
    r = trap(381, (uintptr_t)"Sandbox", 5, (uintptr_t)issue, 0, 0, 0, 0);
    if (r.error || r.value) return 18;
    const char description[] =
        ";01;00000000;00000000;00000000;000000000000000a;probe.mach;dev.ipaworkbench.probe";
    for (unsigned i = 0; i < sizeof description; ++i)
        if (token[64 + i] != description[i]) return 19;
    for (unsigned i = 0; i < sizeof first_digest; ++i) first_digest[i] = token[i];
    issue[2] = (uintptr_t)"dev.ipaworkbench.another";
    r = trap(381, (uintptr_t)"Sandbox", 5, (uintptr_t)issue, 0, 0, 0, 0);
    if (r.error || r.value) return 20;
    differences = 0;
    for (unsigned i = 0; i < sizeof first_digest; ++i) differences += token[i] != first_digest[i];
    return differences ? 0 : 21;
}

uint64_t ProbeSysctlNames(void) {
    // kern_newsysctl.c name2oid input is counted and accepts a trailing dot.
    int request[2] = {0, 3}, mib[2] = {0};
    uint64_t size = sizeof mib;
    const char name[] = "kern.dyld_flags.";
    struct result r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size,
                           (uint64_t)name, sizeof name - 1, 0);
    if (r.error || size != 8 || mib[0] != 1) return 1;
    uint64_t flags = UINT64_MAX;
    r = trap(202, (uint64_t)mib, 2, (uint64_t)&flags, (uint64_t)&size, 0, 0, 0);
    if (r.error || flags) return 2;
    flags = 1;
    r = trap(202, (uint64_t)mib, 2, 0, 0, (uint64_t)&flags, sizeof flags, 0);
    if (!r.error || r.value != 1) return 3; // only launchd can set dyld_flags
    size = sizeof mib;
    r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size, 1, 4, 0);
    if (!r.error || r.value != 14) return 4;
    r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size, (uint64_t)name, 1024, 0);
    if (!r.error || r.value != 63) return 5;
    const char page_name[] = "hw.pagesize";
    // 21D61 has no hw.machine_arch OID, even though the SDK assigns it number 12.
    int arch[2] = {6, 12};
    const char arch_name[] = "hw.machine_arch";
    uint64_t arch_value = UINT64_MAX;
    size = sizeof arch_value;
    r = trap(202, (uint64_t)arch, 2, (uint64_t)&arch_value, (uint64_t)&size, 0, 0, 0);
    if (!r.error || r.value != 2 || arch_value != UINT64_MAX || size != sizeof arch_value) return 90;
    r = trap(274, (uint64_t)arch_name, sizeof arch_name-1, 0, (uint64_t)&size, 0, 0, 0);
    if (!r.error || r.value != 2) return 91;
    const char family_name[] = "hw.cpufamily";
    uint32_t family = 0;
    size = sizeof mib;
    r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size,
             (uint64_t)family_name, sizeof family_name - 1, 0);
    if (r.error || size != sizeof mib) return 60;
    size = sizeof family;
    r = trap(202, (uint64_t)mib, 2, (uint64_t)&family, (uint64_t)&size, 0, 0, 0);
    if (r.error || size != sizeof family || family != 0x2876f5b5) return 61;
    r = trap(202, (uint64_t)mib, 2, 0, 0, (uint64_t)&family, sizeof family, 0);
    if (!r.error || r.value != 1) return 62;
    size = sizeof mib;
    r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size,
             (uint64_t)page_name, sizeof page_name - 1, 0);
    if (r.error) return 6;
    uint64_t pagesize = 0;
    size = sizeof pagesize;
    r = trap(202, (uint64_t)mib, 2, (uint64_t)&pagesize, (uint64_t)&size, 0, 0, 0);
    if (r.error || size != 8 || pagesize != 16384) return 7;
    const char physmem[] = "hw.physmem";
    size = sizeof mib;
    r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size,
             (uint64_t)physmem, sizeof physmem - 1, 0);
    if (r.error || size != sizeof mib || mib[0] != 6 || mib[1] != 5) return 76;
    uint64_t compat = UINT64_MAX, total = 0;
    size = sizeof compat;
    r = trap(202, (uint64_t)mib, 2, (uint64_t)&compat, (uint64_t)&size, 0, 0, 0);
    if (r.error || size != 4 || (compat >> 32) != UINT32_MAX) return 77;
    mib[1] = 24;
    size = sizeof total;
    r = trap(202, (uint64_t)mib, 2, (uint64_t)&total, (uint64_t)&size, 0, 0, 0);
    if (r.error || size != 8 || total == 0 || (uint32_t)compat != (uint32_t)total) return 78;
    const char secure[] = "kern.secure_kernel";
    size = sizeof mib;
    r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size,
             (uint64_t)secure, sizeof secure - 1, 0);
    if (r.error || size != sizeof mib) return 8;
    uint32_t value = 0;
    size = sizeof value;
    r = trap(202, (uint64_t)mib, 2, (uint64_t)&value, (uint64_t)&size, 0, 0, 0);
    if (r.error || size != sizeof value || value != 1) return 9;
    r = trap(202, (uint64_t)mib, 2, 0, 0, (uint64_t)&value, sizeof value, 0);
    if (!r.error || r.value != 1) return 10;
    const char product[] = "kern.osproductversion";
    size = sizeof mib;
    r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size,
             (uint64_t)product, sizeof product - 1, 0);
    if (r.error || size != sizeof mib) return 11;
    char version[7] = {0};
    size = 0;
    r = trap(202, (uint64_t)mib, 2, 0, (uint64_t)&size, 0, 0, 0);
    if (r.error || size != sizeof version) return 12;
    r = trap(202, (uint64_t)mib, 2, (uint64_t)version, (uint64_t)&size, 0, 0, 0);
    const char expected[] = "17.3.1";
    if (r.error || size != sizeof expected) return 13;
    for (unsigned i = 0; i < sizeof expected; ++i) if (version[i] != expected[i]) return 14;
    r = trap(202, (uint64_t)mib, 2, 0, 0, (uint64_t)expected, sizeof expected, 0);
    if (!r.error || r.value != 1) return 15;
    const char support[] = "kern.iossupportversion";
    size = sizeof mib;
    r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size,
             (uint64_t)support, sizeof support - 1, 0);
    if (r.error || size != sizeof mib || mib[0] != 1) return 79;
    size = 0;
    r = trap(202, (uint64_t)mib, 2, 0, (uint64_t)&size, 0, 0, 0);
    if (r.error || size != 1) return 80;
    char support_value[2] = {23, 42};
    size = sizeof support_value;
    r = trap(274, (uint64_t)support, sizeof support - 1, (uint64_t)support_value,
             (uint64_t)&size, 0, 0, 0);
    if (r.error || size != 1 || support_value[0] || support_value[1] != 42) return 81;
    r = trap(202, (uint64_t)mib, 2, 0, 0, (uint64_t)expected, sizeof expected, 0);
    if (!r.error || r.value != 1) return 82;
    const char key[] = "hw.product", identifier[] = "iPhone16,2";
    size = sizeof mib;
    r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size, (uint64_t)key, sizeof key - 1, 0);
    if (r.error || mib[0] != 6 || mib[1] != 27) return 16;
    char actual[sizeof identifier];
    size = sizeof actual;
    r = trap(202, (uint64_t)mib, 2, (uint64_t)actual, (uint64_t)&size, 0, 0, 0);
    if (r.error || size != sizeof identifier) return 17;
    for (unsigned i = 0; i < size; ++i) if (actual[i] != identifier[i]) return 18;
    r = trap(202, (uint64_t)mib, 2, 0, 0, (uint64_t)identifier, sizeof identifier, 0);
    if (!r.error || r.value != 1) return 19;
    const char target_key[] = "hw.target", board[] = "D84AP";
    size = sizeof mib;
    r = trap(202, (uint64_t)request, 2, (uint64_t)mib, (uint64_t)&size,
             (uint64_t)target_key, sizeof target_key-1, 0);
    if (r.error || size != sizeof mib || mib[0] != 6 || mib[1] != 26) return 26;
    size = sizeof actual;
    r = trap(202, (uint64_t)mib, 2, (uint64_t)actual, (uint64_t)&size, 0, 0, 0);
    if (r.error || size != sizeof board) return 27;
    for (unsigned i = 0; i < size; ++i) if (actual[i] != board[i]) return 28;
    int route[] = {4,17,0,0,3,0};
    for (int op = 3; op <= 6; op += 3) {
        route[4] = op;
        uint8_t intact = 0xa7;
        size = 1;
        r = trap(202, (uint64_t)route, 6, (uint64_t)&intact, (uint64_t)&size, 0, 0, 0);
        if (r.error || size || intact != 0xa7) return 29;
        r = trap(202, (uint64_t)route, 6, 0, 0, (uint64_t)&intact, 1, 0);
        if (!r.error || r.value != 1) return 30;
    }
    // lockdown_mode.c: OID_AUTO under security.mac, read-only int from boot.
    int lockdown_oid[3], state = -1;
    const char lockdown_name[] = "security.mac.lockdown_mode_state";
    size = sizeof lockdown_oid;
    r = trap(202, (uint64_t)request, 2, (uint64_t)lockdown_oid, (uint64_t)&size,
             (uint64_t)lockdown_name, sizeof lockdown_name - 1, 0);
    if (r.error || size != sizeof lockdown_oid) return 20;
    size = 0;
    r = trap(202, (uint64_t)lockdown_oid, 3, 0, (uint64_t)&size, 0, 0, 0);
    if (r.error || size != sizeof state) return 21;
    r = trap(202, (uint64_t)lockdown_oid, 3, (uint64_t)&state, (uint64_t)&size, 0, 0, 0);
    if (r.error || state) return 22;
    r = trap(202, (uint64_t)lockdown_oid, 3, 0, 0, (uint64_t)&state, sizeof state, 0);
    return r.error && r.value == 1 ? 0 : 23;
}

// A process starts in /.
static void enter_bundle(void) {
    trap(12, (uint64_t)"/private/var/containers/Bundle/Application/00000000-0000-0000-0000-000000000000/NativeKernel.app", 0, 0, 0, 0, 0, 0);
}

uint64_t ProbeDirectory(void) {
    // xnu-10002.81.5 sys/dirent.h, vfs_syscalls.c getdirentries64,
    // kern_descrip.c finishdup. The read cookie belongs to the fileglob.
    enter_bundle();
    struct result r = trap(5, (uint64_t)".", 0x1100000, 0, 0, 0, 0, 0);
    if (r.error) return 1;
    uint64_t fd = r.value;
    r = trap(41, fd, 0, 0, 0, 0, 0, 0);
    if (r.error) return 2;
    uint64_t copy = r.value, base = 99;
    if (trap(92, fd, 1, 0, 0, 0, 0, 0).value != 1 || trap(92, copy, 1, 0, 0, 0, 0, 0).value) return 3;
    uint8_t buf[1024] __attribute__((aligned(8)));
    r = trap(344, fd, (uint64_t)buf, 32, (uint64_t)&base, 0, 0, 0);
    if (r.error || r.value != 32 || base || buf[20] != 4 || buf[21] != '.' || buf[22]) return 4;
    if (trap(6, fd, 0, 0, 0, 0, 0, 0).error) return 5;
    r = trap(344, copy, (uint64_t)buf, sizeof buf, (uint64_t)&base, 0, 0, 0);
    if (r.error || !base || r.value < 32 || *(uint32_t*)(buf + 1020) != 1 ||
        buf[20] != 4 || buf[21] != '.' || buf[22] != '.' || buf[23]) return 6;
    unsigned files = 0;
    for (uint64_t i = 0; i < r.value;) {
        uint16_t len = *(uint16_t*)(buf + i + 16);
        if (len < 24 || len % 8 || i + len > r.value) return 7;
        if (buf[i + 20] == 8) {
            uint8_t st[144];
            if (trap(338, (uint64_t)(buf+i+21), (uint64_t)st, 0, 0, 0, 0, 0).error) return 8;
            if (*(uint64_t*)(st+8) != *(uint64_t*)(buf+i)) return 9;
            ++files;
        }
        i += len;
    }
    if (files < 2) return 10;
    r = trap(344, copy, (uint64_t)buf, sizeof buf, (uint64_t)&base, 0, 0, 0);
    if (r.error || r.value != 0 || *(uint32_t*)(buf+1020) != 1) return 11;
    return trap(6, copy, 0, 0, 0, 0, 0, 0).error;
}

uint64_t ProbeFiles(void) {
    // syscalls.master, sys/{stat,fcntl}.h; sys_generic.c positional I/O.
    enter_bundle();
    struct result r = trap(5, (uint64_t)"NativeKernel", 0, 0, 0, 0, 0, 0);
    if (r.error) return 1;
    uint64_t fd = r.value;
    uint8_t st[144];
    r = trap(339, fd, (uint64_t)st, 0, 0, 0, 0, 0);
    if (r.error || *(uint16_t*)(st + 4) != 0100444 || *(int64_t*)(st + 96) <= 0) return 2;
    uint32_t fsid[2] = {*(uint32_t*)st, 0};
    char path[1024];
    r = trap(427, (uint64_t)path, sizeof path, (uint64_t)fsid, *(uint64_t*)(st + 8), 0, 0, 0);
    if (r.error || r.value < 14 || path[r.value - 1] || path[r.value - 2] != 'l') return 12;
    r = trap(427, (uint64_t)path, 1, (uint64_t)fsid, *(uint64_t*)(st + 8), 0, 0, 0);
    if (!r.error || r.value != 28) return 13;
    uint32_t magic = 0, again = 0;
    r = trap(153, fd, (uint64_t)&magic, 4, 0, 0, 0, 0);
    if (r.error || r.value != 4 || magic != 0xfeedfacf) return 3;
    r = trap(3, fd, (uint64_t)&again, 4, 0, 0, 0, 0);
    if (r.error || r.value != 4 || magic != again) return 4;
    r = trap(197, 0, 4, 3, 2 | 0x40000, fd, 0, 0);
    if (r.error || *(uint32_t*)r.value != magic) return 14;
    uint64_t mapped = r.value;
    *(uint32_t*)mapped = 0;
    r = trap(153, fd, (uint64_t)&again, 4, 0, 0, 0, 0);
    if (r.error || again != magic) return 15; // private mapping leaves file unchanged
    r = trap(73, mapped, 16384, 0, 0, 0, 0, 0);
    if (r.error) return 16;
    // kern_mman.c::mmap, MAP_RESILIENT_MEDIA on an intact vnode.
    for (uint32_t type = 1; type <= 2; ++type) {
        r = trap(197, 0, 4, 1, type | 0x44000, fd, 0, 0);
        if (r.error || *(uint32_t*)r.value != magic) return 17;
        if (trap(73, r.value, 16384, 0, 0, 0, 0, 0).error) return 18;
    }
    r = trap(197, 0, 4, 1, 0x45002, UINT64_MAX, 0, 0);
    if (!r.error || r.value != 22) return 19;
    r = trap(153, fd, (uint64_t)&again, 4, UINT64_MAX, 0, 0, 0);
    if (!r.error || r.value != 22) return 5;
    r = trap(92, fd, 2, 1, 0, 0, 0, 0);
    if (r.error) return 6;
    r = trap(92, fd, 1, 0, 0, 0, 0, 0);
    if (r.error || r.value != 1) return 7;
    r = trap(6, fd, 0, 0, 0, 0, 0, 0);
    if (r.error) return 8;
    r = trap(6, fd, 0, 0, 0, 0, 0, 0);
    if (!r.error || r.value != 9) return 9;
    r = trap(5, (uint64_t)"does-not-exist", 0, 0, 0, 0, 0, 0);
    if (!r.error || r.value != 2) return 10;
    r = trap(5, (uint64_t)"NativeKernel", 1, 0, 0, 0, 0, 0);
    return r.error && r.value == 30 ? 0 : 11;
}

uint64_t ProbeNoReserve(void) {
    // sys/mman.h: MAP_PRIVATE | MAP_NORESERVE | MAP_ANON | MAP_UNIX03.
    const uint32_t size = 2 * 16384;
    struct result r = trap(197, 0, size, 3, 0x41042, 0xf6000000u, 0, 0);
    if (r.error) return 1;
    volatile uint8_t *p = (volatile uint8_t*)r.value;
    if (p[0] || p[size - 1]) return 2;
    p[0] = 17;
    p[size - 1] = 42;
    if (p[0] != 17 || p[size - 1] != 42) return 3;
    return trap(73, r.value, size, 0, 0, 0, 0, 0).error;
}

uint64_t ProbeAnonymousNoCache(void) {
    const uint64_t page = 16384, size = 6 * page;
    // Compare the internal VM object's zero-fill, writable pages and lifetime
    // with and without MAP_NOCACHE, for both valid inheritance modes.
    const uint32_t flags[] = {0x41002, 0x41402, 0x41401};
    for (unsigned i = 0; i < sizeof(flags) / sizeof(flags[0]); ++i) {
        struct result r = trap(197, 0, size, 3, flags[i], UINT64_MAX, 0, 0);
        if (r.error) return 1;
        volatile uint8_t *bytes = (volatile uint8_t*)r.value;
        for (uint64_t off = 0; off < size; off += page) {
            if (bytes[off] || bytes[off + page - 1]) return 2;
            bytes[off] = (uint8_t)(off / page + 1);
            bytes[off + page - 1] = 42;
        }
        for (uint64_t off = 0; off < size; off += page)
            if (bytes[off] != off / page + 1 || bytes[off + page - 1] != 42) return 3;
        if (trap(73, r.value, size, 0, 0, 0, 0, 0).error) return 4;
    }
    return 0;
}

uint64_t ProbeMemoryProtection(void) {
    struct result r = trap(197, 0, 32768, 3, 0x41002, UINT64_MAX, 0, 0);
    if (r.error) return 1;
    uint64_t address = r.value;
    if (*(uint64_t*)address || *(uint64_t*)(address + 16384)) return 2;
    r = trap(74, address, 16384, 1, 0, 0, 0, 0);
    if (r.error) return 3;
    r = trap(74, address, 16384, 2, 0, 0, 0, 0); // WRITE also implies READ
    if (r.error || *(uint64_t*)address) return 4;
    *(uint64_t*)address = 42;
    uint64_t task = trap((uint64_t)-28, 0, 0, 0, 0, 0, 0, 0).value;
    // kern_mman.c MADV_RANDOM and osfmk/vm/vm_user.c page rounding.
    r = trap(75, address + 5, 18, 1, 0, 0, 0, 0);
    if (r.error || *(uint64_t*)address != 42) return 12;
    // WILLNEED spans two protections and must skip PROT_NONE, leave data
    // intact, accept an empty range, and reject a nonempty hole.
    if (trap(74, address + 16384, 16384, 0, 0, 0, 0, 0).error ||
        trap(75, address + 5, 16384, 3, 0, 0, 0, 0).error ||
        trap(75, UINT64_MAX, 0, 3, 0, 0, 0, 0).error ||
        *(uint64_t*)address != 42 ||
        trap(74, address + 16384, 16384, 3, 0, 0, 0, 0).error) return 19;
    if (trap((uint64_t)-14, task, address, 16384, 0, 1, 0, 0).value ||
        trap((uint64_t)-14, task, address, 16384, 0, 0x13, 0, 0).value) return 13;
    if (*(uint64_t*)address != 42) return 14;
    *(uint64_t*)address = 41;
    uint32_t type = 0;
    if (trap((uint64_t)-76, task, task, (uint64_t)&type, 0, 0, 0, 0).value || type != (1u << 16)) return 15;
    if (trap((uint64_t)-76, task, 0, (uint64_t)&type, 0, 0, 0, 0).value != 15 || type != (1u << 16)) return 16;
    if (trap((uint64_t)-76, task, UINT32_MAX, (uint64_t)&type, 0, 0, 0, 0).value || type != (1u << 20)) return 17;
    r = trap((uint64_t)-14, task, address, 16384, 1, 1, 0, 0);
    if (r.value) return 9;
    r = trap(74, address, 16384, 3, 0, 0, 0, 0);
    if (!r.error || r.value != 13) return 10;
    r = trap((uint64_t)-14, task, address, 16384, 0, 3, 0, 0);
    if (r.value != 2) return 11;
    r = trap(74, address + 1, 16384, 1, 0, 0, 0, 0);
    if (!r.error || r.value != 22) return 5;
    r = trap(73, address, 16384, 0, 0, 0, 0, 0);
    if (r.error) return 6;
    r = trap(75, address, 32768, 2, 0, 0, 0, 0);
    if (!r.error || r.value != 22) return 18;
    r = trap(75, address + 1, 32767, 3, 0, 0, 0, 0);
    if (!r.error || r.value != 22) return 20;
    r = trap(74, address, 32768, 1, 0, 0, 0, 0);
    if (!r.error || r.value != 12) return 7;
    r = trap(73, address + 16384, 16384, 0, 0, 0, 0, 0);
    return r.error ? 8 : 0;
}

uint64_t ProbeMounts(void) {
    struct result r = trap(347, 0, 0, 2, 0, 0, 0, 0);
    if (r.error || r.value != 1) return 1; // this probe runs without cache
    uint8_t mount[2168];
    r = trap(347, (uint64_t)mount, sizeof mount, 2, 0, 0, 0, 0);
    if (r.error || r.value != 1 || *(uint32_t*)(mount + 48) != 1 ||
        (*(uint32_t*)(mount + 64) & 0x4001) != 0x4001 || mount[88] != '/') return 2;
    r = trap(347, 1, sizeof mount, 2, 0, 0, 0, 0);
    if (!r.error || r.value != 14) return 3;
    uint32_t attr[6] = {5, 6, 0x80060000, 0, 0, 0};
    r = trap(220, (uint64_t)"/", (uint64_t)attr, (uint64_t)mount, sizeof mount, 0, 0, 0);
    return r.error && r.value == 22 ? 0 : 4; // no persistent volume UUID
}

uint64_t ProbeActivityIds(void) {
    // xnu-10002.81.5 ipc/ipc_voucher.c: allocate before copyout, target unused.
    uint64_t id = 0, out = (uint64_t)&id;
    if (trap(-43, 0, 0, out, 0, 0, 0, 0).value != 4 ||
        trap(-43, 0, 17, out, 0, 0, 0, 0).value != 4 || id) return 1;
    if (trap(-43, 0, 16, out, 0, 0, 0, 0).value || id != 1) return 2;
    if (trap(-43, 0, 2, 0, 0, 0, 0, 0).value != 14) return 3;
    if (trap(-43, 0, 1, out, 0, 0, 0, 0).value || id != 19) return 4;
    return 0;
}

uint64_t ProbeUnsignedPager(void) {
    // xnu-10002.81.5 mach/dyld_pager.h and vm_unix.c: unsigned file
    // ranges cannot provide a linked private mapping.
    enter_bundle();
    struct result fd = trap(5, (uint64_t)"Info.plist", 0, 0, 0, 0, 0, 0);
    if (fd.error) return 1;
    struct { int32_t fd, prot; uint64_t offset, address, size; } region = {
        (int32_t)fd.value, 1, 0, 0x500000000, 0x4000
    };
    struct {
        uint32_t version; uint16_t page, format;
        uint32_t binds_offset, binds_count, chains_offset, chains_size;
        uint64_t slide, base;
        uint32_t segments, offset;
    } blob = {7, 0x4000, 6, 40, 0, 40, 8, 0, region.address, 1, 0};
    struct result r = trap(550, (uint64_t)&region, 1, (uint64_t)&blob, sizeof(blob), 0, 0, 0);
    trap(6, fd.value, 0, 0, 0, 0, 0, 0);
    return r.error && r.value == 22 ? 0 : 2;
}

uint64_t ProbeTimebase(void) {
    // clock.c mach_timebase_info_trap ignores copyout's return value.
    uint32_t info[2] = {0};
    struct result r = trap((uint64_t)-89, (uint64_t)info, 0, 0, 0, 0, 0, 0);
    if (r.value || info[0] != 125 || info[1] != 3) return 1;
    r = trap((uint64_t)-89, 1, 0, 0, 0, 0, 0, 0);
    if (r.value) return 2;
    int device_type = -1;
    r = trap(54, 2, 0x4004667a, (uint64_t)&device_type, 0, 0, 0, 0);
    if (!r.error || r.value != 25 || device_type != -1) return 3;
    r = trap(54, 99, 0x4004667a, (uint64_t)&device_type, 0, 0, 0, 0);
    return r.error && r.value == 9 ? 0 : 4;
}

int main(void) { return 0; }
