#import <Foundation/Foundation.h>
#import <objc/runtime.h>

extern uint64_t ipa_bridge(uint64_t, uint64_t, uint64_t, uint64_t);

static NSUUID *deviceIdentifierForVendor(id workspace, SEL cmd) {
    uuid_t bytes;
    ipa_bridge(3, (uintptr_t)bytes, sizeof(bytes), 0);
    return [[NSUUID alloc] initWithUUIDBytes:bytes];
}

void ipa_install_vendor_identifier(void) {
    // 21D61 CoreServices 0x187c05f9c calls the lsd identifier service.
    // UIDevice still calls this method through ObjC dispatch at 0x18aa04bdc.
    Class workspace = objc_lookUpClass("LSApplicationWorkspace");
    if (!workspace) return; // An executable can launch without CoreServices.
    Method method = class_getInstanceMethod(workspace, sel_registerName("deviceIdentifierForVendor"));
    if (!method) {
        ipa_bridge(2, (uintptr_t)"-[LSApplicationWorkspace deviceIdentifierForVendor]", 0, 0);
        __builtin_trap();
    }
    method_setImplementation(method, (IMP)deviceIdentifierForVendor);
}
