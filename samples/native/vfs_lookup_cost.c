#include <errno.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>

int main(void) {
    struct stat st, target;
    if (stat("/private/var/tmp", &target)) return 1;
    mach_timebase_info_data_t clock;
    if (mach_timebase_info(&clock)) return 2;
    uint64_t begin = mach_absolute_time();
    for (unsigned i = 0; i < 500; ++i) {
        if (stat("/var/tmp", &st) || st.st_ino != target.st_ino || !S_ISDIR(st.st_mode) ||
            lstat("/var", &st) || !S_ISLNK(st.st_mode) ||
            stat("/System/Library/Caches/com.apple.dyld/dyld_shared_cache_arm64e", &st) ||
            !S_ISREG(st.st_mode) || !st.st_size ||
            stat("/System/Library/Frameworks/IPALookupAbsent.framework", &st) != -1 ||
            errno != ENOENT) return 3;
    }
    uint64_t elapsed = (mach_absolute_time() - begin) * clock.numer / clock.denom;
    printf("2000 lookups verified: archive symlink, data directory, cache file, missing path; %llu us\n",
           (unsigned long long)(elapsed / 1000));
    return 0;
}
