#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

static atomic_int running, finish;
static uint64_t yield_trap(int64_t number) {
    register int64_t nr __asm__("x16") = number;
    register uint64_t result __asm__("x0") = 0;
    __asm__ volatile("svc #0x80" : "+r"(result) : "r"(nr) : "memory","cc");
    return result;
}
static void *worker(void *unused) {
    atomic_store(&running,1);
    while (!atomic_load(&finish)) { if (yield_trap(-60) > 1) return (void *)1; }
    return 0;
}
int main(void) {
    if (yield_trap(-59) || yield_trap(-60)) return 1;
    pthread_t t;
    if (pthread_create(&t,0,worker,0)) return 2;
    while (!atomic_load(&running)) if (yield_trap(-59) > 1) return 3;
    for (unsigned i=0;i<32;++i) if (yield_trap(-59)>1 || yield_trap(-60)>1) return 4;
    atomic_store(&finish,1);
    void *result = 0;
    if (pthread_join(t,&result) || result || yield_trap(-59)) return 5;
    puts("swtch and swtch_pri idle, competing, and joined worker verified");
}
