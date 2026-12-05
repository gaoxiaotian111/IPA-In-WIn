#include <sys/mman.h>
#include <mach/vm_statistics.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>

extern void *mmap(void *, size_t, int, int, int, off_t) __attribute__((weak_import));
extern int munmap(void *, size_t) __attribute__((weak_import));

const uint64_t ProbeVMLayout[] = {
    PROT_NONE, PROT_READ, PROT_WRITE, PROT_EXEC,
    MAP_ANON, MAP_PRIVATE, MAP_SHARED, MAP_FIXED,
    MADV_NORMAL, MADV_RANDOM, MADV_SEQUENTIAL, MADV_WILLNEED, MADV_DONTNEED,
    MADV_FREE, MADV_FREE_REUSABLE, MADV_FREE_REUSE,
    EINVAL, ENOMEM, EACCES, EBADF, ENOTSUP, VM_MAKE_TAG(240)
};

int ProbeVMPageSize(void) { return getpagesize(); }
int ProbeVMAvailable(void) { return (mmap != 0) | ((munmap != 0) << 1); }
void *ProbeVMMap(void *address, size_t length, int prot, int flags, int fd, off_t offset) {
    errno = 0;
    return mmap(address, length, prot, flags, fd, offset);
}
int ProbeVMUnmap(void *address, size_t length) { errno = 0; return munmap(address, length); }
int ProbeVMProtect(void *address, size_t length, int prot) { errno = 0; return mprotect(address, length, prot); }
int ProbeVMAdvise(void *address, size_t length, int advice) { errno = 0; return madvise(address, length, advice); }
int ProbeVMErrno(void) { return errno; }
unsigned int ProbeVMRead(const volatile unsigned char *address) { return *address; }
unsigned int ProbeVMWrite(volatile unsigned char *address, unsigned int value) { *address = value; return *address; }
uint64_t ProbeVMChecksum(const unsigned char *address, size_t length) {
    uint64_t value = 0;
    for (size_t i = 0; i < length; i++) value += address[i];
    return value;
}
int ProbeVMOpen(const char *path) { errno = 0; return open(path, O_RDONLY); }
int ProbeVMClose(int descriptor) { return close(descriptor); }
void ProbeVMCode(volatile uint32_t *address) {
    address[0] = 0x52800540; // mov w0, #42
    address[1] = 0xd65f03c0; // ret
}
int ProbeVMExecute(void *address) { return ((int (*)(void))address)(); }
