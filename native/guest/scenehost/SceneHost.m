// IPA Workbench scene host (guest side).
//
// On a device the system app (SpringBoard) is the FrontBoard server: it vends
// the application-support service and the workspace service on
// com.apple.frontboard.systemappservices and creates each App's scene. This
// host takes that role for one App, built entirely from the real 21D61
// BoardServices / FrontBoardServices / UIKitServices / UIKitCore classes, so
// every message the App receives is encoded by Apple's own code.
//
// Service domains come from this bundle's Info.plist (BSServiceDomains), the
// same mechanism SpringBoard.app/Info.plist uses (see native/README.md).
//
// argv[1]: bundle identifier of the App being hosted (names its scene).
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>
#include <stdio.h>
#include <stdlib.h>

// Selectors of the private classes used here (implemented by the real images).
@interface NSObject (SceneHostPrivate)
+ (id)sharedInstance;
+ (id)defaultContext;
+ (id)listenerWithConfigurator:(void (^)(id))configurator;
+ (id)interface;
+ (id)serviceQuality;
+ (NSString*)identifier;
+ (id)specification;
+ (id)transitionContext;
+ (id)identityForIdentifier:(NSString*)identifier;
+ (id)identityForIdentifier:(NSString*)identifier workspaceIdentifier:(NSString*)workspace
    internalWorkspaceIdentifier:(id)internal;
+ (id)endpointForMachName:(NSString*)name service:(NSString*)service instance:(NSString*)instance;
+ (id)interfaceWithIdentifier:(NSString*)identifier;
+ (id)protocolForProtocol:(Protocol*)protocol;
+ (id)userInteractive;
+ (id)sharedServiceWithDomainName:(NSString*)domain serviceName:(NSString*)service;
- (void)setEnabled:(BOOL)enabled;
+ (NSString*)serviceName;
- (id)initWithLink:(id)link;
- (void)activateClients;
- (void)resume;
- (void)setServer:(id)protocol;
- (id)displayConfiguration;
- (void)setDefaultContext:(id)context;
- (void)setMainDisplayContext:(id)context;
- (void)setLaunchDisplayContext:(id)context;
- (void)setDisplayContext:(id)context;
- (void)setDeviceContext:(id)context;
- (void)setPersistedSceneIdentifiers:(id)identifiers;
- (void)setSupportAppSceneRequests:(BOOL)value;
- (void)start;
- (void)setDomain:(NSString*)domain;
- (void)setService:(NSString*)service;
- (void)setDelegate:(id)delegate;
- (void)activate;
- (void)configureConnection:(void (^)(id))configurator;
- (void)setInterface:(id)interface;
- (void)setInterfaceTarget:(id)target;
- (void)setTargetQueue:(dispatch_queue_t)queue;
- (void)setServiceQuality:(id)quality;
- (void)setActivationHandler:(void (^)(id))handler;
- (void)setInterruptionHandler:(void (^)(id))handler;
- (void)setInvalidationHandler:(void (^)(id))handler;
- (id)remoteTarget;
- (id)initWithSpecification:(id)specification;
- (void)updateSettingsWithBlock:(void (^)(id))block;
- (void)setDisplayConfiguration:(id)configuration;
- (void)setFrame:(CGRect)frame;
- (void)setForeground:(BOOL)foreground;
- (void)setLevel:(double)level;
- (void)setInterfaceOrientation:(long)orientation;
- (void)setDeviceOrientation:(long)orientation;
- (void)setPersistenceIdentifier:(NSString*)identifier;
- (CGRect)bounds;
- (void)createSceneWithIdentity:(id)identity parameters:(id)parameters transitionContext:(id)context
                     completion:(void (^)(id, id))completion;
@end

static Class require_class(const char* name) {
    Class cls = objc_getClass(name);
    if (!cls) {
        fprintf(stderr, "[scenehost] missing class %s\n", name);
        exit(70);
    }
    return cls;
}

static void log_line(NSString* text) {
    fprintf(stderr, "[scenehost] %s\n", text.UTF8String);
}

static NSString* g_bundle_id;
static dispatch_queue_t g_queue;

static void report_exception(NSException* exception) {
    fprintf(stderr, "[scenehost] uncaught %s: %s\n%s\n", exception.name.UTF8String, exception.reason.UTF8String,
            [exception.callStackSymbols componentsJoinedByString:@"\n"].UTF8String);
    fflush(stderr);
}

// Host side of one App's workspace connection. Implements the methods the App
// calls on the host (FBSWorkspaceServiceClientInterface, FrontBoardServices).
@interface IPAWorkspaceClient : NSObject
@property(nonatomic, strong) id connection;
@property(nonatomic) BOOL sceneCreated;
@end

@implementation IPAWorkspaceClient
- (void)createDefaultScene {
    if (self.sceneCreated) return;
    self.sceneCreated = YES;
    id display = [[require_class("UISDisplayContext") defaultContext] displayConfiguration];
    if (!display) {
        log_line(@"no display configuration (UISDisplayContext.defaultContext); scene not created");
        exit(71);
    }
    const CGRect bounds = [display bounds];
    const char *requested = getenv("IPA_SCENE_INTERFACE_ORIENTATION");
    long orientation = requested ? strtol(requested, NULL, 10) : 0;
    if (orientation < 1 || orientation > 4) orientation = bounds.size.width > bounds.size.height ? 3 : 1;
    id spec = [require_class("UIApplicationSceneSpecification") specification];
    id parameters = [[require_class("FBSMutableSceneParameters") alloc] initWithSpecification:spec];
    NSString* sceneID = [NSString stringWithFormat:@"sceneID:%@-default", g_bundle_id];
    [parameters updateSettingsWithBlock:^(id settings) {
        [settings setDisplayConfiguration:display];
        [settings setFrame:bounds];
        [settings setForeground:YES];
        [settings setLevel:1.0];
        [settings setInterfaceOrientation:orientation];
        if ([settings respondsToSelector:@selector(setDeviceOrientation:)]) [settings setDeviceOrientation:orientation];
        if ([settings respondsToSelector:@selector(setPersistenceIdentifier:)]) [settings setPersistenceIdentifier:sceneID];
    }];
    // 21D61 FrontBoardServices 0x1a026ee70 (FBSSceneIdentity initializer)
    // requires NSString identifier and workspace identifier plus an internal
    // workspace identifier: a BSServiceConnectionEndpoint whose service is the
    // workspace service. It is the endpoint this App connected to; the
    // workspace name is SpringBoard's default workspace (BSServiceDomains
    // Options.DefaultWorkspace in SpringBoard.app/Info.plist).
    id endpoint = [require_class("BSServiceConnectionEndpoint")
        endpointForMachName:@"com.apple.frontboard.systemappservices"
                    service:[require_class("FBSWorkspaceServiceSpecification") identifier]
                   instance:nil];
    id identity = [require_class("FBSSceneIdentity") identityForIdentifier:sceneID workspaceIdentifier:@"FBSceneManager"
                                               internalWorkspaceIdentifier:endpoint];
    id transition = [require_class("UIApplicationSceneTransitionContext") transitionContext];
    log_line([NSString stringWithFormat:@"creating scene %@ frame={{%g, %g}, {%g, %g}} orientation=%ld", sceneID,
              bounds.origin.x, bounds.origin.y, bounds.size.width, bounds.size.height, orientation]);
    [[self.connection remoteTarget] createSceneWithIdentity:identity parameters:parameters transitionContext:transition
                                                 completion:^(id first, id second) {
        log_line([NSString stringWithFormat:@"scene creation reply: %@ / %@", first, second]);
    }];
}

// --- FBSWorkspaceServiceClientInterface ---
- (void)handshakeWithRemnants:(id)remnants {
    log_line([NSString stringWithFormat:@"workspace handshake, remnants=%@", remnants]);
    [self createDefaultScene];
}
- (void)requestSceneWithOptions:(id)options completion:(void (^)(id, id))completion {
    log_line([NSString stringWithFormat:@"unimplemented: requestSceneWithOptions:%@", options]);
    exit(72);
}
- (void)createSceneWithOptions:(id)options completion:(void (^)(id, id))completion {
    log_line([NSString stringWithFormat:@"unimplemented: createSceneWithOptions:%@", options]);
    exit(72);
}
- (void)sceneID:(id)sceneID didUpdateClientSettingsWithDiff:(id)diff transitionContext:(id)context
     completion:(void (^)(id))completion {
    log_line([NSString stringWithFormat:@"client settings update %@: %@", sceneID, diff]);
    if (completion) completion(nil);
}
- (void)sceneID:(id)sceneID sendMessage:(id)message withResponse:(void (^)(id))response {
    log_line([NSString stringWithFormat:@"unimplemented: scene message %@: %@", sceneID, message]);
    exit(72);
}
- (void)workspaceID:(id)workspaceID sendActions:(id)actions completion:(void (^)(id))completion {
    log_line([NSString stringWithFormat:@"workspace actions %@: %@", workspaceID, actions]);
    if (completion) completion(nil);
}
- (void)sceneID:(id)sceneID didReceiveActions:(id)actions forExtension:(id)extension {
    log_line([NSString stringWithFormat:@"scene actions %@ (%@): %@", sceneID, extension, actions]);
}
@end

// Host side of com.apple.uis.applicationSupportService
// (UISApplicationSupportXPCServerInterface). The shipped
// UISApplicationSupportService registers every client with FrontBoard's
// FBProcessManager, which requires RunningBoard (runningboardd); this object
// answers the same interface with the real UISApplicationInitializationContext.
@interface IPAApplicationSupport : NSObject
@property(nonatomic, strong) id context;
@end

@implementation IPAApplicationSupport
- (void)initializeClientWithParameters:(id)parameters completion:(void (^)(id, id))completion {
    // 21D61 -[UISApplicationSupportService initializeClientWithParameters:completion:]
    // calls completion(context, error) (0x196a70f18..0x196a70f2c).
    log_line([NSString stringWithFormat:@"initialize client, parameters=%@", parameters]);
    completion(self.context, nil);
}
- (void)destroyScenesPersistentIdentifiers:(id)identifiers animationType:(id)type destroySessions:(id)destroy
                                completion:(void (^)(id))completion {
    log_line([NSString stringWithFormat:@"unimplemented: destroy scenes %@", identifiers]);
    exit(72);
}
- (void)requestPasscodeUnlockUIWithCompletion:(void (^)(id))completion {
    log_line(@"unimplemented: requestPasscodeUnlockUI");
    exit(72);
}
@end

// _UIKeyboardArbiterLink, with the methods of the shipped _UIKeyboardArbiterHost
// (21D61 KeyboardArbiter 0x206eaaacc..0x206eab31c). That one creates the scene in
// which SpringBoard shows the keyboard window of an App over other Apps. Here
// the App shows its windows itself, so there is no such scene to attach to. The
// creation still succeeds: a failure is tried again for ever.
@interface IPAKeyboardLink : NSObject
@property(nonatomic, weak) id owner;
@end
@implementation IPAKeyboardLink
- (NSString*)serviceName { return [require_class("_UIRemoteKeyboards") serviceName]; }
- (void)connectWithQueue:(dispatch_queue_t)queue {}
- (void)createSceneWithCompletion:(void (^)(BOOL))completion {
    if (completion) completion(YES);
    [self.owner activateClients];
}
- (BOOL)isAvailable { return NO; } // the arbiter then attaches no layer (0x206e9dfe4)
- (void)attach:(id)layer {}
- (void)detach:(id)layer {}
- (void)updateSceneSettings {}
@end

@interface IPASceneHost : NSObject
@property(nonatomic, strong) NSMutableArray* clients;
@property(nonatomic, strong) id workspaceListener;
@property(nonatomic, strong) id supportListener;
@property(nonatomic, strong) IPAApplicationSupport* support;
@end

@implementation IPASceneHost
- (void)listener:(id)listener didReceiveConnection:(id)connection withContext:(id)context {
    if (listener == self.supportListener) {
        // Same configuration as the shipped service's handler (0x196a852f4):
        // interface "com.apple.uis.applicationSupportService" whose server
        // protocol is UISApplicationSupportXPCServerInterface, userInteractive.
        id interface = [require_class("BSMutableServiceInterface")
            interfaceWithIdentifier:@"com.apple.uis.applicationSupportService"];
        [interface setServer:[require_class("BSObjCProtocol")
                                 protocolForProtocol:objc_getProtocol("UISApplicationSupportXPCServerInterface")]];
        IPAApplicationSupport* support = self.support;
        [connection configureConnection:^(id config) {
            [config setServiceQuality:[require_class("BSServiceQuality") userInteractive]];
            [config setInterface:interface];
            [config setInterfaceTarget:support];
            [config setTargetQueue:g_queue];
            [config setInvalidationHandler:^(id c) { log_line(@"support connection invalidated"); }];
        }];
        [connection activate];
        log_line(@"application support connection activated");
        return;
    }
    log_line([NSString stringWithFormat:@"workspace connection %@", connection]);
    IPAWorkspaceClient* client = [IPAWorkspaceClient new];
    client.connection = connection;
    [self.clients addObject:client];
    Class spec = require_class("FBSWorkspaceServiceSpecification");
    [connection configureConnection:^(id config) {
        [config setServiceQuality:[spec serviceQuality]];
        [config setInterface:[spec interface]];
        [config setInterfaceTarget:client];
        [config setTargetQueue:g_queue];
        [config setActivationHandler:^(id c) { log_line(@"workspace connection activated"); }];
        [config setInterruptionHandler:^(id c) { log_line(@"workspace connection interrupted"); }];
        [config setInvalidationHandler:^(id c) { log_line(@"workspace connection invalidated"); }];
    }];
    [connection activate];
}
@end

int main(int argc, char** argv) {
    @autoreleasepool {
        static const char* images[] = {
            "/System/Library/PrivateFrameworks/BoardServices.framework/BoardServices",
            "/System/Library/PrivateFrameworks/FrontBoardServices.framework/FrontBoardServices",
            "/System/Library/PrivateFrameworks/UIKitServices.framework/UIKitServices",
            "/System/Library/PrivateFrameworks/UIKitCore.framework/UIKitCore",
        };
        for (size_t i = 0; i < sizeof images / sizeof *images; i++)
            if (!dlopen(images[i], RTLD_NOW)) {
                fprintf(stderr, "[scenehost] dlopen %s: %s\n", images[i], dlerror());
                return 70;
            }
        NSSetUncaughtExceptionHandler(report_exception);
        g_bundle_id = argc > 1 ? [NSString stringWithUTF8String:argv[1]] : @"unknown";
        g_queue = dispatch_queue_create("dev.ipaworkbench.scenehost", DISPATCH_QUEUE_SERIAL);
        class_addProtocol([IPAWorkspaceClient class], objc_getProtocol("FBSWorkspaceServiceClientInterface"));
        class_addProtocol([IPASceneHost class], objc_getProtocol("BSServiceConnectionListenerDelegate"));

        // Application initialization context: the display and device the App
        // starts on, from the same virtual display UIScreen reads.
        id display = [require_class("UISDisplayContext") defaultContext];
        id device = [require_class("UISDeviceContext") defaultContext];
        if (!display || !device) {
            log_line([NSString stringWithFormat:@"initialization context incomplete: display=%@ device=%@", display, device]);
            return 71;
        }
        id context = [[require_class("UISMutableApplicationInitializationContext") alloc] init];
        [context setMainDisplayContext:display];
        [context setLaunchDisplayContext:display];
        [context setDeviceContext:device];
        IPASceneHost* host = [IPASceneHost new];
        host.clients = [NSMutableArray array];
        host.support = [IPAApplicationSupport new];
        host.support.context = context;
        class_addProtocol([IPAApplicationSupport class], objc_getProtocol("UISApplicationSupportXPCServerInterface"));
        host.supportListener = [require_class("BSServiceConnectionListener") listenerWithConfigurator:^(id config) {
            [config setDomain:@"com.apple.frontboard"];
            [config setService:@"com.apple.uis.applicationSupportService"];
            [config setDelegate:(id)host];
        }];
        [host.supportListener activate];
        log_line(@"application support service listening");
        NSString* workspaceService = [require_class("FBSWorkspaceServiceSpecification") identifier];
        host.workspaceListener = [require_class("BSServiceConnectionListener") listenerWithConfigurator:^(id config) {
            [config setDomain:@"com.apple.frontboard"];
            [config setService:workspaceService];
            [config setDelegate:(id)host];
        }];
        [host.workspaceListener activate];
        log_line([NSString stringWithFormat:@"workspace service %@ listening", workspaceService]);
        fflush(stderr);
        // The role of InputUI.app for text fields: the shipped service class
        // keeps the sessions. It has no delegate, so nothing is suggested.
        void* text = dlopen("/System/Library/PrivateFrameworks/RemoteTextInput.framework/RemoteTextInput", RTLD_NOW);
        NSString* __unsafe_unretained* names[3] = {NULL};
        static const char* symbols[3] = {"RTIInputUIServiceMachNameiOS", "RTIInputUIServiceName", "RTIServiceAutoFillName"};
        static NSMutableArray* text_services;
        text_services = [NSMutableArray array];
        for (int i = 0; i < 3; i++)
            if (!text || !(names[i] = (NSString * __unsafe_unretained*)dlsym(text, symbols[i]))) {
                log_line([NSString stringWithFormat:@"missing %s", symbols[i]]);
                return 70;
            }
        for (int i = 1; i < 3; i++) {
            id service = [require_class("RTIInputSystemUIService") sharedServiceWithDomainName:*names[0] serviceName:*names[i]];
            [service setEnabled:YES];
            [text_services addObject:service];
            log_line([NSString stringWithFormat:@"text input service %@ %@ listening", *names[0], *names[i]]);
        }
        // SpringBoard's keyboard arbiter: which process shows the keyboard.
        if (!dlopen("/System/Library/PrivateFrameworks/KeyboardArbiter.framework/KeyboardArbiter", RTLD_NOW)) {
            log_line([NSString stringWithFormat:@"KeyboardArbiter: %s", dlerror()]);
            return 70;
        }
        static IPAKeyboardLink* link;
        static id arbiter;
        link = [IPAKeyboardLink new];
        // updateKeyboardSceneSettings changes that scene through FBSceneManager.
        Class shipped = require_class("_UIKeyboardArbiter");
        Class without_scene = objc_allocateClassPair(shipped, "IPAKeyboardArbiter", 0);
        SEL settings = sel_registerName("updateKeyboardSceneSettings");
        Method method = class_getInstanceMethod(shipped, settings);
        if (!method) { log_line(@"missing -[_UIKeyboardArbiter updateKeyboardSceneSettings]"); return 70; }
        class_addMethod(without_scene, settings, imp_implementationWithBlock(^(id self) {}), method_getTypeEncoding(method));
        objc_registerClassPair(without_scene);
        arbiter = [[without_scene alloc] initWithLink:link];
        if (!link.owner) link.owner = arbiter;
        [arbiter resume];
        log_line([NSString stringWithFormat:@"keyboard arbiter listening on %@", link.serviceName]);
        dispatch_main();
    }
}
