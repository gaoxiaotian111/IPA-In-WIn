// com.apple.dnssd.service: the XPC half of mDNSResponder, used by the original
// dnssd_getaddrinfo_* client (Network.framework and CFNetwork). The protocol
// follows mDNSResponder-2200.80.16 dnssd_xpc.c and dnssd_server.c. The service
// is a listener in this process, under a name that the host declares. Lookups use the original
// DNSServiceGetAddrInfo, whose socket ends at the Windows DNS client.
// HTTPS and SVCB records are reported as absent, because the Windows 10 DNS
// client does not return them.
#import <Foundation/Foundation.h>
#include <dispatch/dispatch.h>
#include <dns_sd.h>
#include <netinet/in.h>

#include "service_bridge.h"

extern uint64_t ipa_bridge(uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2);

// The iOS SDK has no xpc headers.
typedef NSObject *Object;
typedef void (^Handler)(Object);
extern Object xpc_connection_create_mach_service(const char *name, dispatch_queue_t queue, uint64_t flags) NS_RETURNS_RETAINED;
extern void xpc_connection_set_event_handler(Object connection, Handler handler);
extern void xpc_connection_set_target_queue(Object connection, dispatch_queue_t queue);
extern void xpc_connection_resume(Object connection);
extern void xpc_connection_send_message(Object connection, Object message);
extern const void *xpc_get_type(Object object);
extern Object xpc_dictionary_create(const char *const *keys, const void *values, size_t count) NS_RETURNS_RETAINED;
extern Object xpc_dictionary_create_reply(Object message) NS_RETURNS_RETAINED;
extern Object xpc_dictionary_get_value(Object dictionary, const char *key);
extern const char *xpc_dictionary_get_string(Object dictionary, const char *key);
extern uint64_t xpc_dictionary_get_uint64(Object dictionary, const char *key);
extern bool xpc_dictionary_get_bool(Object dictionary, const char *key);
extern void xpc_dictionary_set_value(Object dictionary, const char *key, Object value);
extern void xpc_dictionary_set_string(Object dictionary, const char *key, const char *value);
extern void xpc_dictionary_set_uint64(Object dictionary, const char *key, uint64_t value);
extern void xpc_dictionary_set_int64(Object dictionary, const char *key, int64_t value);
extern void xpc_dictionary_set_data(Object dictionary, const char *key, const void *bytes, size_t size);
extern Object xpc_array_create(const void *objects, size_t count) NS_RETURNS_RETAINED;
extern void xpc_array_append_value(Object array, Object value);
extern size_t xpc_array_get_count(Object array);
extern const char _xpc_type_dictionary, _xpc_type_connection;

static void unsupported(const char *what) { ipa_bridge(2, (uintptr_t)[@"com.apple.dnssd.service " stringByAppendingString:@(what)].UTF8String, 0, 0); }

// One getaddrinfo command. Used on the queue of the service.
@interface IPANameRequest : NSObject {
@public
    DNSServiceRef lookup;
    uint64_t identifier;
    Object __weak peer;
    Object results;
}
@end
@implementation IPANameRequest
- (void)dealloc { if (lookup) DNSServiceRefDeallocate(lookup); }
@end

static dispatch_queue_t service_queue(void) {
    static dispatch_queue_t queue;
    static dispatch_once_t once;
    dispatch_once(&once, ^{ queue = dispatch_queue_create("com.apple.dnssd.service", DISPATCH_QUEUE_SERIAL); });
    return queue;
}
static void add_result(IPANameRequest *request, const char *name, uint16_t type, int32_t error, DNSServiceFlags flags, uint32_t interface, const void *bytes, size_t size) {
    Object result = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_string(result, "rname", name);
    xpc_dictionary_set_uint64(result, "rtype", type);
    xpc_dictionary_set_uint64(result, "rclass", kDNSServiceClass_IN);
    xpc_dictionary_set_data(result, "rdata", bytes ? bytes : "", bytes ? size : 0);
    xpc_dictionary_set_int64(result, "error", error);
    xpc_dictionary_set_uint64(result, "flags", flags);
    xpc_dictionary_set_uint64(result, "interface_index", interface);
    xpc_dictionary_set_uint64(result, "rprotocol", 1); // a plain query
    if (!request->results) request->results = xpc_array_create(NULL, 0);
    xpc_array_append_value(request->results, result);
}
static void flush(IPANameRequest *request) {
    Object peer = request->peer;
    if (!request->results || !peer) return;
    Object message = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(message, "id", request->identifier);
    xpc_dictionary_set_int64(message, "error", 0);
    xpc_dictionary_set_value(message, "results", request->results);
    request->results = nil;
    xpc_connection_send_message(peer, message);
}
static void found(DNSServiceRef ref, DNSServiceFlags flags, uint32_t interface, DNSServiceErrorType error, const char *name,
                  const struct sockaddr *address, uint32_t ttl, void *context) {
    @autoreleasepool {
        IPANameRequest *request = (__bridge IPANameRequest *)context;
        const bool v6 = address && address->sa_family == AF_INET6;
        const void *bytes = !address ? NULL : v6 ? (const void *)&((const struct sockaddr_in6 *)address)->sin6_addr
                                                 : (const void *)&((const struct sockaddr_in *)address)->sin_addr;
        // Any failure means that there is no usable address. The client knows only this one.
        add_result(request, name, v6 ? kDNSServiceType_AAAA : kDNSServiceType_A, error ? kDNSServiceErr_NoSuchRecord : 0,
                   error ? 0 : flags & kDNSServiceFlagsAdd, interface, error ? NULL : bytes, v6 ? 16 : 4);
        if (!(flags & kDNSServiceFlagsMoreComing)) flush(request);
    }
}

static int32_t start(NSMutableDictionary<NSNumber *, IPANameRequest *> *requests, Object peer, uint64_t identifier, Object parameters) {
    const char *host = parameters ? xpc_dictionary_get_string(parameters, "hostname") : NULL;
    if (!host || requests[@(identifier)]) return kDNSServiceErr_BadParam;
    Object resolvers = xpc_dictionary_get_value(parameters, "resolver_uuids");
    if (resolvers && xpc_array_get_count(resolvers)) unsupported("custom resolvers");
    if (xpc_dictionary_get_bool(parameters, "need_encryption")) unsupported("encrypted lookups");
    if (xpc_dictionary_get_value(parameters, "validation_data")) unsupported("DNSSEC validation data");
    IPANameRequest *request = [IPANameRequest new];
    request->identifier = identifier;
    request->peer = peer;
    // Every command has a connection of its own here. The server does not read
    // bit 30 of a request, and aliases only fill the optional cname list.
    const DNSServiceFlags ignored = kDNSServiceFlagsShareConnection | 0x40000000 | kDNSServiceFlagsReturnIntermediates;
    const int32_t error = DNSServiceGetAddrInfo(&request->lookup, (DNSServiceFlags)xpc_dictionary_get_uint64(parameters, "flags") & ~ignored,
        (uint32_t)xpc_dictionary_get_uint64(parameters, "interface_index"), (DNSServiceProtocol)xpc_dictionary_get_uint64(parameters, "protocols"),
        host, found, (__bridge void *)request);
    if (error) return error;
    requests[@(identifier)] = request;
    const char *scheme = xpc_dictionary_get_string(parameters, "service_scheme");
    if (scheme) {
        const bool https = !strcasecmp(scheme, "_443._https");
        NSString *name = https ? @(host) : [NSString stringWithFormat:@"%s.%s", scheme, host];
        add_result(request, name.UTF8String, https ? kDNSServiceType_HTTPS : kDNSServiceType_SVCB, kDNSServiceErr_NoSuchRecord, 0, 0, NULL, 0);
    }
    return DNSServiceSetDispatchQueue(request->lookup, service_queue());
}

static void accept_peer(Object peer) {
    NSMutableDictionary<NSNumber *, IPANameRequest *> *requests = [NSMutableDictionary new];
    Object __weak weak = peer;
    xpc_connection_set_target_queue(peer, service_queue());
    xpc_connection_set_event_handler(peer, ^(Object message) {
        Object strong = weak;
        if (xpc_get_type(message) != &_xpc_type_dictionary || !strong) { [requests removeAllObjects]; return; }
        const char *command = xpc_dictionary_get_string(message, "command");
        const uint64_t identifier = xpc_dictionary_get_uint64(message, "id");
        int32_t error = 0;
        if (command && !strcmp(command, "getaddrinfo")) error = start(requests, strong, identifier, xpc_dictionary_get_value(message, "params"));
        else if (command && !strcmp(command, "stop")) [requests removeObjectForKey:@(identifier)];
        else unsupported(command ? command : "message without a command");
        Object reply = xpc_dictionary_create_reply(message);
        if (reply) {
            xpc_dictionary_set_int64(reply, "error", error);
            xpc_connection_send_message(strong, reply);
        }
    });
    xpc_connection_resume(peer);
}

void ipa_install_name_service(void) {
    static Object listener;
    static const char name[] = "com.apple.dnssd.service";
    if (listener || !ipa_bridge(IPAServiceDeclare, (uintptr_t)name, 0, 0)) return; // no network: the service does not exist
    listener = xpc_connection_create_mach_service(name, service_queue(), 1); // XPC_CONNECTION_MACH_SERVICE_LISTENER
    xpc_connection_set_event_handler(listener, ^(Object peer) {
        if (xpc_get_type(peer) == &_xpc_type_connection) accept_peer(peer);
    });
    xpc_connection_resume(listener);
}
