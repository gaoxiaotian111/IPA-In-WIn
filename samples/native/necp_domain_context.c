// XNU-10002.81.5 bsd/net/necp.h: DOMAIN_CONTEXT (34) is the eTLD+1
// responsible for networking activity. necp_find_domain_info_common copies it
// into nstat_domain_info.domain_tracker_ctxt; it is not a DNS/route request.
// This tests preserved parameters and real routing, not a statistics consumer.
// Build as an ordinary system sample; run with --network.
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int necp_open(int flags);
extern int necp_client_action(int fd, uint32_t action, void *id, size_t id_len,
                              void *buffer, size_t buffer_size);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "NECP domain context line %d errno=%d\n", __LINE__, errno); return 1; \
} } while (0)

enum { Add = 1, Remove = 2, CopyParameters = 3, CopyResult = 4 };
enum { DomainContext = 34, RemoteEndpoint = 201, Flags = 250 };
struct bytes { uint8_t data[1024]; size_t size; };

static uint32_t u32(const void *p) { uint32_t n; memcpy(&n, p, sizeof n); return n; }

static int append(struct bytes *b, uint8_t type, const void *value, uint32_t length) {
    CHECK(length <= sizeof b->data - 5 && b->size <= sizeof b->data - 5 - length);
    b->data[b->size++] = type;
    memcpy(b->data + b->size, &length, 4); b->size += 4;
    if (length) memcpy(b->data + b->size, value, length);
    b->size += length;
    return 0;
}

static int loopback_index(unsigned *index) {
    struct ifaddrs *list = NULL;
    CHECK(getifaddrs(&list) == 0);
    *index = 0;
    for (const struct ifaddrs *p = list; p; p = p->ifa_next) {
        if (!p->ifa_addr || p->ifa_addr->sa_family != AF_INET) continue;
        const struct sockaddr_in *ip = (const void *)p->ifa_addr;
        if (ntohl(ip->sin_addr.s_addr) == 0x7f000001) {
            *index = if_nametoindex(p->ifa_name);
            break;
        }
    }
    freeifaddrs(list);
    CHECK(*index != 0);
    return 0;
}

// Exclude only the independently generated client UUID when comparing paths.
static int normalize(const struct bytes *result, const uint8_t id[16], unsigned loopback,
                     int multipath, struct bytes *out) {
    unsigned ids = 0, flags = 0, interfaces = 0, options = 0;
    out->size = 0;
    for (size_t at = 0; at < result->size;) {
        CHECK(result->size - at >= 5);
        uint8_t type = result->data[at];
        uint32_t length = u32(result->data + at + 1);
        CHECK(length <= result->size - at - 5);
        const uint8_t *value = result->data + at + 5;
        if (type == 1) {
            CHECK(length == 16 && !memcmp(value, id, 16));
            ++ids;
        } else CHECK(append(out, type, value, length) == 0);
        if (type == 7) {
            CHECK(length == 4 && (u32(value) & 0x23) == 0x23); // local/direct/satisfied
            ++flags;
        } else if (type == 5) {
            CHECK(length == 4 && u32(value) == loopback);
            ++interfaces;
        } else if (type == 9) {
            CHECK(length == 24);
            if (!options) CHECK(u32(value) == loopback);
            ++options;
        }
        at += 5 + length;
    }
    CHECK(ids == 1 && flags == 1 && interfaces == 1);
    CHECK(multipath ? options > 0 : options == 0);
    return 0;
}

static int query(int fd, const char *label, const struct bytes *context, unsigned loopback,
                 uint32_t last_flags, struct bytes *canonical) {
    struct bytes parameters = *context, copied = {0}, result = {0}, actual = {0};
    // necp_client_endpoint is the 28-byte sockaddr union, not sockaddr_in.
    const uint8_t endpoint[28] = {16, AF_INET, 0, 80, 127, 0, 0, 1};
    uint32_t first_flags = last_flags ^ 1;
    CHECK(append(&parameters, RemoteEndpoint, endpoint, sizeof endpoint) == 0);
    CHECK(append(&parameters, Flags, &first_flags, sizeof first_flags) == 0);
    CHECK(append(&parameters, Flags, &last_flags, sizeof last_flags) == 0);
    uint8_t id[16];
    printf("NECP domain context: %s begin\n", label); fflush(stdout);
    CHECK(necp_client_action(fd, Add, id, sizeof id, parameters.data, parameters.size) == 0);
    memset(copied.data, 0xa5, sizeof copied.data);
    int n = necp_client_action(fd, CopyParameters, id, sizeof id, copied.data, sizeof copied.data);
    CHECK(n == (int)parameters.size && !memcmp(copied.data, parameters.data, parameters.size));
    for (size_t i = parameters.size; i < sizeof copied.data; ++i) CHECK(copied.data[i] == 0xa5);
    n = necp_client_action(fd, CopyResult, id, sizeof id, result.data, sizeof result.data);
    CHECK(n > 0 && n <= (int)sizeof result.data);
    result.size = (size_t)n;
    CHECK(normalize(&result, id, loopback, last_flags != 0, &actual) == 0);
    if (!canonical->size) *canonical = actual;
    else CHECK(actual.size == canonical->size && !memcmp(actual.data, canonical->data, actual.size));
    CHECK(necp_client_action(fd, Remove, id, sizeof id, NULL, 0) == 0);
    printf("NECP domain context: %s copied unchanged; loopback and trailing flags verified\n", label);
    return 0;
}

int main(void) {
    unsigned loopback;
    CHECK(loopback_index(&loopback) == 0);
    int fd = necp_open(0);
    CHECK(fd >= 0);
    struct bytes valued = {0}, empty = {0}, duplicate = {0}, none = {0};
    struct bytes one_byte = {0}, no_nul = {0}, embedded_nul = {0}, long_context = {0};
    struct bytes multipath = {0}, plain = {0};
    const char first[] = "first.example", last[] = "last.example";
    const char byte = 'x', raw[] = {'r', 'a', 'w'}, embedded[] = {'a', 0, 'b'};
    char long_value[300];
    memset(long_value, 'x', sizeof long_value);
    long_value[sizeof long_value - 1] = 0;
    CHECK(append(&valued, DomainContext, first, sizeof first) == 0);
    CHECK(append(&empty, DomainContext, NULL, 0) == 0);
    CHECK(append(&duplicate, DomainContext, first, sizeof first) == 0);
    CHECK(append(&duplicate, DomainContext, last, sizeof last) == 0);
    CHECK(append(&duplicate, DomainContext, NULL, 0) == 0);
    CHECK(append(&one_byte, DomainContext, &byte, sizeof byte) == 0);
    CHECK(append(&no_nul, DomainContext, raw, sizeof raw) == 0);
    CHECK(append(&embedded_nul, DomainContext, embedded, sizeof embedded) == 0);
    CHECK(append(&long_context, DomainContext, long_value, sizeof long_value) == 0);
    // A valued context goes first to reproduce the observed parameter-34 stop.
    CHECK(query(fd, "valued", &valued, loopback, 1, &multipath) == 0);
    CHECK(query(fd, "baseline-multipath", &none, loopback, 1, &multipath) == 0);
    CHECK(query(fd, "baseline-plain", &none, loopback, 0, &plain) == 0);
    CHECK(query(fd, "empty", &empty, loopback, 0, &plain) == 0);
    CHECK(query(fd, "duplicates", &duplicate, loopback, 0, &plain) == 0);
    CHECK(query(fd, "one-byte", &one_byte, loopback, 1, &multipath) == 0);
    CHECK(query(fd, "no-nul", &no_nul, loopback, 0, &plain) == 0);
    CHECK(query(fd, "embedded-nul", &embedded_nul, loopback, 1, &multipath) == 0);
    CHECK(query(fd, "long-context", &long_context, loopback, 0, &plain) == 0);
    CHECK(plain.size != multipath.size || memcmp(plain.data, multipath.data, plain.size));
    CHECK(close(fd) == 0);
    puts("NECP domain context: values, empty and duplicates preserved; real loopback unchanged; trailing flags effective");
    return 0;
}
