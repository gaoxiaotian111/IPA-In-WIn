// Embedded framework (@rpath/ProbeNative.framework/ProbeNative): exports,
// cross-image calls, a data pointer that needs a rebase, and an initializer
// that must run before the main executable's initializers.
#include <unistd.h>

#include "probe_framework.h"

static int ready;
// Rebased pointer in __DATA; volatile so the read really happens at run time.
static const char* volatile greeting = "framework";

__attribute__((constructor)) static void framework_initializer(void) {
    ready = (greeting[0] == 'f' && getpid() > 0) ? 1 : -1;
}

int ProbeFrameworkReady(void) { return ready; }
long ProbeFrameworkAdd(long a, long b) { return a + b; }
double ProbeFrameworkScale(double a, double b) { return a * b; }
