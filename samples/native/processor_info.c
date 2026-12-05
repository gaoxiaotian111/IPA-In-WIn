// Exercise the real libsystem_kernel host_processor_info client and its OOL replies.
#include <mach/mach.h>
#include <mach/processor_info.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

int main(void) {
    host_t host = mach_host_self();
    host_basic_info_data_t host_info_out;
    mach_msg_type_number_t count = HOST_BASIC_INFO_COUNT;
    if (host_info(host, HOST_BASIC_INFO, (host_info_t)&host_info_out, &count)) return 1;

    natural_t slots;
    processor_info_array_t array;
    if (host_processor_info(host, -1, &slots, &array, &count) != KERN_FAILURE) return 2;
    if (host_processor_info(host, PROCESSOR_BASIC_INFO, &slots, &array, &count)) return 3;
    if (!slots || slots != host_info_out.logical_cpu || count != slots * PROCESSOR_BASIC_INFO_COUNT) return 4;
    processor_basic_info_t basic = (processor_basic_info_t)array;
    for (natural_t i = 0; i < slots; ++i) {
        if (basic[i].slot_num != i || !basic[i].running || basic[i].is_master != (i == 0) ||
            basic[i].cpu_type != host_info_out.cpu_type || basic[i].cpu_subtype != host_info_out.cpu_subtype) return 5;
    }
    if (vm_deallocate(mach_task_self(), (vm_address_t)array, count * sizeof(*array))) return 6;

    processor_info_array_t before;
    natural_t load_slots;
    if (host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &load_slots, &before, &count) ||
        load_slots != slots || count != slots * PROCESSOR_CPU_LOAD_INFO_COUNT) return 7;
    usleep(150000);
    if (host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &load_slots, &array, &count) ||
        load_slots != slots || count != slots * PROCESSOR_CPU_LOAD_INFO_COUNT || array == before) return 8;
    processor_cpu_load_info_t a = (processor_cpu_load_info_t)before, b = (processor_cpu_load_info_t)array;
    uint64_t change = 0;
    for (natural_t i = 0; i < slots; ++i) {
        if (a[i].cpu_ticks[CPU_STATE_NICE] || b[i].cpu_ticks[CPU_STATE_NICE]) return 9;
        for (unsigned k = 0; k < CPU_STATE_MAX; ++k) {
            const uint32_t delta = b[i].cpu_ticks[k] - a[i].cpu_ticks[k];
            if (delta > INT32_MAX) return 10;
            change += delta;
        }
    }
    if (!change || vm_deallocate(mach_task_self(), (vm_address_t)before, count * sizeof(*before)) ||
        vm_deallocate(mach_task_self(), (vm_address_t)array, count * sizeof(*array)) ||
        mach_port_deallocate(mach_task_self(), host)) return 11;
    printf("processor topology and load verified: %u slots, %llu elapsed ticks\n", slots, (unsigned long long)change);
    return 0;
}
