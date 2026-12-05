// xnu-10002.81.5 kern_exec.c::proc_apply_jit_and_vm_policies and Gigacage's
// large anonymous mapping. Touch only the ends and protect the untouched middle.
#include <sys/mman.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    const size_t length = 36ULL << 30, page = (size_t)getpagesize();
    const int ordinary = argc == 2 && !strcmp(argv[1], "ordinary");
    unsigned char *p = mmap(NULL, length, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (p == MAP_FAILED) {
        printf("36 GiB mmap errno=%d\n", errno);
        return ordinary && errno == ENOMEM ? 0 : 1;
    }
    if (ordinary) return 2;
    if (p[0] || p[length - 1]) return 3;
    p[0] = 37;
    p[length - 1] = 59;
    if (mprotect(p + page, length - 2 * page, PROT_NONE)) return 4;
    if (p[0] != 37 || p[length - 1] != 59) return 5;
    if (mprotect(p + 2 * page, page, PROT_READ | PROT_WRITE)) return 6;
    if (p[2 * page]) return 7;
    p[2 * page] = 53;
    if (munmap(p, length)) return 8;
    puts("36 GiB mapped, sparse endpoints writable, interior protections changed, unmapped");
    return 0;
}
