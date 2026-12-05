// Initializer output and stored state prove dyld ran this before the app's main.
#include <stdio.h>
#include <mach-o/dyld.h>
static int initialized;
__attribute__((constructor)) static void initialize(void) {
    initialized = PROBE_VALUE;
    char executable[1024];
    unsigned int length = sizeof executable;
    if (_NSGetExecutablePath(executable, &length)) executable[0] = 0;
    printf("STUDIO_INSERT %d %s\n", initialized, executable);
}
int PROBE_NAME(void) { return initialized; }
