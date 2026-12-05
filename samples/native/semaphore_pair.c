// XNU-10002.81.5 sync_sema.c: only the owner task deactivates a semaphore
// through semaphore_destroy; another task's destroy consumes its send right
// without deactivating the object. Owner task exit calls semaphore_destroy_all.
// Build twice, then run the server with --client-app CLIENT -- serve.
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

extern kern_return_t bootstrap_register(mach_port_t, char *, mach_port_t);
extern kern_return_t bootstrap_look_up(mach_port_t, const char *, mach_port_t *);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "semaphore pair pid=%d line %d: %s\n", getpid(), __LINE__, #x); return 1; \
} } while (0)

enum { MessageBase = 8100, Hello = 1, ClientChecked = 2, ExitOwner = 3 };
static char service[] = "dev.ipaworkbench.semaphore-pair";
static const mach_timespec_t no_wait = {0, 0};
static const mach_msg_option_t receive_audit = MACH_RCV_MSG | MACH_RCV_TIMEOUT |
    MACH_RCV_TRAILER_ELEMENTS(MACH_RCV_TRAILER_AUDIT);

struct stage_message { mach_msg_header_t header; audit_token_t sender; };
struct semaphore_message {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t semaphore;
    audit_token_t sender;
};

struct exit_wait {
    semaphore_t semaphore;
    _Atomic int started, done;
    kern_return_t result;
};

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static void *wait_for_owner_exit(void *argument) {
    struct exit_wait *wait = argument;
    atomic_store_explicit(&wait->started, 1, memory_order_release);
    wait->result = semaphore_timedwait(wait->semaphore, (mach_timespec_t){5, 0});
    atomic_store_explicit(&wait->done, 1, memory_order_release);
    return NULL;
}

static int confirm_blocked(pthread_t worker, struct exit_wait *wait, uint64_t deadline) {
    for (unsigned attempt = 0; attempt < 1000 && now_ns() < deadline; ++attempt) {
        CHECK(!atomic_load_explicit(&wait->done, memory_order_acquire));
        if (atomic_load_explicit(&wait->started, memory_order_acquire)) {
            thread_basic_info_data_t info;
            mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
            // This is pthread's borrowed thread right; do not deallocate it.
            CHECK(thread_info(pthread_mach_thread_np(worker), THREAD_BASIC_INFO,
                              (thread_info_t)&info, &count) == KERN_SUCCESS && count == THREAD_BASIC_INFO_COUNT);
            if (info.run_state == TH_STATE_WAITING) return 0;
        }
        usleep(1000);
    }
    fprintf(stderr, "semaphore pair: worker never entered a blocking semaphore wait\n");
    return 1;
}

static int same_peer(audit_token_t payload, const mach_msg_audit_trailer_t *trailer) {
    return trailer->msgh_trailer_size == sizeof(*trailer) &&
           payload.val[5] != (unsigned)getpid() &&
           !memcmp(&payload, &trailer->msgh_audit, sizeof(payload));
}

static int send_refs(semaphore_t semaphore, mach_port_urefs_t expected) {
    mach_port_urefs_t count = 0;
    mach_port_type_t type = 0;
    return mach_port_get_refs(mach_task_self(), semaphore, MACH_PORT_RIGHT_SEND, &count) == KERN_SUCCESS &&
           count == expected && mach_port_type(mach_task_self(), semaphore, &type) == KERN_SUCCESS &&
           type == MACH_PORT_TYPE_SEND;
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

static int serve(mach_port_t bootstrap, audit_token_t self) {
    const task_t task = mach_task_self();
    semaphore_t semaphore = MACH_PORT_NULL;
    mach_port_t local = MACH_PORT_NULL;
    CHECK(semaphore_create(task, &semaphore, SYNC_POLICY_FIFO, 0) == KERN_SUCCESS && send_refs(semaphore, 1));
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &local) == KERN_SUCCESS);
    CHECK(mach_port_insert_right(task, local, local, MACH_MSG_TYPE_MAKE_SEND) == KERN_SUCCESS);
    CHECK(bootstrap_register(bootstrap, service, local) == KERN_SUCCESS);
    audit_token_t peer = {0};
    mach_port_t reply = MACH_PORT_NULL;
    CHECK(receive_stage(local, Hello, 1, &peer, &reply) == 0);
    struct semaphore_message message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MOVE_SEND_ONCE, 0) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof(message), .msgh_remote_port = reply, .msgh_id = MessageBase + Hello},
        .body = {.msgh_descriptor_count = 1},
        .semaphore = {.name = semaphore, .disposition = MACH_MSG_TYPE_COPY_SEND, .type = MACH_MSG_PORT_DESCRIPTOR},
        .sender = self
    };
    CHECK(mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(message),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(receive_stage(local, ClientChecked, 1, &peer, &reply) == 0);
    CHECK(send_refs(semaphore, 1));
    CHECK(semaphore_timedwait(semaphore, no_wait) == KERN_OPERATION_TIMED_OUT);
    // The client destroyed only its own copied right. The owner's object is
    // still active, and a signal here must be consumable in the client task.
    CHECK(semaphore_signal(semaphore) == KERN_SUCCESS);
    CHECK(send_stage(reply, MACH_PORT_NULL, ClientChecked, self) == 0);
    // ExitOwner is sent only after client thread_info confirms its worker is
    // blocked in semaphore_timedwait. Normal task exit must wake that waiter.
    CHECK(receive_stage(local, ExitOwner, 1, &peer, &reply) == 0);
    CHECK(semaphore_timedwait(semaphore, no_wait) == KERN_OPERATION_TIMED_OUT);
    CHECK(send_stage(reply, MACH_PORT_NULL, ExitOwner, self) == 0);
    printf("semaphore pair server: pid=%u peer=%u nonowner destroy preserved active object; exiting owner\n",
           self.val[5], peer.val[5]);
    // Deliberately retain the semaphore and registered service until normal
    // task exit, so the client can observe owner-exit cleanup, not a manual
    // semaphore_destroy or early service removal.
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
    struct { struct semaphore_message message; mach_msg_audit_trailer_t trailer; } received = {0};
    CHECK(mach_msg(&received.message.header, receive_audit, 0, sizeof(received),
                   local, 5000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(received.message.header.msgh_size == sizeof(received.message) &&
          received.message.header.msgh_id == MessageBase + Hello &&
          received.message.header.msgh_local_port == local &&
          (received.message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX));
    CHECK(received.message.body.msgh_descriptor_count == 1 &&
          received.message.semaphore.type == MACH_MSG_PORT_DESCRIPTOR &&
          received.message.semaphore.disposition == MACH_MSG_TYPE_PORT_SEND &&
          same_peer(received.message.sender, &received.trailer));
    audit_token_t peer = received.message.sender;
    const semaphore_t semaphore = received.message.semaphore.name;
    CHECK(send_refs(semaphore, 1));
    CHECK(mach_port_mod_refs(task, semaphore, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS && send_refs(semaphore, 2));
    CHECK(semaphore_destroy(task, semaphore) == KERN_SUCCESS && send_refs(semaphore, 1));
    CHECK(semaphore_signal(semaphore) == KERN_SUCCESS);
    CHECK(semaphore_signal(semaphore) == KERN_SUCCESS);
    CHECK(semaphore_timedwait(semaphore, no_wait) == KERN_SUCCESS);
    CHECK(semaphore_timedwait(semaphore, no_wait) == KERN_SUCCESS);
    CHECK(semaphore_timedwait(semaphore, no_wait) == KERN_OPERATION_TIMED_OUT);
    CHECK(send_stage(remote, local, ClientChecked, self) == 0);
    CHECK(receive_stage(local, ClientChecked, 0, &peer, NULL) == 0);
    CHECK(semaphore_timedwait(semaphore, no_wait) == KERN_SUCCESS);
    CHECK(semaphore_timedwait(semaphore, no_wait) == KERN_OPERATION_TIMED_OUT);
    static struct exit_wait wait;
    wait.semaphore = semaphore;
    pthread_t worker;
    const uint64_t exit_deadline = now_ns() + UINT64_C(8000000000);
    CHECK(pthread_create(&worker, NULL, wait_for_owner_exit, &wait) == 0);
    CHECK(confirm_blocked(worker, &wait, exit_deadline) == 0);
    CHECK(send_stage(remote, local, ExitOwner, self) == 0);
    CHECK(receive_stage(local, ExitOwner, 0, &peer, NULL) == 0);

    int finished = 0;
    for (unsigned attempt = 0; attempt < 8000 && now_ns() < exit_deadline; ++attempt) {
        if (atomic_load_explicit(&wait.done, memory_order_acquire)) { finished = 1; break; }
        usleep(1000);
    }
    CHECK(finished && wait.result == KERN_TERMINATED);
    CHECK(pthread_join(worker, NULL) == 0);
    CHECK(send_refs(semaphore, 1));

    // Service removal occurs when the server exits. Every lookup reference is
    // released. From worker start through owner disappearance this whole
    // phase has one eight-second deadline; the worker itself waits at most 5.
    int owner_gone = 0;
    for (unsigned attempt = 0; attempt < 1000 && now_ns() < exit_deadline; ++attempt) {
        mach_port_t another = MACH_PORT_NULL;
        status = bootstrap_look_up(bootstrap, service, &another);
        if (status == 1102 && another == MACH_PORT_NULL) { owner_gone = 1; break; }
        CHECK(status == KERN_SUCCESS && another != MACH_PORT_NULL);
        CHECK(mach_port_deallocate(task, another) == KERN_SUCCESS);
        usleep(10000);
    }
    CHECK(owner_gone);
    CHECK(semaphore_signal(semaphore) == KERN_TERMINATED);
    CHECK(semaphore_timedwait(semaphore, no_wait) == KERN_TERMINATED);
    CHECK(mach_port_deallocate(task, semaphore) == KERN_SUCCESS);
    mach_port_type_t type = 0;
    CHECK(mach_port_type(task, semaphore, &type) == KERN_INVALID_NAME);
    CHECK(mach_port_destroy(task, local) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, remote) == KERN_SUCCESS);
    printf("semaphore pair client: pid=%u peer=%u nonowner destroy and owner-exit KERN_TERMINATED verified\n",
           self.val[5], peer.val[5]);
    puts("semaphore pair: owner exit wakes a confirmed blocked waiter with 37");
    puts("semaphore pair: cross-task rights, nonowner destroy and owner-exit lifetime verified");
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
