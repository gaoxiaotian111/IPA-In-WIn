// xnu-10002.81.5 bsd/sys/fcntl.h. Two independent opens and a dup test
// lock ownership through the real libsystem_kernel fcntl entry point.
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

enum { ofd_set = 90, ofd_get = 92 };
static int set_range(int fd, int type, off_t start, off_t length) {
    struct flock fl = {start, length, 0, type, SEEK_SET};
    return fcntl(fd, ofd_set, &fl);
}
static int query(int fd, off_t at, int type, off_t begin, off_t length, int pid) {
    struct flock fl = {at, 1, 0, F_WRLCK, SEEK_SET};
    return fcntl(fd, ofd_get, &fl) == 0 && fl.l_type == type && fl.l_start == begin &&
           fl.l_len == length && fl.l_pid == pid && fl.l_whence == SEEK_SET;
}
static void *wait_for_lock(void *arg) {
    struct flocktimeout request = {{0, 1, 0, F_WRLCK, SEEK_SET}, {2, 0}};
    return (void *)(intptr_t)fcntl(*(int *)arg, 93, &request);
}
static int timed_locks(int holder, int waiter) {
    struct flocktimeout request = {{0, 1, 0, F_WRLCK, SEEK_SET}, {0, 20000000}};
    if (fcntl(holder, 93, &request) || fcntl(waiter, 93, &request) != -1 || errno != ETIMEDOUT) return 1;
    pthread_t worker;
    if (pthread_create(&worker, NULL, wait_for_lock, &waiter)) return 2;
    usleep(20000);
    if (set_range(holder, F_UNLCK, 0, 1)) return 3;
    void *status;
    if (pthread_join(worker, &status) || status || !query(holder, 0, F_WRLCK, 0, 1, -1) ||
        set_range(waiter, F_UNLCK, 0, 1)) return 4;
    puts("OFD timed locks: conflict expired, blocked writer acquired on unlock");
    return 0;
}
// XNU bsd/sys/event_private.h LP64 kevent_qos_s.
struct qos_event {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
};
extern int kevent_qos(int, const struct qos_event*, int, struct qos_event*, int, void*, size_t*, unsigned);
static int vnode_events(void) {
    const char *path = "/var/tmp/event-file", *renamed = "/var/tmp/event-renamed";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600), queue = kqueue();
    if (fd < 0 || queue < 0) return 6;
    struct qos_event ev = {.ident=fd, .filter=EVFILT_VNODE, .flags=0x3a5, .udata=91, .fflags=0x79}, out;
    if (kevent_qos(queue, &ev, 1, &out, 1, NULL, NULL, 1) != 0 || write(fd, "x", 1) != 1 ||
        kevent_qos(queue, NULL, 0, &out, 1, NULL, NULL, 1) != 0) return 7;
    ev.flags = EV_ENABLE | 0x100;
    if (fchmod(fd, 0640) || kevent_qos(queue, NULL, 0, &out, 1, NULL, NULL, 1) != 1 ||
        out.fflags != NOTE_ATTRIB || out.udata != 91 || kevent_qos(queue, &ev, 1, &out, 1, NULL, NULL, 1)) return 12;
    if (fremovexattr(fd, "sample.meta", 0) != -1 || errno != ENOATTR ||
        kevent_qos(queue, NULL, 0, &out, 1, NULL, NULL, 1) != 0 ||
        fsetxattr(fd, "sample.meta", "a", 1, 0, 0) || fremovexattr(fd, "sample.meta", 0) ||
        kevent_qos(queue, NULL, 0, &out, 1, NULL, NULL, 1) != 1 || out.fflags != NOTE_ATTRIB ||
        kevent_qos(queue, &ev, 1, &out, 1, NULL, NULL, 1)) return 13;
    if (ftruncate(fd, 0) || kevent_qos(queue, NULL, 0, &out, 1, NULL, NULL, 1) != 1 ||
        out.fflags != NOTE_ATTRIB || kevent_qos(queue, &ev, 1, &out, 1, NULL, NULL, 1)) return 14;
    if (rename(path, renamed) || unlink(renamed) ||
        kevent_qos(queue, NULL, 0, &out, 1, NULL, NULL, 1) != 1 ||
        out.filter != EVFILT_VNODE || out.fflags != (NOTE_DELETE | NOTE_LINK | NOTE_RENAME) ||
        out.data || out.udata != 91) return 8;
    ev.flags = EV_ENABLE | 0x100;
    if (kevent_qos(queue, &ev, 1, &out, 1, NULL, NULL, 1) != 0) return 9;
    int alias = dup(fd);
    if (alias < 0 || close(fd) || open(path, O_CREAT | O_EXCL | O_RDWR, 0600) != fd ||
        kevent_qos(queue, NULL, 0, &out, 1, NULL, NULL, 1) != 1 ||
        out.flags != (0x380 | EV_ONESHOT) || out.fflags || out.udata != 91 ||
        close(fd) || close(alias) || unlink(path) || close(queue)) return 10;
    puts("vnode: rename and unlink accumulated, clear, fd reuse and vanish verified");
    return 0;
}
int main(void) {
    const char *path = "/var/tmp/ofd-ranges";
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 && errno == ENOENT) { puts("no data volume"); return 0; }
    int other = open(path, O_RDWR), alias = dup(fd);
    if (fd < 0 || other < 0 || alias < 0) return 1;
    if (timed_locks(fd, other)) return 15;
    const char *attr = "sample.user", data[] = {'a', 0, 'z'};
    char value[3] = {};
    if (fgetxattr(other, attr, NULL, 0, 0, 0) != -1 || errno != ENOATTR ||
        setxattr(path, attr, data, sizeof(data), 0, XATTR_CREATE) ||
        fsetxattr(alias, attr, "x", 1, 0, XATTR_CREATE) != -1 || errno != EEXIST ||
        getxattr(path, attr, value, 2, 0, 0) != -1 || errno != ERANGE ||
        getxattr(path, attr, NULL, 0, 0, 0) != 3 || unlink(path) ||
        fgetxattr(other, attr, value, sizeof(value), 0, 0) != 3 || memcmp(data, value, 3) ||
        fsetxattr(other, attr, NULL, 0, 0, XATTR_REPLACE) ||
        fgetxattr(fd, attr, NULL, 0, 0, 0) != 0 || fremovexattr(alias, attr, 0) ||
        fremovexattr(fd, attr, 0) != -1 || errno != ENOATTR) return 11;
    puts("xattrs: binary value, size, create/replace and unlinked vnode verified");
    struct flock fl = {-2, 1, 99, F_WRLCK, SEEK_CUR};
    if (lseek(fd, 10, SEEK_SET) != 10 || fcntl(fd, ofd_get, &fl) ||
        fl.l_type != F_UNLCK || fl.l_start != 8 || fl.l_whence != SEEK_CUR || fl.l_pid != 99) return 2;
    fl = (struct flock){INT64_MAX, 2, 0, F_RDLCK, SEEK_SET};
    if (fcntl(fd, ofd_get, &fl) != -1 || errno != EOVERFLOW) return 3;
    if (set_range(fd, F_WRLCK, 10, -10) || !query(other, 4, F_WRLCK, 0, 10, -1) ||
        !query(alias, 4, F_UNLCK, 4, 1, 0) || set_range(other, F_RDLCK, 4, 1) != -1 ||
        errno != EAGAIN || set_range(alias, F_RDLCK, 2, 3) || !query(other, 3, F_RDLCK, 2, 3, -1) ||
        !query(other, 6, F_WRLCK, 5, 5, -1) || set_range(fd, F_WRLCK, 2, 3) ||
        !query(other, 6, F_WRLCK, 0, 10, -1)) return 4;
    if (set_range(alias, F_UNLCK, 2, 3) || !query(other, 2, F_UNLCK, 2, 1, 0) ||
        close(fd) || !query(other, 5, F_WRLCK, 5, 5, -1) ||
        close(alias) || !query(other, 5, F_UNLCK, 5, 1, 0) || close(other)) return 5;
    puts("OFD ranges: conflict, split, merge, unlink, dup and final close verified");
    return vnode_events();
}
