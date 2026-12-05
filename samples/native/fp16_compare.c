// Arm ARM FCMP/FCMPE (scalar), FPCompare, FPUnpack. Check NZCV and FPSR
// immediately after the guest instruction; the reference uses integer bits.
#include <stdint.h>
#include <stdio.h>

static uint64_t compare(uint16_t lhs, uint16_t rhs, int signaling, int zero) {
    uint64_t flags, status;
#define COMPARE(instruction) __asm__ volatile( \
        "msr fpsr, xzr\n ldr h0, [%2]\n ldr h1, [%3]\n " instruction \
        "\n mrs %0, nzcv\n mrs %1, fpsr" : "=&r"(flags), "=&r"(status) \
        : "r"(&lhs), "r"(&rhs) : "v0", "v1", "cc", "memory")
    if (zero) {
        if (signaling) COMPARE("fcmpe h0, #0.0");
        else COMPARE("fcmp h0, #0.0");
    } else {
        if (signaling) COMPARE("fcmpe h0, h1");
        else COMPARE("fcmp h0, h1");
    }
#undef COMPARE
    return (flags >> 28) | (status << 4);
}

static uint64_t reference(uint16_t a, uint16_t b, int signaling, int flush_half) {
    int ma = a & 0x7fff, mb = b & 0x7fff;
    if (ma > 0x7c00 || mb > 0x7c00) {
        int invalid = signaling || (ma > 0x7c00 && ma < 0x7e00) || (mb > 0x7c00 && mb < 0x7e00);
        return 3 | (invalid << 4);
    }
    if (flush_half && ma < 0x400) ma = 0;
    if (flush_half && mb < 0x400) mb = 0;
    int left = (a >> 15) ? -ma : ma, right = (b >> 15) ? -mb : mb;
    return left == right ? 6 : left < right ? 8 : 2;
}

static uint64_t conditional_compare(uint16_t lhs, uint16_t rhs, int signaling, int take) {
    uint64_t flags, status;
    // Pre-existing IXC must survive either path. With EQ false, even an
    // sNaN must leave IOC clear and NZCV must be the instruction's fallback.
#define CONDITIONAL(instruction) __asm__ volatile( \
        "msr fpsr, %4\n ldr h0, [%2]\n ldr h1, [%3]\n cmp %w5, #1\n " instruction \
        "\n mrs %0, nzcv\n mrs %1, fpsr" : "=&r"(flags), "=&r"(status) \
        : "r"(&lhs), "r"(&rhs), "r"(UINT64_C(16)), "r"(take) : "v0", "v1", "cc", "memory")
    if (signaling) CONDITIONAL("fccmpe h0, h1, #9, eq");
    else CONDITIONAL("fccmp h0, h1, #0, eq");
#undef CONDITIONAL
    return (flags >> 28) | (status << 4);
}

static int check_wider_predicates(void) {
    // A skipped signaling NaN in the S/D forms must also preserve FPSR.
    const uint64_t snan32 = UINT64_C(0x7f800001), snan64 = UINT64_C(0x7ff0000000000001);
    uint64_t flags, status;
#define WIDE_CHECK(load, instruction, input, take, expected_flags, expected_status) do { \
    __asm__ volatile("msr fpsr, xzr\n " load "\n cmp %w3, #1\n " instruction \
                     "\n mrs %0, nzcv\n mrs %1, fpsr" : "=&r"(flags), "=&r"(status) \
                     : "r"(input), "r"(take) : "v0", "cc", "memory"); \
    if ((flags >> 28) != (expected_flags) || status != (expected_status)) return 1; \
} while (0)
    WIDE_CHECK("fmov s0, %w2", "fccmp s0, s0, #5, eq", snan32, 0, 5, 0);
    WIDE_CHECK("fmov s0, %w2", "fccmp s0, s0, #5, eq", snan32, 1, 3, 1);
    WIDE_CHECK("fmov d0, %2", "fccmpe d0, d0, #10, eq", snan64, 0, 10, 0);
    WIDE_CHECK("fmov d0, %2", "fccmpe d0, d0, #10, eq", snan64, 1, 3, 1);
#undef WIDE_CHECK
    return 0;
}

int main(void) {
    static const uint16_t values[] = {
        0, 0x8000, 1, 0x8001, 0x3ff, 0x400, 0x3c00, 0xbc00, 0x7bff, 0xfbff,
        0x7c00, 0xfc00, 0x7e00, 0x7c01, 0xfdff, 0xfe01
    };
    uint64_t old, saved_status;
    __asm__ volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(old), "=r"(saved_status));
    unsigned count = 0, conditional_count = 0;
    for (unsigned mode = 0; mode < 4; ++mode) {
        // FZ is independent from FZ16; AHP applies only to conversions.
        uint64_t control = ((mode & 1) ? 1u << 19 : 0) | ((mode & 2) ? (5u << 24) : 0);
        __asm__ volatile("msr fpcr, %0" :: "r"(control) : "memory");
        for (unsigned a = 0; a < sizeof values / sizeof *values; ++a) {
            for (unsigned b = 0; b < sizeof values / sizeof *values; ++b) {
                for (unsigned form = 0; form < (b == 0 ? 4u : 2u); ++form) {
                    uint64_t actual = compare(values[a], values[b], form & 1, form & 2);
                    uint64_t expected = reference(values[a], values[b], form & 1, mode & 1);
                    if (actual != expected) {
                        printf("mode=%u form=%u lhs=%04x rhs=%04x actual=%llu expected=%llu\n",
                               mode, form, values[a], values[b], actual, expected);
                        return 1;
                    }
                    ++count;
                }
                for (int signaling = 0; signaling < 2; ++signaling) {
                    for (int take = 0; take < 2; ++take) {
                        const uint64_t actual = conditional_compare(values[a], values[b], signaling, take);
                        const uint64_t expected = (take ? reference(values[a], values[b], signaling, mode & 1)
                                                        : signaling ? 9 : 0) | (UINT64_C(16) << 4);
                        if (actual != expected) {
                            printf("FCCMP mode=%u signaling=%d take=%d lhs=%04x rhs=%04x actual=%llu expected=%llu\n",
                                   mode, signaling, take, values[a], values[b], actual, expected);
                            return 1;
                        }
                        ++conditional_count;
                    }
                }
            }
        }
    }
    const int wide_error = check_wider_predicates();
    __asm__ volatile("msr fpcr, %0\n msr fpsr, %1" :: "r"(old), "r"(saved_status) : "memory");
    if (wide_error) {
        puts("FP32/FP64 conditional comparison NZCV or FPSR mismatch");
        return 1;
    }
    printf("FP16 comparisons=%u, NZCV and FPSR matched\n", count);
    printf("FP16 conditional comparisons=%u, NZCV and FPSR matched\n", conditional_count);
    return 0;
}
