// Real libSystem client for xnu-10002.81.5 mach/vm_purgable.h and
// vm/vm_object.c::vm_object_purgable_control, including entry clipping.
#include <mach/mach.h>
#include <mach/vm_purgable.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int state_is(vm_address_t address, int expected) {
    int state = -1;
    return vm_purgable_control(mach_task_self(), address, VM_PURGABLE_GET_STATE, &state) == KERN_SUCCESS &&
           state == expected;
}

static int change(vm_address_t address, int requested, int expected_old) {
    return vm_purgable_control(mach_task_self(), address, VM_PURGABLE_SET_STATE, &requested) == KERN_SUCCESS &&
           requested == expected_old;
}

static int snapshot(mach_port_t task, task_flavor_t flavor, task_vm_info_data_t *info) {
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    return task_info(task, flavor, (task_info_t)info, &count) == KERN_SUCCESS && count == TASK_VM_INFO_COUNT;
}

static int verify_task_info(void) {
    const mach_port_t task = mach_task_self();
    const vm_size_t page = vm_page_size;
    task_name_t name;
    if (task_name_for_pid(task, getpid(), &name)) return 0;
    // task_info.h on 21D61, counts in 32-bit words. The caller was built
    // with the iOS 16 SDK and can request the newest supported revision.
    const mach_msg_type_number_t revisions[] = {36, 38, 42, 84, 86, 87, 89};
    for (mach_msg_type_number_t cap = 35; cap <= 90; ++cap) {
        integer_t words[91];
        memset(words, 0x57, sizeof words);
        mach_msg_type_number_t n = cap, expected = 0;
        for (size_t i = 0; i < sizeof revisions / sizeof *revisions; ++i)
            if (revisions[i] <= cap) expected = revisions[i];
        kern_return_t kr = task_info(name, TASK_VM_INFO_PURGEABLE, words, &n);
        if (!expected) {
            if (kr != KERN_INVALID_ARGUMENT || words[0] != 0x57575757) return 0;
        } else if (kr || n != expected || words[n] != 0x57575757) return 0;
    }
    task_vm_info_data_t before, live, normal;
    vm_address_t address = 0;
    if (!snapshot(name, TASK_VM_INFO_PURGEABLE, &before) ||
        vm_allocate(task, &address, 3 * page, VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE)) return 0;
    volatile char *bytes = (volatile char *)address;
    bytes[0] = 1;
    bytes[2 * page] = 2;
    if (!snapshot(name, TASK_VM_INFO_PURGEABLE, &live) ||
        live.purgeable_volatile_virtual != before.purgeable_volatile_virtual ||
        live.ledger_purgeable_nonvolatile != before.ledger_purgeable_nonvolatile + 2 * page ||
        !change(address, VM_PURGABLE_VOLATILE, VM_PURGABLE_NONVOLATILE) ||
        vm_protect(task, address + page, page, FALSE, VM_PROT_READ) ||
        !snapshot(name, TASK_VM_INFO_PURGEABLE, &live)) return 0;
    if (live.purgeable_volatile_virtual != before.purgeable_volatile_virtual + page ||
        live.purgeable_volatile_pmap != before.purgeable_volatile_pmap + page ||
        live.purgeable_volatile_resident != before.purgeable_volatile_resident + 2 * page ||
        live.ledger_purgeable_volatile != before.ledger_purgeable_volatile + 2 * page ||
        !snapshot(name, TASK_VM_INFO, &normal) || normal.purgeable_volatile_pmap ||
        normal.purgeable_volatile_resident || normal.purgeable_volatile_virtual ||
        normal.ledger_purgeable_volatile != live.ledger_purgeable_volatile) return 0;
    if (!change(address, VM_PURGABLE_EMPTY, VM_PURGABLE_VOLATILE) ||
        !snapshot(name, TASK_VM_INFO_PURGEABLE, &live) ||
        live.purgeable_volatile_virtual != before.purgeable_volatile_virtual + page ||
        live.purgeable_volatile_resident != before.purgeable_volatile_resident ||
        vm_deallocate(task, address, page) || !snapshot(name, TASK_VM_INFO_PURGEABLE, &live) ||
        live.purgeable_volatile_virtual != before.purgeable_volatile_virtual ||
        vm_deallocate(task, address + page, 2 * page)) return 0;
    return !mach_port_deallocate(task, name);
}

int main(void) {
    mach_port_t task = mach_task_self();
    vm_size_t page = vm_page_size;
    vm_address_t address = 0;
    if (vm_allocate(task, &address, page * 3, VM_FLAGS_ANYWHERE | VM_FLAGS_PURGABLE)) return 1;
    volatile unsigned char *bytes = (volatile unsigned char *)address;
    bytes[0] = 19;
    bytes[page * 2] = 31;
    if (!state_is(address + 5, VM_PURGABLE_NONVOLATILE) ||
        vm_protect(task, address + page * 2, page, FALSE, VM_PROT_READ)) return 2;
    int state = VM_PURGABLE_VOLATILE;
    if (vm_purgable_control(task, address + page * 2, VM_PURGABLE_SET_STATE, &state) != KERN_PROTECTION_FAILURE ||
        !change(address + 5, VM_PURGABLE_VOLATILE, VM_PURGABLE_NONVOLATILE) ||
        !state_is(address + page * 2 + 7, VM_PURGABLE_VOLATILE) ||
        !change(address, VM_PURGABLE_NONVOLATILE, VM_PURGABLE_VOLATILE) ||
        bytes[0] != 19 || bytes[page * 2] != 31) return 3;

    vm_address_t middle = address + page;
    if (vm_deallocate(task, middle, page) ||
        vm_purgable_control(task, middle, VM_PURGABLE_GET_STATE, &state) != KERN_INVALID_ADDRESS ||
        vm_allocate(task, &middle, page, VM_FLAGS_FIXED) ||
        vm_purgable_control(task, middle, VM_PURGABLE_GET_STATE, &state) != KERN_INVALID_ARGUMENT) return 4;
    bytes[page] = 43;
    if (!change(address, VM_PURGABLE_EMPTY, VM_PURGABLE_NONVOLATILE) ||
        bytes[0] || bytes[page * 2] || bytes[page] != 43) return 5;
    bytes[0] = 79;
    if (!change(address, VM_PURGABLE_VOLATILE, VM_PURGABLE_EMPTY) || bytes[0] ||
        !state_is(address + page * 2, VM_PURGABLE_EMPTY) ||
        !change(address, VM_PURGABLE_NONVOLATILE, VM_PURGABLE_EMPTY)) return 5;

    state = VM_PURGABLE_DENY;
    if (vm_purgable_control(task, address, VM_PURGABLE_SET_STATE, &state) != KERN_INVALID_ARGUMENT ||
        vm_purgable_control(task, address, VM_PURGABLE_GET_STATE, NULL) != KERN_MEMORY_ERROR) return 6;
    state = 0x40000000; // outside VM_PURGABLE_ALL_MASKS
    if (vm_purgable_control(task, address, VM_PURGABLE_SET_STATE, &state) != KERN_INVALID_ARGUMENT) return 7;

    int *read_only = (int *)middle;
    *read_only = VM_PURGABLE_VOLATILE;
    if (vm_protect(task, middle, page, FALSE, VM_PROT_READ) ||
        vm_purgable_control(task, address, VM_PURGABLE_SET_STATE, read_only) != KERN_MEMORY_ERROR ||
        !state_is(address, VM_PURGABLE_VOLATILE) || vm_deallocate(task, address, page * 3)) return 8;
    puts("purgeable VM: volatility, split mappings, discarded bytes, protection and copyout verified");
    if (!verify_task_info()) return 9;
    puts("purgeable task info revision counts, split entry sizes and resident ledgers verified");
    return 0;
}
