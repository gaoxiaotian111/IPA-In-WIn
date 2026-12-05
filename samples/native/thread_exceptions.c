// xnu-10002.81.5 osfmk/mach/thread_act.defs (3613..3615) and
// osfmk/kern/ipc_tt.c thread_{set,get,swap}_exception_ports.
// Only port registration is tested here; no exception handler is simulated.
#include <mach/mach.h>
#include <mach/notify.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(value) do { if (!(value)) { \
    printf("thread exceptions failed at line %d\n", __LINE__); return 1; \
} } while (0)

struct group {
    exception_mask_t mask;
    mach_port_t port;
    exception_behavior_t behavior;
    thread_state_flavor_t flavor;
};
struct reply {
    exception_mask_t masks[EXC_TYPES_COUNT];
    mach_port_t ports[EXC_TYPES_COUNT];
    exception_behavior_t behaviors[EXC_TYPES_COUNT];
    thread_state_flavor_t flavors[EXC_TYPES_COUNT];
    mach_msg_type_number_t count;
};
struct worker {
    pthread_t pthread;
    thread_t port;
    semaphore_t ready, release;
};

static const exception_behavior_t state_codes = EXCEPTION_STATE | MACH_EXCEPTION_CODES;
static const exception_behavior_t default_codes = EXCEPTION_DEFAULT | MACH_EXCEPTION_CODES;
static const exception_mask_t wanted = EXC_MASK_BAD_ACCESS | EXC_MASK_BAD_INSTRUCTION;

static int make_port(mach_port_t *port) {
    return !mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, port) &&
           !mach_port_insert_right(mach_task_self(), *port, *port, MACH_MSG_TYPE_MAKE_SEND);
}

static mach_port_urefs_t send_refs(mach_port_t port) {
    mach_port_urefs_t count = UINT32_MAX;
    if (mach_port_get_refs(mach_task_self(), port, MACH_PORT_RIGHT_SEND, &count)) return UINT32_MAX;
    return count;
}

static int release_reply(struct reply *reply) {
    int ok = 1;
    for (unsigned i = 0; i < reply->count; ++i)
        if (MACH_PORT_VALID(reply->ports[i]) && mach_port_deallocate(mach_task_self(), reply->ports[i])) ok = 0;
    return ok;
}

static int matches(const struct reply *reply, const struct group *groups, unsigned count) {
    if (reply->count != count) return 0;
    for (unsigned i = 0; i < count; ++i)
        if (reply->masks[i] != groups[i].mask || reply->ports[i] != groups[i].port ||
            reply->behaviors[i] != groups[i].behavior || reply->flavors[i] != groups[i].flavor) return 0;
    return 1;
}

static int expect_get(thread_t thread, exception_mask_t mask, const struct group *groups, unsigned count) {
    struct reply reply = {.count = EXC_TYPES_COUNT};
    if (thread_get_exception_ports(thread, mask, reply.masks, &reply.count,
                                   reply.ports, reply.behaviors, reply.flavors)) return 0;
    int ok = matches(&reply, groups, count);
    return release_reply(&reply) && ok;
}

static void *worker_main(void *argument) {
    struct worker *worker = argument;
    worker->port = mach_thread_self();
    if (semaphore_signal(worker->ready) || semaphore_wait(worker->release)) return (void *)1;
    return NULL;
}

static int start_worker(struct worker *worker) {
    return !semaphore_create(mach_task_self(), &worker->ready, SYNC_POLICY_FIFO, 0) &&
           !semaphore_create(mach_task_self(), &worker->release, SYNC_POLICY_FIFO, 0) &&
           !pthread_create(&worker->pthread, NULL, worker_main, worker) && !semaphore_wait(worker->ready);
}

static int join_worker(struct worker *worker) {
    void *result = (void *)1;
    return !semaphore_signal(worker->release) && !pthread_join(worker->pthread, &result) && !result &&
           !mach_port_deallocate(mach_task_self(), worker->port) &&
           !semaphore_destroy(mach_task_self(), worker->ready) &&
           !semaphore_destroy(mach_task_self(), worker->release);
}

static void wrong_signal_fallback(int signal) {
    (void)signal;
    _exit(99);
}

static int fault_mode(void) {
    struct sigaction action = {0};
    action.sa_handler = wrong_signal_fallback;
    sigemptyset(&action.sa_mask);
    CHECK(!sigaction(SIGSEGV, &action, NULL) && !sigaction(SIGBUS, &action, NULL));
    void *page = mmap(NULL, (size_t)getpagesize(), PROT_NONE, MAP_PRIVATE | MAP_ANON, -1, 0);
    CHECK(page != MAP_FAILED);
    // Until Mach exception messages are implemented, this must stop by name.
    // Returning through the BSD handler would incorrectly bypass the thread port.
    *(volatile unsigned char *)page = 1;
    return 98;
}

int main(int argc, char **argv) {
    const task_t task = mach_task_self();
    const thread_t self = mach_thread_self();
    mach_port_t first = MACH_PORT_NULL, second = MACH_PORT_NULL, lifetime = MACH_PORT_NULL;
    CHECK(make_port(&first) && make_port(&second) && make_port(&lifetime));

    // First thread RPC: reproduce the WebContent 60-byte MIG 3613 request.
    CHECK(!thread_set_exception_ports(self, wanted, first, state_codes, ARM_THREAD_STATE));
    if (argc == 2 && !strcmp(argv[1], "fault")) return fault_mode();
    CHECK(argc == 1 && send_refs(first) == 1);
    struct group initial[] = {{wanted, first, state_codes, ARM_THREAD_STATE}};
    CHECK(expect_get(self, wanted, initial, 1) && send_refs(first) == 1);

    // The stored action keeps a send right after the caller drops its own.
    CHECK(!mach_port_deallocate(task, first) && send_refs(first) == 0);
    struct reply reply = {.count = EXC_TYPES_COUNT};
    CHECK(!thread_get_exception_ports(self, wanted, reply.masks, &reply.count,
                                      reply.ports, reply.behaviors, reply.flavors));
    CHECK(matches(&reply, initial, 1) && send_refs(first) == 1);
    // Keep this newly returned right for later calls.

    CHECK(!task_set_exception_ports(task, wanted, second, default_codes, ARM_THREAD_STATE64));
    struct worker a = {0}, b = {0};
    CHECK(start_worker(&a) && start_worker(&b));
    // ipc_thread_init does not inherit the task's or another thread's actions.
    CHECK(expect_get(a.port, wanted, NULL, 0) && expect_get(b.port, wanted, NULL, 0));
    CHECK(!thread_set_exception_ports(a.port, EXC_MASK_BAD_ACCESS, second, default_codes, ARM_THREAD_STATE64));
    struct group a_groups[] = {
        {EXC_MASK_BAD_ACCESS, second, default_codes, ARM_THREAD_STATE64},
        {EXC_MASK_BAD_INSTRUCTION, MACH_PORT_NULL, 0, 0}
    };
    CHECK(expect_get(a.port, wanted, a_groups, 2) && expect_get(self, wanted, initial, 1));
    CHECK(expect_get(b.port, wanted, NULL, 0));

    // Even a successful zero mask allocates the otherwise empty thread table.
    CHECK(!thread_set_exception_ports(b.port, 0, first, state_codes, ARM_THREAD_STATE));
    struct group empty[] = {{wanted, MACH_PORT_NULL, 0, 0}};
    CHECK(expect_get(b.port, wanted, empty, 1));
    CHECK(!thread_set_exception_ports(b.port, EXC_MASK_ARITHMETIC, lifetime, default_codes, ARM_THREAD_STATE64));

    reply.count = EXC_TYPES_COUNT;
    CHECK(!thread_swap_exception_ports(self, EXC_MASK_BAD_ACCESS | EXC_MASK_BREAKPOINT,
                                       second, default_codes, ARM_THREAD_STATE64, reply.masks, &reply.count,
                                       reply.ports, reply.behaviors, reply.flavors));
    struct group previous[] = {
        {EXC_MASK_BAD_ACCESS, first, state_codes, ARM_THREAD_STATE},
        {EXC_MASK_BREAKPOINT, MACH_PORT_NULL, 0, 0}
    };
    CHECK(matches(&reply, previous, 2) && send_refs(first) == 2 && release_reply(&reply) && send_refs(first) == 1);
    struct group split[] = {
        {EXC_MASK_BAD_ACCESS | EXC_MASK_BREAKPOINT, second, default_codes, ARM_THREAD_STATE64},
        {EXC_MASK_BAD_INSTRUCTION, first, state_codes, ARM_THREAD_STATE}
    };
    CHECK(expect_get(self, wanted | EXC_MASK_BREAKPOINT, split, 2));
    CHECK(expect_get(a.port, wanted, a_groups, 2));

    // Mask, live-port behavior, flavor and MACH_EXCEPTION_CODES validation.
    const mach_port_urefs_t refs_before_errors = send_refs(first);
    CHECK(thread_set_exception_ports(self, 1, first, state_codes, ARM_THREAD_STATE) == KERN_INVALID_ARGUMENT);
    CHECK(thread_set_exception_ports(self, wanted, first, 9, 0) == KERN_INVALID_ARGUMENT);
    CHECK(thread_set_exception_ports(self, wanted, first, default_codes, 31) == KERN_INVALID_ARGUMENT);
    CHECK(thread_set_exception_ports(self, wanted, first, 4, 0) == KERN_INVALID_ARGUMENT);
    CHECK(thread_set_exception_ports(self, wanted, MACH_PORT_NULL, 0x20000001, 0) == KERN_INVALID_ARGUMENT);
    CHECK(thread_set_exception_ports(self, wanted, MACH_PORT_NULL, 9, 31) == KERN_INVALID_ARGUMENT);
    CHECK(send_refs(first) == refs_before_errors);
    CHECK(expect_get(self, wanted | EXC_MASK_BREAKPOINT, split, 2));
    // With no port, the base behavior is ignored; flavor validation still applies.
    CHECK(!thread_set_exception_ports(self, EXC_MASK_BAD_ACCESS, MACH_PORT_NULL, 9, 0));
    struct group cleared[] = {{EXC_MASK_BAD_ACCESS, MACH_PORT_NULL, 9, 0}};
    CHECK(expect_get(self, EXC_MASK_BAD_ACCESS, cleared, 1));

    // Other threads and the task retain their independent registrations.
    reply.count = EXC_TYPES_COUNT;
    CHECK(!task_get_exception_ports(task, wanted, reply.masks, &reply.count,
                                    reply.ports, reply.behaviors, reply.flavors));
    struct group task_groups[] = {{wanted, second, default_codes, ARM_THREAD_STATE64}};
    CHECK(matches(&reply, task_groups, 1) && release_reply(&reply));
    CHECK(expect_get(a.port, wanted, a_groups, 2));

    // An installed action owns one right per selected exception. Dropping our
    // send right must not notify yet; thread termination must release the last.
    mach_port_t notify = MACH_PORT_NULL, old_notify = MACH_PORT_NULL;
    CHECK(!mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &notify));
    CHECK(!mach_port_request_notification(task, lifetime, MACH_NOTIFY_NO_SENDERS, 0,
                                          notify, MACH_MSG_TYPE_MAKE_SEND_ONCE, &old_notify) && !old_notify);
    CHECK(!mach_port_deallocate(task, lifetime));
    union { mach_msg_header_t header; mach_no_senders_notification_t note; uint32_t words[32]; } notification;
    memset(&notification, 0, sizeof(notification));
    CHECK(mach_msg(&notification.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                    sizeof(notification), notify, 0, MACH_PORT_NULL) == MACH_RCV_TIMED_OUT);
    CHECK(join_worker(&b));
    CHECK(!mach_msg(&notification.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                    sizeof(notification), notify, 1000, MACH_PORT_NULL));
    CHECK(notification.header.msgh_id == MACH_NOTIFY_NO_SENDERS &&
          notification.header.msgh_size == 36 && notification.note.not_count == 1);
    CHECK(!thread_set_exception_ports(a.port, EXC_MASK_ALL, MACH_PORT_NULL, EXCEPTION_DEFAULT, 0));
    CHECK(join_worker(&a));
    CHECK(!thread_set_exception_ports(self, EXC_MASK_ALL, MACH_PORT_NULL, EXCEPTION_DEFAULT, 0));
    CHECK(!task_set_exception_ports(task, wanted, MACH_PORT_NULL, EXCEPTION_DEFAULT, 0));
    CHECK(!mach_port_deallocate(task, self));
    CHECK(!mach_port_mod_refs(task, first, MACH_PORT_RIGHT_RECEIVE, -1) &&
          !mach_port_mod_refs(task, second, MACH_PORT_RIGHT_RECEIVE, -1) &&
          !mach_port_mod_refs(task, lifetime, MACH_PORT_RIGHT_RECEIVE, -1) &&
          !mach_port_mod_refs(task, notify, MACH_PORT_RIGHT_RECEIVE, -1));
    puts("thread exceptions: registration, get/swap, references, isolation, errors and exit cleanup verified");
    return 0;
}
