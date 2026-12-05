// xnu-10002.81.5 bsd/sys/attr.h and bsd/vfs/vfs_attrlist.c::getvolattrlist.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <unistd.h>

int main(int argc, char** argv) {
    struct attrlist query = {.bitmapcount = ATTR_BIT_MAP_COUNT,
        .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_CRTIME,
        .volattr = ATTR_VOL_INFO | ATTR_VOL_NAME | ATTR_VOL_CAPABILITIES | ATTR_VOL_UUID | ATTR_VOL_ATTRIBUTES};
    struct __attribute__((packed, aligned(4))) {
        uint32_t size;
        attribute_set_t mask;
        struct timespec created;
        attrreference_t label;
        vol_capabilities_attr_t caps;
        unsigned char uuid[16];
        vol_attributes_attr_t attrs;
        unsigned char tail[4];
    } full;
    memset(&full, 0xab, sizeof full);
    if (getattrlist("/", &query, &full, sizeof full, FSOPT_PACK_INVAL_ATTRS) ||
        full.size != sizeof full || full.mask.commonattr != ATTR_CMN_RETURNED_ATTRS ||
        full.mask.volattr != (ATTR_VOL_CAPABILITIES | ATTR_VOL_ATTRIBUTES) ||
        full.mask.fileattr || full.mask.dirattr || full.mask.forkattr ||
        full.created.tv_sec || full.created.tv_nsec || full.label.attr_length != 1 ||
        (const char*)&full.label + full.label.attr_dataoffset != (const char*)full.tail ||
        full.tail[0] || memcmp(full.uuid, (unsigned char[16]){0}, 16)) return 1;
    if (full.caps.capabilities[VOL_CAPABILITIES_INTERFACES] != (VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_USERACCESS) ||
        full.caps.valid[VOL_CAPABILITIES_INTERFACES] != (VOL_CAP_INT_ATTRLIST | VOL_CAP_INT_USERACCESS | VOL_CAP_INT_EXTENDED_SECURITY) ||
        full.caps.valid[VOL_CAPABILITIES_FORMAT] != (VOL_CAP_FMT_NO_IMMUTABLE_FILES | VOL_CAP_FMT_NO_PERMISSIONS) ||
        !(full.attrs.validattr.volattr & ATTR_VOL_MOUNTFLAGS) || full.attrs.nativeattr.volattr) return 2;
    struct {
        uint32_t size;
        attribute_set_t mask;
        vol_capabilities_attr_t caps;
        vol_attributes_attr_t attrs;
        unsigned char reserved[40];
    } compact;
    if (getattrlist("/", &query, &compact, sizeof compact, 0) || compact.size != sizeof compact ||
        memcmp(&full.mask, &compact.mask, sizeof compact.mask) ||
        memcmp(&full.caps, &compact.caps, sizeof compact.caps) ||
        memcmp(&full.attrs, &compact.attrs, sizeof compact.attrs)) return 3;
    uint32_t short_read[2] = {0, 0xcafef00d};
    if (getattrlist("/", &query, short_read, 4, FSOPT_PACK_INVAL_ATTRS | FSOPT_REPORT_FULLSIZE) ||
        short_read[0] != sizeof full || short_read[1] != 0xcafef00d ||
        getattrlist("/", &query, short_read, 4, FSOPT_PACK_INVAL_ATTRS) || short_read[0] != 4) return 4;
    if (pathconf("/", _PC_FILESIZEBITS) != 8 * sizeof(off_t) ||
        pathconf("/absent-volume-test-entry", _PC_FILESIZEBITS) != -1 || errno != ENOENT) return 6;
    query.commonattr = 0;
    if (!getattrlist("/", &query, &full, sizeof full, 0) || errno != EINVAL ||
        !getattrlist("/", &query, &full, sizeof full, FSOPT_PACK_INVAL_ATTRS) || errno != EINVAL) return 5;
    query.volattr = ATTR_VOL_INFO | ATTR_VOL_MOUNTFLAGS | ATTR_VOL_CAPABILITIES;
    struct { uint32_t size, flags; vol_capabilities_attr_t caps; } mounted;
    if (argc < 1 || getattrlist(argv[0], &query, &mounted, sizeof mounted, 0) ||
        mounted.size != sizeof mounted || mounted.flags != (MNT_LOCAL | MNT_RDONLY | MNT_ROOTFS) ||
        memcmp(&full.caps, &mounted.caps, sizeof mounted.caps)) return 7;
    printf("bundle mount flags=%x interfaces=%x\n", mounted.flags, mounted.caps.capabilities[1]);
    if (getattrlist("/private/var/mobile", &query, &mounted, sizeof mounted, 0) == 0) {
        if (mounted.flags != MNT_LOCAL) return 8;
        printf("data mount flags=%x\n", mounted.flags);
        struct statfs data, by_fd, mounts[8];
        int fd = open("/private/var/mobile", O_RDONLY);
        if (fd < 0 || statfs("/var", &data) || fstatfs(fd, &by_fd) || close(fd) ||
            strcmp(data.f_mntonname, "/private/var") || strcmp(data.f_fstypename, "ipa-memfs") ||
            data.f_flags != MNT_LOCAL || !data.f_blocks || data.f_bavail > data.f_blocks ||
            memcmp(&by_fd.f_fsid, &data.f_fsid, sizeof(fsid_t))) return 9;
        int count = getfsstat(mounts, sizeof mounts, MNT_NOWAIT);
        int matches = 0;
        for (int i = 0; i < count; ++i)
            if (!memcmp(&mounts[i].f_fsid, &data.f_fsid, sizeof(fsid_t)) &&
                !strcmp(mounts[i].f_mntonname, data.f_mntonname)) ++matches;
        if (matches != 1 || statfs("/var/absent-statfs-test", &data) != -1 || errno != ENOENT ||
            fstatfs(fd, &data) != -1 || errno != EBADF) return 10;
        printf("data mount path, descriptor and enumeration agree\n");
    } else if (errno != ENOENT) return 8;
    int existing = open("/", O_RDONLY);
    struct rlimit limits, actual;
    if (existing < 0 || getrlimit(RLIMIT_NOFILE, &limits)) return 11;
    limits.rlim_cur = limits.rlim_max = existing + 1;
    if (setrlimit(RLIMIT_NOFILE, &limits) || getrlimit(RLIMIT_NOFILE, &actual) ||
        actual.rlim_cur != limits.rlim_cur || actual.rlim_max != limits.rlim_max ||
        dup(existing) != -1 || errno != EMFILE) return 12;
    limits.rlim_cur = 1;
    if (setrlimit(RLIMIT_NOFILE, &limits) || fcntl(existing, F_GETFD) < 0) return 13;
    limits.rlim_max++;
    if (!setrlimit(RLIMIT_NOFILE, &limits) || errno != EPERM) return 14;
    limits.rlim_cur = limits.rlim_max + 1;
    if (!setrlimit(RLIMIT_NOFILE, &limits) || errno != EINVAL || close(existing)) return 15;
    printf("NOFILE soft and hard limits enforced, open fd retained\n");
    printf("volume packed=%u compact=%u interface=%x valid=%x unavailable=time,label,uuid\n",
           (unsigned)sizeof full, compact.size, compact.caps.capabilities[1], compact.caps.valid[1]);
    return 0;
}
