// Exercise the MAP_JIT interface and its flag validation without WebKit.
#include <errno.h>
#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

static void *map(int flags) {
    return mmap((flags & MAP_FIXED) ? (void *)0x380000000ull : NULL,
                (size_t)getpagesize(), PROT_READ | PROT_WRITE | PROT_EXEC, flags, -1, 0);
}

int main(void) {
    int flags = MAP_PRIVATE | MAP_ANON | MAP_JIT;
    void *p = map(flags);
    int denied = p == MAP_FAILED ? errno : 0;
    printf("ordinary MAP_JIT errno=%d\n", denied);
    if (p != MAP_FAILED) { munmap(p, (size_t)getpagesize()); return 1; }
    const int invalid[] = {flags | MAP_FIXED, MAP_SHARED | MAP_ANON | MAP_JIT,
                           MAP_PRIVATE | MAP_JIT, flags | 0x2000, flags | 0x4000, flags | 0x80000};
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        if (map(invalid[i]) != MAP_FAILED || errno != EINVAL) return 2;
    }
    puts("six MAP_JIT flag conflicts rejected");
    return denied != EINVAL;
}
