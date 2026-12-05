// XNU 10002.81.5 kern_mman.c retries non-fixed hints on KERN_NO_SPACE;
// Mach vm_map itself does not retry from the bottom of the map.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mem_entry_name_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);

static int exercise(uintptr_t hint, size_t size, int flags, int fd) {
    volatile unsigned char *p = mmap((void *)hint, size, PROT_READ | PROT_WRITE, flags, fd, 0);
    if (p == MAP_FAILED) { printf("mmap hint=%llx errno=%d\n", (unsigned long long)hint, errno); return 1; }
    p[0] = 17;
    p[size - 1] = 29;
    if (p[0] != 17 || p[size - 1] != 29) return 2;
    if (hint == 0x380000000ull && (uintptr_t)p != hint) return 3;
    if (hint >= 0x3d7ffc000ull && (uintptr_t)p >= hint) return 4;
    printf("mmap hint=%llx -> %llx size=%zu\n", (unsigned long long)hint,
           (unsigned long long)(uintptr_t)p, size);
    return munmap((void *)p, size) ? 5 : 0;
}

int main(void) {
    const size_t page = (size_t)getpagesize();
    const int anonymous = MAP_ANON | MAP_PRIVATE;
    if (exercise(0x380000000ull, page, anonymous, -1)) return 10;
    if (exercise(0x343768c00000ull, 4 * 1024 * 1024, anonymous, -1)) return 11;
    // Valid starting address, but the span runs beyond the normal task map.
    if (exercise(0x3d8000000ull - page, 2 * page, anonymous, -1)) return 12;
    if (exercise(UINTPTR_MAX, page, anonymous, -1)) return 13;
    void *p = mmap((void *)0x343768c00000ull, page, PROT_READ | PROT_WRITE,
                   anonymous | MAP_FIXED, -1, 0);
    if (p != MAP_FAILED || errno != EINVAL) return 14;
    p = mmap((void *)0x3d8000000ull, page, PROT_READ, anonymous | MAP_FIXED, -1, 0);
    if (p != MAP_FAILED || errno != ENOMEM) return 15;
    p = mmap((void *)0x343768c00000ull, (size_t)0x8000000000ull,
             PROT_READ, anonymous, -1, 0);
    if (p != MAP_FAILED || errno != ENOMEM) return 16;
    mach_vm_address_t address = 0x343768c00000ull;
    kern_return_t kr = mach_vm_map(mach_task_self(), &address, page, 0, VM_FLAGS_ANYWHERE,
                                  MACH_PORT_NULL, 0, FALSE, VM_PROT_READ | VM_PROT_WRITE,
                                  VM_PROT_ALL, VM_INHERIT_DEFAULT);
    printf("Mach hint result=%d address=%llx\n", kr, (unsigned long long)address);
    if (kr != KERN_NO_SPACE) return 17;

    char path[] = "/var/tmp/mmap-hint-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0 || unlink(path) || ftruncate(fd, 2 * page)) return 18;
    if (exercise(0x343768c00000ull, 2 * page, MAP_PRIVATE, fd)) return 19;
    unsigned char value = 255;
    if (pread(fd, &value, 1, 0) != 1 || value != 0) return 20;
    if (exercise(0x343768c00000ull, 2 * page, MAP_SHARED, fd)) return 21;
    if (pread(fd, &value, 1, 0) != 1 || value != 17 ||
        pread(fd, &value, 1, 2 * page - 1) != 1 || value != 29) return 22;
    if (exercise(0x3d0000000ull - page, 2 * page, MAP_SHARED, fd)) return 23;
    if (close(fd)) return 24;
    puts("mmap hints: anonymous/private/shared retry, fixed errors, no-space and Mach unchanged verified");
    return 0;
}
