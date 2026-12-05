#import <CoreFoundation/CoreFoundation.h>
#include <stdint.h>
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include "display_config.h"
extern CFTypeRef MGCopyAnswer(CFStringRef question);
extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);
static IPADisplayConfig device;

void ipa_install_device_class(void) {
    ipa_bridge(1, (uintptr_t)&device, sizeof device, 0);
}

// Apple Metal Feature Set Tables: M2-series is Apple8 and A17 Pro is Apple9.
unsigned ipa_metal_apple_family(void) {
    return ipa_device_is_m2_ipad(&device) ? 1008 : 1009;
}

static CFTypeRef virtualDeviceAnswer(CFStringRef question) {
    // Public MobileGestalt property boundary; values describe the selected
    // virtual device. UIKit continues to compute its own layout and traits.
    if (question && device.product_type[0]) {
        if (CFEqual(question, CFSTR("ProductType")))
            return CFStringCreateWithCString(NULL, device.product_type, kCFStringEncodingASCII);
        if (CFEqual(question, CFSTR("HWModelStr")))
            return CFStringCreateWithCString(NULL, device.hardware_model, kCFStringEncodingASCII);
        if (CFEqual(question, CFSTR("DeviceClass")))
            return CFRetain(device.user_interface_idiom ? CFSTR("iPad") : CFSTR("iPhone"));
        if (CFEqual(question, CFSTR("DeviceName")))
            return CFRetain(device.user_interface_idiom ? CFSTR("iPad") : CFSTR("iPhone"));
        if (CFEqual(question, CFSTR("DeviceClassNumber"))) {
            int number = device.user_interface_idiom ? 3 : 1;
            return CFNumberCreate(NULL, kCFNumberIntType, &number);
        }
    }
    if (question && CFEqual(question, CFSTR("UniqueDeviceID"))) {
        char udid[26];
        ipa_bridge(11, (uintptr_t)udid, sizeof udid, 0);
        return CFStringCreateWithCString(kCFAllocatorDefault, udid, kCFStringEncodingASCII);
    }
    // dyld excludes the interposer image's own binds from replacement, so
    // other properties continue to execute the original MobileGestalt code.
    return MGCopyAnswer(question);
}
__attribute__((used, section("__DATA,__interpose")))
static const struct { const void* replacement; const void* original; } deviceIdentityBinding = {
    (const void*)virtualDeviceAnswer, (const void*)MGCopyAnswer
};
