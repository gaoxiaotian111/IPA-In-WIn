#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
// iOS public SDK omits kern_control.h. Layout/constants from XNU 10002.81.5.
#define SYSPROTO_CONTROL 2
#define AF_SYS_CONTROL 2
struct ctl_info { uint32_t ctl_id; char ctl_name[96]; };
struct sockaddr_ctl { uint8_t sc_len,sc_family; uint16_t ss_sysaddr; uint32_t sc_id,sc_unit,sc_reserved[5]; };
#define CTLIOCGINFO _IOWR('N',3,struct ctl_info)
#define CHECK(x) do { if(!(x)){printf("source line %d errno %d\n",__LINE__,errno);return 1;} } while(0)
static uint32_t word(const void* p){uint32_t n;memcpy(&n,p,4);return n;}
int main(void){
    int fd=socket(PF_SYSTEM,SOCK_DGRAM,SYSPROTO_CONTROL);CHECK(fd>=0);
    struct ctl_info info={0};strcpy(info.ctl_name,"com.apple.netsrc");
    CHECK(ioctl(fd,CTLIOCGINFO,&info)==0 && info.ctl_id);
    struct sockaddr_ctl ctl={0};ctl.sc_len=sizeof ctl;ctl.sc_family=AF_SYSTEM;ctl.ss_sysaddr=AF_SYS_CONTROL;ctl.sc_id=info.ctl_id;
    CHECK(connect(fd,(struct sockaddr*)&ctl,sizeof ctl)==0);
    CHECK(fcntl(fd,F_SETFL,O_NONBLOCK)==0);
    unsigned char request[36]={2,0,0,0},reply[64]={0};
    struct sockaddr_in address={0};address.sin_len=sizeof address;address.sin_family=AF_INET;address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    memcpy(request+8,&address,sizeof address);
    CHECK(send(fd,request,sizeof request,0)==sizeof request);
    CHECK(recv(fd,reply,sizeof reply,MSG_PEEK)==56);
    CHECK(recv(fd,reply,sizeof reply,0)==56);
    CHECK(reply[0]==16 && reply[1]==AF_INET && word(reply+4)==htonl(INADDR_LOOPBACK));
    CHECK((word(reply+40)&0x60)==0x60 && reply[44]==4 && reply[46]==35 && reply[48]==4 && reply[50]==35);
    CHECK(recv(fd,reply,sizeof reply,0)==-1 && errno==EAGAIN);
    request[0]=1;CHECK(send(fd,request,sizeof request,0)==sizeof request && recv(fd,reply,sizeof reply,0)==40);
    request[0]=3;CHECK(send(fd,request,sizeof request,0)==-1 && errno==EINVAL);
    CHECK(close(fd)==0);puts("kernel netsrc IPv4 source, v1/v2 layout, policy, datagram peek and invalid version verified");return 0;
}
