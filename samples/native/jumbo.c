// Exercise sparse anonymous memory through regular BSD and Mach entry points.
#include <errno.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mach_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);
extern kern_return_t mach_vm_deallocate(mach_port_t, mach_vm_address_t, mach_vm_size_t);

static int check_pages(volatile unsigned char *p, size_t size) {
    size_t offsets[] = {0, size / 2, size - vm_page_size};
    for (unsigned i = 0; i < 3; ++i) {
        if (p[offsets[i]]) return 1;
        p[offsets[i]] = 17 + i;
    }
    if (mprotect((void *)p, size, PROT_NONE) || mprotect((void *)p, size, PROT_READ)) return 2;
    for (unsigned i = 0; i < 3; ++i) if (p[offsets[i]] != 17 + i) return 3;
    return 0;
}

int main(int argc, char **argv) {
    const int jumbo = argc > 1 && !strcmp(argv[1], "jumbo");
    const size_t gib = (size_t)1 << 30, size = 36 * gib;
    unsigned char *p = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    int error = p == MAP_FAILED ? errno : 0;
    printf("36 GiB mmap errno=%d\n", error);
    if (jumbo ? error != 0 : error != ENOMEM) return 1;
    if (!error && (check_pages(p, size) || munmap(p, size))) return 2;
    mach_vm_address_t address = 0;
    kern_return_t kr = mach_vm_map(mach_task_self(), &address, size, 2 * gib - 1, VM_FLAGS_ANYWHERE,
                                   MACH_PORT_NULL, 0, FALSE, VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_DEFAULT);
    printf("36 GiB mach_vm_map kr=%d\n", kr);
    if (jumbo ? kr != KERN_SUCCESS : kr != KERN_NO_SPACE) return 3;
    if (!kr && ((address & (2 * gib - 1)) || check_pages((unsigned char *)address, size) ||
                mach_vm_deallocate(mach_task_self(), address, size))) return 4;
    const size_t ordinary_size = gib / 4;
    p = mmap(NULL, ordinary_size, PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (p == MAP_FAILED || mprotect(p, ordinary_size, PROT_READ | PROT_WRITE) ||
        check_pages(p, ordinary_size) || munmap(p, ordinary_size)) return 5;
    puts("sparse anonymous VM OK");
    return 0;
}
