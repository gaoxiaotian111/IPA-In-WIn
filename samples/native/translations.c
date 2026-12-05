// Built twice with a different STEP: the same addresses hold different code.
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>

#ifndef STEP
#define STEP 3
#endif
static atomic_ulong total;

// Only the leaf instructions change across builds. Their callers have the
// same bytes, so a cached inline copy must include the callee in its hash.
#define STRINGIFY_(x) #x
#define STRINGIFY(x) STRINGIFY_(x)
extern unsigned long call_before(unsigned long), call_after(unsigned long);
__asm__(".text\n.p2align 8\n"
        "Lbefore: add x0,x0,#" STRINGIFY(STEP) "\nret\n"
        ".globl _call_before\n_call_before:\nstp x29,x30,[sp,#-16]!\nbl Lbefore\nldp x29,x30,[sp],#16\nret\n"
        ".globl _call_after\n_call_after:\nstp x29,x30,[sp,#-16]!\nbl Lafter\nldp x29,x30,[sp],#16\nret\n"
        "Lafter: add x0,x0,#" STRINGIFY(STEP) "\nret\n");

__attribute__((noinline)) static unsigned long advance(unsigned long value) { return value * STEP + 1; }

static void *work(void *unused) {
    unsigned long value = 1;
    for (int i = 0; i < 20000; ++i) {
        value = advance(value);
        atomic_fetch_add(&total, 1);
    }
    return (void *)value;
}

int main(void) {
    if (call_before(7) != 7 + STEP || call_after(7) != 7 + STEP) return 4;
    pthread_t threads[4];
    unsigned long expected = 1;
    for (int i = 0; i < 20000; ++i) expected = expected * STEP + 1;
    // Waves of short-lived threads, each of which needs the same code.
    for (int wave = 0; wave < 8; ++wave) {
        for (int i = 0; i < 4; ++i) if (pthread_create(&threads[i], NULL, work, NULL)) return 1;
        for (int i = 0; i < 4; ++i) {
            void *result;
            if (pthread_join(threads[i], &result) || (unsigned long)result != expected) return 2;
        }
    }
    if (atomic_load(&total) != 8ul * 4 * 20000) return 3;
    printf("step %d result %lu\n", STEP, expected);
    return 0;
}
