#import <Foundation/Foundation.h>
#include <mach/mach.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
// The local iOS SDK exports libxpc through libSystem but omits xpc/xpc.h.
typedef struct _xpc_object_s *xpc_object_t;
extern xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char *);
extern int64_t xpc_dictionary_get_int64(xpc_object_t, const char *);
extern size_t xpc_dictionary_get_count(xpc_object_t);
extern void xpc_dictionary_set_uint64(xpc_object_t, const char *, uint64_t);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
extern void xpc_dictionary_set_bool(xpc_object_t, const char *, bool);
extern void xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
extern void xpc_dictionary_set_uuid(xpc_object_t, const char *, const unsigned char *);
extern void xpc_dictionary_set_value(xpc_object_t, const char *, xpc_object_t);
extern void xpc_release(xpc_object_t);

// Apple launchd liblaunch/bootstrap.h. The iOS SDK exports the routine
// through libSystem, but omits this user-space header.
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
extern kern_return_t bootstrap_register(mach_port_t, char *, mach_port_t);

static int check_sessions(bool logged_in) {
    bool (*enabled)(void) = dlsym(RTLD_DEFAULT, "xpc_user_sessions_enabled");
    uid_t (*foreground)(int *) = dlsym(RTLD_DEFAULT, "xpc_user_sessions_get_foreground_uid");
    uid_t (*session)(void) = dlsym(RTLD_DEFAULT, "xpc_user_sessions_get_session_uid");
    if (!enabled || !foreground || !session || !enabled()) return 1;
    int error = 0;
    uid_t fg = foreground(&error), current = session();
    printf("sessions foreground=%u error=%d session=%u\n", fg, error, current);
    if (logged_in) return fg != getuid() || error != 0 || current != getuid();
    // 21D61 libxpc 0x1f1f39674..0x1f1f39688: no foreground domain.
    return fg != (uid_t)-101 || error != 112 || current != 0;
}

// 21D61 libxpc 0x1f1f2a4d8..0x1f1f2a600: use the same wire request as
// xpc_connection, with a test-owned Mach service and an inspectable reply.
static int domain_request(bool check_in, const char *name, uint64_t flags, unsigned type, uint64_t handle,
                          mach_port_t *port, const unsigned char *instance) {
    int (*routine)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    // 21D61 libxpc 0x1f1f2a7dc constructs 805 (listener check-in).
    mach_port_t (*extract)(xpc_object_t, const char *) = dlsym(RTLD_DEFAULT,
        check_in ? "xpc_dictionary_extract_mach_recv" : "_xpc_dictionary_extract_mach_send");
    if (!routine || !extract) return -1;
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
    xpc_dictionary_set_uint64(request, "type", type);
    xpc_dictionary_set_uint64(request, "handle", handle);
    if (!check_in) xpc_dictionary_set_uint64(request, "lookup-handle", 0);
    xpc_dictionary_set_uint64(request, "flags", flags);
    xpc_dictionary_set_string(request, "name", name);
    if (instance) xpc_dictionary_set_uuid(request, "instance", instance);
    int error = routine(check_in ? 805 : 804, request, &reply);
    *port = reply ? extract(reply, "port") : MACH_PORT_NULL;
    if (reply) xpc_release(reply);
    xpc_release(request);
    return error;
}

static int service_request(bool check_in, const char *name, uint64_t flags, mach_port_t *port) {
    return domain_request(check_in, name, flags, check_in ? 6 : 7, 0, port, NULL);
}

static int check_connection_port(void) {
    mach_port_t task = mach_task_self(), plain = 0, service = 0, peer = 0;
    mach_port_options_t opts = {.flags = MPO_CONNECTION_PORT | MPO_INSERT_SEND_RIGHT | MPO_QLIMIT};
    opts.mpl.mpl_qlimit = 3;
    if (mach_port_construct(task, &opts, 0, &peer) != KERN_INVALID_ARGUMENT) return 40;
    opts.service_port_name = MACH_PORT_DEAD;
    if (mach_port_construct(task, &opts, 0, &peer) != KERN_INVALID_NAME ||
        mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &plain)) return 41;
    opts.service_port_name = plain;
    if (mach_port_construct(task, &opts, 0, &peer) != KERN_INVALID_RIGHT ||
        mach_port_insert_right(task, plain, plain, MACH_MSG_TYPE_MAKE_SEND) ||
        mach_port_construct(task, &opts, 0, &peer) != KERN_INVALID_CAPABILITY) return 42;
    if (service_request(false, "dev.ipaworkbench.listener", 0, &service)) return 43;
    opts.service_port_name = service;
    if (mach_port_construct(task, &opts, 0, &peer) || !MACH_PORT_VALID(peer) || peer == service) return 44;
    mach_port_limits_t limits = {0};
    mach_msg_type_number_t count = MACH_PORT_LIMITS_INFO_COUNT;
    if (mach_port_get_attributes(task, peer, MACH_PORT_LIMITS_INFO, (mach_port_info_t)&limits, &count) ||
        limits.mpl_qlimit != 3) return 45;
    mach_msg_header_t ping = {.msgh_bits=MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND,0),
        .msgh_size=sizeof(ping), .msgh_remote_port=peer, .msgh_id=42};
    struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } out = {0};
    if (mach_msg(&ping, MACH_SEND_MSG, sizeof(ping), 0, 0, 0, 0) ||
        mach_msg(&out.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(out), peer, 0, 0) ||
        out.h.msgh_id != 42) return 46;
    // xnu-10002.81.5 ipc/mach_port.c mach_port_is_connection_for_service.
    // Even an existing service send right cannot stand in for its receiver.
    uint64_t policy = UINT64_MAX;
    if (mach_port_is_connection_for_service(task, MACH_PORT_DEAD, service, &policy) != KERN_INVALID_NAME ||
        mach_port_is_connection_for_service(task, peer, plain, &policy) != KERN_INVALID_CAPABILITY ||
        mach_port_is_connection_for_service(task, peer, service, &policy) != KERN_INVALID_RIGHT) return 47;
    mach_port_t listener = MACH_PORT_NULL;
    if (service_request(true, "dev.ipaworkbench.listener", 0, &listener) || listener != service ||
        mach_port_is_connection_for_service(task, peer, listener, &policy) || policy != 0) return 48;
    puts("connection port errors=4,15,17,20 limit=3 message=42 policy=0");
    return 0;
}

static int check_service(void) {
    const char *name = "dev.ipaworkbench.listener";
    mach_port_t send = 0, receive = 0, extra = 0;
    if (service_request(true, "dev.ipaworkbench.absent", 0, &extra) != EPERM || extra) return 20;
    if (service_request(false, name, 0, &send) || !MACH_PORT_VALID(send)) return 21;
    mach_msg_header_t message = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
        .msgh_size = sizeof(message), .msgh_remote_port = send, .msgh_id = 105};
    if (mach_msg(&message, MACH_SEND_MSG, sizeof(message), 0, 0, 0, 0)) return 22;
    struct { mach_msg_header_t h; mach_msg_max_trailer_t trailer; } queued = {0};
    if (mach_msg(&queued.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(queued), send, 0, 0)
          != MACH_RCV_INVALID_NAME) return 23;
    if (service_request(true, name, 0, &receive) || receive != send) return 24;
    if (service_request(true, name, 0, &extra) != EALREADY || extra) return 25;
    if (mach_msg(&queued.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(queued), receive, 0, 0) ||
        queued.h.msgh_id != 105) return 26;
    const mach_port_context_t guard = 0xabcdef0123456789ULL;
    if (mach_port_guard(mach_task_self(), receive, guard, 1) ||
        mach_port_destruct(mach_task_self(), receive, 0, guard)) return 27;
    message.msgh_id = 106;
    if (mach_msg(&message, MACH_SEND_MSG, sizeof(message), 0, 0, 0, 0) ||
        service_request(true, name, 0, &receive) || receive != send ||
        mach_port_deallocate(mach_task_self(), send) ||
        mach_msg(&queued.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(queued), receive, 0, 0) ||
        queued.h.msgh_id != 106) return 28;
    if (mach_port_guard(mach_task_self(), receive, guard + 1, 0) ||
        mach_port_unguard(mach_task_self(), receive, guard + 1)) return 29;
    puts("check-in denied=1 duplicate=37 queued=105 returned=106");
    return 0;
}

static int check_process_domain(bool large) {
    int (*routine)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!routine) return 1;
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t paths = xpc_dictionary_create(NULL, NULL, 0);
    xpc_object_t environment = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(paths, [[[NSBundle mainBundle] executablePath] UTF8String], 2);
    if (large) {
        for (unsigned i = 0; i < 900; ++i) {
            char path[96];
            snprintf(path, sizeof path, "/Library/Frameworks/DomainProbe%u.framework/DomainProbe%u", i, i);
            xpc_dictionary_set_uint64(paths, path, 2);
        }
    }
    xpc_dictionary_set_string(environment, "TMPDIR", [NSTemporaryDirectory() UTF8String]);
    xpc_dictionary_set_uint64(request, "type", 5);
    xpc_dictionary_set_uint64(request, "handle", getpid());
    xpc_dictionary_set_value(request, "paths", paths);
    xpc_dictionary_set_value(request, "environment", environment);
    xpc_dictionary_set_string(request, "origin", [[[NSBundle mainBundle] bundlePath] UTF8String]);
    xpc_release(paths);
    xpc_release(environment);
    xpc_object_t reply = NULL;
    int first = routine(802, request, &reply);
    if (reply) xpc_release(reply);
    reply = NULL;
    int second = routine(802, request, &reply);
    if (reply) xpc_release(reply);
    xpc_release(request);
    printf("process domain first=%d duplicate=%d\n", first, second);
    return first || second != EALREADY;
}

static int check_library_search(bool lookup) {
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!call) return 30;
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(request, "type", 5);
    xpc_dictionary_set_uint64(request, "handle", getpid());
    xpc_object_t reply = NULL;
    if (call(800, request, &reply) || !reply || xpc_dictionary_get_count(reply)) return 31;
    xpc_release(reply);
    xpc_object_t paths = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(paths, "/System/Library/Frameworks/AVKit.framework/AVKit", 2);
    xpc_dictionary_set_uint64(paths, "/System/Library/Frameworks/Foundation.framework/Foundation", 2);
    xpc_dictionary_set_value(request, "paths", paths);
    xpc_release(paths);
    for (int i = 0; i < 2; ++i) {
        reply = NULL;
        if (call(800, request, &reply) || !reply || xpc_dictionary_get_count(reply) != 2 ||
            !xpc_dictionary_get_value(reply, "bootstrap-error") || xpc_dictionary_get_int64(reply, "bootstrap-error")) return 32;
        xpc_object_t errors = xpc_dictionary_get_value(reply, "errors");
        if (!errors || xpc_dictionary_get_count(errors)) return 33;
        xpc_release(reply);
    }
    xpc_release(request);
    puts("bundle discovery completed twice for AVKit and Foundation");
    if (lookup) {
        mach_port_t service = MACH_PORT_NULL;
        return service_request(false, "com.apple.avkit.SharedPreferences", 0, &service);
    }
    return 0;
}

static int check_instance_lookup(void) {
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!call) return 54;
    const unsigned char identifier[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    for (int oneshot = 0; oneshot < 2; ++oneshot) {
        xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_uint64(request, "type", 5);
        xpc_dictionary_set_uint64(request, "handle", getpid());
        xpc_dictionary_set_uint64(request, "lookup-handle", 0);
        xpc_dictionary_set_uint64(request, "flags", oneshot ? 32 : 4);
        xpc_dictionary_set_string(request, "name", "dev.ipaworkbench.absent");
        for (int identified = 0; identified < 2; ++identified) {
            if (identified) xpc_dictionary_set_uuid(request, "instance", identifier);
            xpc_object_t reply = NULL;
            int error = call(804, request, &reply);
            bool unexpected_port = reply && xpc_dictionary_get_value(reply, "port");
            if (reply) xpc_release(reply);
            if (error != (identified ? ESRCH : EINVAL) || unexpected_port) {
                xpc_release(request);
                return 55;
            }
        }
        xpc_release(request);
    }
    puts("persistent and one-shot instance lookup: missing UUID=EINVAL absent service=ESRCH");
    return 0;
}

static int check_process_service_lookup(bool bundled) {
    if (check_process_domain(false)) return 50;
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(request, "type", 5);
    xpc_dictionary_set_uint64(request, "handle", getpid());
    for (unsigned i = 0; i < 2; ++i) {
        xpc_object_t reply = NULL;
        if (call(803, request, &reply) || !reply || xpc_dictionary_get_count(reply)) return 51;
        xpc_release(reply);
    }
    xpc_release(request);
    if (check_library_search(false)) return 52;
    mach_port_t port = MACH_PORT_NULL;
    const char *service = bundled ? "com.apple.avkit.SharedPreferences" : "dev.ipaworkbench.absent";
    int error = domain_request(false, service, 0, 5, getpid(), &port, NULL);
    printf("process service error=%d port=%u\n", error, port);
    if (bundled) {
        mach_port_t again = MACH_PORT_NULL;
        if (error || !MACH_PORT_VALID(port) || domain_request(false,service,0,5,getpid(),&again,NULL) || again != port) return 53;
        puts("repeated lookups returned the same service port");
        mach_port_deallocate(mach_task_self(),again);
        mach_port_deallocate(mach_task_self(),port);
        return 0;
    }
    return error == ESRCH && port == MACH_PORT_NULL ? check_instance_lookup() : 56;
}

static int check_system_service(void) {
    if (check_process_domain(false)) return 71;
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!call) return 72;
    xpc_object_t req = xpc_dictionary_create(NULL,NULL,0), reply = NULL;
    xpc_object_t paths = xpc_dictionary_create(NULL,NULL,0);
    xpc_dictionary_set_uint64(req,"type",5);
    xpc_dictionary_set_uint64(req,"handle",getpid());
    xpc_dictionary_set_uint64(paths,"/System/Library/Frameworks/MediaAccessibility.framework/MediaAccessibility",2);
    xpc_dictionary_set_value(req,"paths",paths);
    xpc_release(paths);
    int error = call(800,req,&reply);
    if (reply) xpc_release(reply);
    xpc_release(req);
    if (error) return 73;
    const char* name = "com.apple.accessibility.mediaaccessibilityd";
    mach_port_t first = MACH_PORT_NULL, again = MACH_PORT_NULL;
    if (domain_request(false,name,0,5,getpid(),&first,NULL) || !MACH_PORT_VALID(first)) return 74;
    if (domain_request(false,name,0,7,0,&again,NULL) || again != first) return 75;
    mach_port_deallocate(mach_task_self(),first);
    mach_port_deallocate(mach_task_self(),again);
    puts("System XPC service: process and default domain lookups returned the same live port");
    return 0;
}

static int check_named_service_instances(bool signal_instance) {
    if (check_process_domain(false)) return 61;
    int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!call) return 62;
    xpc_object_t req = xpc_dictionary_create(NULL,NULL,0), reply = NULL;
    xpc_object_t paths = xpc_dictionary_create(NULL,NULL,0);
    xpc_dictionary_set_uint64(req,"type",5);
    xpc_dictionary_set_uint64(req,"handle",getpid());
    xpc_dictionary_set_uint64(paths,"/System/Library/Frameworks/WebKit.framework/WebKit",2);
    xpc_dictionary_set_value(req,"paths",paths);
    xpc_release(paths);
    int err = call(800,req,&reply);
    if (reply) xpc_release(reply);
    xpc_release(req);
    if (err) return 63;

    mach_port_t ports[3] = {};
    unsigned char uuid[16] = {1};
    for (unsigned i = 0; i < 3; ++i) {
        if (i == 2) ++uuid[0];
        if (domain_request(false,"com.apple.WebKit.WebContent",4,5,getpid(),&ports[i],uuid) ||
            !MACH_PORT_VALID(ports[i])) return 64;
    }
    const bool distinct = ports[0] == ports[1] && ports[0] != ports[2];
    for (unsigned i = 0; i < 3; ++i) mach_port_deallocate(mach_task_self(),ports[i]);
    if (!distinct) return 65;
    puts("two instance UUIDs returned two distinct service ports; repeated UUID reused its port");
    if (signal_instance) {
        req=xpc_dictionary_create(NULL,NULL,0); reply=NULL;
        xpc_dictionary_set_uint64(req,"type",5);
        xpc_dictionary_set_uint64(req,"handle",getpid());
        xpc_dictionary_set_string(req,"name","com.apple.WebKit.WebContent.01000000-0000-0000-0000-000000000000");
        xpc_dictionary_set_int64(req,"signal",9);
        err=call(812,req,&reply);
        if(reply) xpc_release(reply);
        xpc_release(req);
        // A live instance accepts SIGKILL. If it already exited, its known
        // job returns ESRCH, never the absent-job error 113.
        printf("known service instance signal returned %d\n",err);
        return err==0 || err==3 ? 0 : 66;
    }
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        bool any_endpoint = argc == 2 && !strcmp(argv[1], "connection-lookup-any");
        bool use_connection_lookup = any_endpoint || (argc == 2 && !strcmp(argv[1], "connection-lookup"));
        uint64_t lookup_flags = any_endpoint ? 0x200 : 0;
        if (argc > 1 && !use_connection_lookup) {
            if (!strcmp(argv[1], "bootstrap-info")) {
                xpc_object_t (*copy_bootstrap)(void) = dlsym(RTLD_DEFAULT, "xpc_copy_bootstrap");
                int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_service_routine");
                if (!copy_bootstrap || !call) return 60;
                xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
                xpc_dictionary_set_uint64(request, "type", 5);
                xpc_dictionary_set_uint64(request, "handle", getpid());
                xpc_dictionary_set_bool(request, "self", true);
                int error = call(711, request, &reply);
                if (reply) xpc_release(reply);
                xpc_release(request);
                xpc_object_t info = copy_bootstrap();
                if (info) xpc_release(info);
                printf("ordinary job bootstrap info absent=%d error=%d\n", info == NULL, error);
                return info != NULL || error != 125;
            }
            if (!strcmp(argv[1], "process-domain")) return check_process_domain(false);
            if (!strcmp(argv[1], "large-process-domain")) return check_process_domain(true);
            if (!strcmp(argv[1], "library-search")) return check_library_search(false);
            if (!strcmp(argv[1], "library-service")) return check_library_search(true);
            if (!strcmp(argv[1], "process-service-absent")) return check_process_service_lookup(false);
            if (!strcmp(argv[1], "process-service-bundled")) return check_process_service_lookup(true);
            if (!strcmp(argv[1], "process-service-instances")) return check_named_service_instances(false);
            if (!strcmp(argv[1], "process-service-signal")) return check_named_service_instances(true);
            if (!strcmp(argv[1], "system-service")) return check_system_service();
            if (!strcmp(argv[1], "user-bootstrap-lookup")) {
                int (*call)(int, xpc_object_t, xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
                if (!call) return 30;
                xpc_object_t req = xpc_dictionary_create(NULL, NULL, 0), reply = NULL;
                xpc_dictionary_set_uint64(req, "type", 2);
                xpc_dictionary_set_uint64(req, "handle", getuid());
                xpc_dictionary_set_uint64(req, "flags", 0x200);
                xpc_dictionary_set_string(req, "name", "dev.ipaworkbench.bootstrap.absent");
                int err = call(207, req, &reply);
                bool no_port = !reply || !xpc_dictionary_get_value(reply, "port");
                if (reply) xpc_release(reply);
                xpc_release(req);
                printf("user bootstrap lookup error=%d no-port=%d\n", err, no_port);
                return err != 1102 || !no_port;
            }
            if (!strcmp(argv[1], "privileged-missing")) {
                mach_port_t port = MACH_PORT_NULL;
                int err = service_request(false, "dev.ipaworkbench.absent", 8, &port);
                printf("privileged lookup flags=8 error=%d port=%u\n", err, port);
                return err != ESRCH || port != MACH_PORT_NULL;
            }
            if (!strcmp(argv[1], "user-domain-lookup")) {
                mach_port_t port = MACH_PORT_NULL;
                int err = domain_request(false, "dev.ipaworkbench.absent", 0, 2, getuid(), &port, NULL);
                printf("user-domain uid=%u lookup=%d port=%u\n", getuid(), err, port);
                return err != ESRCH || MACH_PORT_VALID(port);
            }
            if (!strcmp(argv[1], "check-in")) return check_service();
            if (!strcmp(argv[1], "connection-port")) return check_connection_port();
            if (!strcmp(argv[1], "sessions")) return check_sessions(true);
            if (!strcmp(argv[1], "prelogin")) return check_sessions(false);
            return 11;
        }
        NSArray *items = @[@"west", @"east"];
        NSString *joined = [[items sortedArrayUsingSelector:@selector(compare:)] componentsJoinedByString:@"/"];
        NSString *line = [NSString stringWithFormat:@"Foundation %@ %lu", joined, (unsigned long)[items count]];
        puts(line.UTF8String);
        if (![line isEqualToString:@"Foundation east/west 2"]) return 1;
        mach_port_t bp = MACH_PORT_NULL, service = MACH_PORT_NULL;
        if (task_get_bootstrap_port(mach_task_self(), &bp) != KERN_SUCCESS || !MACH_PORT_VALID(bp)) return 2;
        int missing = use_connection_lookup ? ESRCH : 1102;
        kern_return_t result = use_connection_lookup ? service_request(false, "dev.ipaworkbench.absent", lookup_flags, &service) :
            bootstrap_look_up(bp, "dev.ipaworkbench.absent", &service);
        printf("bootstrap lookup=%d port=%u\n", result, service);
        if (result != missing || service != MACH_PORT_NULL) return 3;
        char name[] = "dev.ipaworkbench.foundation";
        mach_port_t local;
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &local) ||
            mach_port_insert_right(mach_task_self(), local, local, MACH_MSG_TYPE_MAKE_SEND) ||
            bootstrap_register(bp, name, local)) return 4;
        if (bootstrap_register(bp, name, local) != 1103) return 5; // BOOTSTRAP_SERVICE_ACTIVE
        result = use_connection_lookup ? service_request(false, name, lookup_flags, &service) : bootstrap_look_up(bp, name, &service);
        if (result || service != local) return 6;
        struct { mach_msg_header_t h; uint32_t data; } msg = {
            .h = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0), .msgh_size = sizeof(msg),
                  .msgh_remote_port = service, .msgh_id = 91}, .data = 12345
        };
        if (mach_msg(&msg.h, MACH_SEND_MSG, sizeof(msg), 0, MACH_PORT_NULL, 0, MACH_PORT_NULL)) return 7;
        struct { mach_msg_header_t h; uint32_t data; mach_msg_max_trailer_t trailer; } received = {0};
        if (mach_msg(&received.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(received), local, 1000, MACH_PORT_NULL) ||
            received.h.msgh_id != 91 || received.data != msg.data) return 8;
        if (mach_port_deallocate(mach_task_self(), service) || mach_port_deallocate(mach_task_self(), local) ||
            mach_port_mod_refs(mach_task_self(), local, MACH_PORT_RIGHT_RECEIVE, -1)) return 9;
        service = MACH_PORT_NULL;
        result = use_connection_lookup ? service_request(false, name, lookup_flags, &service) : bootstrap_look_up(bp, name, &service);
        if (result != missing || service != MACH_PORT_NULL || mach_port_deallocate(mach_task_self(), bp)) return 10;
        printf("bootstrap message=%d payload=%u\n", received.h.msgh_id, received.data);
        return 0;
    }
}
