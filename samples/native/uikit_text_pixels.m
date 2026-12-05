#import <UIKit/UIKit.h>
#import <QuartzCore/QuartzCore.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        enum { width = 120, height = 48 };
        UIView *view = [[UIView alloc] initWithFrame:CGRectMake(0, 0, width, height)];
        view.backgroundColor = UIColor.redColor;
        UILabel *label = [[UILabel alloc] initWithFrame:view.bounds];
        label.text = @"弓箭手";
        label.textColor = UIColor.whiteColor;
        [view addSubview:label];
        [view layoutIfNeeded];
        unsigned char pixels[height][width][4] = {0};
        CGColorSpaceRef rgb = CGColorSpaceCreateDeviceRGB();
        CGContextRef context = CGBitmapContextCreate(pixels, width, height, 8, width * 4, rgb,
                                   kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
        CGColorSpaceRelease(rgb);
        if (!context) return 1;
        for (int pass = 0; pass < 2; ++pass) {
            label.hidden = pass == 0;
            [view.layer renderInContext:context];
            unsigned red = 0, white = 0;
            for (unsigned y = 0; y < height; ++y) for (unsigned x = 0; x < width; ++x) {
                const unsigned char *p = pixels[y][x];
                red += p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255;
                white += p[0] > 220 && p[1] > 220 && p[2] > 220 && p[3] == 255;
            }
            printf("label %s red %u white %u\n", pass ? "visible" : "hidden", red, white);
            if (pass ? (!red || !white) : (red != width * height || white)) return 2;
        }
        CGContextRelease(context);
        return 0;
    }
}
