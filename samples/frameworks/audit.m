#import <Foundation/Foundation.h>
#import <objc/runtime.h>

extern id objc_alloc_init(Class cls);
extern int AuditMissingWeakFunction(void) __attribute__((weak_import));
extern char *strchr(const char *, int) __attribute__((weak_import));
static long long loadOrder, initializeOrder, initCount;
__attribute__((weak)) long long AuditCoalesced = 11;

@interface AuditParent : NSObject @end
@interface AuditMiddle : AuditParent @end
@interface AuditChild : AuditMiddle @end

@implementation AuditMiddle @end

// Deliberately emitted before its superclass: the loader must order +load.
@implementation AuditChild
+ (void)load { loadOrder = loadOrder * 10 + 2; }
+ (void)initialize {
    if (self == [AuditChild class]) initializeOrder = initializeOrder * 10 + 2;
}
- (id)init {
    self = [super init];
    if (self) initCount++;
    return self;
}
@end

@implementation AuditParent
+ (void)load { loadOrder = loadOrder * 10 + 1; }
+ (void)initialize {
    if (self == [AuditParent class]) initializeOrder = initializeOrder * 10 + 1;
}
@end

long long AuditLoadOrder(void) { return loadOrder; }
long long AuditInitializeOrder(void) { return initializeOrder; }
long long AuditInitCount(void) { return initCount; }
id AuditNew(void) { return [AuditChild new]; }
id AuditAllocInit(void) { return objc_alloc_init([AuditChild class]); }
long long AuditMetaSuper(void) {
    return class_getSuperclass(object_getClass([AuditChild class])) == object_getClass([AuditMiddle class]);
}
long long AuditMissingWeak(void) { return AuditMissingWeakFunction != 0; }
long long AuditCoalescedValue(void) { return AuditCoalesced; }
long long AuditKnownWeak(void) {
    const char *text = "abc";
    return strchr && strchr(text, 'b') == text + 1;
}
