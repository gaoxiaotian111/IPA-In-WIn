// xnu-10002.81.5 vfs_syscalls.c open1, vfs_vnops.c vn_ioctl,
// kern/sys_generic.c ioctl: VREG/VDIR accept FASYNC/FNONBLOCK as file flags.
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if(!(x)) {printf("file async line %d errno %d\n",__LINE__,errno);return 1;} }while(0)
int main(void) {
    char path[100]; snprintf(path,sizeof path,"/var/tmp/file-async-%d",getpid());
    int fd=open(path,O_CREAT|O_WRONLY|O_TRUNC,0600); CHECK(fd>=0);
    CHECK(write(fd,"abc",3)==3); CHECK(close(fd)==0);
    fd=open(path,O_RDONLY|O_APPEND|O_NONBLOCK|O_ASYNC); CHECK(fd>=0);
    CHECK(fcntl(fd,F_GETFL)==(O_APPEND|O_NONBLOCK|O_ASYNC));
    int alias=dup(fd); CHECK(alias>=0);
    int value=0; CHECK(ioctl(alias,FIOASYNC,&value)==0);
    CHECK(fcntl(fd,F_GETFL)==(O_APPEND|O_NONBLOCK));
    value=1; CHECK(ioctl(fd,FIOASYNC,&value)==0);
    value=0; CHECK(ioctl(fd,FIONBIO,&value)==0);
    CHECK(fcntl(alias,F_GETFL)==(O_APPEND|O_ASYNC));
    CHECK(fcntl(alias,F_SETFL,O_NONBLOCK)==0);
    CHECK(fcntl(fd,F_GETFL)==O_NONBLOCK);
    char data[4]={}; CHECK(read(fd,data,3)==3 && !strcmp(data,"abc"));
    errno=0; CHECK(write(fd,"d",1)==-1 && errno==EBADF);
    CHECK(close(fd)==0 && close(alias)==0);
    fd=open("/var/tmp",O_RDONLY|O_ASYNC); CHECK(fd>=0);
    CHECK(fcntl(fd,F_GETFL)==O_ASYNC);
    value=0; CHECK(ioctl(fd,FIOASYNC,&value)==0);
    CHECK(fcntl(fd,F_GETFL)==0 && close(fd)==0);
    CHECK(unlink(path)==0);
    puts("file async: open flags, dup state, ioctl, fcntl, data and directory verified");
    return 0;
}
