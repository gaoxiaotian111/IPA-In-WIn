// Prints the Objective-C surface of the 21D61 scene/service frameworks from
// inside the guest (real libobjc reading the real images). Used to derive the
// scene host's protocol from the shipped code instead of guessing.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <string.h>

static const char* kImages[] = {
    "/System/Library/PrivateFrameworks/BoardServices.framework/BoardServices",
    "/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices",
    "/System/Library/PrivateFrameworks/UIKitServices.framework/UIKitServices",
    "/System/Library/PrivateFrameworks/FrontBoard.framework/FrontBoard",
    "/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore",
    "/System/Library/Frameworks/QuartzCore.framework/QuartzCore",
};

static void dump_methods(Class cls, char kind) {
    unsigned n = 0;
    Method* list = class_copyMethodList(cls, &n);
    for (unsigned i = 0; i < n; i++)
        printf("    %c%s  %s  imp=%p\n", kind, sel_getName(method_getName(list[i])), method_getTypeEncoding(list[i]),
               (void*)method_getImplementation(list[i]));
    free(list);
}

static void dump_class(const char* name) {
    Class cls = objc_getClass(name);
    if (!cls) { printf("class %s: missing\n", name); return; }
    Class super = class_getSuperclass(cls);
    printf("class %s : %s\n", name, super ? class_getName(super) : "-");
    unsigned pn = 0;
    Protocol* __unsafe_unretained* protos = class_copyProtocolList(cls, &pn);
    for (unsigned i = 0; i < pn; i++) printf("    <%s>\n", protocol_getName(protos[i]));
    free(protos);
    unsigned vn = 0;
    Ivar* ivars = class_copyIvarList(cls, &vn);
    for (unsigned i = 0; i < vn; i++) printf("    ivar %s %s\n", ivar_getName(ivars[i]), ivar_getTypeEncoding(ivars[i]));
    free(ivars);
    dump_methods(object_getClass(cls), '+');
    dump_methods(cls, '-');
}

static void dump_protocol(Protocol* p) {
    printf("protocol %s\n", protocol_getName(p));
    for (int req = 1; req >= 0; req--)
        for (int inst = 1; inst >= 0; inst--) {
            unsigned n = 0;
            struct objc_method_description* d = protocol_copyMethodDescriptionList(p, req, inst, &n);
            for (unsigned i = 0; i < n; i++)
                printf("    %s%c%s  %s\n", req ? "" : "@optional ", inst ? '-' : '+', sel_getName(d[i].name), d[i].types);
            free(d);
        }
}

static int matches(const char* name, int argc, char** argv) {
    for (int i = 1; i < argc; i++)
        if (argv[i][0] == '=' ? !strcmp(name, argv[i] + 1) : !!strstr(name, argv[i])) return 1;
    return 0;
}

int main(int argc, char** argv) {
    @autoreleasepool {
        for (size_t i = 0; i < sizeof kImages / sizeof *kImages; i++)
            if (!dlopen(kImages[i], RTLD_NOW)) printf("dlopen %s: %s\n", kImages[i], dlerror());
        // argv: substrings; a leading '=' requests an exact class name.
        for (size_t i = 0; i < sizeof kImages / sizeof *kImages; i++) {
            unsigned n = 0;
            const char** names = objc_copyClassNamesForImage(kImages[i], &n);
            for (unsigned j = 0; j < n; j++)
                if (matches(names[j], argc, argv)) dump_class(names[j]);
            free(names);
        }
        unsigned pn = 0;
        Protocol* __unsafe_unretained* protos = objc_copyProtocolList(&pn);
        for (unsigned i = 0; i < pn; i++)
            if (matches(protocol_getName(protos[i]), argc, argv)) dump_protocol(protos[i]);
        free(protos);
        fflush(stdout);
    }
    return 0;
}
