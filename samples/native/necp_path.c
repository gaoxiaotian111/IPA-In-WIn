// XNU necp.h client ABI, exercised through the device libsystem_kernel.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <unistd.h>

extern int necp_open(int flags);
extern int necp_client_action(int fd, uint32_t action, void* id, size_t id_len, void* data, size_t len);

// XNU bsd/sys/event_private.h LP64 kevent_qos_s.
struct qos_event {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
};
extern int kevent_qos(int, const struct qos_event*, int, struct qos_event*, int, void*, size_t*, unsigned);

// necp_client_endpoint is a 28-byte union of Darwin sockaddr variants.
static int test_endpoints(int fd) {
    const unsigned char endpoints[][28] = {
        {16,2,0,80,192,0,2,1}, {28,30,0,53,0,0,0,0,0x20,1,0x0d,0xb8},
        {28,0,0,80,2,0,0,0,'e','x','a','m','p','l','e'}, {7,2,0,80,192,0,2,1}
    };
    for (unsigned i = 0; i < sizeof(endpoints)/sizeof(endpoints[0]); ++i) {
        unsigned char params[33] = {201,28}, result[64], id[16];
        memcpy(params+5, endpoints[i], 28);
        if (necp_client_action(fd,1,id,16,params,sizeof(params)) ||
            necp_client_action(fd,3,id,16,result,sizeof(result)) != sizeof(params) ||
            memcmp(params,result,sizeof(params)) ||
            necp_client_action(fd,4,id,16,result,sizeof(result)) != 39 ||
            result[0] != 7 || result[5] || memcmp(id,result+14,16) || result[35] ||
            necp_client_action(fd,2,id,16,NULL,0)) return 1;
    }
    // Domain, URL, account, traffic class, transport and IP protocol are
    // policy lookup keys. Check lossless copyout and the actual offline result.
    unsigned char query[] = {3,4,0,0,0,'d','e','v',0, 42,2,0,0,0,'/',0,
        4,2,0,0,0,'a',0, 10,4,0,0,0,0,0,0,0, 11,2,0,0,0,6,0, 221,1,0,0,0,6,
        37,2,0,0,0,0xbb,1, 151,1,0,0,0,0x7e, 250,4,0,0,0,0x84,0x10,6,0};
    unsigned char id[16], result[80];
    if (necp_client_action(fd,1,id,16,query,sizeof(query)) ||
        necp_client_action(fd,3,id,16,result,sizeof(result)) != sizeof(query) ||
        memcmp(result,query,sizeof(query)) ||
        necp_client_action(fd,4,id,16,result,sizeof(result)) != 39 ||
        result[5] || result[35] || memcmp(id,result+14,16) ||
        necp_client_action(fd,2,id,16,NULL,0)) return 2;
    return 0;
}

// Packed necp_policy_condition_addr: prefix followed by the sockaddr union.
static int test_addresses(int fd) {
    const unsigned char addresses[][29] = {
        {32,16,2,0,80,192,0,2,1},
        {128,28,30,0,53,0,0,0,0,0x20,1,0x0d,0xb8},
        {0,16,2},                               // wildcard
        {32,7,2,0,80,127,0,0,1},                // malformed sockaddr length
        {0,28,0,0,80,6,0,0,0,'a','p','p'}       // AF_UNSPEC is not an IP address
    };
    for (unsigned type = 12; type <= 13; ++type) {
        for (unsigned i = 0; i < sizeof(addresses)/sizeof(addresses[0]); ++i) {
            unsigned char params[34] = {(unsigned char)type,29}, result[64], id[16];
            memcpy(params+5, addresses[i], sizeof(addresses[i]));
            if (necp_client_action(fd,1,id,16,params,sizeof(params)) ||
                necp_client_action(fd,3,id,16,result,sizeof(result)) != sizeof(params) ||
                memcmp(params,result,sizeof(params)) ||
                necp_client_action(fd,4,id,16,result,sizeof(result)) != 39 ||
                result[0] != 7 || result[5] || memcmp(id,result+14,16) || result[35] ||
                necp_client_action(fd,2,id,16,NULL,0)) return 1;
        }
    }
    // Even a loopback address is ignored when the packed union is incomplete.
    unsigned char short_addr[33] = {13,28,0,0,0, 32,16,2,0,80,127,0,0,1};
    unsigned char result[64], id[16];
    if (necp_client_action(fd,1,id,16,short_addr,sizeof(short_addr)) ||
        necp_client_action(fd,3,id,16,result,sizeof(result)) != sizeof(short_addr) ||
        memcmp(short_addr,result,sizeof(short_addr)) ||
        necp_client_action(fd,4,id,16,result,sizeof(result)) != 39 ||
        result[5] || result[35] ||
        necp_client_action(fd,2,id,16,NULL,0)) return 2;
    return 0;
}

int main(void) {
    int fd = necp_open(0), other = necp_open(0);
    if (fd < 0 || other < 0 || fcntl(fd, F_GETFD) != FD_CLOEXEC || fcntl(fd, F_GETFL) != O_RDONLY) return 1;
    if (test_endpoints(other)) return 15;
    if (test_addresses(other)) return 16;
    int alias = dup(fd);
    if (alias < 0 || fcntl(alias, F_GETFD) != 0) return 2;
    unsigned char id[16], second[16], bytes[64], params[] = {101,1,0,0,0,2};
    if (necp_client_action(fd, 1, id, sizeof id, params, sizeof params) ||
        necp_client_action(fd, 1, second, sizeof second, params, sizeof params) ||
        !memcmp(id, second, sizeof id) || (id[9]&1) || (id[6]>>4) != 4) return 3;
    if (necp_client_action(other, 3, id, sizeof id, bytes, sizeof bytes) != -1 || errno != ENOENT) return 4;
    if (close(fd) || necp_client_action(alias, 3, id, sizeof id, bytes, sizeof bytes) != sizeof params ||
        memcmp(bytes, params, sizeof params)) return 5;
    if (necp_client_action(alias, 4, id, 15, bytes, sizeof bytes) != -1 || errno != ERANGE ||
        necp_client_action(alias, 4, id, sizeof id, bytes, 38) != -1 || errno != EINVAL) return 6;
    unsigned char expected[39] = {7,4,0,0,0, 0,0,0,0, 1,16,0,0,0};
    memcpy(expected+14, id, 16);
    expected[30] = 2;
    expected[31] = 4;
    if (necp_client_action(alias, 16, id, 16, bytes, sizeof bytes) != 39 || memcmp(bytes, expected, 39) ||
        necp_client_action(alias, 16, id, 16, bytes, sizeof bytes) != 0) return 7;
    if (necp_client_action(alias, 4, NULL, 0, bytes, sizeof bytes) != 39 || memcmp(bytes+14, second, 16) ||
        necp_client_action(alias, 4, NULL, 0, bytes, sizeof bytes) != -1 || errno != ENOENT) return 8;
    if (necp_client_action(alias, 2, id, 16, NULL, 0) ||
        necp_client_action(alias, 2, id, 16, NULL, 0) != -1 || errno != ENOENT) return 9;
    int queue = kqueue();
    struct qos_event change = {.ident=other, .filter=EVFILT_READ, .flags=0x385, .udata=41,
                               .fflags=NOTE_LOWAT, .data=1}, event = {0};
    if (queue < 0 || necp_client_action(other, 1, id, 16, params, sizeof params) ||
        kevent_qos(queue, &change, 1, &event, 1, NULL, NULL, 1) != 1 ||
        event.ident != other || event.filter != EVFILT_READ || event.udata != 41 ||
        event.data || event.fflags || (event.flags & 0x200)) return 10;
    if (kevent_qos(queue, NULL, 0, &event, 1, NULL, NULL, 1) != 0 ||
        necp_client_action(other, 4, id, 16, bytes, sizeof bytes) != 39) return 11;
    change.flags = EV_ENABLE | 0x100;
    if (kevent_qos(queue, &change, 1, &event, 1, NULL, NULL, 1) != 0) return 12;
    int held = dup(other);
    if (held < 0 || close(other) || (other = necp_open(0)) != (int)change.ident ||
        kevent_qos(queue, NULL, 0, &event, 1, NULL, NULL, 1) != 1 ||
        event.flags != (0x380 | EV_ONESHOT) || event.ident != other || event.udata != 41 ||
        necp_client_action(held, 2, id, 16, NULL, 0)) return 13;
    if (close(alias) || close(other) || close(held) || close(queue)) return 14;
    puts("NECP: addresses copied, two clients, isolated opens, shared dup, 39-byte offline result, updates drained, read/vanish verified");
    return 0;
}
