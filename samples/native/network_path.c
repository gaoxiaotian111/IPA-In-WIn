#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
extern int necp_open(int);
extern int necp_client_action(int, uint32_t, void*, size_t, void*, size_t);
#define CHECK(x) do { if (!(x)) { printf("line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
static uint32_t u32(const void* p) { uint32_t n; memcpy(&n,p,4); return n; }
static uint32_t field(const unsigned char* p, size_t count, unsigned type) {
    for (size_t at=0; count-at>=5;) {
        unsigned tag=p[at]; uint32_t size=u32(p+at+1); at+=5;
        if (size>count-at) break;
        if (tag==type && size>=4) return u32(p+at);
        at+=size;
    }
    return 0;
}
static int check_routes(int family, int operation) {
    // Darwin net/route.h rt_msghdr and RTAX_* order. Inspect the records
    // using the guest's own sysctl and socket address routines.
    int mib[] = {4,17,0,family,operation,operation == 2 ? 2 : 0};
    size_t size = 0;
    CHECK(sysctl(mib, 6, NULL, &size, NULL, 0) == 0);
    uint8_t *bytes = malloc(size + 1);
    CHECK(bytes);
    CHECK(sysctl(mib, 6, bytes, &size, NULL, 0) == 0);
    size_t first = 0, count = 0;
    int saw_loopback = 0;
    for (size_t pos = 0; pos < size;) {
        const uint8_t *row = bytes + pos;
        uint16_t len, index;
        CHECK(size - pos >= 92);
        memcpy(&len, row, 2);
        memcpy(&index, row + 4, 2);
        char name[IF_NAMESIZE];
        CHECK(index && if_indextoname(index, name));
        CHECK(len >= 92 && len <= size - pos && row[2] == 5 && row[3] == (operation == 7 ? 0x14 : 4));
        const uint32_t flags = u32(row + 8), addrs = u32(row + 12);
        CHECK((flags & 1) && (operation != 2 || (flags & 2)) && (addrs & 3) == 3);
        size_t at = 92;
        for (unsigned bit = 0; bit < 8; ++bit) {
            if (!(addrs & (1u << bit))) continue;
            CHECK(at < len);
            unsigned n = row[at];
            unsigned padded = n ? ((n + 3) & ~3u) : 4;
            CHECK(padded <= len - at);
            if (bit == 0 || (bit == 1 && (flags & 2))) {
                int af = row[at+1];
                CHECK((af == AF_INET || af == AF_INET6) && (!family || af == family));
                CHECK(n == (af == AF_INET ? 16 : 28));
                if (!bit && af == AF_INET && !memcmp(row+at+4, (uint8_t[]){127,0,0,1}, 4)) saw_loopback = 1;
                if (bit == 1 && operation == 2) {
                    char gateway[INET6_ADDRSTRLEN];
                    CHECK(inet_ntop(af, row+at+(af == AF_INET ? 4 : 8), gateway, sizeof gateway));
                    printf("route gateway family=%d index=%u next=%s\n", af, index, gateway);
                }
            } else if (bit == 1) {
                CHECK(n >= 8 && row[at+1] == AF_LINK);
            }
            at += padded;
        }
        CHECK(at == len);
        if (!count) first = len;
        ++count;
        pos += len;
    }
    if (operation != 2 && family != AF_INET6) CHECK(saw_loopback);
    if (count > 1) {
        size_t short_size = first + 1;
        bytes[first] = 0x5a;
        CHECK(sysctl(mib, 6, bytes, &short_size, NULL, 0) == -1 && errno == ENOMEM &&
              short_size == first && bytes[first] == 0x5a);
    }
    free(bytes);
    return 0;
}

int main(void) {
    struct ifaddrs* list=NULL;
    CHECK(getifaddrs(&list)==0 && list);
    unsigned loopback=0, addresses=0;
    for (struct ifaddrs* p=list;p;p=p->ifa_next) {
        CHECK(p->ifa_name && p->ifa_addr);
        if (p->ifa_addr->sa_family==AF_INET) {
            addresses++;
            struct sockaddr_in* ip=(struct sockaddr_in*)p->ifa_addr;
            if (ntohl(ip->sin_addr.s_addr)==0x7f000001) loopback=if_nametoindex(p->ifa_name);
        }
    }
    CHECK(loopback && addresses);
    freeifaddrs(list);
    int mib[]={4,17,0,0,6,0}; size_t size=0;
    CHECK(sysctl(mib,6,NULL,&size,NULL,0)==0 && size>=160);
    CHECK(!check_routes(AF_INET, 2) && !check_routes(AF_INET6, 2));
    CHECK(!check_routes(AF_INET, 1) && !check_routes(AF_UNSPEC, 7));
    int fd=necp_open(0); CHECK(fd>=0);
    unsigned char id[16], params[33]={201,28,0,0,0,16,2,0,80,127,0,0,1}, result[512];
    CHECK(necp_client_action(fd,1,id,16,params,sizeof(params))==0);
    int count=necp_client_action(fd,4,id,16,result,sizeof(result)); CHECK(count>39);
    CHECK((field(result,count,7)&0x23)==0x23 && field(result,count,5)==loopback);
    unsigned char details[116];
    CHECK(necp_client_action(fd,9,&loopback,4,details,sizeof(details))==0);
    CHECK(u32(details+24)==loopback && u32(details+28) && u32(details+32)==1 && u32(details+44));
    CHECK(necp_client_action(fd,16,id,16,result,sizeof(result))==0);
    CHECK(necp_client_action(fd,2,id,16,NULL,0)==0);
    // necp.h: multipath returns the selected interface first, then other
    // eligible interfaces. Scope the query to lo to make the answer unique.
    char ifname[IF_NAMESIZE]; CHECK(if_indextoname(loopback, ifname));
    unsigned char scoped[96] = {250,4,0,0,0,1,0,0,0};
    memcpy(scoped+9, params, sizeof params);
    size_t pos = 9 + sizeof params;
    uint32_t name_size = (uint32_t)strlen(ifname) + 1;
    scoped[pos++] = 8;
    memcpy(scoped+pos, &name_size, 4); pos += 4;
    memcpy(scoped+pos, ifname, name_size); pos += name_size;
    CHECK(necp_client_action(fd,1,id,16,scoped,pos)==0);
    count=necp_client_action(fd,4,id,16,result,sizeof result);
    CHECK(count>39 && field(result,count,5)==loopback);
    unsigned options=0;
    for (size_t at=0; at+5<=(size_t)count;) {
        unsigned tag=result[at]; uint32_t n=u32(result+at+1); at+=5;
        CHECK(n<=(size_t)count-at);
        if(tag==9) {
            CHECK(n==24 && u32(result+at)==loopback && u32(result+at+4)==u32(details+28));
            CHECK(!memcmp(result+at+8,(unsigned char[16]){0},16));
            options++;
        }
        at+=n;
    }
    CHECK(options==1 && necp_client_action(fd,2,id,16,NULL,0)==0);
    // A non-existent required interface cannot produce a satisfied route.
    unsigned char absent[]={8,12,0,0,0,'n','o','-','s','u','c','h','-','i','f','x',0};
    CHECK(necp_client_action(fd,1,id,16,absent,sizeof(absent))==0);
    count=necp_client_action(fd,4,id,16,result,sizeof(result));
    CHECK(count>=39 && !(field(result,count,7)&0x20) && !field(result,count,5));
    CHECK(necp_client_action(fd,2,id,16,NULL,0)==0 && close(fd)==0);
    printf("real interfaces %u, loopback %u, scoped route, 116-byte NECP details and absent route verified\n",addresses,loopback);
    return 0;
}
