// Independent reproduction of JavaScriptCore's ARMv8.3 FJCVTZS usage.
// Keep this separate from the application and its generated JavaScript.
#include <stdint.h>
#include <stdio.h>

int main(void) {
    const double input = 42.0;
    uint64_t value, flags, status;
    __asm__ volatile(
        "msr fpsr, xzr\n"
        "ldr d0, [%3]\n"
        ".inst 0x1e7e000a\n" // fjcvtzs w10, d0
        "mov %0, x10\n"
        "mrs %1, nzcv\n"
        "mrs %2, fpsr"
        : "=r"(value), "=r"(flags), "=r"(status)
        : "r"(&input) : "x10", "v0", "cc", "memory");
    printf("FJCVTZS exact input: value=%llu NZCV=%llx FPSR=%llx\n",
           (unsigned long long)value, (unsigned long long)(flags >> 28),
           (unsigned long long)status);
    return value != 42 || (flags >> 28) != 4 || status != 0;
}
