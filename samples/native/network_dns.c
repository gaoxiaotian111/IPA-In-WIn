#include <dns_sd.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#define CHECK(x) do { if(!(x)) { printf("DNS line %d\n",__LINE__); return 1; } } while(0)
struct Result { int calls,good,error; };
static void answer(DNSServiceRef ref,DNSServiceFlags flags,uint32_t iface,DNSServiceErrorType error,
    const char* name,uint16_t type,uint16_t cls,uint16_t length,const void* data,uint32_t ttl,void* context) {
    struct Result* r=context; r->calls++; r->error=error;
    if(!error && type==1 && cls==1 && length==4) {
        char ip[INET_ADDRSTRLEN]; inet_ntop(AF_INET,data,ip,sizeof ip);
        printf("DNS %s %s ttl %u\n",name,ip,ttl); r->good=1;
    }
}
static int wait_result(DNSServiceRef ref) {
    struct pollfd p={DNSServiceRefSockFD(ref),POLLIN,0};
    if(poll(&p,1,15000)!=1 || !(p.revents&POLLIN)) return 0;
    return DNSServiceProcessResult(ref)==0;
}
int main(int argc,char** argv) {
    const char* name=argc>1?argv[1]:"localhost";
    DNSServiceRef standalone=NULL; struct Result first={0};
    CHECK(DNSServiceQueryRecord(&standalone,0,0,name,1,1,answer,&first)==0);
    CHECK(wait_result(standalone) && first.good); DNSServiceRefDeallocate(standalone);
    DNSServiceRef parent=NULL; CHECK(DNSServiceCreateConnection(&parent)==0);
    DNSServiceRef shared=parent; struct Result second={0};
    CHECK(DNSServiceQueryRecord(&shared,kDNSServiceFlagsShareConnection,0,name,1,1,answer,&second)==0);
    CHECK(wait_result(parent) && second.good); DNSServiceRefDeallocate(shared); DNSServiceRefDeallocate(parent);
    struct addrinfo hints={0},*result=NULL; hints.ai_family=AF_INET; hints.ai_socktype=SOCK_STREAM;
    int e=getaddrinfo(name,"80",&hints,&result); if(e) printf("getaddrinfo %d %s\n",e,gai_strerror(e));
    CHECK(e==0 && result); freeaddrinfo(result);
    puts("real DNS standalone, shared SCM_RIGHTS and libc getaddrinfo verified"); return 0;
}
