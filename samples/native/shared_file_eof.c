// A file-backed mapping may outlive EOF. A later ftruncate changes what an
// existing mapping can access. xnu-10002.81.5, bsd/kern/ubc_subr.c
// (ubc_setsize_ex) and bsd/uxkern/ux_exception.c (EXC_BAD_ACCESS).
#include <fcntl.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <unistd.h>

static sigjmp_buf resume;
static volatile sig_atomic_t expecting_bus;

static void on_bus(int signal) {
    if (!expecting_bus) _exit(70);
    siglongjmp(resume, 1);
}

static int faults_on_read(volatile unsigned char *address) {
    if (sigsetjmp(resume, 1)) {
        expecting_bus = 0;
        return 1;
    }
    expecting_bus = 1;
    (void)*address;
    expecting_bus = 0;
    return 0;
}

int main(void) {
    const size_t page = (size_t)getpagesize();
    const size_t span = 64 * page;
    char path[] = "/var/tmp/vnode-eof-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0 || unlink(path) || ftruncate(fd, page)) return 1;
    struct sigaction action = {0};
    action.sa_handler = on_bus;
    sigemptyset(&action.sa_mask);
    if (sigaction(SIGBUS, &action, NULL)) return 2;
    unsigned char *a = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (a == MAP_FAILED) return 3;
    unsigned char *b = mmap(NULL, page, PROT_READ, MAP_SHARED, fd, page);
    if (b == MAP_FAILED) return 4;
    a[page - 1] = 17;
    if (!faults_on_read(a + page) || !faults_on_read(b)) return 5;
    if (ftruncate(fd, 2 * page + 1)) return 6;
    if (a[page] || b[0] || a[2 * page] || a[3 * page - 1]) return 7;
    a[page] = 29;
    unsigned char byte = 0;
    if (b[0] != 29 || pread(fd, &byte, 1, page) != 1 || byte != 29) return 8;
    if (ftruncate(fd, page) || !faults_on_read(b) || !faults_on_read(a + page)) return 9;
    if (ftruncate(fd, 2 * page) || a[page] || b[0] || a[page - 1] != 17) return 10;
    if (munmap(a, span) || munmap(b, page) || close(fd)) return 11;
    puts("vnode EOF: SIGBUS, growth, aliases, shrink, regrowth verified");
    return 0;
}
