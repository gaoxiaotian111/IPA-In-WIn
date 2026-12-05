// xnu-10002.81.5 pthread_workqueue.c::bsdthread_set_self unbind ordering.
#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <unistd.h>

struct event { uint64_t ident; int16_t filter; uint16_t flags; int32_t qos; uint64_t udata;
    uint32_t fflags,xflags; int64_t data; uint64_t ext[4]; };
extern int kevent_qos(int,const struct event*,int,struct event*,int,void*,size_t*,unsigned);
typedef int (*setup_fn)(void (*)(unsigned long),void (*)(void**,int*),int,int);
static int (*ctl)(unsigned long,unsigned long,unsigned long,unsigned long);
static pthread_mutex_t gate=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed=PTHREAD_COND_INITIALIZER;
static int completed,errors;
static void unexpected(unsigned long priority) { __builtin_trap(); }
static void consume(void **events,int *count) {
    pthread_mutex_lock(&gate);
    struct event *e=*events;
    if(*count!=1 || !e || e->ident!=19 || e->data!=completed+1) ++errors;
    // Workqueue event binding exists once; a repeated unbind gets EALREADY.
    if(ctl(0x100,0,0,0x10)) ++errors;
    errno=0;
    if(ctl(0x100,0,0,0x10)!=-1 || errno!=EALREADY) ++errors;
    ++completed;
    *count=0;
    pthread_cond_signal(&changed);
    pthread_mutex_unlock(&gate);
}
int main(void) {
    ctl=dlsym(RTLD_DEFAULT,"__bsdthread_ctl");
    setup_fn setup=dlsym(RTLD_DEFAULT,"_pthread_workqueue_init_with_kevent");
    if(!ctl || !setup) return 1;
    errno=0;
    if(ctl(0x100,0,0,0x10)!=-1 || errno!=EINVAL) return 2;
    if(setup(unexpected,consume,0,0)) return 3;
    struct event e={.ident=19,.filter=EVFILT_USER,.flags=EV_ADD|EV_CLEAR,.qos=0x8ff};
    if(kevent_qos(-1,&e,1,NULL,0,NULL,NULL,0x20)) return 4;
    for(int i=1;i<=2;++i) {
        e.flags=0; e.fflags=NOTE_TRIGGER; e.data=i;
        pthread_mutex_lock(&gate);
        if(kevent_qos(-1,&e,1,NULL,0,NULL,NULL,0x20)) return 5;
        while(completed<i) pthread_cond_wait(&changed,&gate);
        pthread_mutex_unlock(&gate);
    }
    e.flags=EV_DELETE;
    if(kevent_qos(-1,&e,1,NULL,0,NULL,NULL,0x20)) return 6;
    printf("workqueue unbind: ordinary=EINVAL duplicate=EALREADY events=%d errors=%d\n",completed,errors);
    return errors ? 7 : 0;
}
