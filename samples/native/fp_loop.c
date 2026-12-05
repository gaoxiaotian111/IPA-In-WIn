// The time of small loops that a compiler did not vectorize.
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#pragma clang optimize off
__attribute__((noinline)) static uint64_t coverage(float u, float x, float y, float scale) {
    uint64_t mask = 0;
    for (int row = 0; row < 8; ++row)
        for (int column = 0; column < 8; ++column) {
            float value = u + x * ((float)row + 0.5f) * scale + y * ((float)column + 0.5f) * scale;
            if (value <= 0.0f) mask |= 1ull << (63 - (row * 8 + column));
        }
    return mask;
}
#pragma clang optimize on

__attribute__((noinline)) static uint64_t coverage_registers(float u, float x, float y, float scale) {
    uint64_t mask = 0;
    for (int row = 0; row < 8; ++row) {
        const float start = u + x * ((float)row + 0.5f) * scale;
        for (int column = 0; column < 8; ++column) {
            __asm__ volatile("" : "+r"(column)); // one iteration at a time
            const float value = start + y * ((float)column + 0.5f) * scale;
            mask |= value > 0.0f ? 0 : 1ull << (63 - (row * 8 + column));
        }
    }
    return mask;
}
__attribute__((noinline)) static uint32_t checksum(const uint8_t *p, size_t n) {
    uint32_t h = 0;
    while (n--) h = (h >> 1) ^ ((h ^ *p++) & 1 ? 0xedb88320u : 0);
    return h;
}

int main(int argc, char **argv) {
    const int rounds = argc > 1 ? atoi(argv[1]) : 400000;
    mach_timebase_info_data_t base;
    mach_timebase_info(&base);
    uint64_t sum = 0;
    static uint8_t bytes[65536];
    for (size_t i = 0; i < sizeof bytes; ++i) bytes[i] = (uint8_t)(i * 7);
    for (int test = 0; test < 3; ++test) {
        const uint64_t begin = mach_absolute_time();
        for (int i = 0; i < rounds; ++i) {
            const float f = (float)i / (float)rounds;
            if (test == 0) sum += coverage(f - 0.5f, 0.3f, -f, 0.25f);
            else if (test == 1) sum += coverage_registers(f - 0.5f, 0.3f, -f, 0.25f);
            else if (!(i & 1023)) sum += checksum(bytes, sizeof bytes);
        }
        const double ns = (double)(mach_absolute_time() - begin) * base.numer / base.denom;
        const double iterations = test == 2 ? (double)((rounds + 1023) / 1024) * sizeof bytes : (double)rounds * 64;
        printf("%s: %.2f ns per iteration\n", (const char *[]){"unoptimized", "registers", "checksum"}[test], ns / iterations);
    }
    return sum == 1;
}
