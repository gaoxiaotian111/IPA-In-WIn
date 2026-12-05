// Exercise the system's default CI backend and compare with explicitly
// selected software and Metal backends, using the same pixel operation.
#import <CoreImage/CoreImage.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *mode = argc == 2 ? argv[1] : "default";
        printf("creating %s Core Image context\n", mode);
        fflush(stdout);
        CIContext *context;
        if (!strcmp(mode, "default")) {
            context = [CIContext contextWithOptions:nil];
        } else if (!strcmp(mode, "software")) {
            context = [CIContext contextWithOptions:@{kCIContextUseSoftwareRenderer:@YES}];
        } else if (!strcmp(mode, "metal")) {
            id<MTLDevice> device = MTLCreateSystemDefaultDevice();
            if (!device) return 2;
            context = [CIContext contextWithMTLDevice:device options:nil];
        } else return 3;
        if (!context) return 4;
        puts("Core Image context created");
        fflush(stdout);
        const CGRect rect = CGRectMake(0, 0, 8, 8);
        CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        if (!space) return 5;
        // Color and bitmap use the same named space. Midtones exercise the
        // sRGB transfer, and translucent black isolates the alpha channel.
        const uint8_t expected[][4] = {{0,255,0,255}, {9,125,194,255}, {0,0,0,96}};
        for (size_t c = 0; c < sizeof(expected) / sizeof(expected[0]); ++c) {
            const uint8_t *rgba = expected[c];
            CIColor *color = [CIColor colorWithRed:rgba[0]/255.0 green:rgba[1]/255.0
                                              blue:rgba[2]/255.0 alpha:rgba[3]/255.0 colorSpace:space];
            CIImage *image = [[CIImage imageWithColor:color] imageByCroppingToRect:rect];
            uint8_t pixels[8 * 8 * 4];
            memset(pixels, 0x55, sizeof(pixels));
            [context render:image toBitmap:pixels rowBytes:8 * 4 bounds:rect format:kCIFormatRGBA8 colorSpace:space];
            for (size_t i = 0; i < sizeof(pixels); ++i) {
                int delta = (int)pixels[i] - rgba[i % 4];
                if (delta < -1 || delta > 1) {
                    printf("%s case %zu pixel %zu channel %zu expected %u got %u\n",
                           mode, c, i / 4, i % 4, rgba[i % 4], pixels[i]);
                    CGColorSpaceRelease(space);
                    return 6;
                }
            }
        }
        CGColorSpaceRelease(space);
        printf("%s rendered 192 sRGB pixels including midtones and alpha\n", mode);
        return 0;
    }
}
