#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int cryptex_library(void) {
    const char *alias = "/private/preboot/Cryptexes/OS/usr/lib/libstdc++.6.dylib";
    const char *file = "/private/preboot/Cryptexes/OS/usr/lib/libstdc++.6.0.9.dylib";
    const char expected[] = "libstdc++.6.0.9.dylib";
    char target[128];
    struct stat link, resolved, regular;
    if (lstat(alias, &link) || !S_ISLNK(link.st_mode)) return 11;
    if (readlink(alias, target, sizeof target) != sizeof expected - 1 ||
        memcmp(target, expected, sizeof expected - 1)) return 12;
    if (lstat(file, &regular) || !S_ISREG(regular.st_mode) || regular.st_size <= 0) return 13;
    if (stat(alias, &resolved) || !S_ISREG(resolved.st_mode) ||
        resolved.st_dev != regular.st_dev || resolved.st_ino != regular.st_ino ||
        resolved.st_size != regular.st_size) return 14;
    int fd = open(alias, O_RDONLY | O_NOFOLLOW);
    if (fd != -1) { close(fd); return 15; }
    if (errno != ELOOP) return 16;
    void *handle = dlopen("/usr/lib/libstdc++.6.dylib", RTLD_NOW | RTLD_LOCAL);
    if (!handle) { puts(dlerror()); return 17; }
    if (dlclose(handle)) return 18;
    puts("Cryptex relative symlink, resolved inode, O_NOFOLLOW and system library dlopen verified");
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "cryptex-library")) return cryptex_library();
        const char *path = "/System/Library/PrivateFrameworks/WebCore.framework/WebCore";
        if (!dlopen(path, RTLD_LAZY | RTLD_LOCAL)) { puts(dlerror()); return 1; }
        CFBundleRef bundle = CFBundleGetBundleWithIdentifier(CFSTR("com.apple.WebCore"));
        if (!bundle) return 2;
        NSString *key = @"Copy (ActionSheet)";
        for (NSString *region in @[@"en", @"fr"]) {
            NSURL *url = CFBridgingRelease(CFBundleCopyResourceURLForLocalization(bundle,
                CFSTR("Localizable"), CFSTR("strings"), NULL, (__bridge CFStringRef)region));
            if (!url) return 3;
            NSDictionary *table = [NSDictionary dictionaryWithContentsOfURL:url];
            NSString *expected = [region isEqualToString:@"fr"] ? @"Copier" : @"Copy";
            if (![table[key] isEqualToString:expected]) return 4;
        }
        NSString *value = CFBridgingRelease(CFBundleCopyLocalizedString(bundle,
            (__bridge CFStringRef)key, CFSTR("_missing_"), NULL));
        if (!value.length || [value isEqualToString:@"_missing_"] || [value isEqualToString:key]) return 5;
        puts("loaded cache framework resolved by identifier, English and French resources verified");
        return 0;
    }
}
