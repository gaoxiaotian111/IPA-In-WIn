#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <sys/sysctl.h>

static int verify_readonly_string(const char *name, int root, size_t depth, size_t length,
                                  const char *expected) {
    int oid[CTL_MAXNAME];
    size_t count = CTL_MAXNAME, size = 0;
    if (sysctlnametomib(name, oid, &count) || count != depth || oid[0] != root ||
        sysctlbyname(name, NULL, &size, NULL, 0) || size != length) return 10;
    char value[80], again[80];
    memset(value, 0x59, sizeof(value));
    size = length - 1;
    if (sysctl(oid, count, value, &size, NULL, 0) != -1 || errno != ENOMEM || size || value[0] != 0x59)
        return 11;
    size = sizeof(value);
    if (sysctl(oid, count, value, &size, NULL, 0) || size != length || value[length - 1] || value[length] != 0x59 ||
        sysctlbyname(name, again, &size, NULL, 0) || size != length || memcmp(value, again, size) ||
        (expected && strcmp(expected, value))) return 12;
    if (sysctlbyname(name, NULL, NULL, value, size) != -1 || errno != EPERM) return 13;
    printf("%s %s\n", expected ? name : "kernel build UUID", value);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "kernel-uuid"))
        return verify_readonly_string("kern.uuid", CTL_KERN, 2, 37, NULL);
    if (argc == 2 && !strcmp(argv[1], "cpu-brand")) {
        const char brand[] = "ARM architecture processor";
        return verify_readonly_string("machdep.cpu.brand_string", CTL_MACHDEP, 3, sizeof brand, brand);
    }
    const char *name = "kern.willshutdown";
    int mib[CTL_MAXNAME];
    size_t count = CTL_MAXNAME;
    if (sysctlnametomib(name, mib, &count) || count != 2 || mib[0] != CTL_KERN) return 1;
    int state = -1;
    size_t size = sizeof(state);
    if (sysctl(mib, count, &state, &size, NULL, 0) != -1 || errno != ENOENT || state != -1) return 2;
    if (sysctlbyname(name, NULL, &size, NULL, 0) != -1 || errno != ENOENT) return 3;
    int request = 1;
    if (sysctlbyname(name, NULL, NULL, &request, sizeof(request)) != -1 || errno != EPERM) return 4;
    name = "kern.willuserspacereboot";
    size = 0;
    if (sysctlbyname(name, NULL, &size, NULL, 0) || size != sizeof(state)) return 5;
    size = 1;
    if (sysctlbyname(name, &state, &size, NULL, 0) != -1 || errno != ENOMEM || size || state != -1) return 6;
    size = sizeof(state);
    if (sysctlbyname(name, &state, &size, NULL, 0) || state != 0 || size != sizeof(state)) return 7;
    if (sysctlbyname(name, NULL, NULL, &request, sizeof(request)) != -1 || errno != EPERM) return 8;
    puts("power shutdown OID resolved, unstarted root domain and mobile write errors verified; reboot read verified");
    return 0;
}
