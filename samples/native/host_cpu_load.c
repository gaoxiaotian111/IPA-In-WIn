// xnu-10002.81.5 osfmk/kern/host.c: host_statistics,
// host_statistics64 and rate_limit_host_statistics; kern/processor.c:
// processor_cpu_load_info. Exercise the real libsystem_kernel MIG clients.
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <mach/processor_info.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHECK(test) do { if (!(test)) { printf("host CPU load check failed at line %d\n", __LINE__); return 1; } } while (0)

static kern_return_t statistics(host_t host, int wide, natural_t *words,
                                mach_msg_type_number_t *count) {
    return wide ? host_statistics64(host, HOST_CPU_LOAD_INFO, (host_info64_t)words, count)
                : host_statistics(host, HOST_CPU_LOAD_INFO, (host_info_t)words, count);
}

static int processor_sum(host_t host, uint32_t sum[CPU_STATE_MAX]) {
    natural_t slots = 0;
    mach_msg_type_number_t count = 0;
    processor_info_array_t words = NULL;
    if (host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &slots, &words, &count)) return 0;
    int ok = slots && count == slots * PROCESSOR_CPU_LOAD_INFO_COUNT;
    memset(sum, 0, CPU_STATE_MAX * sizeof(*sum));
    if (ok) {
        const processor_cpu_load_info_t counters = (processor_cpu_load_info_t)words;
        for (natural_t i = 0; i < slots; ++i)
            for (unsigned state = 0; state < CPU_STATE_MAX; ++state)
                sum[state] += counters[i].cpu_ticks[state];
    }
    return !vm_deallocate(mach_task_self(), (vm_address_t)words,
                          count * sizeof(*words)) && ok;
}

static int capacity_checks(host_t host, int wide) {
    const unsigned capacities[] = {0, HOST_CPU_LOAD_INFO_COUNT - 1,
                                   HOST_CPU_LOAD_INFO_COUNT, HOST_CPU_LOAD_INFO_COUNT + 1};
    for (unsigned i = 0; i < sizeof(capacities) / sizeof(capacities[0]); ++i) {
        natural_t words[CPU_STATE_MAX + 2];
        for (unsigned j = 0; j < CPU_STATE_MAX + 2; ++j) words[j] = 0xcafe1234;
        mach_msg_type_number_t count = capacities[i];
        const kern_return_t result = statistics(host, wide, words, &count);
        if (capacities[i] < HOST_CPU_LOAD_INFO_COUNT) {
            if (result != KERN_FAILURE) return 0;
            for (unsigned j = 0; j < CPU_STATE_MAX + 2; ++j)
                if (words[j] != 0xcafe1234) return 0;
        } else if (result || count != HOST_CPU_LOAD_INFO_COUNT ||
                   words[CPU_STATE_NICE] || words[CPU_STATE_MAX] != 0xcafe1234) return 0;
    }
    return 1;
}

static int fresh_summary(host_t host, int wide, uint32_t sum[CPU_STATE_MAX]) {
    // Non-platform callers share a one-second cache window. Wait until the
    // preceding checks can no longer supply an older cached CPU snapshot.
    usleep(1100000);
    uint32_t before[CPU_STATE_MAX], after[CPU_STATE_MAX];
    if (!processor_sum(host, before)) return 0;
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    if (statistics(host, wide, sum, &count) || count != HOST_CPU_LOAD_INFO_COUNT ||
        !processor_sum(host, after)) return 0;
    for (unsigned state = 0; state < CPU_STATE_MAX; ++state) {
        // Tick fields intentionally wrap at 32 bits, including the sum.
        const uint32_t span = after[state] - before[state];
        if (span > INT32_MAX || (uint32_t)(sum[state] - before[state]) > span) return 0;
    }
    return sum[CPU_STATE_NICE] == 0;
}

static int cache_checks(host_t host) {
    mach_timebase_info_data_t scale;
    if (mach_timebase_info(&scale)) return 0;
    // The random allowance is at most ten. Calls after that must return the
    // same cached snapshot in BOTH interfaces until this window expires.
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        usleep(1100000);
        const uint64_t start = mach_absolute_time();
        uint32_t cached[CPU_STATE_MAX] = {0};
        int equal = 1;
        for (unsigned i = 0; i < 20; ++i) {
            uint32_t words[CPU_STATE_MAX];
            mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
            if (statistics(host, i & 1, words, &count) || count != HOST_CPU_LOAD_INFO_COUNT) return 0;
            if (i == 10) memcpy(cached, words, sizeof(cached));
            if (i > 10 && memcmp(cached, words, sizeof(cached))) equal = 0;
        }
        const uint64_t elapsed = mach_absolute_time() - start;
        if (elapsed * scale.numer / scale.denom < 1000000000ull) return equal;
        // A heavily delayed test may have crossed a genuine window boundary.
    }
    return 0;
}

int main(void) {
    _Static_assert(CPU_STATE_MAX == 4 && HOST_CPU_LOAD_INFO_COUNT == 4, "CPU load ABI");
    host_t host = mach_host_self();
    // Match the original application's first request before error-path tests.
    natural_t initial[CPU_STATE_MAX];
    mach_msg_type_number_t initial_count = HOST_CPU_LOAD_INFO_COUNT;
    CHECK(!statistics(host, 0, initial, &initial_count) && initial_count == HOST_CPU_LOAD_INFO_COUNT);
    CHECK(capacity_checks(host, 0) && capacity_checks(host, 1));
    uint32_t first[CPU_STATE_MAX], second[CPU_STATE_MAX];
    CHECK(fresh_summary(host, 0, first));
    CHECK(fresh_summary(host, 1, second));
    uint64_t changed = 0;
    for (unsigned state = 0; state < CPU_STATE_MAX; ++state) {
        const uint32_t delta = second[state] - first[state];
        CHECK(delta <= INT32_MAX);
        changed += delta;
    }
    CHECK(changed && cache_checks(host));
    CHECK(!mach_port_deallocate(mach_task_self(), host));
    puts("host CPU load: per-CPU sums, counts, 32/64-bit calls, cache and refresh verified");
    return 0;
}
