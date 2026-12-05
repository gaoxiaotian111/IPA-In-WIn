// No plugin loader or opt-in: dyld must run injected constructors before main.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        for (const char **name = (const char *[]){"Timing", "Layout", NULL}; *name; ++name) {
            char symbol[80];
            snprintf(symbol, sizeof symbol, "studio_debug_%s", *name);
            int (*probe)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, symbol);
            if (probe) printf("%s.dylib = %d\n", *name, probe());
        }
        puts("STUDIO_MAIN");
        return 0;
    }
}
