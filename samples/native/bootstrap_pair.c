#include <mach/mach.h>
#include <mach/mach_voucher.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

extern kern_return_t bootstrap_register(mach_port_t, char *, mach_port_t);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);

static char service[] = "dev.ipaworkbench.pair";
static const mach_msg_option_t receive_audit = MACH_RCV_MSG | MACH_RCV_TIMEOUT |
    MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);

struct request {
    mach_msg_header_t h;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t service;
    mach_msg_port_descriptor_t inbox;
    audit_token_t sender;
};
struct response { mach_msg_header_t h; audit_token_t sender; };

static int same_peer(audit_token_t payload, const mach_msg_audit_trailer_t *trailer) {
    return trailer->msgh_trailer_size == sizeof(*trailer) && payload.val[5] != (unsigned)getpid() &&
           !memcmp(&payload, &trailer->msgh_audit, sizeof(payload));
}

// bank/bank_types.h proc_persona_info, persona_token and BANK_* commands.
struct bank_identity {
    uint64_t unique_pid;
    int32_t pid;
    uint32_t flags, version, persona, uid, gid;
    uint8_t uuid[16];
};
static int inspect_bank(mach_port_t voucher, uint32_t holder, audit_token_t forwarder) {
    uint32_t pid = 0, size = 3;
    if (mach_voucher_attr_command(voucher, 3, 1, NULL, 0, (uint8_t*)&pid, &size) != KERN_NO_SPACE) return 0;
    size = sizeof(pid);
    if (mach_voucher_attr_command(voucher, 3, 1, NULL, 0, (uint8_t*)&pid, &size) || size != sizeof(pid) || pid != holder) return 0;
    struct bank_identity identities[2] = {0};
    size = sizeof(identities);
    if (mach_voucher_attr_command(voucher, 3, 2, NULL, 0, (uint8_t*)identities, &size) || size != sizeof(identities)) return 0;
    for (int i = 0; i < 2; ++i)
        if (identities[i].pid != (int32_t)forwarder.val[5] || identities[i].version != forwarder.val[7] ||
            identities[i].uid != forwarder.val[3] || identities[i].gid != forwarder.val[4] ||
            identities[i].persona != UINT32_MAX || identities[i].flags) return 0;
    uint32_t persona = 0, adoption = UINT32_MAX;
    size = sizeof(persona);
    if (mach_voucher_attr_command(voucher, 3, 3, NULL, 0, (uint8_t*)&persona, &size) || persona != UINT32_MAX) return 0;
    size = sizeof(adoption);
    return mach_voucher_attr_command(voucher, 3, 4, NULL, 0, (uint8_t*)&adoption, &size) == 0 && adoption == 0;
}

static int check_bank(mach_port_t voucher, uint32_t holder, audit_token_t forwarder) {
    // COPY keeps the cross-process BANK_ACCOUNT, including originator and
    // proximate identities. It must not redeem it as the copying task.
    const uint32_t keys[] = {MACH_VOUCHER_ATTR_KEY_BANK, UINT32_MAX};
    for (unsigned i = 0; i < 2; ++i) {
        uint32_t recipe[] = {keys[i], MACH_VOUCHER_ATTR_COPY, voucher, 0};
        mach_port_t copy;
        if (host_create_mach_voucher(mach_host_self(), (uint8_t *)recipe, sizeof(recipe), &copy) ||
            copy != voucher || !inspect_bank(copy, holder, forwarder) ||
            mach_port_deallocate(mach_task_self(), copy)) return 0;
    }
    return inspect_bank(voucher, holder, forwarder);
}

static int serve(mach_port_t bp, audit_token_t self) {
    mach_port_t local, spare;
    // Reserve names in this space so the incoming descriptor requires translation.
    for (int i = 0; i < 16; ++i)
        if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &spare)) return 10;
    if (mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &local) ||
        mach_port_insert_right(mach_task_self(), local, local, MACH_MSG_TYPE_MAKE_SEND) ||
        bootstrap_register(bp, service, local)) return 11;
    struct { struct request request; mach_msg_audit_trailer_t trailer; } received = {0};
    if (mach_msg(&received.request.h, receive_audit | MACH_RCV_VOUCHER, 0, sizeof(received), local, 10000, 0)) return 12;
    const struct request *r = &received.request;
    if (r->h.msgh_local_port != local || r->h.msgh_id != 301 || r->body.msgh_descriptor_count != 2 ||
        r->service.name != local || r->service.disposition != MACH_MSG_TYPE_PORT_SEND ||
        MACH_MSGH_BITS_REMOTE(r->h.msgh_bits) != MACH_MSG_TYPE_PORT_SEND_ONCE ||
        !same_peer(r->sender, &received.trailer)) return 13;
    if (!check_bank(r->h.msgh_voucher_port, r->sender.val[5], r->sender)) return 16;
    mach_port_context_t context = 1;
    struct { mach_msg_header_t h; mach_msg_trailer_t trailer; } queued = {0};
    if (r->inbox.disposition != MACH_MSG_TYPE_PORT_RECEIVE ||
        mach_port_get_context(mach_task_self(), r->inbox.name, &context) || context ||
        mach_msg(&queued.h, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(queued), r->inbox.name, 1000, 0) ||
        queued.h.msgh_id != 303 || queued.h.msgh_local_port != r->inbox.name) return 17;
    struct response reply = {.h = {.msgh_bits = MACH_MSGH_BITS_SET(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0, MACH_MSG_TYPE_MOVE_SEND, 0),
        .msgh_voucher_port = r->h.msgh_voucher_port, .msgh_size = sizeof(reply), .msgh_remote_port = r->h.msgh_remote_port,
        .msgh_id = 302}, .sender = self};
    if (mach_msg(&reply.h, MACH_SEND_MSG, sizeof(reply), 0, 0, 0, 0)) return 14;
    if (mach_msg(&reply.h, MACH_SEND_MSG, sizeof(reply), 0, 0, 0, 0) != MACH_SEND_INVALID_DEST) return 15;
    printf("server pid=%u peer=%u receive=%u reply consumed\n", self.val[5], r->sender.val[5], local);
    return 0;
}

static int call(mach_port_t bp, audit_token_t self) {
    mach_port_t remote = 0, local = 0;
    int status = 1102; // bootstrap.h BOOTSTRAP_UNKNOWN_SERVICE
    for (int i = 0; i < 1000 && status == 1102; ++i) {
        status = bootstrap_look_up(bp, service, &remote);
        if (status == 1102) usleep(10000);
    }
    if (status || mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &local)) return 20;
    mach_port_t voucher;
    uint32_t recipe[] = {MACH_VOUCHER_ATTR_KEY_BANK, 610, 0, 0};
    if (host_create_mach_voucher(mach_host_self(), (uint8_t*)recipe, sizeof(recipe), &voucher)) return 25;
    mach_port_t inbox, set;
    mach_port_options_t options = {.flags = MPO_CONTEXT_AS_GUARD | MPO_STRICT | MPO_INSERT_SEND_RIGHT};
    if (mach_port_construct(mach_task_self(), &options, 7501, &inbox) ||
        mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &set) ||
        mach_port_insert_member(mach_task_self(), inbox, set)) return 27;
    mach_msg_header_t queued = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_COPY_SEND, 0),
        .msgh_size = sizeof(queued), .msgh_remote_port = inbox, .msgh_id = 303};
    if (mach_msg(&queued, MACH_SEND_MSG, sizeof(queued), 0, 0, 0, 0)) return 28;
    struct request request = {
        .h = {.msgh_bits = MACH_MSGH_BITS_SET(MACH_MSG_TYPE_COPY_SEND, MACH_MSG_TYPE_MAKE_SEND_ONCE,
                                               MACH_MSG_TYPE_MOVE_SEND, MACH_MSGH_BITS_COMPLEX), .msgh_voucher_port = voucher,
              .msgh_remote_port = remote, .msgh_local_port = local, .msgh_size = sizeof(request), .msgh_id = 301},
        .body = {2}, .service = {.name = remote, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
        .inbox = {.name = inbox, .disposition = MACH_MSG_TYPE_MOVE_RECEIVE, .type = MACH_MSG_PORT_DESCRIPTOR},
        .sender = self
    };
    if (mach_msg(&request.h, MACH_SEND_MSG, sizeof(request), 0, 0, 0, 0)) return 21;
    if (mach_msg(&queued, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(queued), set, 0, 0) != MACH_RCV_TIMED_OUT ||
        mach_msg(&queued, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(queued), inbox, 0, 0) != MACH_RCV_INVALID_NAME ||
        mach_port_deallocate(mach_task_self(), inbox)) return 29;
    struct { struct response reply; mach_msg_audit_trailer_t trailer; } received = {0};
    if (mach_msg(&received.reply.h, receive_audit | MACH_RCV_VOUCHER, 0, sizeof(received), local, 10000, 0) ||
        received.reply.h.msgh_id != 302 || received.reply.h.msgh_local_port != local ||
        !same_peer(received.reply.sender, &received.trailer)) return 22;
    if (!check_bank(received.reply.h.msgh_voucher_port, self.val[5], received.reply.sender) ||
        mach_port_deallocate(mach_task_self(), received.reply.h.msgh_voucher_port)) return 26;
    for (int i = 0; i < 1000; ++i) {
        mach_port_t another = 0;
        status = bootstrap_look_up(bp, service, &another);
        if (status == 1102 && !another) {
            printf("client pid=%u peer=%u send=%u service gone\n", self.val[5], received.reply.sender.val[5], remote);
            return 0;
        }
        if (status || mach_port_deallocate(mach_task_self(), another)) return 23;
        usleep(10000);
    }
    return 24;
}

int main(int argc, char **argv) {
    mach_port_t bootstrap;
    audit_token_t self;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_get_bootstrap_port(mach_task_self(), &bootstrap) ||
        task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&self, &count) ||
        self.val[5] != (unsigned)getpid()) return 1;
    return argc == 2 && !strcmp(argv[1], "serve") ? serve(bootstrap, self) : call(bootstrap, self);
}
