#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

int main(void) {
    const size_t page = (size_t)getpagesize();
    const char *path = "/var/tmp/shared-vnode";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, 2 * page + 3)) return 1;
    int ro = open(path, O_RDONLY);
    if (ro < 0 || mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) != MAP_FAILED ||
        errno != EACCES) return 2;
    unsigned char *a = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    unsigned char *b = mmap(NULL, page, PROT_READ, MAP_SHARED, ro, page);
    unsigned char *private = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, ro, page);
    if (a == MAP_FAILED || b == MAP_FAILED || private == MAP_FAILED || a + page == b) return 3;
    private[3] = 99;
    a[page + 3] = 17;
    unsigned char result;
    if (b[3] != 17 || private[3] != 99 || pread(ro, &result, 1, page + 3) != 1 || result != 17) return 4;
    if (mprotect(b, page, PROT_READ | PROT_WRITE) != -1 || errno != EACCES ||
        mprotect(a + page, page, PROT_NONE) || pwrite(fd, "J", 1, page + 3) != 1 ||
        mprotect(a + page, page, PROT_READ | PROT_WRITE) || a[page + 3] != 'J' || b[3] != 'J') return 5;
    if (munmap(a, page) || unlink(path) || close(fd) || close(ro)) return 6;
    a[page + 4] = 42;
    if (b[4] != 42 || munmap(a + page, page) || b[3] != 'J' || munmap(b, page) || munmap(private, page)) return 7;
    puts("shared vnode: two aliases, independent private write, descriptor I/O, partial unmap, unlink and last close verified");
    return 0;
}
