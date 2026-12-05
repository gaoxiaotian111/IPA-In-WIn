// Exercise fixed hardware OIDs through the iOS libc MIB and name interfaces.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>

int main(void) {
    const struct { int oid; const char *name; int error; uint32_t value; } cases[] = {
        {10, "hw.epoch", EINVAL, 0}, {11, NULL, ENOENT, 0},
        {8, NULL, ENOENT, 0}, {9, NULL, ENOENT, 0},
        {13, "hw.vectorunit", 0, 0}, {14, "hw.busfrequency_compat", ENOENT, 0},
        {15, "hw.cpufrequency_compat", ENOENT, 0}, {19, "hw.l2settings", 0, 1},
        {21, "hw.l3settings", EINVAL, 0}, {22, "hw.l3cachesize_compat", EINVAL, 0}
    };
    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
        int mib[] = {CTL_HW, cases[i].oid};
        for (int named = 0; named <= (cases[i].name != NULL); ++named) {
            uint32_t output[] = {UINT32_MAX, UINT32_MAX};
            size_t length = sizeof(output);
            errno = 0;
            int rc = named ? sysctlbyname(cases[i].name, output, &length, NULL, 0)
                           : sysctl(mib, 2, output, &length, NULL, 0);
            if (cases[i].error) {
                if (rc != -1 || errno != cases[i].error || length != sizeof(output) ||
                    output[0] != UINT32_MAX || output[1] != UINT32_MAX) return 1;
            } else if (rc || length != sizeof(uint32_t) || output[0] != cases[i].value ||
                       output[1] != UINT32_MAX) return 2;
        }
        if (cases[i].name) {
            int registered[2];
            size_t count = 2;
            if (sysctlnametomib(cases[i].name, registered, &count) || count != 2 ||
                memcmp(registered, mib, sizeof(mib))) return 3;
        }
        int replacement = 1;
        if (sysctl(mib, 2, NULL, NULL, &replacement, sizeof(replacement)) != -1 ||
            errno != (cases[i].name ? EPERM : ENOENT)) return 4;
    }
    puts("fixed hardware OIDs, registration, integer widths and errors verified");
    return 0;
}
