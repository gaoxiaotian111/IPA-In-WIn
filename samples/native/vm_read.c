// xnu-10002.81.5 vm/vm_user.c::mach_vm_read and vm_map.c copyin/copyout.
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern kern_return_t mach_vm_read(mach_port_t, mach_vm_address_t, mach_vm_size_t,
                                 vm_offset_t *, mach_msg_type_number_t *);
extern kern_return_t mach_vm_allocate(mach_port_t, mach_vm_address_t *, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(mach_port_t, mach_vm_address_t, mach_vm_size_t);
extern kern_return_t mach_vm_protect(mach_port_t, mach_vm_address_t, mach_vm_size_t, boolean_t, vm_prot_t);

#define CHECK(x) do { if (!(x)) { printf("failed line %d: %s\n", __LINE__, #x); return 1; } } while (0)

int main(void) {
    mach_port_t task = mach_task_self();
    mach_vm_address_t base = 0;
    size_t page = vm_page_size, span = 5 * page;
    CHECK(!mach_vm_allocate(task, &base, span, VM_FLAGS_ANYWHERE));
    unsigned char *source = (unsigned char *)base;
    for (size_t i = 0; i < span; ++i) source[i] = (unsigned char)(i * 29 + i / 257);
    const size_t sizes[] = {1, 47, 2 * page + 13};
    for (unsigned i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
        vm_offset_t data = 0;
        mach_msg_type_number_t count = 0;
        CHECK(!mach_vm_read(task, base + 19, sizes[i], &data, &count));
        CHECK(data && count == sizes[i] && !memcmp((void *)data, source + 19, count));
        unsigned char saved = source[19];
        source[19] ^= 255;
        CHECK(*(unsigned char *)data == saved);
        *(unsigned char *)data ^= 123;
        CHECK(source[19] == (unsigned char)(saved ^ 255));
        source[19] = saved;
        CHECK(!mach_vm_deallocate(task, data, count));
    }
    vm_offset_t data = 123;
    mach_msg_type_number_t count = 99;
    CHECK(!mach_vm_read(task, UINT64_MAX, 0, &data, &count) && !data && !count);
    CHECK(mach_vm_read(task, base, UINT64_C(0x100000000), &data, &count) == KERN_INVALID_ARGUMENT);
    CHECK(mach_vm_read(task, UINT64_MAX - 3, 8, &data, &count) == KERN_INVALID_ADDRESS);
    CHECK(!mach_vm_protect(task, base, span, FALSE, VM_PROT_NONE));
    CHECK(mach_vm_read(task, base, 7, &data, &count) == KERN_INVALID_ADDRESS);
    CHECK(mach_vm_read(task, base, 3 * page, &data, &count) == KERN_PROTECTION_FAILURE);
    CHECK(!mach_vm_protect(task, base, span, FALSE, VM_PROT_READ | VM_PROT_WRITE));
    CHECK(!mach_vm_deallocate(task, base + page, page));
    CHECK(mach_vm_read(task, base + page - 1, 2, &data, &count) == KERN_INVALID_ADDRESS);
    CHECK(!mach_vm_deallocate(task, base, span));
    puts("VM read: unaligned small/large snapshots, independent lifetime, zero length and errors verified");
    return 0;
}
