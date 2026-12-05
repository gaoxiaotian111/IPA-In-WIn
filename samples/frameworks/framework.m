#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>
extern long long ProbeLeafCompute(long long input);
static long long seed;
static long long loadCount;
static dispatch_once_t onceToken;

__attribute__((constructor))
static void initializeFramework(void) { seed = ProbeLeafCompute(1); }

@interface ProbeFramework : NSObject
+ (long long)compute:(long long)input;
@end
@implementation ProbeFramework
+ (void)load {
    dispatch_once(&onceToken, ^{ loadCount += 1; });
    dispatch_once(&onceToken, ^{ loadCount += 1; });
}
+ (long long)compute:(long long)input { return loadCount == 1 ? ProbeLeafCompute(input) + seed : -1000; }
@end
