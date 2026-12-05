#import <UIKit/UIKit.h>
#import <WebKit/WebKit.h>
#include <stdio.h>
#include <stdlib.h>

#ifdef WEB_RENDER_PROBE
static void logLayers(CALayer *layer, unsigned depth) {
    const CGRect bounds = layer.bounds;
    printf("web layer %u %s %.0fx%.0f hidden=%d opacity=%.2f contents=%s\n", depth,
           NSStringFromClass(layer.class).UTF8String, bounds.size.width, bounds.size.height,
           layer.hidden, layer.opacity, layer.contents ? NSStringFromClass([layer.contents class]).UTF8String : "-");
    for (CALayer *child in layer.sublayers) logLayers(child, depth + 1);
}

static void logSnapshot(UIImage *image, NSError *error) {
    CGImageRef source = image.CGImage;
    if (!source) {
        printf("web snapshot unavailable (%s, %ld)\n",
               error ? error.domain.UTF8String : "no image", (long)error.code);
        fflush(stdout);
        return;
    }
    const size_t width = CGImageGetWidth(source), height = CGImageGetHeight(source);
    CGImageRef pixel = CGImageCreateWithImageInRect(source, CGRectMake(width / 4, height / 2, 1, 1));
    uint8_t rgba[4] = {0};
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGContextRef context = CGBitmapContextCreate(rgba, 1, 1, 8, sizeof(rgba), space,
        kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
    CGColorSpaceRelease(space);
    if (pixel && context) {
        CGContextDrawImage(context, CGRectMake(0, 0, 1, 1), pixel);
        printf("web snapshot %zux%zu button RGBA=%u,%u,%u,%u\n",
               width, height, rgba[0], rgba[1], rgba[2], rgba[3]);
    } else {
        puts("web snapshot pixel unavailable");
    }
    if (context) CGContextRelease(context);
    if (pixel) CGImageRelease(pixel);
    fflush(stdout);
}
#endif

@interface WebViewApp : UIResponder <UIApplicationDelegate, WKNavigationDelegate, WKScriptMessageHandler>
@property(nonatomic, strong) UIWindow *window;
@end

@implementation WebViewApp
- (BOOL)application:(UIApplication *)app didFinishLaunchingWithOptions:(NSDictionary *)options {
    self.window = [[UIWindow alloc] initWithFrame:UIScreen.mainScreen.bounds];
    UIViewController *controller = [UIViewController new];
    self.window.rootViewController = controller;
    [self.window makeKeyAndVisible];
    WKWebViewConfiguration *configuration = [WKWebViewConfiguration new];
    [configuration.userContentController addScriptMessageHandler:self name:@"interaction"];
    WKWebView *web = [[WKWebView alloc] initWithFrame:controller.view.bounds configuration:configuration];
    web.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
    web.navigationDelegate = self;
    [controller.view addSubview:web];
    puts("requesting local web page");
    fflush(stdout);
    [web loadHTMLString:@"<meta name='viewport' content='width=device-width,initial-scale=1'>"
         @"<style>body{margin:0}button{width:100vw;height:100vh;color:white;background:#0040c0}</style>"
         @"<button onclick=\"this.style.background='#008040';this.textContent='Opened';"
         @"window.webkit.messageHandlers.interaction.postMessage(this.textContent)\">Open</button>"
                baseURL:nil];
    return YES;
}
- (void)webView:(WKWebView *)web didFinishNavigation:(WKNavigation *)navigation {
    puts("local web page loaded");
    fflush(stdout);
#ifdef WEB_RENDER_PROBE
    [web evaluateJavaScript:@"(function(){const b=document.querySelector('button');"
                            @"return b.textContent+' '+getComputedStyle(b).backgroundColor;})()"
          completionHandler:^(id value, NSError *error) {
        printf("web DOM: %s\n", error ? error.localizedDescription.UTF8String : [[value description] UTF8String]);
        fflush(stdout);
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 3 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{
            logLayers(web.layer, 0);
            fflush(stdout);
        });
        [web takeSnapshotWithConfiguration:nil completionHandler:^(UIImage *image, NSError *snapshotError) {
            logSnapshot(image, snapshotError);
        }];
    }];
#endif
}
- (void)webView:(WKWebView *)web didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    fprintf(stderr, "local web navigation failed (%s, %ld)\n", error.domain.UTF8String, (long)error.code);
    exit(2);
}
- (void)userContentController:(WKUserContentController *)controller didReceiveScriptMessage:(WKScriptMessage *)message {
    if (!message.frameInfo.isMainFrame || ![message.body isEqual:@"Opened"]) exit(3);
    puts("web button activated");
    fflush(stdout);
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{ exit(0); });
}
@end

int main(int argc, char **argv) {
    @autoreleasepool { return UIApplicationMain(argc, argv, nil, NSStringFromClass(WebViewApp.class)); }
}
