#import <UIKit/UIKit.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        UIDevice *device = UIDevice.currentDevice;
        NSUUID *first = device.identifierForVendor;
        if (!first || ![first isEqual:device.identifierForVendor]) return 1;
        puts(first.UUIDString.UTF8String);
        return 0;
    }
}
