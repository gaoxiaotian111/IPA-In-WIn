// XNU-10002.81.5 bsd/net/necp.h and necp.c:
// APPLICATION/REAL_APPLICATION/PID/UID are policy attribution inputs. The
// unprivileged policy parser ignores a foreign value when its delegation
// privilege check fails; it does not fail ADD. No NECP policies or agents are
// installed in this test environment, so these values cannot change routing.
// Build as an ordinary ad-hoc sample without delegation entitlements; run with
// --network. DELEGATED_UPID (210), which has different authorization, is not used.
#include <arpa/inet.h>
#include <errno.h>
#include <ifaddrs.h>
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <net/if.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern int necp_open(int flags);
extern int necp_client_action(int fd, uint32_t action, void *id, size_t id_len,
                              void *buffer, size_t buffer_size);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "NECP delegation line %d errno=%d\n", __LINE__, errno); return 1; \
} } while (0)

enum { Add = 1, Remove = 2, CopyParameters = 3, CopyResult = 4 };
enum { Application = 1, RealApplication = 2, Pid = 6, Uid = 7,
       RemoteEndpoint = 201, Flags = 250 };
struct bytes { uint8_t data[1024]; size_t size; };

static uint32_t u32(const void *p) { uint32_t n; memcpy(&n, p, sizeof n); return n; }

// The TLV length is a native-endian uint32 at byte 1, with no struct padding.
static int append(struct bytes *b, uint8_t type, const void *value, uint32_t length) {
    CHECK(length <= sizeof b->data - 5 && b->size <= sizeof b->data - 5 - length);
    b->data[b->size++] = type;
    memcpy(b->data + b->size, &length, sizeof length); b->size += sizeof length;
    if (length) memcpy(b->data + b->size, value, length);
    b->size += length;
    return 0;
}

static int executable_uuid(uint8_t out[16]) {
    const struct mach_header *header = _dyld_get_image_header(0);
    CHECK(header && header->magic == MH_MAGIC_64);
    const uint8_t *at = (const uint8_t *)header + sizeof(struct mach_header_64);
    size_t remaining = header->sizeofcmds;
    for (uint32_t i = 0; i < header->ncmds; ++i) {
        CHECK(remaining >= sizeof(struct load_command));
        const struct load_command *command = (const void *)at;
        CHECK(command->cmdsize >= sizeof *command && command->cmdsize <= remaining);
        if (command->cmd == LC_UUID) {
            CHECK(command->cmdsize >= sizeof(struct uuid_command));
            memcpy(out, ((const struct uuid_command *)command)->uuid, 16);
            return 0;
        }
        remaining -= command->cmdsize;
        at += command->cmdsize;
    }
    CHECK(0 && "executable has no LC_UUID");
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

// Keep all result bytes except the per-client UUID. Do not erase attribution
// differences or synthesize a route to make the comparisons match.
static int normalize(const struct bytes *result, const uint8_t id[16], unsigned loopback,
                     int multipath, struct bytes *out) {
    unsigned saw_id = 0, saw_flags = 0, saw_interface = 0, options = 0;
    out->size = 0;
    for (size_t at = 0; at < result->size;) {
        CHECK(result->size - at >= 5);
        uint8_t type = result->data[at];
        uint32_t length = u32(result->data + at + 1);
        CHECK(length <= result->size - at - 5);
        const uint8_t *value = result->data + at + 5;
        if (type == 1) {
            CHECK(length == 16 && !memcmp(value, id, 16));
            ++saw_id;
        } else {
            CHECK(append(out, type, value, length) == 0);
        }
        if (type == 7) {
            CHECK(length == 4 && (u32(value) & 0x23) == 0x23); // local, direct, satisfied
            ++saw_flags;
        } else if (type == 5) {
            CHECK(length == 4 && u32(value) == loopback);
            ++saw_interface;
        } else if (type == 9) {
            CHECK(length == 24);
            if (!options) CHECK(u32(value) == loopback);
            ++options;
        }
        at += 5 + length;
    }
    CHECK(saw_id == 1 && saw_flags == 1 && saw_interface == 1);
    CHECK(multipath ? options > 0 : options == 0);
    return 0;
}

static int query(int fd, const char *label, const struct bytes *identity,
                 unsigned loopback, uint32_t first_flags, uint32_t last_flags,
                 struct bytes *canonical) {
    struct bytes parameters = *identity, copied = {0}, result = {0}, actual = {0};
    // necp_client_endpoint is the 28-byte sockaddr union; IPv4 uses its first 16.
    const uint8_t endpoint[28] = {16, AF_INET, 0, 80, 127, 0, 0, 1};
    CHECK(append(&parameters, RemoteEndpoint, endpoint, sizeof endpoint) == 0);
    CHECK(append(&parameters, Flags, &first_flags, sizeof first_flags) == 0);
    CHECK(append(&parameters, Flags, &last_flags, sizeof last_flags) == 0);
    const pid_t pid = getpid();
    const uid_t uid = getuid(), euid = geteuid();
    uint8_t id[16];
    printf("NECP delegation: %s begin\n", label);
    fflush(stdout);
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
    CHECK(getpid() == pid && getuid() == uid && geteuid() == euid);
    printf("NECP delegation: %s copied unchanged; loopback and trailing flags verified\n", label);
    return 0;
}

int main(void) {
    _Static_assert(sizeof(pid_t) == 4 && sizeof(uid_t) == 4, "Darwin PID/UID ABI");
    unsigned loopback;
    CHECK(loopback_index(&loopback) == 0);
    uint8_t self_uuid[16], foreign_uuid[20] = {0};
    CHECK(executable_uuid(self_uuid) == 0);
    memcpy(foreign_uuid, self_uuid, 16);
    foreign_uuid[0] ^= 0x80;
    const uint32_t self_pid = (uint32_t)getpid(), foreign_pid = self_pid ^ 0x40000000u;
    const uint32_t self_uid = (uint32_t)getuid(), foreign_uid = self_uid ^ 0x40000000u;
    uint8_t foreign_pid_long[8], foreign_uid_long[8];
    memcpy(foreign_pid_long, &foreign_pid, 4); memset(foreign_pid_long + 4, 0x91, 4);
    memcpy(foreign_uid_long, &foreign_uid, 4); memset(foreign_uid_long + 4, 0x72, 4);
    memset(foreign_uuid + 16, 0x53, 4);
    int fd = necp_open(0);
    CHECK(fd >= 0);
    struct bytes empty = {0}, plain = {0}, multipath = {0};
    CHECK(query(fd, "baseline-plain", &empty, loopback, 1, 0, &plain) == 0);
    CHECK(query(fd, "baseline-multipath", &empty, loopback, 0, 1, &multipath) == 0);
    CHECK(plain.size != multipath.size || memcmp(plain.data, multipath.data, plain.size));

    // PID goes first so an unfixed runner reproduces the observed process
    // identity boundary before reaching the separate UUID identity cases.
    const uint8_t types[] = {Pid, Uid, Application, RealApplication};
    const char *labels[] = {"pid", "uid", "application", "real-application"};
    const void *values[] = {&foreign_pid, &foreign_uid, foreign_uuid, foreign_uuid};
    const uint32_t sizes[] = {4, 4, 16, 16};
    for (unsigned i = 0; i < sizeof types; ++i) {
        struct bytes one = {0};
        CHECK(append(&one, types[i], values[i], sizes[i]) == 0);
        CHECK(query(fd, labels[i], &one, loopback, 0, 1, &multipath) == 0);
    }
    struct bytes all = {0}, short_values = {0}, zero_values = {0}, long_values = {0}, duplicate = {0};
    const void *long_data[] = {foreign_pid_long, foreign_uid_long, foreign_uuid, foreign_uuid};
    const void *self_data[] = {&self_pid, &self_uid, self_uuid, self_uuid};
    for (unsigned i = 0; i < sizeof types; ++i) {
        CHECK(append(&all, types[i], values[i], sizes[i]) == 0);
        CHECK(append(&short_values, types[i], values[i], sizes[i] - 1) == 0);
        CHECK(append(&zero_values, types[i], NULL, 0) == 0);
        CHECK(append(&long_values, types[i], long_data[i], sizes[i] + 4) == 0);
        CHECK(append(&duplicate, types[i], values[i], sizes[i]) == 0);
        CHECK(append(&duplicate, types[i], self_data[i], sizes[i]) == 0);
        CHECK(append(&duplicate, types[i], values[i], sizes[i]) == 0);
    }
    CHECK(query(fd, "all-foreign", &all, loopback, 0, 1, &multipath) == 0);
    CHECK(query(fd, "short-values", &short_values, loopback, 0, 1, &multipath) == 0);
    CHECK(query(fd, "zero-values", &zero_values, loopback, 0, 1, &multipath) == 0);
    CHECK(query(fd, "long-values", &long_values, loopback, 0, 1, &multipath) == 0);
    CHECK(query(fd, "duplicates", &duplicate, loopback, 0, 1, &multipath) == 0);
    CHECK(query(fd, "duplicates-final-flags-zero", &duplicate, loopback, 1, 0, &plain) == 0);
    CHECK(close(fd) == 0);
    puts("NECP delegation: policy identities preserved, short values and duplicates parsed, real loopback unchanged, trailing flags effective");
    return 0;
}
