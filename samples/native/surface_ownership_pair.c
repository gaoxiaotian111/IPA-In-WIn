// 21D61 IOSurface selector 44 resolves a task identity token before applying
// the ownership-transfer privilege check. A live foreign task is denied to
// this ordinary app; a token whose process exited no longer resolves.
// Build twice and run the server with --client-app CLIENT -- serve.
#include <IOSurface/IOSurfaceRef.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern kern_return_t bootstrap_register(mach_port_t, char *, mach_port_t);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);
extern kern_return_t task_create_identity_token(task_t, mach_port_t *);
extern kern_return_t IOSurfaceSetOwnershipIdentity(IOSurfaceRef, mach_port_t, int, unsigned);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "surface ownership pair pid=%d line %d: %s\n", getpid(), __LINE__, #x); return 1; \
} } while (0)

enum { MessageBase = 8200, Hello = 1, ExitOwner = 2, AllocBytes = 16384, LedgerCount = 16 };
static char service[] = "dev.ipaworkbench.surface-ownership-pair";
static const mach_msg_option_t receive_audit = MACH_RCV_MSG | MACH_RCV_TIMEOUT |
    MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);

struct stage_message { mach_msg_header_t header; audit_token_t sender; };
struct token_message {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t token;
    audit_token_t sender;
};
struct ledgers { int64_t values[LedgerCount]; };

static int same_peer(audit_token_t payload, const mach_msg_audit_trailer_t *trailer) {
    return trailer->msgh_trailer_size == sizeof(*trailer) && payload.val[5] != (unsigned)getpid() &&
           !memcmp(&payload, &trailer->msgh_audit, sizeof(payload));
}

static int token_ref_is_one(mach_port_t token) {
    mach_port_urefs_t count = 0;
    mach_port_type_t type = 0;
    return mach_port_get_refs(mach_task_self(), token, MACH_PORT_RIGHT_SEND, &count) == KERN_SUCCESS &&
           count == 1 && mach_port_type(mach_task_self(), token, &type) == KERN_SUCCESS &&
           type == MACH_PORT_TYPE_SEND;
}

static int snapshot(task_t task, struct ledgers *ledgers) {
    task_vm_info_data_t info;
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    CHECK(task_info(task, TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS &&
          count >= TASK_VM_INFO_REV3_COUNT);
    memcpy(ledgers->values, &info.ledger_tag_network_nonvolatile, sizeof(ledgers->values));
    return 0;
}

static int send_stage(mach_port_t remote, mach_port_t local, int phase, audit_token_t self) {
    struct stage_message message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(local ? MACH_MSG_TYPE_COPY_SEND : MACH_MSG_TYPE_MOVE_SEND_ONCE,
                                             local ? MACH_MSG_TYPE_MAKE_SEND_ONCE : 0),
                   .msgh_size = sizeof(message), .msgh_remote_port = remote,
                   .msgh_local_port = local, .msgh_id = MessageBase + phase},
        .sender = self
    };
    CHECK(mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(message),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    return 0;
}

static int receive_stage(mach_port_t local, int phase, int wants_reply,
                         audit_token_t *peer, mach_port_t *reply) {
    struct { struct stage_message message; mach_msg_audit_trailer_t trailer; } received = {0};
    CHECK(mach_msg(&received.message.header, receive_audit, 0, sizeof(received),
                   local, 5000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(received.message.header.msgh_size == sizeof(received.message) &&
          received.message.header.msgh_id == MessageBase + phase &&
          received.message.header.msgh_local_port == local &&
          !(received.message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX));
    CHECK(MACH_MSGH_BITS_REMOTE(received.message.header.msgh_bits) ==
          (wants_reply ? MACH_MSG_TYPE_PORT_SEND_ONCE : 0));
    CHECK(same_peer(received.message.sender, &received.trailer));
    CHECK(!peer->val[5] || !memcmp(peer, &received.message.sender, sizeof(*peer)));
    *peer = received.message.sender;
    if (reply) *reply = received.message.header.msgh_remote_port;
    return 0;
}

static IOSurfaceRef create_pixels(void) {
    const void *keys[] = {kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement,
                         kIOSurfaceBytesPerRow, kIOSurfaceAllocSize};
    const int64_t sizes[] = {37, 19, 4, 256, AllocBytes};
    const void *values[5];
    for (unsigned i = 0; i < 5; ++i) values[i] = CFNumberCreate(NULL, kCFNumberSInt64Type, &sizes[i]);
    CFDictionaryRef properties = CFDictionaryCreate(NULL, keys, values, 5,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (unsigned i = 0; i < 5; ++i) CFRelease(values[i]);
    IOSurfaceRef surface = IOSurfaceCreate(properties);
    CFRelease(properties);
    return surface;
}

static int serve(mach_port_t bootstrap, audit_token_t self) {
    const task_t task = mach_task_self();
    mach_port_t token = MACH_PORT_NULL, local = MACH_PORT_NULL;
    CHECK(task_create_identity_token(task, &token) == KERN_SUCCESS && token_ref_is_one(token));
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &local) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(task, local, local, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK(bootstrap_register(bootstrap, service, local) == KERN_SUCCESS);
    audit_token_t peer = {0};
    mach_port_t reply = MACH_PORT_NULL;
    CHECK(receive_stage(local, Hello, 1, &peer, &reply) == 0);
    struct token_message message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof(message), .msgh_remote_port = reply, .msgh_id = MessageBase + Hello},
        .body = {.msgh_descriptor_count = 1},
        .token = {.name = token, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
        .sender = self
    };
    CHECK(mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(message),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(receive_stage(local, ExitOwner, 1, &peer, &reply) == 0 && token_ref_is_one(token));
    CHECK(send_stage(reply, MACH_PORT_NULL, ExitOwner, self) == 0);
    printf("surface ownership pair server: pid=%u peer=%u exiting after live-token check\n", self.val[5], peer.val[5]);
    // Retain the registration until normal task exit; the client's bootstrap
    // lookup observes that exit before it attempts to resolve the stale token.
    return 0;
}

static int call(mach_port_t bootstrap, audit_token_t self) {
    const task_t task = mach_task_self();
    mach_port_t remote = MACH_PORT_NULL, local = MACH_PORT_NULL;
    int status = 1102; // BOOTSTRAP_UNKNOWN_SERVICE
    for (unsigned attempt = 0; attempt < 1000 && status == 1102; ++attempt) {
        status = bootstrap_look_up(bootstrap, service, &remote);
        if (status == 1102) usleep(10000);
    }
    CHECK(status == KERN_SUCCESS && remote != MACH_PORT_NULL);
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &local) == KERN_SUCCESS);
    CHECK(send_stage(remote, local, Hello, self) == 0);
    struct { struct token_message message; mach_msg_audit_trailer_t trailer; } received = {0};
    CHECK(mach_msg(&received.message.header, receive_audit, 0, sizeof(received),
                   local, 5000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(received.message.header.msgh_size == sizeof(received.message) &&
          received.message.header.msgh_id == MessageBase + Hello &&
          received.message.header.msgh_local_port == local &&
          (received.message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX));
    CHECK(received.message.body.msgh_descriptor_count == 1 &&
          received.message.token.type == MACH_MSG_PORT_DESCRIPTOR &&
          received.message.token.disposition == MACH_MSG_TYPE_PORT_SEND &&
          same_peer(received.message.sender, &received.trailer));
    audit_token_t peer = received.message.sender;
    const mach_port_t foreign_token = received.message.token.name;
    CHECK(token_ref_is_one(foreign_token));
    mach_port_t self_token = MACH_PORT_NULL;
    CHECK(task_create_identity_token(task, &self_token) == KERN_SUCCESS && token_ref_is_one(self_token));
    IOSurfaceRef surface = create_pixels();
    CHECK(surface != NULL && IOSurfaceGetAllocSize(surface) == AllocBytes);
    CHECK(IOSurfaceLock(surface, 0, NULL) == KERN_SUCCESS);
    void *pixels = IOSurfaceGetBaseAddress(surface);
    CHECK(pixels != NULL);
    memset(pixels, 0x57, AllocBytes);
    CHECK(IOSurfaceUnlock(surface, 0, NULL) == KERN_SUCCESS);
    struct ledgers before, expected, after;
    CHECK(snapshot(task, &before) == 0);
    CHECK(IOSurfaceSetOwnershipIdentity(surface, self_token, 3, 0) == KERN_SUCCESS);
    expected = before;
    expected.values[4] += AllocBytes; // ledger_tag_media_footprint
    CHECK(snapshot(task, &after) == 0 && !memcmp(&expected, &after, sizeof(expected)));
    CHECK(token_ref_is_one(self_token) && token_ref_is_one(foreign_token));

    CHECK(IOSurfaceSetOwnershipIdentity(surface, foreign_token, 4, 0) == KERN_NO_ACCESS);
    CHECK(snapshot(task, &after) == 0 && !memcmp(&expected, &after, sizeof(expected)));
    CHECK(token_ref_is_one(self_token) && token_ref_is_one(foreign_token));
    CHECK(send_stage(remote, local, ExitOwner, self) == 0);
    CHECK(receive_stage(local, ExitOwner, 0, &peer, NULL) == 0);
    int owner_gone = 0;
    for (unsigned attempt = 0; attempt < 1000; ++attempt) {
        mach_port_t another = MACH_PORT_NULL;
        status = bootstrap_look_up(bootstrap, service, &another);
        if (status == 1102 && another == MACH_PORT_NULL) { owner_gone = 1; break; }
        CHECK(status == KERN_SUCCESS && another != MACH_PORT_NULL);
        CHECK(mach_port_deallocate(task, another) == KERN_SUCCESS);
        usleep(10000);
    }
    CHECK(owner_gone && token_ref_is_one(foreign_token));
    CHECK((uint32_t)IOSurfaceSetOwnershipIdentity(surface, foreign_token, 4, 0) == UINT32_C(0xe00002c2));
    CHECK(snapshot(task, &after) == 0 && !memcmp(&expected, &after, sizeof(expected)));
    CHECK(token_ref_is_one(self_token) && token_ref_is_one(foreign_token));
    CHECK(mach_port_deallocate(task, foreign_token) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, self_token) == KERN_SUCCESS);
    CFRelease(surface);
    CHECK(mach_port_destroy(task, local) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, remote) == KERN_SUCCESS);
    printf("surface ownership pair client: pid=%u peer=%u live foreign=8 exited foreign=0xe00002c2\n",
           self.val[5], peer.val[5]);
    puts("surface ownership pair: live and exited foreign identities preserve self ledgers and token references");
    return 0;
}

int main(int argc, char **argv) {
    mach_port_t bootstrap = MACH_PORT_NULL;
    audit_token_t self;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    CHECK(task_get_bootstrap_port(mach_task_self(), &bootstrap) == KERN_SUCCESS);
    CHECK(task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&self, &count) == KERN_SUCCESS &&
          count == TASK_AUDIT_TOKEN_COUNT && self.val[5] == (unsigned)getpid());
    int result = argc == 2 && !strcmp(argv[1], "serve") ? serve(bootstrap, self) : call(bootstrap, self);
    CHECK(mach_port_deallocate(mach_task_self(), bootstrap) == KERN_SUCCESS);
    return result;
}
