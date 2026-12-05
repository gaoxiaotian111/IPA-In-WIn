// Reuse the independent libxpc wire helpers, not any application code.
#define main foundation_sample_main
#include "foundation.m"
#undef main

static int signal_job(const char *name) {
    int (*call)(int,xpc_object_t,xpc_object_t *) = dlsym(RTLD_DEFAULT,"_xpc_domain_routine");
    xpc_object_t req=xpc_dictionary_create(NULL,NULL,0), reply=NULL;
    xpc_dictionary_set_uint64(req,"type",5);
    xpc_dictionary_set_uint64(req,"handle",getpid());
    xpc_dictionary_set_string(req,"name",name);
    xpc_dictionary_set_int64(req,"signal",9);
    int result=call(812,req,&reply);
    if(reply)xpc_release(reply);
    xpc_release(req);
    return result;
}

static bool is_dead(mach_port_t port) {
    mach_port_type_t type=0;
    return mach_port_type(mach_task_self(),port,&type)==KERN_SUCCESS &&
           (type & MACH_PORT_TYPE_DEAD_NAME);
}

int main(void) {
    @autoreleasepool {
        if(check_process_domain(false))return 1;
        int (*call)(int,xpc_object_t,xpc_object_t *)=dlsym(RTLD_DEFAULT,"_xpc_domain_routine");
        xpc_object_t req=xpc_dictionary_create(NULL,NULL,0), reply=NULL;
        xpc_object_t paths=xpc_dictionary_create(NULL,NULL,0);
        xpc_dictionary_set_uint64(req,"type",5);
        xpc_dictionary_set_uint64(req,"handle",getpid());
        xpc_dictionary_set_uint64(paths,"/System/Library/Frameworks/WebKit.framework/WebKit",2);
        xpc_dictionary_set_value(req,"paths",paths);
        xpc_release(paths);
        int error=call(800,req,&reply);
        if(reply)xpc_release(reply);
        xpc_release(req);
        if(error)return 2;

        unsigned char uuid[16]={0xab};
        mach_port_t first=0,again=0,sibling=0;
        if(domain_request(false,"com.apple.WebKit.WebContent",4,5,getpid(),&first,uuid))return 3;
        if(domain_request(false,"com.apple.WebKit.WebContent",4,5,getpid(),&again,uuid))return 4;
        uuid[0]=0xcd;
        if(domain_request(false,"com.apple.WebKit.WebContent",4,5,getpid(),&sibling,uuid))return 5;
        if(first!=again || first==sibling || is_dead(first) || is_dead(sibling))return 6;
        // Unknown UUIDs must not fall back to another instance of the template.
        if(signal_job("com.apple.WebKit.WebContent.EF000000-0000-0000-0000-000000000000")!=113)return 7;
        if(is_dead(first)||is_dead(sibling))return 8;
        // Uppercase UUID hex is accepted; service name remains case-sensitive.
        if(signal_job("com.apple.WebKit.WebContent.AB000000-0000-0000-0000-000000000000"))return 9;
        for(int i=0;i<5000 && !is_dead(first);++i)usleep(1000);
        if(!is_dead(first)||!is_dead(again)||is_dead(sibling))return 10;
        mach_port_urefs_t refs=0;
        if(mach_port_get_refs(mach_task_self(),first,MACH_PORT_RIGHT_DEAD_NAME,&refs)||refs!=2)return 11;
        if(signal_job("com.apple.WebKit.WebContent.ab000000-0000-0000-0000-000000000000")!=ESRCH)return 12;
        if(signal_job("com.apple.WebKit.WebContent.cd000000-0000-0000-0000-000000000000"))return 13;
        for(int i=0;i<5000 && !is_dead(sibling);++i)usleep(1000);
        if(!is_dead(sibling))return 14;
        if(mach_port_deallocate(mach_task_self(),first)||mach_port_deallocate(mach_task_self(),again)||
           mach_port_deallocate(mach_task_self(),sibling))return 15;
        puts("service SIGKILL: exact UUID, sibling survival, dead-name refs and ESRCH verified");
        return 0;
    }
}
