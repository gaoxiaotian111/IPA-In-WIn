// How long other threads wait while a game with much memory asks for the memory
// statistics of the system and its own size, as many do every second.
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static atomic_int done;
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

// A thread that only sends messages and maps memory, like the audio and display threads.
static uint64_t longest_call[2];
static void *other(void *unused) {
    (void)unused;
    mach_port_t port;
    while (!done) {
        uint64_t begin = now();
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port) ||
            mach_port_mod_refs(mach_task_self(), port, MACH_PORT_RIGHT_RECEIVE, -1)) exit(2);
        uint64_t time = now() - begin;
        if (time > longest_call[0]) longest_call[0] = time;
        begin = now();
        char *p = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (p == MAP_FAILED) exit(3);
        for (int i = 0; i < 65536; i += 4096) p[i] = 1;
        munmap(p, 65536);
        time = now() - begin;
        if (time > longest_call[1]) longest_call[1] = time;
        usleep(500);
    }
    return NULL;
}

int main(int argc, char **argv) {
    const size_t megabytes = argc > 1 ? (size_t)atoi(argv[1]) : 2048;
    const int rounds = argc > 2 ? atoi(argv[2]) : 10;
    const size_t size = megabytes << 20;
    char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (memory == MAP_FAILED) return 1;
    for (size_t i = 0; i < size; i += 4096) memory[i] = 1;
    pthread_t thread;
    pthread_create(&thread, NULL, other, NULL);
    usleep(200000);
    const uint64_t alone[2] = {longest_call[0], longest_call[1]};
    longest_call[0] = longest_call[1] = 0;
    uint64_t host_time = 0, host_longest = 0, task_time = 0, task_longest = 0, vm_time = 0, vm_longest = 0;
    uint64_t active = 0, resident = 0;
    for (int i = 0; i < rounds; ++i) {
        vm_statistics64_data_t vm;
        mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
        uint64_t begin = now(), time;
        if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&vm, &count)) return 4;
        time = now() - begin; host_time += time; if (time > host_longest) host_longest = time;
        active = vm.active_count;
        struct mach_task_basic_info basic;
        count = MACH_TASK_BASIC_INFO_COUNT;
        begin = now();
        if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&basic, &count)) return 5;
        time = now() - begin; task_time += time; if (time > task_longest) task_longest = time;
        resident = basic.resident_size;
        task_vm_info_data_t info;
        count = TASK_VM_INFO_COUNT;
        begin = now();
        if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count)) return 6;
        time = now() - begin; vm_time += time; if (time > vm_longest) vm_longest = time;
        usleep(100000);
    }
    done = 1;
    pthread_join(thread, NULL);
    printf("%zu MB: host_statistics64 %.2f ms (longest %.2f), MACH_TASK_BASIC_INFO %.2f ms (%.2f), TASK_VM_INFO %.2f ms (%.2f)\n", megabytes,
           host_time / 1e6 / rounds, host_longest / 1e6, task_time / 1e6 / rounds, task_longest / 1e6, vm_time / 1e6 / rounds, vm_longest / 1e6);
    printf("longest message %.2f ms, longest mmap %.2f ms; alone %.2f and %.2f ms\n", longest_call[0] / 1e6, longest_call[1] / 1e6, alone[0] / 1e6, alone[1] / 1e6);
    const uint64_t pages = size / (uint64_t)getpagesize();
    const int right = active >= pages && resident >= size;
    printf("active %llu pages, resident %llu MB: %s\n", active, resident >> 20, right ? "complete" : "INCOMPLETE");
    return right ? 0 : 7;
}
