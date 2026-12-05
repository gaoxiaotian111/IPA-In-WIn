// A name must be looked up again after something changed one of its directories.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { printf("directory changes: line %d, errno %d\n", __LINE__, errno); return 1; } } while (0)
static int found(const char *path) { struct stat s; return stat(path, &s) ? -errno : 1; }
int main(void) {
    char root[1024];
    snprintf(root, sizeof root, "%s/tmp/directory-changes-%d", getenv("HOME"), getpid());
    CHECK(!mkdir(root, 0755) && !chdir(root));
    CHECK(!mkdir("one", 0755) && !mkdir("two", 0755));
    int fd = open("one/file", O_CREAT | O_WRONLY, 0644);
    CHECK(fd >= 0 && !close(fd));
    CHECK(found("one/file") == 1 && found("one/missing") == -ENOENT);
    CHECK(!rename("one", "three"));
    CHECK(found("one/file") == -ENOENT && found("three/file") == 1);
    CHECK(!symlink("three", "link"));
    CHECK(found("link/file") == 1 && found("link/missing") == -ENOENT);
    CHECK(open("link/file", O_RDONLY | O_NOFOLLOW_ANY) < 0 && errno == ELOOP); // the directory was just resolved
    CHECK(!unlink("link") && found("link/file") == -ENOENT);
    CHECK(!symlink("two", "link") && found("link/file") == -ENOENT);
    CHECK(!unlink("link") && !symlink("three", "link") && found("link/file") == 1);
    CHECK(!chmod("three", 0600) && found("three/file") == -EACCES && found("link/file") == -EACCES);
    CHECK(!chmod("three", 0755) && found("three/file") == 1);
    CHECK(found("three/file/below") == -ENOTDIR || errno == ENOENT);
    fd = open("three/new", O_CREAT | O_EXCL | O_WRONLY, 0644);
    CHECK(fd >= 0 && !close(fd) && found("link/new") == 1);
    CHECK(!unlink("three/new") && found("link/new") == -ENOENT);
    CHECK(!unlink("three/file") && !rmdir("three") && found("three/file") == -ENOENT && found("link/file") == -ENOENT);
    // Descriptors: always the lowest free number.
    int a = open("two", O_RDONLY), b = open("two", O_RDONLY), c = open("two", O_RDONLY);
    CHECK(b == a + 1 && c == b + 1 && !close(b) && open("two", O_RDONLY) == b && !close(a) && open("two", O_RDONLY) == a);
    CHECK(!unlink("link") && !rmdir("two") && !chdir("/") && !rmdir(root));
    puts("changed directories are looked up again");
    return 0;
}