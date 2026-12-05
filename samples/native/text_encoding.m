// Missing xattrs are ENOATTR (xnu-10002.81.5 bsd/vfs/vfs_xattr.c,
// default_getxattr). Foundation probes TextEncoding before decoding a file.
#import <Foundation/Foundation.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

int main(void) {
    @autoreleasepool {
        NSString *path = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"encoding.json"];
        const char *file = path.fileSystemRepresentation;
        int fd = open(file, O_RDONLY);
        if (fd < 0) return 1;
        const char *names[] = {"com.apple.TextEncoding", "sample.absent", "com.apple.ResourceFork", "com.apple.decmpfs"};
        for (unsigned i = 0; i < sizeof names / sizeof names[0]; ++i) {
            char value[24];
            memset(value, 0x5a, sizeof value);
            if (getxattr(file, names[i], NULL, 0, 0, 0) != -1 || errno != ENOATTR ||
                fgetxattr(fd, names[i], value, sizeof value, 0, 0) != -1 || errno != ENOATTR)
                return 2;
            for (unsigned j = 0; j < sizeof value; ++j) if (value[j] != 0x5a) return 3;
        }
        const char *attr = names[0];
        char buffer[32];
        if (fgetxattr(-1, attr, NULL, 0, 0, 0) != -1 || errno != EBADF ||
            fgetxattr(fd, attr, buffer, sizeof buffer, 1, 0) != -1 || errno != EINVAL ||
            fsetxattr(fd, attr, "x", 1, 0, 0) != -1 || errno != EROFS ||
            fremovexattr(fd, attr, 0) != -1 || errno != EROFS || close(fd)) return 4;
        NSString *missing = [path stringByAppendingString:@".missing"];
        if (getxattr(missing.fileSystemRepresentation, attr, NULL, 0, 0, 0) != -1 || errno != ENOENT) return 5;
        NSError *error = nil;
        NSStringEncoding encoding = 0;
        NSString *text = [NSString stringWithContentsOfFile:path usedEncoding:&encoding error:&error];
        if (error || encoding != NSUTF8StringEncoding || ![text isEqualToString:@"{\"message\":\"中文\"}\n"]) {
            printf("decode: encoding=%lu error=%s text=%s\n", (unsigned long)encoding,
                   error.description.UTF8String ?: "none", text.UTF8String ?: "nil");
            return 6;
        }
        puts("read-only absent xattrs: ENOATTR, unchanged buffer, path/fd errors and UTF-8 decoding verified");
        char writable[] = "/private/var/tmp/text-encoding.XXXXXX";
        fd = mkstemp(writable);
        if (fd < 0) return 7;
        const char bytes[] = "stored-encoding";
        if (fsetxattr(fd, attr, bytes, sizeof bytes, 0, XATTR_CREATE) ||
            getxattr(writable, attr, NULL, 0, 0, 0) != sizeof bytes ||
            fgetxattr(fd, attr, buffer, 1, 0, 0) != -1 || errno != ERANGE ||
            fgetxattr(fd, attr, buffer, sizeof buffer, 0, 0) != sizeof bytes || memcmp(bytes, buffer, sizeof bytes) ||
            fremovexattr(fd, attr, 0) || fgetxattr(fd, attr, NULL, 0, 0, 0) != -1 || errno != ENOATTR ||
            close(fd) || unlink(writable)) return 8;
        puts("writable text metadata: stored bytes, size, ERANGE and removal verified");
        return 0;
    }
}
