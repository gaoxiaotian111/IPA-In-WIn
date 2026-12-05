// task_info, task_threads, thread_info and the exception ports of the own task.
#include <mach/mach.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static atomic_int stop;
static void *spin(void *unused) {
    pthread_setname_np("spinner");
    while (!atomic_load(&stop)) {}
    return NULL;
}
static void *sleeper(void *semaphore) { semaphore_wait(*(semaphore_t *)semaphore); return NULL; }

static int info(task_flavor_t flavor, void *out, mach_msg_type_number_t words) {
    mach_msg_type_number_t count = words, few = words - 1;
    memset(out, 0, words * 4);
    return task_info(mach_task_self(), flavor, out, &few) == KERN_INVALID_ARGUMENT &&
           task_info(mach_task_self(), flavor, out, &count) == KERN_SUCCESS && count == words;
}

int main(void) {
    pthread_t threads[2];
    semaphore_t wake;
    CHECK(!semaphore_create(mach_task_self(), &wake, SYNC_POLICY_FIFO, 0));
    CHECK(!pthread_create(&threads[0], NULL, spin, NULL) && !pthread_create(&threads[1], NULL, sleeper, &wake));
    usleep(300000);

    mach_task_basic_info_data_t basic;
    CHECK(info(MACH_TASK_BASIC_INFO, &basic, MACH_TASK_BASIC_INFO_COUNT));
    CHECK(basic.virtual_size > basic.resident_size && basic.resident_size >= 16384 * 4 && basic.resident_size_max >= basic.resident_size);
    CHECK(basic.policy == POLICY_TIMESHARE && !basic.suspend_count);
    task_thread_times_info_data_t times;
    CHECK(info(TASK_THREAD_TIMES_INFO, &times, TASK_THREAD_TIMES_INFO_COUNT));
    CHECK(times.user_time.seconds || times.user_time.microseconds > 50000);
    task_absolutetime_info_data_t absolute;
    CHECK(info(TASK_ABSOLUTETIME_INFO, &absolute, TASK_ABSOLUTETIME_INFO_COUNT) && absolute.total_user >= absolute.threads_user && absolute.threads_user);
    task_power_info_data_t power;
    CHECK(info(TASK_POWER_INFO, &power, TASK_POWER_INFO_COUNT) && power.total_user >= absolute.total_user);
    task_flags_info_data_t flags;
    CHECK(info(TASK_FLAGS_INFO, &flags, TASK_FLAGS_INFO_COUNT) && flags.flags == 3);
    task_extmod_info_data_t external;
    CHECK(info(TASK_EXTMOD_INFO, &external, TASK_EXTMOD_INFO_COUNT) && !external.extmod_statistics.task_for_pid_count);

    int pid = 0;
    task_t own = 0, name = 0;
    CHECK(!pid_for_task(mach_task_self(), &pid) && pid == getpid());
    CHECK(!task_for_pid(mach_task_self(), getpid(), &own) && own == mach_task_self() && !mach_port_deallocate(mach_task_self(), own));
    CHECK(task_for_pid(mach_task_self(), 0, &own) == KERN_FAILURE && !own && task_for_pid(mach_task_self(), 1, &own) == KERN_FAILURE);
    CHECK(!task_name_for_pid(mach_task_self(), getpid(), &name) && !pid_for_task(name, &pid) && pid == getpid());
    CHECK(pid_for_task(0, &pid) == KERN_FAILURE && pid == -1 && pid_for_task(mach_host_self(), &pid) == KERN_FAILURE);

    thread_act_array_t list;
    mach_msg_type_number_t count = 0;
    CHECK(!task_threads(mach_task_self(), &list, &count) && count >= 3);
    const mach_port_t self = mach_thread_self();
    CHECK(list[0] == self); // the main thread comes first
    int spinning = 0, waiting = 0;
    for (unsigned i = 0; i < count; ++i) {
        thread_basic_info_data_t thread;
        thread_identifier_info_data_t identity;
        thread_extended_info_data_t extended;
        mach_msg_type_number_t words = THREAD_BASIC_INFO_COUNT;
        CHECK(!thread_info(list[i], THREAD_BASIC_INFO, (thread_info_t)&thread, &words) && words == THREAD_BASIC_INFO_COUNT);
        words = THREAD_IDENTIFIER_INFO_COUNT;
        CHECK(!thread_info(list[i], THREAD_IDENTIFIER_INFO, (thread_info_t)&identity, &words) && identity.thread_id);
        words = THREAD_EXTENDED_INFO_COUNT;
        CHECK(!thread_info(list[i], THREAD_EXTENDED_INFO, (thread_info_t)&extended, &words) && extended.pth_maxpriority == 63);
        arm_unified_thread_state_t unified;
        arm_debug_state64_t debug;
        arm_neon_state64_t vectors;
        arm_exception_state64_t exception;
        words = ARM_UNIFIED_THREAD_STATE_COUNT;
        CHECK(!thread_get_state(list[i], ARM_THREAD_STATE, (thread_state_t)&unified, &words) && words == 70);
        CHECK(unified.ash.flavor == ARM_THREAD_STATE64 && unified.ash.count == 68 && arm_thread_state64_get_sp(unified.ts_64));
        words = ARM_DEBUG_STATE64_COUNT;
        memset(&debug, 1, sizeof debug);
        CHECK(!thread_get_state(list[i], ARM_DEBUG_STATE64, (thread_state_t)&debug, &words) && words == 130 && !debug.__bcr[0] && !debug.__wcr[15]);
        words = ARM_NEON_STATE64_COUNT;
        CHECK(!thread_get_state(list[i], ARM_NEON_STATE64, (thread_state_t)&vectors, &words) && words == 132);
        words = ARM_EXCEPTION_STATE64_COUNT;
        CHECK(!thread_get_state(list[i], ARM_EXCEPTION_STATE64, (thread_state_t)&exception, &words) && words == 4);
        const pthread_t thread_of = pthread_from_mach_thread_np(list[i]);
        uint64_t id = 0;
        CHECK(thread_of && !pthread_threadid_np(thread_of, &id) && id == identity.thread_id);
        if (thread_of == threads[0]) spinning = thread.cpu_usage > 300 && thread.run_state == TH_STATE_RUNNING && !strcmp(extended.pth_name, "spinner");
        if (thread_of == threads[1]) waiting = thread.cpu_usage < 100 && thread.run_state == TH_STATE_WAITING && !thread.suspend_count;
    }
    CHECK(spinning && waiting);
    for (unsigned i = 0; i < count; ++i) CHECK(!mach_port_deallocate(mach_task_self(), list[i]));
    CHECK(!vm_deallocate(mach_task_self(), (vm_address_t)list, count * sizeof *list));

    // What a crash reporter does: register a port, keep the previous ones, restore them.
    mach_port_t port = 0;
    CHECK(!mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &port));
    CHECK(!mach_port_insert_right(mach_task_self(), port, port, MACH_MSG_TYPE_MAKE_SEND));
    exception_mask_t masks[EXC_TYPES_COUNT];
    mach_port_t ports[EXC_TYPES_COUNT];
    exception_behavior_t behaviors[EXC_TYPES_COUNT];
    thread_state_flavor_t flavors[EXC_TYPES_COUNT];
    const exception_mask_t wanted = EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION;
    count = EXC_TYPES_COUNT;
    CHECK(!task_get_exception_ports(mach_task_self(), wanted, masks, &count, ports, behaviors, flavors));
    CHECK(count == 1 && masks[0] == wanted && !ports[0]);
    CHECK(!task_set_exception_ports(mach_task_self(), wanted, port, (exception_behavior_t)(EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES), ARM_THREAD_STATE64));
    CHECK(task_set_exception_ports(mach_task_self(), wanted, port, 9, 0) == KERN_INVALID_ARGUMENT);
    count = EXC_TYPES_COUNT;
    CHECK(!task_swap_exception_ports(mach_task_self(), EXC_MASK_BAD_ACCESS | EXC_MASK_BREAKPOINT, MACH_PORT_NULL, EXCEPTION_DEFAULT, 0,
                                     masks, &count, ports, behaviors, flavors));
    CHECK(count == 2 && masks[0] == EXC_MASK_BAD_ACCESS && ports[0] == port && flavors[0] == ARM_THREAD_STATE64 && !ports[1]);
    CHECK(!mach_port_deallocate(mach_task_self(), ports[0]));
    count = EXC_TYPES_COUNT;
    CHECK(!task_get_exception_ports(mach_task_self(), wanted, masks, &count, ports, behaviors, flavors));
    CHECK(count == 2 && !ports[0] && ports[1] == port);

    // Address space queries: an own mapping, a hole, the shared region.
    vm_address_t block = 0;
    const vm_size_t page = vm_page_size, size = 3 * page;
    CHECK(!vm_allocate(mach_task_self(), &block, size, VM_FLAGS_ANYWHERE | VM_MAKE_TAG(77)));
    memset((void *)block, 7, page);
    CHECK(!vm_protect(mach_task_self(), block + 2 * page, page, 0, VM_PROT_READ));
    vm_address_t at = block + 5;
    vm_size_t extent = 0;
    natural_t depth = 0;
    vm_region_submap_info_data_64_t entry;
    count = VM_REGION_SUBMAP_INFO_COUNT_64;
    CHECK(!vm_region_recurse_64(mach_task_self(), &at, &extent, &depth, (vm_region_recurse_info_t)&entry, &count));
    CHECK(at == block && extent == 2 * page && !depth && !entry.is_submap && entry.user_tag == 77 && entry.protection == 3);
    CHECK(entry.pages_resident >= 1 && entry.pages_dirtied >= 1 && entry.share_mode == SM_PRIVATE && entry.object_id_full);
    vm_region_basic_info_data_64_t plain;
    mach_port_t object = 1;
    at = block + 2 * page;
    count = VM_REGION_BASIC_INFO_COUNT_64;
    CHECK(!vm_region_64(mach_task_self(), &at, &extent, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&plain, &count, &object));
    CHECK(at == block + 2 * page && extent == page && plain.protection == VM_PROT_READ && plain.max_protection == 7 && !object);
    const vm_address_t system = (vm_address_t)&puts & 0x7fffffffff;
    at = system;
    depth = 0;
    count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
    CHECK(!vm_region_recurse_64(mach_task_self(), &at, &extent, &depth, (vm_region_recurse_info_t)&entry, &count));
    CHECK(((vm_region_submap_short_info_64_t)&entry)->is_submap && at <= system && extent >> 30 == 4);
    at = system;
    depth = 1;
    count = VM_REGION_SUBMAP_INFO_COUNT_64;
    CHECK(!vm_region_recurse_64(mach_task_self(), &at, &extent, &depth, (vm_region_recurse_info_t)&entry, &count));
    CHECK(depth == 1 && !entry.is_submap && entry.protection == (VM_PROT_READ | VM_PROT_EXECUTE) && entry.external_pager);
    integer_t disposition = 0, references = 0;
    CHECK(!vm_map_page_query(mach_task_self(), block, &disposition, &references));
    CHECK(disposition & VM_PAGE_QUERY_PAGE_PRESENT && disposition & VM_PAGE_QUERY_PAGE_DIRTY && references == 1);

    // Copies that report an error instead of a crash.
    char text[8];
    vm_size_t copied = 0;
    CHECK(!vm_read_overwrite(mach_task_self(), (vm_address_t)"safely", 7, (vm_address_t)text, &copied) && copied == 7 && !strcmp(text, "safely"));
    CHECK(vm_read_overwrite(mach_task_self(), 16, 7, (vm_address_t)text, &copied) == KERN_INVALID_ADDRESS);
    mach_port_t wrong_map[] = { mach_thread_self(), mach_host_self() };
    for (unsigned i = 0; i < sizeof wrong_map / sizeof wrong_map[0]; ++i) {
        CHECK(vm_read_overwrite(wrong_map[i], (vm_address_t)"denied", 7, (vm_address_t)text, &copied) == KERN_INVALID_ARGUMENT);
        CHECK(!strcmp(text, "safely") && !mach_port_deallocate(mach_task_self(), wrong_map[i]));
    }
    puts("read overwrite rejected thread and host rights");
    CHECK(!vm_write(mach_task_self(), block + page, (vm_offset_t)text, 7) && !strcmp((char *)block + page, "safely"));
    CHECK(vm_write(mach_task_self(), block + 2 * page, (vm_offset_t)text, 7) == KERN_PROTECTION_FAILURE);
    CHECK(!vm_deallocate(mach_task_self(), block, size));

    // dispatch_io changes the flags of a regular file.
    char path[1024];
    snprintf(path, sizeof path, "%s/flags", getenv("TMPDIR") ?: "/tmp");
    const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && write(fd, "abc", 3) == 3 && !fcntl(fd, F_SETFL, O_APPEND | O_NONBLOCK));
    CHECK(fcntl(fd, F_GETFL) == (O_RDWR | O_APPEND | O_NONBLOCK));
    CHECK(!lseek(fd, 0, SEEK_SET) && write(fd, "d", 1) == 1 && lseek(fd, 0, SEEK_END) == 4);
    CHECK(!fcntl(fd, F_SETFL, 0) && !lseek(fd, 0, SEEK_SET) && write(fd, "e", 1) == 1 && lseek(fd, 0, SEEK_END) == 4);
    close(fd);
    unlink(path);

    atomic_store(&stop, 1);
    semaphore_signal(wake);
    pthread_join(threads[0], NULL);
    pthread_join(threads[1], NULL);
    puts("task, threads, exception ports and file flags verified");
    return 0;
}
