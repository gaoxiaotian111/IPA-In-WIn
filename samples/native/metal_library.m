#import <Metal/Metal.h>
#include <stdio.h>

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        NSError *error = nil;
        NSString *path = [NSBundle.mainBundle.bundlePath stringByAppendingPathComponent:@"missing-library.metallib"];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        if ([dev newLibraryWithFile:path error:&error] || !error ||
            [dev newLibraryWithFile:path error:NULL]) return 8;
#pragma clang diagnostic pop
        NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 position [[position]]; };\n"
            "struct F { float4 color [[color(0)]]; };\n"
            "vertex V first() { V v; v.position=float4(0,0,0,1); return v; }\n"
            "fragment F second() { F f; f.color=float4(COMPONENT,0,0,1); return f; }\n";
        MTLCompileOptions *options = [MTLCompileOptions new];
        options.preprocessorMacros = @{@"COMPONENT":@1};
        error = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:source options:options error:&error];
        if (!lib) { printf("compile error %s\n",error.localizedDescription.UTF8String); return 1; }
        if (lib.device != dev || lib.functionNames.count != 2 || ![lib.functionNames containsObject:@"first"] ||
            ![lib.functionNames containsObject:@"second"] || [lib newFunctionWithName:@"missing"]) return 2;
        id<MTLFunction> v = [lib newFunctionWithName:@"first"], f = [lib newFunctionWithName:@"second"];
        if (v.functionType != MTLFunctionTypeVertex || f.functionType != MTLFunctionTypeFragment ||
            f.device != dev || ![f.name isEqualToString:@"second"] ||
            v.patchType != MTLPatchTypeNone || v.patchControlPointCount != -1) return 3;
        source = [source stringByReplacingOccurrencesOfString:@"v.position=float4" withString:@"v.unknown=float4"];
        if ([dev newLibraryWithSource:source options:options error:&error] || ![error.domain isEqualToString:MTLLibraryErrorDomain] ||
            error.code != MTLLibraryErrorCompileFailure || !error.localizedDescription.length) return 4;
        source = @"constant uint scale [[function_constant(7)]];\n"
            "struct F { float4 c [[color(0)]]; };\nfragment F chosen() { F f; f.c=float4(scale,0,0,1); return f; }";
        lib = [dev newLibraryWithSource:source options:nil error:&error];
        MTLFunctionConstantValues *values = [MTLFunctionConstantValues new];
        if (!lib || [lib newFunctionWithName:@"chosen"] ||
            [lib newFunctionWithName:@"chosen" constantValues:values error:&error] ||
            error.code != MTLLibraryErrorCompileFailure) return 5;
        uint32_t number = 5;
        [values setConstantValue:&number type:MTLDataTypeUInt withName:@"scale"];
        if (![lib newFunctionWithName:@"chosen" constantValues:values error:&error]) return 6;
        [values reset];
        [values setConstantValue:&number type:MTLDataTypeUInt atIndex:7];
        if (![lib newFunctionWithName:@"chosen" constantValues:values error:&error]) return 7;
        puts("Metal source library two DXIL stages, macros, name lookup, missing function and compiler NSError verified");
        return 0;
    }
}
