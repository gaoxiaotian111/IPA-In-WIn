// Read our own exec strings, including a mutable argv entry.
#include <sys/sysctl.h>
#include <unistd.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { printf("line %d errno %d\n", __LINE__, errno); return 1; } } while(0)
int main(int argc, char **argv) {
    CHECK(argc == 3 && !strcmp(argv[1], "before") && !strcmp(argv[2], ""));
    int mib[] = {CTL_KERN, KERN_PROCARGS2, getpid()};
    int argmax = 0;
    size_t limit_size = sizeof(argmax);
    CHECK(!sysctlbyname("kern.argmax", &argmax, &limit_size, NULL, 0));
    CHECK(limit_size == sizeof(argmax) && argmax == 256 * 1024);
    size_t needed = 0;
    CHECK(!sysctl(mib, 3, NULL, &needed, NULL, 0) && needed >= sizeof(int) + strlen(argv[0]) + 2);
    strcpy(argv[1], "after!");
    char *buf = malloc(needed);
    size_t n = needed;
    CHECK(buf && !sysctl(mib, 3, buf, &n, NULL, 0) && n == needed);
    int actual_argc; memcpy(&actual_argc, buf, sizeof(actual_argc));
    CHECK(actual_argc == argc);
    char *path = buf + sizeof(int);
    CHECK(!strcmp(path, argv[0]));
    char *arg = path + strlen(path);
    while (arg < buf+n && !*arg) ++arg;
    for (int i=0; i<argc; ++i) {
        CHECK(arg < buf+n && !strcmp(arg, argv[i]));
        arg += strlen(arg)+1;
    }
    int found = 0;
    while (arg < buf+n && *arg) {
        size_t len = strnlen(arg, buf+n-arg);
        CHECK(len < (size_t)(buf+n-arg));
        found |= !strcmp(arg, "PROCARGS_TEST=two words");
        arg += len+1;
    }
    CHECK(found);
    unsigned char tiny[12]; memset(tiny, 0xa5, sizeof(tiny)); n=sizeof(tiny);
    CHECK(!sysctl(mib,3,tiny,&n,NULL,0) && n==sizeof(tiny));
    memcpy(&actual_argc,tiny,4); CHECK(actual_argc==argc);
    for (int i=4; i<12; ++i) CHECK(tiny[i]==0);
    n=sizeof(int); CHECK(sysctl(mib,3,tiny,&n,NULL,0)==-1 && errno==EINVAL);
    mib[2]=2147483647; n=0; CHECK(sysctl(mib,3,NULL,&n,NULL,0)==-1 && errno==EINVAL);
    free(buf);
    puts("own live exec argv, empty argument, environment and short buffer verified");
    return 0;
}
