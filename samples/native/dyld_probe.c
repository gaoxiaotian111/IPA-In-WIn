// Integration client for the real cached libSystem and dyld initialization.
// The import stub used at link time contains export metadata, no implementation.
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <mach/mach.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
extern int csops(pid_t, unsigned, void *, size_t);
// iOS exports the 64-bit routines in libSystem. The public iPhone SDK
// omits mach/mach_vm.h; declarations follow xnu-10002.81.5 mach_vm.defs.
extern kern_return_t mach_vm_allocate(mach_port_name_t, mach_vm_address_t *, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(mach_port_name_t, mach_vm_address_t, mach_vm_size_t);
extern kern_return_t mach_vm_protect(mach_port_name_t, mach_vm_address_t, mach_vm_size_t, boolean_t, vm_prot_t);
extern kern_return_t mach_vm_remap(mach_port_name_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                   int, mach_port_name_t, mach_vm_address_t, boolean_t, vm_prot_t *,
                                   vm_prot_t *, vm_inherit_t);
static unsigned initialized;
// A dedicated page in the normal read/execute image mapping. Both page
// boundaries lie inside this object so deallocating a page cannot remove code.
static const unsigned char immutable_pages[32768] __attribute__((aligned(16384),used,section("__TEXT,__const"))) =
    {[16383]=21, [16384]=42};

static int check_shared_remap(void) {
    const mach_port_t task = mach_task_self();
    const mach_vm_address_t page = 16384, source = (uintptr_t)immutable_pages;
    mach_vm_address_t hole = 0, second = 0;
    if (mach_vm_allocate(task, &hole, 4 * page, VM_FLAGS_ANYWHERE)) return 1;
    vm_prot_t current = 0, maximum = 0;
    mach_vm_address_t at = hole;
    if (mach_vm_remap(task, &at, 2, 0, VM_FLAGS_FIXED, task, source+page-1, FALSE, &current, &maximum,
                      VM_INHERIT_NONE) != KERN_NO_SPACE) return 2;
    if (mach_vm_deallocate(task, hole, 4 * page)) return 3;
    if (mach_vm_remap(task, &at, 2, 0, VM_FLAGS_FIXED, task, source+page-1, FALSE, &current, &maximum,
                      VM_INHERIT_NONE) || at != hole+page-1 || current != 5 || maximum != 5) return 4;
    second = hole + 2 * page;
    if (mach_vm_remap(task, &second, 2 * page, 0, VM_FLAGS_FIXED, task, hole, FALSE, &current, &maximum,
                      VM_INHERIT_NONE)) return 5;
    if (mach_vm_protect(task, second, page, FALSE, VM_PROT_READ|VM_PROT_WRITE) != KERN_PROTECTION_FAILURE) return 6;
    if (mach_vm_deallocate(task, source, page) || mach_vm_deallocate(task, hole, 2 * page)) return 7;
    mach_vm_address_t reuse = source;
    if (mach_vm_allocate(task, &reuse, page, VM_FLAGS_FIXED)) return 8;
    *(volatile unsigned char *)(reuse+page-1) = 7;
    volatile const unsigned char *alias = (volatile const unsigned char *)second;
    if (alias[page-1] != 21 || alias[page] != 42 || mach_vm_deallocate(task, second, 2 * page)) return 9;
    puts("shared remap: offset, protections, re-alias and source address reuse verified");
    return 0;
}

__attribute__((constructor)) static void initialize(void) {
    initialized = 0x12345678;
    const char text[] = "real-dyld: initializer\n";
    write(1, text, sizeof text - 1);
}

int main(int argc, char **argv) {
    if (initialized != 0x12345678) return 99;
    if (argc == 2 && !strcmp(argv[1], "vm-remap-shared")) return check_shared_remap();
    if (argc == 2 && !strcmp(argv[1], "main-image")) {
        const struct segment_command_64 *text = getsegbyname("__TEXT");
        const struct mach_header *header = _dyld_get_image_header(0);
        intptr_t slide = _dyld_get_image_vmaddr_slide(0);
        if (!text || (const void *)header != &_mh_execute_header ||
            text->vmaddr + slide != (uintptr_t)header) return 75;
        printf("main image header=%p preferred=%#llx slide=%lld verified\n",
               (const void *)header, (unsigned long long)text->vmaddr, (long long)slide);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "vm-remap")) {
        const mach_port_t task = mach_task_self();
        mach_vm_address_t source = 0, destination = 0;
        const mach_vm_size_t page = vm_page_size;
        if (mach_vm_allocate(task, &source, 2 * page, VM_FLAGS_ANYWHERE) ||
            mach_vm_allocate(task, &destination, 2 * page, VM_FLAGS_ANYWHERE)) return 70;
        volatile unsigned char *a = (volatile unsigned char *)source;
        volatile unsigned char *b = (volatile unsigned char *)destination;
        a[page - 1] = 21;
        a[page] = 42;
        if (mach_vm_protect(task, source + page, page, TRUE, VM_PROT_READ)) return 71;
        vm_prot_t current = 0, maximum = 0;
        mach_vm_address_t address = destination;
        if (mach_vm_remap(task, &address, 2, 0, VM_FLAGS_FIXED, task, source + page - 1,
                          TRUE, &current, &maximum, VM_INHERIT_NONE) != KERN_NO_SPACE ||
            b[page - 1] || b[page]) return 72;
        if (mach_vm_remap(task, &address, 2, 0, VM_FLAGS_OVERWRITE, task, source + page - 1,
                          TRUE, &current, &maximum, VM_INHERIT_NONE) ||
            address != destination + page - 1 || current != VM_PROT_READ || maximum != VM_PROT_READ ||
            b[page - 1] != 21 || b[page] != 42) return 73;
        b[page - 1] = 77;
        if (a[page - 1] != 21 || mach_vm_protect(task, destination + page, page, FALSE,
                VM_PROT_READ | VM_PROT_WRITE) != KERN_PROTECTION_FAILURE) return 74;
        puts("vm_remap: cross-page offset, private writes and protections verified");
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "signature-status")) {
        uint32_t status = UINT32_MAX;
        unsigned char team[40];
        if (csops(0, 0, &status, sizeof status)) return 96;
        errno = 0;
        const int rc = csops(0, 14, team, sizeof team);
        printf("csops status=%08x team_rc=%d team_errno=%d\n", status, rc, errno);
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "inspect-exec")) {
        char path[256];
        uint32_t size = sizeof path;
        const char *label = getenv("XPC_SERVICE_NAME");
        const char *second = getenv("PROBE_VALUE");
        if (_NSGetExecutablePath(path, &size) || strcmp(path, argv[0]) ||
            strcmp(path, "/usr/libexec/NativeDyld") || !label || strcmp(label, "dev.ipaworkbench.exec") ||
            !second || strcmp(second, "two words")) return 98;
        const char text[] = "real-dyld: verified standalone path, argv and envp\n";
        write(1, text, sizeof text - 1);
        return 0;
    }
    const char text[] = "real-dyld: main\n";
    write(1, text, sizeof text - 1);
    return 7;
}
