#include <sys/socket.h>
#include <sys/event.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <fcntl.h>
#include <poll.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#define CHECK(x) do { if(!(x)) { printf("line %d errno %d\n",__LINE__,errno); return 1; } } while(0)
int main(void) {
    int pair[2], transferred[2];
    CHECK(socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0);
    CHECK(socketpair(AF_UNIX,SOCK_STREAM,0,transferred)==0);
    struct stat sender, receiver, alias;
    int duplicate = dup(pair[0]);
    CHECK(duplicate >= 0 && !fstat(pair[0], &sender) && !fstat(duplicate, &alias) && !close(duplicate));
    CHECK(!fstat(pair[1], &receiver) && sender.st_ino != receiver.st_ino && sender.st_ino == alias.st_ino);
    CHECK(sender.st_mode == (S_IFSOCK | 0666) && sender.st_dev == (dev_t)-1 && !sender.st_size);
    CHECK(sender.st_uid == geteuid() && sender.st_gid == getegid() && sender.st_blksize == 8192);
    char control[CMSG_SPACE(sizeof(int))]={0}, byte='x';
    struct iovec io={&byte,1}; struct msghdr msg={0};
    msg.msg_iov=&io; msg.msg_iovlen=1; msg.msg_control=control; msg.msg_controllen=sizeof control;
    struct cmsghdr* c=CMSG_FIRSTHDR(&msg); c->cmsg_len=CMSG_LEN(sizeof(int)); c->cmsg_level=SOL_SOCKET; c->cmsg_type=SCM_RIGHTS;
    memcpy(CMSG_DATA(c),&transferred[1],sizeof(int));
    CHECK(sendmsg(pair[0],&msg,0)==1 && close(transferred[1])==0);
    CHECK(!fstat(pair[1], &receiver) && receiver.st_size == 1);
    memset(control,0,sizeof control); byte=0;
    CHECK(recvmsg(pair[1],&msg,MSG_PEEK)==1 && byte=='x' && msg.msg_flags==0);
    int peekfd; memcpy(&peekfd,CMSG_DATA(CMSG_FIRSTHDR(&msg)),sizeof(int)); CHECK(close(peekfd)==0);
    msg.msg_controllen=sizeof control;
    CHECK(recvmsg(pair[1],&msg,0)==1 && byte=='x' && msg.msg_flags==0);
    int received; memcpy(&received,CMSG_DATA(CMSG_FIRSTHDR(&msg)),sizeof(int));
    CHECK(write(received,"held",4)==4); char data[16384];
    CHECK(read(transferred[0],data,4)==4 && !memcmp(data,"held",4));
    CHECK(close(received)==0 && read(transferred[0],data,4)==0 && close(transferred[0])==0);
    CHECK(fcntl(pair[0],F_SETFL,O_NONBLOCK)==0);
    memset(data,'q',sizeof data);
    ssize_t sent=write(pair[0],data,sizeof data); CHECK(sent>0 && sent<sizeof data);
    CHECK(write(pair[0],data,1)==-1 && errno==EAGAIN);
    int q=kqueue(); struct kevent event,out; struct timespec zero={0};
    EV_SET(&event,pair[0],EVFILT_WRITE,EV_ADD|EV_CLEAR,0,0,0);
    CHECK(kevent(q,&event,1,&out,1,&zero)==0);
    CHECK(read(pair[1],data,sent)==sent);
    CHECK(kevent(q,NULL,0,&out,1,&zero)==1 && out.data>=sent);
    CHECK(kevent(q,NULL,0,&out,1,&zero)==0);
    CHECK(shutdown(pair[0],SHUT_WR)==0 && read(pair[1],data,1)==0);
    CHECK(!fstat(pair[0], &sender) && sender.st_mode == (S_IFSOCK | 0444));
    CHECK(!fstat(pair[1], &receiver) && receiver.st_mode == (S_IFSOCK | 0222));
    CHECK(write(pair[1],"a",1)==1 && read(pair[0],data,1)==1 && data[0]=='a');
    CHECK(close(pair[0])==0 && close(pair[1])==0 && close(q)==0);
    puts("local stream SCM_RIGHTS, peek, retained lifetime, backpressure, kevent and half-close verified");
    return 0;
}
