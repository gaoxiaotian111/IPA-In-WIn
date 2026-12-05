#include <CoreFoundation/CoreFoundation.h>
#include <stdio.h>

extern CFTypeRef MGCopyAnswer(CFStringRef question);

// An independent entry point through the original MobileGestalt library.
// Pass the observed key on the command line; no
// application identifiers, expected answers or replacement values are used.
int main(int argc, char **argv) {
    if (argc != 2) return 64;
    CFStringRef question = CFStringCreateWithCString(NULL, argv[1], kCFStringEncodingUTF8);
    if (!question) return 65;
    printf("MobileGestalt query: %s\n", argv[1]);
    fflush(stdout);
    CFTypeRef result = MGCopyAnswer(question);
    CFRelease(question);
    if (!result) {
        puts("MobileGestalt returned no answer");
        return 2;
    }
    CFShow(result);
    CFRelease(result);
    puts("MobileGestalt service reply received");
    return 0;
}
