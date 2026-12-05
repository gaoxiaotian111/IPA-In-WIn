#include <errno.h>
#include <fcntl.h>
#include <mach/mach_time.h>
#include <mach-o/dyld.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    char root[1024], path[1200], data[65536];
    uint32_t capacity = sizeof root;
    mach_timebase_info_data_t scale;
    if (_NSGetExecutablePath(root, &capacity) || mach_timebase_info(&scale)) return 1;
    char *slash = strrchr(root, '/');
    if (!slash) return 2;
    *slash = 0;

    struct stat status;
    uint64_t begin = mach_absolute_time();
    for (int i = 0; i < 3000; ++i) {
        snprintf(path, sizeof path, "%s/assets/missing-%d", root, i);
        if (stat(path, &status) != -1 || errno != ENOENT) return 3;
    }
    uint64_t missing = mach_absolute_time() - begin;
    snprintf(path, sizeof path, "%s/resource.dat", root);
    begin = mach_absolute_time();
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 4;
    unsigned total = 0, checksum = 0;
    ssize_t n;
    while ((n = read(fd, data, sizeof data)) > 0) {
        total += (unsigned)n;
        checksum += (unsigned char)data[0];
    }
    close(fd);
    if (n < 0 || total != 8 * 1024 * 1024 || checksum != 128 * 'x') return 5;
    uint64_t reading = mach_absolute_time() - begin;
    snprintf(path, sizeof path, "%s/marker.txt", root);
    fd = open(path, O_RDONLY);
    if (fd < 0 || (n = read(fd, data, 64)) <= 0) return 6;
    close(fd);
    data[n] = 0;
    printf("marker=%s missing_us=%llu read_us=%llu\n", data,
           (unsigned long long)(missing * scale.numer / scale.denom / 1000),
           (unsigned long long)(reading * scale.numer / scale.denom / 1000));
    return 0;
}
