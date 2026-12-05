#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
typedef void *xpc_object_t;
extern xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
extern void xpc_dictionary_set_uint64(xpc_object_t, const char *, uint64_t);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
extern void xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
extern void xpc_dictionary_set_value(xpc_object_t, const char *, xpc_object_t);
extern void xpc_dictionary_set_bool(xpc_object_t, const char *, bool);
extern xpc_object_t xpc_array_create(const xpc_object_t *, size_t);
extern void xpc_array_append_value(xpc_object_t, xpc_object_t);
extern xpc_object_t xpc_string_create(const char *);
extern void xpc_release(xpc_object_t);

// 21D61 xpc_connection_kill builds a type-5 process-domain request for
// routine 812. Use an absent service in this sample's own domain.
static int check_absent_service_signal(void) {
    int (*domain)(int,xpc_object_t,xpc_object_t *) = dlsym(RTLD_DEFAULT, "_xpc_domain_routine");
    if (!domain) return 1;
    xpc_object_t req = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(req, "type", 5);
    xpc_dictionary_set_uint64(req, "handle", getpid());
    xpc_dictionary_set_string(req, "name", "dev.ipaworkbench.absent-signal-target");
    xpc_dictionary_set_int64(req, "signal", SIGTERM);
    xpc_object_t reply = NULL;
    int status = domain(812, req, &reply);
    if (reply) xpc_release(reply);
    printf("absent service signal returned %d\n", status);
    // The 21D61 launchd handler returns 113 when both job lookups miss.
    if (status != 113) return 1;
    const int invalid[] = {0, -1, 32, 255};
    for (unsigned i=0;i<sizeof invalid/sizeof *invalid;++i) {
        xpc_dictionary_set_int64(req,"signal",invalid[i]);
        reply=NULL;
        status=domain(812,req,&reply);
        if(reply) xpc_release(reply);
        if(status!=22) return 2;
    }
    xpc_dictionary_set_int64(req,"signal",SIGTERM);
    xpc_dictionary_set_string(req,"name","");
    reply=NULL; status=domain(812,req,&reply);
    if(reply) xpc_release(reply);
    if(status!=113) return 4;
    xpc_dictionary_set_value(req,"name",NULL);
    reply=NULL; status=domain(812,req,&reply);
    if(reply) xpc_release(reply);
    xpc_release(req);
    if(status!=22) return 3;
    puts("service signal: absent job and invalid signal/name errors verified");
    return 0;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 2 && !strcmp(argv[1], "absent-service-signal"))
            return check_absent_service_signal();
        int (*call)(int,xpc_object_t,xpc_object_t *) = dlsym(RTLD_DEFAULT,"_xpc_service_routine");
        if (!call) return 1;
        xpc_object_t req=xpc_dictionary_create(NULL,NULL,0), reply=NULL;
        xpc_object_t info=xpc_dictionary_create(NULL,NULL,0);
        xpc_object_t array=xpc_array_create(NULL,0);
        xpc_dictionary_set_value(info,"languages",array);
        xpc_release(array);
        xpc_dictionary_set_string(info,"probe","original bootstrap bytes");
        xpc_dictionary_set_value(req,"bootstrap",info);
        xpc_dictionary_set_uint64(req,"type",5);
        xpc_dictionary_set_uint64(req,"handle",getpid());
        xpc_dictionary_set_string(req,"name","dev.ipaworkbench.absent");
        int missing=call(710,req,&reply);
        if(reply) xpc_release(reply);
        xpc_release(req); xpc_release(info);
        req=xpc_dictionary_create(NULL,NULL,0); reply=NULL;
        xpc_dictionary_set_bool(req,"self",true);
        xpc_dictionary_set_uint64(req,"type",5);
        xpc_dictionary_set_uint64(req,"handle",getpid());
        int ordinary=call(710,req,&reply);
        if(reply) xpc_release(reply);
        xpc_release(req);
        printf("bootstrap update absent service error=%d\n",missing);
        printf("bootstrap update ordinary job error=%d\n",ordinary);
        if (missing!=113 || ordinary!=125) return 2;
        int (*domain)(int,xpc_object_t,xpc_object_t *)=dlsym(RTLD_DEFAULT,"_xpc_domain_routine");
        if(!domain) return 3;
        req=xpc_dictionary_create(NULL,NULL,0); reply=NULL;
        xpc_dictionary_set_uint64(req,"type",5);
        xpc_dictionary_set_uint64(req,"handle",getpid());
        xpc_object_t paths=xpc_dictionary_create(NULL,NULL,0);
        xpc_dictionary_set_uint64(paths,"/System/Library/Frameworks/WebKit.framework/WebKit",2);
        xpc_dictionary_set_value(req,"paths",paths); xpc_release(paths);
        int scan=domain(800,req,&reply);
        if(reply)xpc_release(reply);
        if(scan)return 4;
        xpc_dictionary_set_value(req,"paths",NULL);
        xpc_dictionary_set_string(req,"name","com.apple.WebKit.WebContent");
        info=xpc_dictionary_create(NULL,NULL,0);
        array=xpc_array_create(NULL,0);
        xpc_object_t language=xpc_string_create("en-GB");
        xpc_array_append_value(array,language); xpc_release(language);
        xpc_dictionary_set_value(info,"languages",array); xpc_release(array);
        xpc_dictionary_set_string(info,"probe","template bootstrap data");
        xpc_dictionary_set_value(req,"bootstrap",info); xpc_release(info);
        for(int i=0;i<3;++i) {
            if(i==1)xpc_dictionary_set_string(req,"bootstrap","replacement value");
            if(i==2)xpc_dictionary_set_value(req,"bootstrap",NULL);
            reply=NULL;
            int update=call(710,req,&reply);
            if(reply)xpc_release(reply);
            if(update)return 5+i;
        }
        xpc_release(req);
        puts("bootstrap template set, replaced and cleared");
        return 0;
    }
}
