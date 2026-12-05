#include <CoreFoundation/CoreFoundation.h>
#include <dlfcn.h>
#include <stdio.h>
int main(void) {
    void* lib = dlopen("/usr/lib/libMobileGestalt.dylib", RTLD_NOW);
    if (!lib) return 1;
    CFTypeRef (*answer)(CFStringRef) = dlsym(lib, "MGCopyAnswer");
    if (!answer) return 2;
    CFTypeRef value = answer(CFSTR("UniqueDeviceID"));
    if (!value) { puts("UniqueDeviceID unavailable"); return 3; }
    if (CFGetTypeID(value) != CFStringGetTypeID()) return 4;
    char text[128];
    if (!CFStringGetCString(value, text, sizeof text, kCFStringEncodingUTF8)) return 5;
    puts(text); CFRelease(value);
    return 0;
}
