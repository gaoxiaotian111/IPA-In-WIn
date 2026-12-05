#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

extern kern_return_t mach_vm_remap(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                   int, mach_port_t, mach_vm_address_t, boolean_t, vm_prot_t *, vm_prot_t *,
                                   vm_inherit_t);

int main(void) {
    const size_t page = getpagesize(), size = (size_t)256 << 20;
    unsigned char *source = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (source == MAP_FAILED) return 1;
    volatile unsigned char *first = source + page, *last = source + size - 2 * page;
    *first = 21;
    const mach_port_t task = mach_task_self();
    mach_vm_address_t target = 0;
    vm_prot_t current = 0, maximum = 0;
    const size_t span = size - 2 * page;
    const int kr = mach_vm_remap(task, &target, span, 0, VM_FLAGS_ANYWHERE | 8 /* VM_FLAGS_RANDOM_ADDR */,
                                 task, (uintptr_t)first, FALSE, &current, &maximum, VM_INHERIT_NONE);
    printf("shared random remap kr=%d prot=%d/%d\n", kr, current, maximum);
    if (kr || !target || target == (uintptr_t)first || current != 3 || maximum != 7) return 2;
    volatile unsigned char *alias = (volatile unsigned char *)(uintptr_t)target;
    if (alias[0] != 21 || alias[span-page]) return 3;
    alias[span-page] = 42;
    if (*last != 42 || mprotect((void *)alias, page, PROT_READ)) return 4;
    *first = 17;
    if (alias[0] != 17) return 5;
    volatile unsigned char *donor = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (donor == MAP_FAILED) return 8;
    *donor = 91;
    mach_vm_address_t destination = (uintptr_t)first;
    const int copy = mach_vm_remap(task, &destination, page, 0, VM_FLAGS_OVERWRITE, task, (uintptr_t)donor,
                                   TRUE, &current, &maximum, VM_INHERIT_NONE);
    printf("private overwrite kr=%d destination=%u old alias=%u donor=%u\n", copy, *first, alias[0], *donor);
    if (copy || destination != (uintptr_t)first || *first != 91 || alias[0] != 17) return 9;
    *first = 54;
    if (*donor != 91 || alias[0] != 17 || munmap((void *)donor, page) || munmap(source, size)) return 10;
    if (mmap((void *)first, page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON | MAP_FIXED, -1, 0) != first) return 6;
    *first = 1;
    if (alias[0] != 17 || alias[span-page] != 42 || munmap((void *)alias, span) || munmap((void *)first, page)) return 7;
    puts("sparse shared alias preserves bytes, protections and object lifetime");
    return 0;
}
