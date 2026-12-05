// xnu-10002.81.5 uipc_syscalls.c socket_common and
// uipc_socket.c socreate_internal: falloc precedes protocol lookup.
#include <sys/socket.h>
#include <sys/resource.h>
#include <errno.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#define CHECK(x) do { if (!(x)) { printf("socket invalid line %d errno %d\n",__LINE__,errno); return 1; } } while(0)
int main(void) {
    char path[100]; snprintf(path,sizeof path,"/var/tmp/socket-invalid-%d",getpid());
    int probe=open(path,O_CREAT|O_RDWR|O_TRUNC,0600);
    CHECK(probe>=0);
    CHECK(close(probe)==0);
    int families[]={-1,0,41,255,0x7fffffff};
    for(unsigned i=0;i<sizeof families/sizeof *families;++i) {
        errno=0; CHECK(socket(families[i],255,255)==-1 && errno==EAFNOSUPPORT);
        int fd=open(path,O_RDONLY);
        CHECK(fd==probe); CHECK(close(fd)==0);
    }
    struct rlimit old,limit;
    CHECK(getrlimit(RLIMIT_NOFILE,&old)==0);
    limit=old; limit.rlim_cur=probe+1;
    CHECK(setrlimit(RLIMIT_NOFILE,&limit)==0);
    int fd=open(path,O_RDONLY); CHECK(fd==probe);
    errno=0; CHECK(socket(255,255,255)==-1 && errno==EMFILE);
    CHECK(close(fd)==0);
    errno=0; CHECK(socket(255,255,255)==-1 && errno==EAFNOSUPPORT);
    CHECK(setrlimit(RLIMIT_NOFILE,&old)==0);
    CHECK(unlink(path)==0);
    puts("invalid socket families: EAFNOSUPPORT, no descriptor leak and EMFILE precedence verified");
    return 0;
}
