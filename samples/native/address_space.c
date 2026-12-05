// Free address space is found again after every order of mapping and unmapping,
// also by several threads, next to shared mappings of files.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s errno=%d\n", __LINE__, #x, errno); exit(1); } } while (0)
enum { MB = 1 << 20, kPage = 16384 };

static char *anonymous(void *hint, size_t size) {
    char *p = mmap(hint, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(p != MAP_FAILED);
    return p;
}

// The rest of a gap stays known when its start is used again.
static void gaps(void) {
    char *block[16];
    for (int i = 0; i < 16; ++i) block[i] = anonymous(NULL, 8 * MB);
    char *low = block[0], *high = block[0];
    for (int i = 1; i < 16; ++i) {
        if (block[i] < low) low = block[i];
        if (block[i] > high) high = block[i];
    }
    char *beyond = anonymous(NULL, 512 * MB); // looks at all of them
    CHECK(beyond > high);
    CHECK(!munmap(beyond, 512 * MB));
    for (int i = 0; i < 16; ++i) CHECK(!munmap(block[i], 8 * MB));
    char *small = anonymous(low, 5 * MB), *large = anonymous(NULL, 64 * MB);
    CHECK(small == low && large < high);
    CHECK(!munmap(small, 5 * MB) && !munmap(large, 64 * MB));
}

static char path[1100];
static void *work(void *argument) {
    const uintptr_t number = (uintptr_t)argument;
    const int fd = open(path, O_RDWR);
    CHECK(fd >= 0);
    unsigned seed = (unsigned)number + 1;
    for (int i = 0; i < 400; ++i) {
        const size_t size = (size_t)(1 + rand_r(&seed) % 24) * kPage;
        char *shared = mmap(NULL, 16 * kPage, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        CHECK(shared != MAP_FAILED);
        shared[number * kPage + (size_t)i] = (char)number;
        char *p = anonymous(shared + (size_t)(rand_r(&seed) % 64) * kPage, size); // among the shared ones, if it is free
        CHECK(!p[0] && !p[size - 1]);
        memset(p, 1, size);
        CHECK(!mprotect(p, kPage, PROT_READ));
        CHECK(!munmap(shared, 16 * kPage));
        if (size > kPage) CHECK(!munmap(p + kPage, size - kPage)); // another thread can use it now
        CHECK(!munmap(p, kPage));
    }
    close(fd);
    return NULL;
}

int main(void) {
    gaps();
    snprintf(path, sizeof path, "%s/tmp/shared", getenv("HOME"));
    const int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, 16 * kPage));
    pthread_t threads[8];
    for (uintptr_t i = 0; i < 8; ++i) CHECK(!pthread_create(&threads[i], NULL, work, (void *)i));
    for (int i = 0; i < 8; ++i) CHECK(!pthread_join(threads[i], NULL));
    char byte = 0;
    CHECK(pread(fd, &byte, 1, 7 * kPage + 399) == 1 && byte == 7);
    // Two mappings of a file that is larger than 128 MB.
    CHECK(!ftruncate(fd, 160 * MB));
    char *a = mmap(NULL, 160 * MB, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0), *b = mmap(NULL, 160 * MB, PROT_READ, MAP_SHARED, fd, 0);
    CHECK(a != MAP_FAILED && b != MAP_FAILED);
    a[159 * MB] = 5;
    CHECK(b[159 * MB] == 5 && !munmap(a, 160 * MB) && !munmap(b, 160 * MB) && !close(fd) && !unlink(path));
    puts("address space OK");
    return 0;
}
