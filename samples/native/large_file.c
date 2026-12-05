// XNU vfs_syscalls.c / vfs_vnops.c: signed 64-bit regular-file offsets,
// zero-filled growth, shared open vnode lifetime and durable fsync.
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>

#define CHECK(x) do { if (!(x)) { printf("failed line %d errno %d: %s\n", __LINE__, errno, #x); return 1; } } while (0)
static const char *path = "/private/var/tmp/data-file-test";
static const off_t far = (off_t)4 * 1024 * 1024 * 1024 + 123;
int main(int argc, char **argv) {
    CHECK(argc == 2);
    const int create = !strcmp(argv[1], "write") || !strcmp(argv[1], "legacy-write");
    int fd = open(path, create ? O_CREAT | O_TRUNC | O_RDWR : O_RDWR, 0600);
    CHECK(fd >= 0);
    const char first[] = "old save survives";
    if (create) {
        CHECK(write(fd, first, sizeof first) == sizeof first);
        if (!strcmp(argv[1], "write")) {
            CHECK(pwrite(fd, "tail", 4, far) == 4);
            unsigned char zero[33]; memset(zero, 1, sizeof zero);
            CHECK(pread(fd, zero, sizeof zero, far - 33) == sizeof zero);
            for (unsigned i = 0; i < sizeof zero; ++i) CHECK(!zero[i]);
        }
        CHECK(!fsync(fd)); CHECK(!close(fd));
        puts("data file written"); return 0;
    }
    char head[sizeof first];
    CHECK(pread(fd, head, sizeof head, 0) == sizeof head && !memcmp(head, first, sizeof head));
    if (!strcmp(argv[1], "legacy-read")) { CHECK(!close(fd)); puts("legacy bytes preserved"); return 0; }
    struct stat st; CHECK(!fstat(fd, &st) && st.st_size == far + 4);
    char tail[4]; CHECK(pread(fd, tail, 4, far) == 4 && !memcmp(tail, "tail", 4));
    CHECK(!ftruncate(fd, 8)); CHECK(!ftruncate(fd, far + 4));
    CHECK(pread(fd, tail, 4, far) == 4);
    CHECK(!tail[0] && !tail[1] && !tail[2] && !tail[3]);
    CHECK(!rename(path, "/private/var/tmp/data-file-moved"));
    CHECK(!unlink("/private/var/tmp/data-file-moved"));
    CHECK(pwrite(fd, "live", 4, far) == 4);
    CHECK(pread(fd, tail, 4, far) == 4 && !memcmp(tail, "live", 4));
    CHECK(!fsync(fd)); CHECK(!close(fd));
    CHECK(open(path, O_RDONLY) == -1 && errno == ENOENT);
    puts("large file restart, holes, truncation and unlinked descriptor verified");
    return 0;
}
