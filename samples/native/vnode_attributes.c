// xnu-10002.81.5 bsd/sys/attr.h and bsd/vfs/vfs_attrlist.c.
#include <mach-o/dyld.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <sys/xattr.h>
#include <unistd.h>

static int legacy_identity(const char *path, int nofollow, unsigned type) {
    // 21D61 libsystem_c realpath at 0x18fe00500..0x18fe00580 passes this
    // attrlist and reads the no-bitmap fields at offsets 12, 16 and 20.
    struct attrlist query = {.bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_NAME | ATTR_CMN_DEVID | ATTR_CMN_OBJTYPE | ATTR_CMN_OBJID};
    struct __attribute__((packed, aligned(4))) {
        uint32_t length;
        attrreference_t name;
        dev_t device;
        fsobj_type_t type;
        fsobj_id_t identifier;
        char tail[NAME_MAX + 1];
    } out = {};
    const char *name = strrchr(path, '/') + 1;
    struct stat st;
    int opts = nofollow ? FSOPT_NOFOLLOW : 0;
    if ((nofollow ? lstat(path, &st) : stat(path, &st)) ||
        getattrlist(path, &query, &out, sizeof(out), opts)) return 0;
    const size_t offset = __builtin_offsetof(typeof(out), tail);
    const size_t length = strlen(name) + 1;
    uint32_t short_out[] = {0, 0xcafef00d};
    return offset == 28 && out.length == offset + ((length + 3) & ~(size_t)3) &&
           out.name.attr_dataoffset == offset - sizeof(uint32_t) && out.name.attr_length == length &&
           !memcmp(name, out.tail, length) && out.device == st.st_dev && out.type == type &&
           out.identifier.fid_objno == (uint32_t)st.st_ino && out.identifier.fid_generation == 0 &&
           !getattrlist(path, &query, short_out, 4, opts | FSOPT_REPORT_FULLSIZE) &&
           short_out[0] == out.length && short_out[1] == 0xcafef00d;
}

static int link_descriptor(void) {
    struct attrlist query = {.bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_OBJTYPE | ATTR_CMN_ACCESSMASK | ATTR_CMN_FILEID};
    struct __attribute__((packed, aligned(4))) {
        uint32_t length, kind, mode;
        uint64_t ino;
    } out;
    struct stat link;
    if (lstat("/var", &link) || open("/var", O_RDONLY | O_NOFOLLOW) != -1 || errno != ELOOP) return 0;
    int fd = open("/var", O_RDONLY | O_SYMLINK);
    if (fd < 0 || fgetattrlist(fd, &query, &out, sizeof out, 0) ||
        out.length != sizeof out || out.kind != 5 || out.mode != link.st_mode || out.ino != link.st_ino ||
        close(fd)) return 0;
    fd = open("/var/tmp", O_RDONLY | O_DIRECTORY | O_SYMLINK);
    if (fd < 0 || fgetattrlist(fd, &query, &out, sizeof out, 0) || out.kind != 2 || close(fd)) return 0;
    return fgetattrlist(-1, &query, &out, sizeof out, 0) == -1 && errno == EBADF;
}

static int finder_info(void) {
    const char *path = "/private/var/tmp/vnode-finder-info";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0) return 0;
    // xnu-10002.81.5 kern_descrip.c F_{GET,SET}PROTECTIONCLASS.
    if (fcntl(fd, 63) != -1 || errno != ENOTSUP ||
        fcntl(fd, 64, 3) != -1 || errno != ENOTSUP ||
        fcntl(-1, 64, 3) != -1 || errno != EBADF) return 0;
    struct attrlist query = {.bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_FNDRINFO};
    struct {
        uint32_t size;
        attribute_set_t mask;
        attrreference_t name;
        unsigned char finder[32];
        char tail[64];
    } out;
    unsigned char data[32], empty[32] = {0};
    for (unsigned i = 0; i < sizeof data; ++i) data[i] = i + 1;
    const char *attr = "com.apple.FinderInfo";
    char names[64];
    if (flistxattr(fd, names, sizeof names, 0) != 0 ||
        flistxattr(-1, names, sizeof names, XATTR_NOFOLLOW) != -1 || errno != EINVAL ||
        flistxattr(-1, names, sizeof names, 0) != -1 || errno != EBADF) return 0;
    if (getattrlist(path, &query, &out, sizeof out, FSOPT_REPORT_FULLSIZE) ||
        out.mask.commonattr != (query.commonattr & ~ATTR_CMN_FNDRINFO) ||
        (char *)&out.name + out.name.attr_dataoffset != out.tail || strcmp(out.tail, "vnode-finder-info") ||
        getattrlist(path, &query, &out, sizeof out, FSOPT_PACK_INVAL_ATTRS) ||
        out.mask.commonattr != query.commonattr || memcmp(out.finder, empty, 32) ||
        fsetxattr(fd, attr, data, 31, 0, 0) != -1 || errno != EINVAL ||
        fsetxattr(fd, attr, data, 32, 0, XATTR_CREATE) ||
        getattrlist(path, &query, &out, sizeof out, 0) || out.mask.commonattr != query.commonattr ||
        memcmp(out.finder, data, 32) || strcmp(out.tail, "vnode-finder-info") ||
        fsetxattr(fd, "user.test", data, 1, 0, XATTR_CREATE) ||
        listxattr(path, NULL, 0, XATTR_NOFOLLOW) != (ssize_t)(strlen(attr) + 1 + sizeof "user.test") ||
        flistxattr(fd, names, 0, 0) != listxattr(path, NULL, 0, 0) ||
        flistxattr(fd, names, sizeof names, 0) != (ssize_t)(strlen(attr) + 1 + sizeof "user.test") ||
        !((!strcmp(names, attr) && !strcmp(names + strlen(attr) + 1, "user.test")) ||
          (!strcmp(names, "user.test") && !strcmp(names + sizeof "user.test", attr))) ||
        listxattr(path, names, 1, 0) != -1 || errno != ERANGE ||
        fsetxattr(fd, attr, empty, 32, 0, XATTR_CREATE) != -1 || errno != EEXIST ||
        fsetxattr(fd, attr, empty, 32, 0, XATTR_REPLACE) ||
        getxattr(path, attr, data, 32, 0, 0) != -1 || errno != ENOATTR) return 0;
    struct { uint32_t size; unsigned char info[32]; } raw;
    query.commonattr = ATTR_CMN_FNDRINFO;
    if (getattrlist(path, &query, &raw, sizeof raw, 0) || raw.size != sizeof raw ||
        memcmp(raw.info, empty, 32)) return 0;
    struct { uint32_t length, kind, links; } types = {0, 0, 0xcafef00d};
    query.commonattr = ATTR_CMN_OBJTYPE;
    query.dirattr = ATTR_DIR_LINKCOUNT;
    if (getattrlist(path, &query, &types, sizeof types, FSOPT_NOFOLLOW) ||
        types.length != 8 || types.kind != 1 || types.links != 0xcafef00d ||
        getattrlist("/private/var/tmp", &query, &types, sizeof types, FSOPT_NOFOLLOW) ||
        types.length != 12 || types.kind != 2 || types.links != 1) return 0;
    query.dirattr = 0;
    query.commonattr = ATTR_CMN_DATA_PROTECT_FLAGS;
    raw.size = 0xdeadbeef;
    if (getattrlist(path, &query, &raw, sizeof raw, FSOPT_NOFOLLOW) != -1 ||
        errno != EINVAL || raw.size != 0xdeadbeef) return 0;
    query.commonattr |= ATTR_CMN_RETURNED_ATTRS;
    if (getattrlist(path, &query, &out, sizeof out, FSOPT_PACK_INVAL_ATTRS) ||
        out.mask.commonattr != ATTR_CMN_RETURNED_ATTRS || out.size != 28 ||
        out.name.attr_dataoffset != 0) return 0;
    puts("unavailable file protection class: required error and optional zero slot verified");
    return !close(fd) && !unlink(path);
}

// Both are what an App asks to decide whether a download fits and can be stored.
static int space_and_access(void) {
    struct attrlist query = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_RETURNED_ATTRS,
        .volattr = ATTR_VOL_INFO | ATTR_VOL_SIZE | ATTR_VOL_SPACEFREE | ATTR_VOL_SPACEAVAIL | ATTR_VOL_SPACEUSED};
    struct __attribute__((packed, aligned(4))) {
        uint32_t length;
        attribute_set_t actual;
        int64_t size, free, available, used;
    } volume = {0};
    if (getattrlist("/private/var/mobile", &query, &volume, sizeof volume, 0) || volume.length != sizeof volume ||
        volume.actual.volattr != (query.volattr & ~ATTR_VOL_INFO) || volume.size <= 0 || volume.free <= 0 ||
        volume.available > volume.free || volume.free > volume.size || volume.used != volume.size - volume.free) return 0;
    query.volattr = 0;
    query.commonattr |= ATTR_CMN_ACCESSMASK | ATTR_CMN_USERACCESS;
    struct { uint32_t length; attribute_set_t actual; uint32_t mode, access; } out;
    const char *paths[] = {"/private/var/mobile", "/private/var", "/private/var/tmp", "/"};
    for (int i = 0; i < 4; ++i) {
        if (getattrlist(paths[i], &query, &out, sizeof out, 0) || out.length != sizeof out ||
            out.actual.commonattr != query.commonattr) return 0;
        if (access(paths[i], 0700)) return 0;
        for (int wanted = 1; wanted <= 4; wanted <<= 1) {
            if (!access(paths[i], wanted) != !!(out.access & wanted)) return 0;
            if (!access(paths[i], wanted | 0700) != !!(out.access & wanted)) return 0;
            if (!faccessat(AT_FDCWD, paths[i], wanted | 0700, 0) != !!(out.access & wanted)) return 0;
        }
    }
    return 1;
}

static int bulk_entries(void) {
    char path[] = "/private/var/tmp/vnode-bulk.XXXXXX";
    if (!mkdtemp(path)) return 0;
    int dir = open(path, O_RDONLY | O_DIRECTORY);
    if (dir < 0) return 0;
    const char *items[] = {"first", "other"};
    for (int i = 0; i < 2; ++i) {
        int fd = openat(dir, items[i], O_WRONLY | O_CREAT | O_EXCL, 0600);
        if (fd < 0 || close(fd)) return 0;
    }
    // vfs_attrlist.c getattrlistbulk: the minimum list is NAME and
    // RETURNED_ATTRS. A short buffer must leave the next record unread.
    struct attrlist query = {.bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_NAME};
    struct {
        uint32_t length;
        attribute_set_t actual;
        attrreference_t name;
        uint32_t type;
        char tail[8];
    } out;
    if (getattrlistbulk(dir, &query, &out, sizeof out, 0) != -1 || errno != EINVAL) return 0;
    query.commonattr |= ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_OBJTYPE;
    if (getattrlistbulk(dir, &query, &out, 4, 0) != -1 || errno != ERANGE) return 0;
    unsigned seen = 0;
    for (int i = 0; i < 2; ++i) {
        if (getattrlistbulk(dir, &query, &out, sizeof out, 0) != 1 ||
            out.length != sizeof out || out.actual.commonattr != query.commonattr ||
            out.type != 1 || out.name.attr_length != 6 ||
            (char *)&out.name + out.name.attr_dataoffset != out.tail || out.tail[5]) return 0;
        if (!strcmp(out.tail, items[0])) seen |= 1;
        else if (!strcmp(out.tail, items[1])) seen |= 2;
        else return 0;
    }
    if (seen != 3 || getattrlistbulk(dir, &query, &out, sizeof out, 0) != 0) return 0;
    for (int i = 0; i < 2; ++i) if (unlinkat(dir, items[i], 0)) return 0;
    return !close(dir) && !unlinkat(AT_FDCWD, path, AT_REMOVEDIR);
}

static int same_time(struct timespec a, struct timespec b) {
    return a.tv_sec == b.tv_sec && a.tv_nsec == b.tv_nsec;
}

static int fork_sizes(void) {
    char path[] = "/private/var/tmp/vnode-forks.XXXXXX";
    if (!mkdtemp(path)) return 0;
    int dir = open(path, O_RDONLY | O_DIRECTORY);
    if (dir < 0) return 0;
    int fd = openat(dir, "data", O_RDWR | O_CREAT | O_EXCL, 0600);
    struct stat st;
    if (fd < 0 || ftruncate(fd, 513) || fstat(fd, &st) ||
        fgetxattr(fd, "com.apple.ResourceFork", NULL, 0, 0, 0) != -1 || errno != ENOATTR) return 0;
    struct attrlist attrs = {.bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME, .fileattr = ATTR_FILE_TOTALSIZE |
        ATTR_FILE_ALLOCSIZE | ATTR_FILE_DATALENGTH | ATTR_FILE_DATAALLOCSIZE |
        ATTR_FILE_RSRCLENGTH | ATTR_FILE_RSRCALLOCSIZE};
    struct __attribute__((packed, aligned(4))) {
        uint32_t length;
        attribute_set_t actual;
        attrreference_t name;
        off_t total, allocated, data, data_allocated, resource, resource_allocated;
        char tail[8];
    } out;
    for (int bulk = 0; bulk <= 1; ++bulk) {
        memset(&out, 0xa5, sizeof out);
        int n = bulk ? getattrlistbulk(dir, &attrs, &out, sizeof out, 0) :
                       fgetattrlist(fd, &attrs, &out, sizeof out, 0);
        if (n != bulk || out.length != sizeof out || out.actual.commonattr != attrs.commonattr ||
            out.actual.fileattr != attrs.fileattr || out.name.attr_length != 5 ||
            (char *)&out.name + out.name.attr_dataoffset != out.tail || strcmp(out.tail, "data") ||
            out.total != 513 || out.data != 513 || out.allocated != st.st_blocks * 512 ||
            out.data_allocated != out.allocated || out.resource || out.resource_allocated) return 0;
    }
    return !getattrlistbulk(dir, &attrs, &out, sizeof out, 0) && !close(fd) &&
           !unlinkat(dir, "data", 0) && !close(dir) && !rmdir(path);
}

static int has_birth_time(const char *path, struct timespec expected) {
    // attr_pack_common packs a user64_timespec immediately after the
    // length, or after the length and all five returned attribute bitmaps.
    struct attrlist query = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME};
    struct __attribute__((packed, aligned(4))) {
        uint32_t length;
        struct timespec time;
    } fixed;
    struct {
        uint32_t length;
        attribute_set_t actual;
        struct timespec time;
    } bitmap;
    _Static_assert(sizeof fixed == 20 && sizeof bitmap == 40, "LP64 creation time records");
    struct stat st;
    if (stat(path, &st) || !same_time(st.st_birthtimespec, expected) ||
        getattrlist(path, &query, &fixed, sizeof fixed, 0) ||
        fixed.length != sizeof fixed || !same_time(fixed.time, expected)) return 0;
    query.commonattr |= ATTR_CMN_RETURNED_ATTRS;
    const attribute_set_t mask = {.commonattr = query.commonattr};
    return !getattrlist(path, &query, &bitmap, sizeof bitmap, 0) && bitmap.length == sizeof bitmap &&
           !memcmp(&bitmap.actual, &mask, sizeof mask) && same_time(bitmap.time, expected);
}

static int verify_birth_times(const char *phase) {
    const int writing = !strcmp(phase, "birth-write");
    if (!writing && strcmp(phase, "birth-read")) return 20;
    const struct timespec dates[] = {{5000000001LL, 123456789}, {0, 0}, {-1234567890, 987654321}};
    struct attrlist attrs = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_CRTIME};
    for (unsigned i = 0; i < sizeof dates / sizeof dates[0]; ++i) {
        char path[96];
        snprintf(path, sizeof path, "/private/var/tmp/vnode-birth-%u", i);
        if (writing) {
            // The owner may set explicit times on an owned read-only file.
            int fd = open(path, O_RDONLY | O_CREAT | O_EXCL, 0400);
            struct stat before, after;
            struct timespec date = dates[i];
            if (fd < 0 || fstat(fd, &before) || !has_birth_time(path, before.st_birthtimespec) ||
                setattrlist(path, &attrs, &date, sizeof date - 1, 0) != -1 || errno != EINVAL ||
                !has_birth_time(path, before.st_birthtimespec)) return 21;
            if (setattrlist(path, &attrs, &date, sizeof date, 0) || fstat(fd, &after) ||
                !same_time(after.st_birthtimespec, date) || !same_time(after.st_atimespec, before.st_atimespec) ||
                !same_time(after.st_mtimespec, before.st_mtimespec) || close(fd)) return 22;
        }
        if (!has_birth_time(path, dates[i]) || (!writing && unlink(path))) return 23;
    }
    if (writing) {
        // setattrlist does namei first; setattrlist_internal unpacks the
        // time before vnode_authattr and vnode_authorize see the vnode.
        char executable[PATH_MAX];
        uint32_t size = sizeof executable;
        struct timespec date = dates[0];
        if (_NSGetExecutablePath(executable, &size) ||
            setattrlist("/private/var", &attrs, &date, sizeof date - 1, 0) != -1 || errno != EINVAL ||
            setattrlist("/private/var", &attrs, &date, sizeof date, 0) != -1 || errno != EACCES ||
            setattrlist(executable, &attrs, &date, sizeof date - 1, 0) != -1 || errno != EINVAL ||
            setattrlist(executable, &attrs, &date, sizeof date, 0) != -1 || errno != EROFS) return 24;
        attrs.bitmapcount = 0;
        if (setattrlist("/private/var/tmp/missing-vnode-birth", &attrs, &date, sizeof date - 1, 0) != -1 ||
            errno != ENOENT || setattrlist("/private/var", &attrs, &date, sizeof date, 0) != -1 ||
            errno != EINVAL) return 25;
        puts("three creation times verified with unchanged access and modification times; size and permission order verified");
    } else {
        puts("reopened creation times verified in stat and 20/40-byte attribute records");
    }
    return 0;
}

static struct timespec as_timespec(struct timeval time) {
    return (struct timespec){time.tv_sec, (long)time.tv_usec * 1000};
}

static int has_file_times(const char *path, const struct timeval times[2]) {
    const struct timespec access = as_timespec(times[0]), modified = as_timespec(times[1]);
    struct attrlist attrs = {.bitmapcount = ATTR_BIT_MAP_COUNT, .commonattr = ATTR_CMN_MODTIME | ATTR_CMN_ACCTIME};
    struct __attribute__((packed, aligned(4))) {
        uint32_t length;
        struct timespec modified, access;
    } fixed;
    struct {
        uint32_t length;
        attribute_set_t actual;
        struct timespec modified, access;
    } bitmap;
    struct stat st;
    if (stat(path, &st) || !same_time(st.st_atimespec, access) || !same_time(st.st_mtimespec, modified) ||
        getattrlist(path, &attrs, &fixed, sizeof fixed, 0) || fixed.length != sizeof fixed ||
        !same_time(fixed.modified, modified) || !same_time(fixed.access, access)) return 0;
    attrs.commonattr |= ATTR_CMN_RETURNED_ATTRS;
    const attribute_set_t mask = {.commonattr = attrs.commonattr};
    return !getattrlist(path, &attrs, &bitmap, sizeof bitmap, 0) && bitmap.length == sizeof bitmap &&
           !memcmp(&bitmap.actual, &mask, sizeof mask) &&
           same_time(bitmap.modified, modified) && same_time(bitmap.access, access);
}

static int verify_file_times(const char *phase) {
    const char *path = "/private/var/tmp/vnode-utimes";
    const struct timeval path_times[2] = {{5000000001LL, 654321}, {1, 999999}};
    const struct timeval fd_times[2] = {{0, 0}, {-1234567890, 123456}};
    if (!strcmp(phase, "times-read")) {
        if (!has_file_times(path, fd_times) || unlink(path)) return 30;
        puts("reopened distinct timeval timestamps agree with stat and both attribute layouts");
        return 0;
    }
    if (strcmp(phase, "times-write")) return 31;
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    struct stat initial, st;
    if (fd < 0 || fstat(fd, &initial) || utimes(path, path_times) || !has_file_times(path, path_times) ||
        close(fd)) return 32;
    fd = open(path, O_RDWR);
    if (fd < 0 || write(fd, "", 0) || pwrite(fd, "", 0, 0) || !has_file_times(path, path_times)) return 33;
    // XNU getutimes uses a single microtime for both values on a NULL request.
    for (int by_fd = 0; by_fd <= 1; ++by_fd) {
        struct timeval before, after;
        if (gettimeofday(&before, NULL) || (by_fd ? futimes(fd, NULL) : utimes(path, NULL)) ||
            fstat(fd, &st) || gettimeofday(&after, NULL) || !same_time(st.st_atimespec, st.st_mtimespec) ||
            st.st_atimespec.tv_nsec % 1000) return 34;
        struct timeval seen = {st.st_atimespec.tv_sec, (suseconds_t)(st.st_atimespec.tv_nsec / 1000)};
        if (timercmp(&seen, &before, <) || timercmp(&seen, &after, >)) return 35;
    }
    // vfs_syscalls.c::utimes resolves the vnode before copying the values;
    // futimes does the copy before looking up the descriptor.
    const struct timeval *bad = (const struct timeval *)(uintptr_t)1;
    if (utimes("/private/var/tmp/missing-utimes", bad) != -1 || errno != ENOENT ||
        utimes(path, bad) != -1 || errno != EFAULT || futimes(-1, bad) != -1 || errno != EFAULT ||
        futimes(-1, fd_times) != -1 || errno != EBADF ||
        utimes("/private/var", fd_times) != -1 || errno != EPERM ||
        utimes("/private/var", NULL) != -1 || errno != EACCES) return 36;
    struct iovec parts[] = {{(void *)"a", 1}, {(void *)"bc", 2}};
    for (int operation = 0; operation < 3; ++operation) {
        if (futimes(fd, fd_times)) return 37;
        if ((operation == 0 && writev(fd, parts, 2) != 3) ||
            (operation == 1 && pwrite(fd, "x", 1, 0) != 1) ||
            (operation == 2 && ftruncate(fd, 1))) return 38;
        if (fstat(fd, &st) || same_time(st.st_mtimespec, as_timespec(fd_times[1])) ||
            !same_time(st.st_atimespec, as_timespec(fd_times[0])) ||
            !same_time(st.st_birthtimespec, initial.st_birthtimespec)) return 39;
    }
    if (futimes(fd, fd_times) || close(fd) || !has_file_times(path, fd_times)) return 40;
    puts("path and descriptor times, NULL microtime, error order and content changes verified");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strncmp(argv[1], "times-", 6)) return verify_file_times(argv[1]);
    if (argc == 2) return verify_birth_times(argv[1]);
    char path[1024];
    uint32_t capacity = sizeof(path);
    if (_NSGetExecutablePath(path, &capacity)) return 1;
    struct stat st;
    if (stat(path, &st)) return 2;
    struct attrlist query = {.bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_OBJTYPE |
            ATTR_CMN_MODTIME | ATTR_CMN_OWNERID | ATTR_CMN_ACCESSMASK | ATTR_CMN_ADDEDTIME,
        .dirattr = ATTR_DIR_MOUNTSTATUS, .fileattr = ATTR_FILE_DATALENGTH};
    struct __attribute__((packed, aligned(4))) result {
        uint32_t length;
        attribute_set_t actual;
        attrreference_t name;
        uint32_t type;
        struct timespec mtime;
        uint32_t uid, mode;
        int64_t data_length;
        unsigned char tail[192];
    } out = {0};
    if (getattrlist(path, &query, &out, sizeof(out), FSOPT_REPORT_FULLSIZE) ||
        out.actual.commonattr != (query.commonattr & ~ATTR_CMN_ADDEDTIME) ||
        out.actual.fileattr != query.fileattr || out.actual.dirattr || out.actual.forkattr ||
        out.type != 1 || out.mtime.tv_sec != st.st_mtimespec.tv_sec ||
        out.mtime.tv_nsec != st.st_mtimespec.tv_nsec || out.uid != st.st_uid ||
        out.mode != st.st_mode || out.data_length != st.st_size) return 3;
    const char *name = strrchr(path, '/') + 1;
    size_t offset = __builtin_offsetof(struct result, name) + out.name.attr_dataoffset;
    if (offset != __builtin_offsetof(struct result, tail) + sizeof(struct timespec) ||
        out.name.attr_length != strlen(name) + 1 || offset + out.name.attr_length > out.length ||
        out.length > sizeof(out) || strcmp((char *)&out + offset, name)) return 4;
    uint32_t short_result[2] = {0, 0xcafef00d};
    if (getattrlist(path, &query, short_result, 4, FSOPT_REPORT_FULLSIZE) ||
        short_result[0] != out.length || short_result[1] != 0xcafef00d ||
        getattrlist(path, &query, short_result, 4, 0) || short_result[0] != 4) return 5;
    puts("vnode metadata matches stat, variable offset and both short lengths verified");
    if (!legacy_identity(path, 1, 1)) return 6;
    struct stat link;
    if (lstat("/var", &link)) return errno == ENOENT ? 0 : 7; // optional device system volume
    if (!S_ISLNK(link.st_mode) || !legacy_identity("/var", 1, 5) ||
        !legacy_identity("/var", 0, 2) || !legacy_identity("/private/var", 0, 2)) return 8;
    char canonical[PATH_MAX];
    if (!realpath("/var/tmp", canonical) || strcmp(canonical, "/private/var/tmp")) return 9;
    puts("legacy vnode identity verified for file, symlink and mount; realpath /var/tmp -> /private/var/tmp");
    if (!finder_info()) return 10;
    puts("FinderInfo xattr, compact and fixed getattrlist records, path and fd name lists verified");
    if (!space_and_access()) return 10;
    puts("volume space and user access verified");
    if (!bulk_entries()) return 11;
    puts("bulk directory records, short buffer, resume and EOF verified");
    if (!fork_sizes()) return 17;
    puts("data and resource fork sizes and allocations match stat in descriptor and bulk records");
    if (!link_descriptor()) return 12;
    puts("open link identity, intermediate link traversal and invalid descriptor verified");
    struct iovec parts[] = {{(void *)"gathered", 8}, {NULL, 0}, {(void *)" output\n", 8}};
    if (writev(STDOUT_FILENO, parts, 3) != 16 ||
        writev(STDOUT_FILENO, parts, 0) != -1 || errno != EINVAL) return 13;
    int pair[2];
    char copied[16];
    if (pipe(pair) || writev(pair[0], parts, 3) != -1 || errno != EBADF ||
        writev(pair[1], parts, 3) != sizeof copied || read(pair[0], copied, sizeof copied) != sizeof copied ||
        memcmp(copied, "gathered output\n", sizeof copied) || close(pair[0]) || close(pair[1])) return 14;
    char tempfile[] = "/private/var/tmp/vnode-writev.XXXXXX";
    int file = mkstemp(tempfile);
    if (file < 0 || unlink(tempfile) || writev(file, parts, 3) != sizeof copied ||
        lseek(file, 0, SEEK_CUR) != sizeof copied || pread(file, copied, sizeof copied, 0) != sizeof copied ||
        memcmp(copied, "gathered output\n", sizeof copied) || close(file)) return 15;
    parts[0] = (struct iovec){NULL, 4};
    if (writev(STDOUT_FILENO, parts, 1) != -1 || errno != EFAULT ||
        writev(-1, parts, 1) != -1 || errno != EBADF) return 16;
    puts("console, pipe and unlinked file writev verified");
    return 0;
}
