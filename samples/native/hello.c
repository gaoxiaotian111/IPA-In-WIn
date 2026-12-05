// native runner smoke test: initializers, libc formatting, heap, atexit,
// argv and the exit code. tests/verify_native.py compares the exact output.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "probe_framework.h"

static int init_order[4];
static int init_count;

// The getpid() calls keep clang from evaluating the constructors at compile
// time (GlobalOpt would otherwise fold them away and emit no initializers).
__attribute__((constructor)) static void first_initializer(void) { init_order[init_count++] = 1 + (getpid() < 0); }
__attribute__((constructor)) static void second_initializer(void) { init_order[init_count++] = 2 + (getpid() < 0); }

static void at_exit_handler(void) { printf("atexit ran\n"); }

int main(int argc, char** argv) {
    printf("hello from arm64 guest: argc=%d exe=%s\n", argc, strrchr(argv[0], '/') + 1);
    printf("initializers: count=%d order=%d,%d framework_ready=%d\n", init_count, init_order[0], init_order[1],
           ProbeFrameworkReady());
    char* p = malloc(100);
    strcpy(p, "heap ok");
    printf("%s len=%zu\n", p, strlen(p));
    p = realloc(p, 100000);
    printf("realloc kept=%s\n", p);
    free(p);
    printf("fmt: %5d|%-5s|%x|%llu|%.3f|%c|%%\n", -42, "ab", 0xbeefu, 123456789012345ULL, 3.14159, 'Z');
    double sum = 0;
    for (int i = 1; i <= 10; i++) sum += 1.0 / i;
    printf("harmonic10=%.6f\n", sum);
    printf("framework add=%ld mul=%.2f\n", ProbeFrameworkAdd(40, 2), ProbeFrameworkScale(1.5, 3.0));
    atexit(at_exit_handler);
    return 7;
}
