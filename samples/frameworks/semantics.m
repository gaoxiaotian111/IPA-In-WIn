#import <Foundation/Foundation.h>
#include <stdarg.h>
#include <stdint.h>

// Keep these as device ARM64 calls: their ABI, not a Python formatting helper,
// is what the loader regression verifies.
static unsigned int descriptionCalls;
@interface ProbeDescription : NSObject
@end
@implementation ProbeDescription
- (NSString *)description {
    descriptionCalls += 1;
    return [NSString stringWithFormat:@"guest-%@", @"描述"];
}
@end

static NSString *formatArguments(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSString *result = [[NSString alloc] initWithFormat:format arguments:arguments];
    va_end(arguments);
    return result;
}

static void logArguments(NSString *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    NSLogv(format, arguments);
    va_end(arguments);
}

NSString *ProbeFormatCase(unsigned int index) {
    switch (index) {
    case 0:
        return [NSString stringWithFormat:@"%hhd|%hhu|%hd|%hu|%d|%u|%ld|%lld|%zu",
            (signed char)255, (unsigned char)0x1234, (short)65535, (unsigned short)0x12345, -2147483647, 0xfedcba98u,
            -4294967297L, -9223372036854775807LL, (size_t)0x123456789ULL];
    case 1:
        return [NSString stringWithFormat:@"[%+09.2f][%#.0f][%-8.3g][%*.2f][%.*f]",
            12.5, 2.0, 1.25, 7, 3.5, 3, 1.125];
    case 2: {
        const unichar text[] = {0x4e2d, 0x6587, 0};
        return formatArguments(@"i=%d/u=%llu/f=%0*.3f/s=%.3s/%@/%C/%S/%%",
            -7, 18446744073709551615ULL, 8, 1.25, "abcdef", @"桥接", (unichar)0x6c49, text);
    }
    case 3:
        return [[NSString alloc] initWithFormat:@"init:%@:%04d", @"中文", 23];
    case 4:
        return formatArguments(@"[%.0d][%#.0o][%#08x][%#X][%+d][% d][%-5u]",
            0, 0u, 0x2au, 0xbeefu, 3, 3, 4u);
    case 5:
        return formatArguments(@"before:%@/%d:after", [ProbeDescription new], 41);
    case 6:
        return [NSString stringWithFormat:@"[%s][%@][%p]", (char *)NULL, (id)nil, (void *)0x1234];
    case 7:
        return formatArguments(@"[%*.*f][%.3s][%C]", -9, -1, 1.25, "abcdef", (unichar)'Z');
    case 8:
        return formatArguments(@"%2$d", 1, 2);
    case 9:
        return formatArguments(@"%a", 1.25);
    case 10: {
        const unichar emoji[] = {0xd83d, 0xde00, 0};
        return formatArguments(@"[%5s][%-5s][%5S][%-5S]", "汉", "汉", emoji, emoji);
    }
    case 11:
        return formatArguments(@"[%20.1@][%5C][%20s][%20S]", @"完整", (unichar)0x6c49, (char *)NULL, (unichar *)NULL);
    case 12:
        return formatArguments(@"%ls", L"wide");
    case 13:
        return formatArguments(@"%lc", 0x1f600);
    default:
        return nil;
    }
}

unsigned int ProbeDescriptionCount(void) { return descriptionCalls; }

NSString *ProbeFormatBounded(const char *input, unsigned int precision) {
    return formatArguments(@"[%.*s]", precision, input);
}

NSInteger ProbeCompareCase(unsigned int index) {
    switch (index) {
    case 0: return [@"16.5" compare:@"9.9" options:NSNumericSearch];
    case 1: return [@"file2" compare:@"file10" options:NSNumericSearch];
    case 2: return [@"AbC" compare:@"abc" options:NSCaseInsensitiveSearch];
    case 3: return [@"abc" compare:@"abd" options:NSLiteralSearch];
    default: return 99;
    }
}

void ProbeFormatLog(void) {
    logArguments(@"va-log:%@:%lld:%.2f", @"日志", -4294967297LL, 1.25);
    NSLog(@"direct-log:%u:%%", 42u);
}
