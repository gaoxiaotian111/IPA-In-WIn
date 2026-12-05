#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <os/proc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>

static void *consume_cpu(void *unused) {
    (void)unused;
    mach_timebase_info_data_t scale;
    mach_timebase_info(&scale);
    const uint64_t end = mach_absolute_time() + 180000000ull * scale.denom / scale.numer;
    while (mach_absolute_time() < end) {}
    return NULL;
}

static int basic(task_name_t port, task_basic_info_64_2_data_t *info) {
    mach_msg_type_number_t n = TASK_BASIC_INFO_64_2_COUNT;
    return task_info(port, TASK_BASIC_INFO_64_2, (task_info_t)info, &n) == KERN_SUCCESS &&
           n == TASK_BASIC_INFO_64_2_COUNT && info->policy == POLICY_TIMESHARE && !info->suspend_count;
}

static uint64_t finished_cpu(const task_basic_info_64_2_data_t *info) {
    return ((uint64_t)info->user_time.seconds + info->system_time.seconds) * 1000000 +
           info->user_time.microseconds + info->system_time.microseconds;
}

static int verify_task_basic(void) {
    task_basic_info_64_2_data_t before, live, after;
    integer_t words[TASK_BASIC_INFO_64_2_COUNT + 1];
    memset(words, 0x45, sizeof words);
    mach_msg_type_number_t n = TASK_BASIC_INFO_64_2_COUNT - 1;
    task_name_t name = MACH_PORT_NULL;
    if (task_info(mach_task_self(), TASK_BASIC_INFO_64_2, words, &n) != KERN_INVALID_ARGUMENT ||
        words[0] != 0x45454545 || task_name_for_pid(mach_task_self(), getpid(), &name)) return 0;
    n = TASK_BASIC_INFO_64_2_COUNT + 1;
    if (task_info(name, TASK_BASIC_INFO_64_2, words, &n) || n != TASK_BASIC_INFO_64_2_COUNT ||
        words[n] != 0x45454545 || !basic(name, &before)) return 0;
    size_t size = 8 * 1024 * 1024;
    char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) return 0;
    memset(p, 1, size);
    if (!basic(mach_task_self(), &live) || live.virtual_size < before.virtual_size + size ||
        live.resident_size < before.resident_size + size / 2 || munmap(p, size) ||
        !basic(name, &after) || after.virtual_size + size != live.virtual_size) return 0;
    pthread_t worker;
    if (pthread_create(&worker, NULL, consume_cpu, NULL) || pthread_join(worker, NULL)) return 0;
    for (unsigned i = 0; i < 20; ++i) {
        if (!basic(name, &after)) return 0;
        if (finished_cpu(&after) > finished_cpu(&before)) return mach_port_deallocate(mach_task_self(), name) == 0;
        usleep(10000);
    }
    return 0;
}

static int verify_task_events(void) {
    const mach_port_t task = mach_task_self();
    mach_port_t mailbox;
    task_name_t name;
    if (task_name_for_pid(task, getpid(), &name) ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &mailbox)) return 0;
    integer_t words[TASK_EVENTS_INFO_COUNT + 1];
    memset(words, 0x45, sizeof words);
    mach_msg_type_number_t n = TASK_EVENTS_INFO_COUNT - 1;
    if (task_info(task, TASK_EVENTS_INFO, words, &n) != KERN_INVALID_ARGUMENT ||
        words[0] != 0x45454545) return 0;
    n = TASK_EVENTS_INFO_COUNT + 1;
    if (task_info(name, TASK_EVENTS_INFO, words, &n) || n != TASK_EVENTS_INFO_COUNT ||
        words[n] != 0x45454545) return 0;
    task_events_info_data_t before, after;
    memcpy(&before, words, sizeof before);
    for (unsigned i = 0; i < 3; ++i) {
        struct { mach_msg_header_t header; mach_msg_trailer_t trailer; } msg = {0};
        msg.header.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0);
        msg.header.msgh_size = sizeof msg.header;
        msg.header.msgh_remote_port = mailbox;
        msg.header.msgh_id = 123;
        if (write(-1, "x", 1) != -1 || errno != EBADF ||
            mach_msg(&msg.header, MACH_SEND_MSG, sizeof msg.header, 0, MACH_PORT_NULL, 0, MACH_PORT_NULL) ||
            mach_msg(&msg.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof msg, mailbox, 0, MACH_PORT_NULL) ||
            msg.header.msgh_id != 123) return 0;
    }
    n = TASK_EVENTS_INFO_COUNT;
    if (task_info(task, TASK_EVENTS_INFO, (task_info_t)&after, &n) || n != TASK_EVENTS_INFO_COUNT) return 0;
    // Each snapshot includes the incoming request and excludes its own reply.
    if (after.messages_sent - before.messages_sent < 4 ||
        after.messages_received - before.messages_received < 4 ||
        after.syscalls_mach - before.syscalls_mach < 7 ||
        after.syscalls_unix - before.syscalls_unix < 3) return 0;
    return !mach_port_mod_refs(task, mailbox, MACH_PORT_RIGHT_RECEIVE, -1) && !mach_port_deallocate(task, name);
}

static int verify_vm_counts(void) {
    host_t host = mach_host_self();
    vm_statistics_data_t before, live, after;
    for (unsigned capacity = 11; capacity <= 16; ++capacity) {
        natural_t words[17];
        for (unsigned i = 0; i < 17; ++i) words[i] = 0xcafe1234;
        mach_msg_type_number_t n = capacity;
        kern_return_t kr = host_statistics(host, HOST_VM_INFO, (host_info_t)words, &n);
        if (capacity < 12) {
            if (kr != KERN_FAILURE || words[0] != 0xcafe1234) return 0;
        } else if (kr || n != (capacity >= 15 ? 15u : capacity >= 14 ? 14u : 12u) ||
                   words[n] != 0xcafe1234) return 0;
    }
    size_t page = getpagesize(), bytes = 8 * 1024 * 1024;
    mach_msg_type_number_t n = HOST_VM_INFO_COUNT;
    sleep(1); // XNU rate-limits each output revision in one-second windows.
    if (host_statistics(host, HOST_VM_INFO, (host_info_t)&before, &n)) return 0;
    size_t available = os_proc_available_memory();
    unsigned char *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return 0;
    for (size_t i = 0; i < bytes; i += page) p[i] = 1;
    if (host_statistics(host, HOST_VM_INFO, (host_info_t)&live, &n) ||
        live.active_count <= before.active_count || live.free_count >= before.free_count ||
        live.zero_fill_count < before.zero_fill_count + bytes/page ||
        available != os_proc_available_memory() + bytes) return 0;
    task_vm_info_data_t task;
    n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&task, &n) ||
        n < TASK_VM_INFO_REV4_COUNT || task.limit_bytes_remaining != os_proc_available_memory()) return 0;
    if (munmap(p, bytes)) return 0;
    n = HOST_VM_INFO_COUNT;
    sleep(1);
    return !host_statistics(host, HOST_VM_INFO, (host_info_t)&after, &n) &&
           after.active_count < live.active_count && after.free_count > live.free_count &&
           os_proc_available_memory() == available;
}

static int verify_vm64(void) {
    _Static_assert(sizeof(vm_statistics64_data_t) == 38 * sizeof(integer_t), "VM64 ABI");
    const host_t host = mach_host_self();
    const unsigned capacities[] = {23, 24, 37, 38, 39};
    for (unsigned i = 0; i < sizeof(capacities)/sizeof(capacities[0]); ++i) {
        natural_t words[40];
        for (unsigned j = 0; j < 40; ++j) words[j] = 0xcafe1234;
        mach_msg_type_number_t n = capacities[i];
        kern_return_t kr = host_statistics64(host, HOST_VM_INFO64, (host_info64_t)words, &n);
        if (capacities[i] < 24) {
            if (kr != KERN_FAILURE || words[0] != 0xcafe1234) return 0;
        } else if (kr || n != (capacities[i] >= 38 ? 38u : 24u) || words[n] != 0xcafe1234) return 0;
    }
    sleep(1);
    vm_statistics64_data_t before, live, released;
    mach_msg_type_number_t n = HOST_VM_INFO64_COUNT;
    if (host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&before, &n)) return 0;
    const size_t bytes = 8 * 1024 * 1024, page = getpagesize();
    volatile unsigned char *p = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return 0;
    for (size_t i = 0; i < bytes; i += page) p[i] = 7;
    if (host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&live, &n) ||
        live.internal_page_count <= before.internal_page_count ||
        live.internal_page_count + live.external_page_count != live.active_count ||
        live.zero_fill_count < before.zero_fill_count + bytes/page || munmap((void *)p, bytes)) return 0;
    sleep(1);
    return !host_statistics64(host, HOST_VM_INFO64, (host_info64_t)&released, &n) &&
           released.internal_page_count < live.internal_page_count && released.free_count > live.free_count;
}

static int verify_wiring(void) {
    size_t page = getpagesize();
    unsigned char *p = mmap(NULL, 3*page, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED || mlock(p+1, page) || mlock(p+page, 1) || munlock(p+1, page) ||
        mlock((void *)UINTPTR_MAX, 0) || mlock((void *)UINTPTR_MAX, 2) != -1 || errno != EINVAL)
        return 0;
    // The first two locks overlap on one page. One unwire leaves it resident.
    sleep(1);
    vm_statistics_data_t live, released;
    int mib[] = {CTL_HW, HW_USERMEM};
    uint32_t usermem_live, usermem_released;
    uint64_t physical;
    size_t len = sizeof(physical);
    if (sysctlbyname("hw.memsize", &physical, &len, NULL, 0) || len != sizeof(physical)) return 0;
    len = sizeof(usermem_live);
    if (sysctl(mib, 2, &usermem_live, &len, NULL, 0) || len != sizeof(usermem_live)) return 0;
    mach_msg_type_number_t n = HOST_VM_INFO_COUNT;
    if (host_statistics(mach_host_self(), HOST_VM_INFO, (host_info_t)&live, &n) || !live.wire_count ||
        usermem_live != (uint32_t)(physical - page * live.wire_count) ||
        munlock(p+page, 1) || munmap(p+2*page, page) ||
        mlock(p+page, 2*page) != -1 || errno != ENOMEM) return 0;
    if (host_statistics(mach_host_self(), HOST_VM_INFO, (host_info_t)&released, &n) ||
        released.wire_count + 1 != live.wire_count || munmap(p, 2*page)) return 0;
    if (sysctlbyname("hw.usermem", &usermem_released, &len, NULL, 0) ||
        len != sizeof(usermem_released) || usermem_released != usermem_live + (uint32_t)page) return 0;
    return 1;
}

int main(void) {
    size_t page = (size_t)getpagesize();
    unsigned char *p = mmap(NULL, 4*page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED) return 1;
    memset(p, 0x43, 4*page);
    if (mprotect(p+2*page, page, PROT_READ) || madvise(p+page+7, page, MADV_FREE) ||
        p[0] != 0x43 || p[3*page] != 0x43) return 2;
    for (size_t i=page; i<3*page; ++i) if (p[i] && p[i] != 0x43) return 3;
    p[page] = 91;
    if (p[page] != 91 || munmap(p+2*page, page) || madvise(p+page, 2*page, MADV_FREE) != -1 ||
        errno != EINVAL || madvise(NULL, page, MADV_FREE) != -1 || errno != EINVAL ||
        madvise(NULL, 0, MADV_FREE) || munmap(p, 2*page) || munmap(p+3*page, page)) return 4;
    puts("MADV_FREE rounded range, adjacent data, read-only mapping, hole and null verified");
    if (!verify_vm_counts()) return 5;
    puts("host VM revisions, touched pages and application memory allowance verified");
    if (!verify_vm64()) return 9;
    puts("host VM64 revisions, pageable backing and live anonymous pages verified");
    if (!verify_wiring()) return 6;
    puts("overlapping page locks, unwire, overflow and hole verified");
    if (!verify_task_basic()) return 7;
    puts("task basic sizes, terminated CPU time and reply length verified");
    if (!verify_task_events()) return 8;
    puts("task events reply length and live Mach, Unix and IPC counters verified");
    return 0;
}
