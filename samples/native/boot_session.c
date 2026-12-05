// XNU 10002.81.5 kern_sysctl.c registers the read-only bootsessionuuid string.
// IOPMrootDomain::initializeBootSessionUUID generates one uppercase UUID per boot.
#include <dispatch/dispatch.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

typedef struct _xpc_object_s *xpc_object_t;
typedef xpc_object_t xpc_connection_t;
typedef const struct _xpc_type_s *xpc_type_t;
extern const struct _xpc_type_s _xpc_type_connection, _xpc_type_dictionary;
extern xpc_connection_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, unsigned long long);
extern void xpc_connection_set_event_handler(xpc_connection_t, void (^)(xpc_object_t));
extern void xpc_connection_resume(xpc_connection_t);
extern void xpc_connection_send_message(xpc_connection_t, xpc_object_t);
extern xpc_object_t xpc_connection_send_message_with_reply_sync(xpc_connection_t, xpc_object_t);
extern xpc_type_t xpc_get_type(xpc_object_t);
extern xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t);
extern void xpc_dictionary_set_string(xpc_object_t, const char *, const char *);
extern const char *xpc_dictionary_get_string(xpc_object_t, const char *);
extern void xpc_release(xpc_object_t);

static char session[37];
static char sentinel[13];
static const char service[] = "dev.ipaworkbench.boot-session";
static int query(void) {
    size_t length = 0;
    if (sysctlbyname("kern.bootsessionuuid", NULL, &length, NULL, 0) || length != 37) return 1;
    char buffer[40]; memset(buffer, 0x5a, sizeof buffer);
    length = sizeof buffer;
    if (sysctlbyname("kern.bootsessionuuid", buffer, &length, NULL, 0) || length != 37 ||
        buffer[36] || buffer[37] != 0x5a) return 2;
    for (int i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) { if (buffer[i] != '-') return 3; }
        else if (!((buffer[i] >= '0' && buffer[i] <= '9') || (buffer[i] >= 'A' && buffer[i] <= 'F'))) return 4;
    }
    memcpy(session, buffer, 37);
    int mib[3]; size_t count = 3;
    if (sysctlnametomib("kern.bootsessionuuid", mib, &count) || count != 2) return 5;
    length = sizeof buffer;
    if (sysctl(mib, 2, buffer, &length, NULL, 0) || length != 37 || memcmp(buffer, session, 37)) return 6;
    memset(buffer, 0x5a, sizeof buffer); length = 36;
    if (sysctl(mib, 2, buffer, &length, NULL, 0) != -1 || errno != ENOMEM || length != 0) return 7;
    for (size_t i = 0; i < sizeof buffer; ++i) if (buffer[i] != 0x5a) return 8;
    length = sizeof buffer;
    if (sysctl(mib, 2, buffer, &length, "new", 4) != -1 || errno != EPERM || length != sizeof buffer) return 9;
    mib[2] = 1;
    if (sysctl(mib, 3, buffer, &length, NULL, 0) != -1 || errno != EISDIR) return 10;
    length = 37;
    if (sysctl(mib, 2, (void *)1, &length, NULL, 0) != -1 || errno != EFAULT) return 11;
    length = sizeof buffer;
    if (sysctl(mib, 2, buffer, &length, NULL, 0) || memcmp(buffer, session, 37)) return 12;
    length = 0;
    if (sysctlbyname("security.mac.sandbox.sentinel", NULL, &length, NULL, 0) || length != 13) return 13;
    length = sizeof sentinel;
    if (sysctlbyname("security.mac.sandbox.sentinel", sentinel, &length, NULL, 0) ||
        length != 13 || strncmp(sentinel, ".sb-", 4) || sentinel[12]) return 14;
    for (int i = 4; i < 12; ++i)
        if (!((sentinel[i] >= '0' && sentinel[i] <= '9') || (sentinel[i] >= 'a' && sentinel[i] <= 'f'))) return 15;
    int sb_mib[5]; count = 5;
    if (sysctlnametomib("security.mac.sandbox.sentinel", sb_mib, &count) || count != 4) return 16;
    length = sizeof buffer;
    if (sysctl(sb_mib, 4, buffer, &length, NULL, 0) || length != 13 || memcmp(buffer, sentinel, 13)) return 17;
    memset(buffer, 0x5a, sizeof buffer); length = 12;
    if (sysctl(sb_mib, 4, buffer, &length, NULL, 0) != -1 || errno != ENOMEM || length != 0 || buffer[0] != 0x5a) return 18;
    length = sizeof buffer;
    if (sysctl(sb_mib, 4, buffer, &length, "new", 4) != -1 || errno != EPERM) return 19;
    sb_mib[4] = 1;
    if (sysctl(sb_mib, 5, buffer, &length, NULL, 0) != -1 || errno != EISDIR) return 23;
    return 0;
}
int main(int argc, char **argv) {
    int error = query();
    if (error) { printf("boot session query failed at %d errno=%d\n", error, errno); return error; }
    if (argc == 2 && !strcmp(argv[1], "emit")) { printf("%s\n%s\n", session, sentinel); return 0; }
    if (argc == 2 && !strcmp(argv[1], "serve")) {
        xpc_connection_t listener = xpc_connection_create_mach_service(service, NULL, 1);
        xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
            if (xpc_get_type(peer) != &_xpc_type_connection) return;
            xpc_connection_set_event_handler(peer, ^(xpc_object_t request) {
                if (xpc_get_type(request) != &_xpc_type_dictionary) return;
                const char *value = xpc_dictionary_get_string(request, "boot");
                if (!value || strcmp(value, session)) _exit(20);
                value = xpc_dictionary_get_string(request, "sentinel");
                if (!value || strcmp(value, sentinel)) _exit(24);
                xpc_object_t reply = xpc_dictionary_create_reply(request);
                if (!reply) _exit(21);
                xpc_dictionary_set_string(reply, "boot", session);
                xpc_dictionary_set_string(reply, "sentinel", sentinel);
                puts("boot session: server matched client"); fflush(stdout);
                xpc_connection_send_message(peer, reply); xpc_release(reply);
            });
            xpc_connection_resume(peer);
        });
        xpc_connection_resume(listener); dispatch_main();
    }
    xpc_connection_t peer = xpc_connection_create_mach_service(service, NULL, 0);
    xpc_connection_set_event_handler(peer, ^(xpc_object_t event) { (void)event; });
    xpc_connection_resume(peer);
    xpc_object_t request = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(request, "boot", session);
    xpc_dictionary_set_string(request, "sentinel", sentinel);
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(peer, request);
    const char *value = xpc_get_type(reply) == &_xpc_type_dictionary ? xpc_dictionary_get_string(reply, "boot") : NULL;
    int matched = value && !strcmp(value, session);
    value = xpc_get_type(reply) == &_xpc_type_dictionary ? xpc_dictionary_get_string(reply, "sentinel") : NULL;
    matched = matched && value && !strcmp(value, sentinel);
    xpc_release(request); xpc_release(reply); xpc_release(peer);
    if (!matched) return 22;
    puts("boot session and sandbox sentinel: format, MIB, errors and two-task identity verified");
    return 0;
}
