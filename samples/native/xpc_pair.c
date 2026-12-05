#include <dispatch/dispatch.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// The 16.5 SDK exports these libxpc entry points through libSystem.tbd.
typedef struct _xpc_object_s *xpc_object_t;
typedef xpc_object_t xpc_connection_t;
typedef const struct _xpc_type_s *xpc_type_t;
extern const struct _xpc_type_s _xpc_type_connection, _xpc_type_dictionary;
#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1ULL << 0)
extern xpc_connection_t xpc_connection_create_mach_service(const char *, dispatch_queue_t, uint64_t);
extern void xpc_connection_set_event_handler(xpc_connection_t, void (^)(xpc_object_t));
extern void xpc_connection_resume(xpc_connection_t);
extern void xpc_connection_send_message(xpc_connection_t, xpc_object_t);
extern xpc_object_t xpc_connection_send_message_with_reply_sync(xpc_connection_t, xpc_object_t);
extern xpc_type_t xpc_get_type(xpc_object_t);
extern xpc_object_t xpc_dictionary_create(const char *const *, const xpc_object_t *, size_t);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t);
extern int64_t xpc_dictionary_get_int64(xpc_object_t, const char *);
extern void xpc_dictionary_set_int64(xpc_object_t, const char *, int64_t);
extern void xpc_release(xpc_object_t);
extern char *xpc_copy_description(xpc_object_t);

static const char service[] = "dev.ipaworkbench.xpc-pair";
static void serve(void) {
    xpc_connection_t listener = xpc_connection_create_mach_service(service, NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
        if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
        xpc_connection_set_event_handler(peer, ^(xpc_object_t req) {
            if (xpc_get_type(req) != XPC_TYPE_DICTIONARY) return;
            xpc_object_t reply = xpc_dictionary_create_reply(req);
            int64_t value = xpc_dictionary_get_int64(req, "value");
            if (!reply || value != 41) _exit(5);
            xpc_dictionary_set_int64(reply, "value", value + 1);
            xpc_dictionary_set_int64(reply, "pid", getpid());
            printf("server pid=%d received %lld\n", getpid(), (long long)value);
            fflush(stdout);
            xpc_connection_send_message(peer, reply);
            xpc_release(reply);
        });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
    dispatch_main();
}
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "serve")) serve();
    xpc_connection_t client = xpc_connection_create_mach_service(service, NULL, 0);
    xpc_connection_set_event_handler(client, ^(xpc_object_t event) {(void)event;});
    xpc_connection_resume(client);
    xpc_object_t req = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(req, "value", 41);
    xpc_object_t reply = xpc_connection_send_message_with_reply_sync(client, req);
    xpc_release(req);
    if (xpc_get_type(reply) != XPC_TYPE_DICTIONARY) {
        char *message = xpc_copy_description(reply);
        fprintf(stderr, "reply error %s\n", message);
        free(message);
        xpc_release(reply);
        xpc_release(client);
        return 3;
    }
    int64_t got = xpc_dictionary_get_int64(reply, "value"), pid = xpc_dictionary_get_int64(reply, "pid");
    xpc_release(reply);
    xpc_release(client);
    printf("client received %lld peer=%lld\n", (long long)got, (long long)pid);
    return got != 42 || pid <= 0 || pid == getpid();
}
