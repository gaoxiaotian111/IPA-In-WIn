// xnu-10002.81.5 tests/vm/vm_user.c::permanent_mapping and vm_map.c.
// Exercise the full mach_vm_map MIG path (max protection RW) and its
// interaction with mach_vm_allocate, mach_vm_protect and deallocation.
#include <mach/mach.h>
#include <stdio.h>

extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mach_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);
extern kern_return_t mach_vm_allocate(mach_port_t, mach_vm_address_t *, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(mach_port_t, mach_vm_address_t, mach_vm_size_t);
extern kern_return_t mach_vm_protect(mach_port_t, mach_vm_address_t, mach_vm_size_t, boolean_t, vm_prot_t);
extern kern_return_t mach_vm_copy(mach_port_t, mach_vm_address_t, mach_vm_size_t, mach_vm_address_t);

static kern_return_t map_at(mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask, int flags) {
    return mach_vm_map(mach_task_self(), address, size, mask, flags, MACH_PORT_NULL, 0, FALSE,
                       VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_DEFAULT);
}

int main(void) {
    mach_port_t task = mach_task_self();
    const mach_vm_size_t page = vm_page_size;
    mach_vm_address_t empty = ~(mach_vm_address_t)0;
    if (mach_vm_allocate(task, &empty, 0, VM_FLAGS_ANYWHERE) || empty) return 9;
    mach_vm_address_t base = ~(mach_vm_address_t)0; // ANYWHERE disregards the input
    if (mach_vm_allocate(task, &base, 3 * page, VM_FLAGS_ANYWHERE)) return 1;
    volatile unsigned char *bytes = (volatile unsigned char *)base;
    mach_vm_address_t occupied = base + 7;
    if (mach_vm_allocate(task, &occupied, 1, VM_FLAGS_FIXED) != KERN_NO_SPACE ||
        occupied != base + 7) return 10;
    bytes[0] = 23;
    bytes[page] = 41;
    bytes[2 * page] = 67;
    const mach_vm_address_t middle = base + page;
    mach_vm_address_t target = middle + 7; // map rounds its address down
    if (map_at(&target, 1, page-1, VM_FLAGS_FIXED | VM_FLAGS_PERMANENT) != KERN_NO_SPACE ||
        bytes[page] != 41) return 2;
    if (map_at(&target, 1, page-1, VM_FLAGS_OVERWRITE | VM_FLAGS_PERMANENT) ||
        target != middle || bytes[0] != 23 || bytes[page] || bytes[2 * page] != 67) return 3;
    bytes[page] = 13;
    if (mach_vm_protect(task, middle, page, FALSE, VM_PROT_EXECUTE) != KERN_PROTECTION_FAILURE ||
        mach_vm_copy(task, base, 1, middle) || bytes[page] != 23 ||
        mach_vm_protect(task, middle, page, TRUE, VM_PROT_READ) || bytes[page] != 23 ||
        mach_vm_protect(task, middle, page, FALSE, VM_PROT_DEFAULT) != KERN_PROTECTION_FAILURE) return 4;

    // An ordinary fixed map preserves the occupied entry on failure. An
    // overwrite invokes vm_map_delete and removes both access and max access.
    if (map_at(&target, page, 0, VM_FLAGS_FIXED) != KERN_NO_SPACE || bytes[page] != 23 ||
        mach_vm_allocate(task, &target, page, VM_FLAGS_OVERWRITE) != KERN_NO_SPACE ||
        mach_vm_protect(task, middle, page, FALSE, VM_PROT_READ) != KERN_PROTECTION_FAILURE ||
        mach_vm_copy(task, middle, 1, base) != KERN_INVALID_ADDRESS ||
        bytes[0] != 23 || bytes[2 * page] != 67) return 5;

    mach_vm_address_t pair = 0;
    if (map_at(&pair, 2 * page, 0, VM_FLAGS_ANYWHERE | VM_FLAGS_PERMANENT)) return 6;
    volatile unsigned char *p = (volatile unsigned char *)pair;
    p[page] = 91;
    if (mach_vm_deallocate(task, pair + 5, 1) ||
        mach_vm_protect(task, pair, page, FALSE, VM_PROT_READ) != KERN_PROTECTION_FAILURE ||
        map_at(&pair, page, 0, VM_FLAGS_FIXED) != KERN_NO_SPACE || p[page] != 91 ||
        mach_vm_protect(task, pair + page, page, TRUE, VM_PROT_COPY | VM_PROT_DEFAULT) != KERN_NO_SPACE ||
        mach_vm_protect(task, pair + page, page, FALSE, VM_PROT_READ) != KERN_PROTECTION_FAILURE) return 7;
    if (mach_vm_deallocate(task, base, 3 * page) ||
        map_at(&base, page, 0, VM_FLAGS_FIXED) || map_at(&target, page, 0, VM_FLAGS_FIXED) != KERN_NO_SPACE) return 8;
    puts("permanent VM: anonymous replacement, max protection, clipped removal and reserved addresses verified");
    return 0;
}
