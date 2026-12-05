// Public Mach API probe for semaphore descriptors and object lifetime.
// XNU-10002.81.5: sync_sema.c convert_semaphore_to_port/no_senders keep the
// object alive for send rights; semaphore_destroy deactivates it. task.defs
// uses semaphore_consume_ref_t (MOVE_SEND), consuming one caller send uref.
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "semaphore transfer line %d: %s\n", __LINE__, #x); return 1; \
} } while (0)

struct semaphore_message {
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t semaphore;
};

struct port_snapshot {
    mach_port_name_array_t names;
    mach_port_type_array_t types;
    mach_msg_type_number_t count, type_count;
};

static int snapshot_ports(task_t task, struct port_snapshot *snapshot) {
    CHECK(mach_port_names(task, &snapshot->names, &snapshot->count,
                         &snapshot->types, &snapshot->type_count) == KERN_SUCCESS);
    CHECK(snapshot->count == snapshot->type_count);
    return 0;
}

static int release_snapshot(task_t task, struct port_snapshot *snapshot) {
    if (snapshot->count)
        CHECK(vm_deallocate(task, (vm_address_t)snapshot->names,
                            snapshot->count * sizeof(*snapshot->names)) == KERN_SUCCESS);
    if (snapshot->type_count)
        CHECK(vm_deallocate(task, (vm_address_t)snapshot->types,
                            snapshot->type_count * sizeof(*snapshot->types)) == KERN_SUCCESS);
    return 0;
}

static int unchanged_ports(task_t task, const struct port_snapshot *before) {
    struct port_snapshot after = {0};
    CHECK(snapshot_ports(task, &after) == 0);
    int same = before->count == after.count;
    for (mach_msg_type_number_t i = 0; same && i < before->count; ++i) {
        int found = 0;
        for (mach_msg_type_number_t j = 0; j < after.count; ++j)
            if (before->names[i] == after.names[j] && before->types[i] == after.types[j]) {
                found = 1;
                break;
            }
        same = found;
    }
    CHECK(release_snapshot(task, &after) == 0);
    CHECK(same);
    return 0;
}

static int send_refs(semaphore_t semaphore, mach_port_urefs_t expected) {
    mach_port_urefs_t count = 0;
    mach_port_type_t type = 0;
    return mach_port_get_refs(mach_task_self(), semaphore, MACH_PORT_RIGHT_SEND, &count) == KERN_SUCCESS &&
           count == expected && mach_port_type(mach_task_self(), semaphore, &type) == KERN_SUCCESS &&
           type == MACH_PORT_TYPE_SEND;
}

static int send_semaphore(mach_port_t queue, semaphore_t semaphore, mach_msg_type_name_t disposition, int id) {
    struct semaphore_message message = {
        .header = {.msgh_bits = MACH_MSGH_BITS(MACH_MSG_TYPE_MAKE_SEND, 0) | MACH_MSGH_BITS_COMPLEX,
                   .msgh_size = sizeof(message), .msgh_remote_port = queue, .msgh_id = id},
        .body = {.msgh_descriptor_count = 1},
        .semaphore = {.name = semaphore, .disposition = disposition, .type = MACH_MSG_PORT_DESCRIPTOR}
    };
    CHECK(mach_msg(&message.header, MACH_SEND_MSG | MACH_SEND_TIMEOUT, sizeof(message),
                   0, MACH_PORT_NULL, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    return 0;
}

static int receive_semaphore(mach_port_t queue, semaphore_t *semaphore, int id) {
    struct { struct semaphore_message message; mach_msg_trailer_t trailer; } received = {0};
    CHECK(mach_msg(&received.message.header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0,
                   sizeof(received), queue, 1000, MACH_PORT_NULL) == MACH_MSG_SUCCESS);
    CHECK(received.message.header.msgh_size == sizeof(received.message) &&
          received.message.header.msgh_local_port == queue && received.message.header.msgh_id == id &&
          (received.message.header.msgh_bits & MACH_MSGH_BITS_COMPLEX));
    CHECK(received.message.body.msgh_descriptor_count == 1 &&
          received.message.semaphore.type == MACH_MSG_PORT_DESCRIPTOR &&
          received.message.semaphore.disposition == MACH_MSG_TYPE_PORT_SEND);
    *semaphore = received.message.semaphore.name;
    CHECK(*semaphore != MACH_PORT_NULL && *semaphore != MACH_PORT_DEAD);
    return 0;
}

static int round_trip_and_destroy(task_t task) {
    semaphore_t original = MACH_PORT_NULL, received = MACH_PORT_NULL;
    // Keep creation before any other test setup, for a precise new baseline.
    CHECK(semaphore_create(task, &original, SYNC_POLICY_FIFO, 0) == KERN_SUCCESS && send_refs(original, 1));
    mach_port_t queue = MACH_PORT_NULL;
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &queue) == KERN_SUCCESS);
    CHECK(send_semaphore(queue, original, MACH_MSG_TYPE_COPY_SEND, 701) == 0);
    CHECK(send_refs(original, 1));
    CHECK(receive_semaphore(queue, &received, 701) == 0 && received == original && send_refs(original, 2));
    CHECK(semaphore_signal(original) == KERN_SUCCESS);
    CHECK(semaphore_signal(received) == KERN_SUCCESS);
    const mach_timespec_t no_wait = {0, 0};
    CHECK(semaphore_timedwait(received, no_wait) == KERN_SUCCESS);
    CHECK(semaphore_timedwait(original, no_wait) == KERN_SUCCESS);
    CHECK(semaphore_timedwait(received, no_wait) == KERN_OPERATION_TIMED_OUT);
    CHECK(mach_port_deallocate(task, original) == KERN_SUCCESS && send_refs(received, 1));

    // Move the remaining right out of the task. Its queued descriptor must
    // keep the semaphore alive until it is received under a new valid name.
    const mach_port_t moved_name = received;
    CHECK(send_semaphore(queue, received, MACH_MSG_TYPE_MOVE_SEND, 702) == 0);
    mach_port_type_t type = 0;
    CHECK(mach_port_type(task, moved_name, &type) == KERN_INVALID_NAME);
    CHECK(receive_semaphore(queue, &received, 702) == 0 && send_refs(received, 1));
    CHECK(semaphore_signal(received) == KERN_SUCCESS);
    CHECK(semaphore_timedwait(received, no_wait) == KERN_SUCCESS);
    CHECK(semaphore_timedwait(received, no_wait) == KERN_OPERATION_TIMED_OUT);

    // Preserve one send right across semaphore_destroy's MOVE_SEND argument.
    // Destroy changes the object state; it does not invalidate other rights.
    CHECK(mach_port_mod_refs(task, received, MACH_PORT_RIGHT_SEND, 1) == KERN_SUCCESS && send_refs(received, 2));
    CHECK(semaphore_destroy(task, received) == KERN_SUCCESS && send_refs(received, 1));
    CHECK(semaphore_signal(received) == KERN_TERMINATED);
    CHECK(semaphore_timedwait(received, no_wait) == KERN_TERMINATED);
    CHECK(send_refs(received, 1));
    CHECK(mach_port_deallocate(task, received) == KERN_SUCCESS);
    CHECK(mach_port_type(task, received, &type) == KERN_INVALID_NAME);
    CHECK(mach_port_destroy(task, queue) == KERN_SUCCESS);
    puts("semaphore transfer: copied names, moved rights, counts and terminated object verified");
    return 0;
}

static int destroy_unread_queue(task_t task) {
    struct port_snapshot before = {0};
    CHECK(snapshot_ports(task, &before) == 0);
    mach_port_t queue = MACH_PORT_NULL;
    semaphore_t semaphore = MACH_PORT_NULL;
    CHECK(mach_port_allocate(task, MACH_PORT_RIGHT_RECEIVE, &queue) == KERN_SUCCESS);
    CHECK(semaphore_create(task, &semaphore, SYNC_POLICY_FIFO, 1) == KERN_SUCCESS && send_refs(semaphore, 1));
    CHECK(send_semaphore(queue, semaphore, MACH_MSG_TYPE_MOVE_SEND, 703) == 0);
    mach_port_type_t type = 0;
    CHECK(mach_port_type(task, semaphore, &type) == KERN_INVALID_NAME);
    CHECK(mach_port_destroy(task, queue) == KERN_SUCCESS);
    CHECK(mach_port_type(task, semaphore, &type) == KERN_INVALID_NAME);
    CHECK(unchanged_ports(task, &before) == 0);
    CHECK(release_snapshot(task, &before) == 0);
    puts("semaphore transfer: destroying an unread queue leaves no semaphore names");
    return 0;
}

struct blocking_wait {
    semaphore_t semaphore;
    _Atomic int started, done;
    kern_return_t result;
    uint64_t begin_ns, end_ns;
};

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static void *wait_for_timeout(void *argument) {
    struct blocking_wait *wait = argument;
    wait->begin_ns = now_ns();
    atomic_store_explicit(&wait->started, 1, memory_order_release);
    wait->result = semaphore_timedwait(wait->semaphore, (mach_timespec_t){2, 0});
    wait->end_ns = now_ns();
    atomic_store_explicit(&wait->done, 1, memory_order_release);
    return NULL;
}

static int last_send_during_wait(task_t task) {
    // The waiter holds an internal semaphore reference even after the last
    // user send right disappears. no-senders must not terminate this wait.
    static struct blocking_wait wait;
    CHECK(semaphore_create(task, &wait.semaphore, SYNC_POLICY_FIFO, 0) == KERN_SUCCESS);
    CHECK(send_refs(wait.semaphore, 1));
    pthread_t worker;
    const uint64_t deadline = now_ns() + UINT64_C(5000000000);
    CHECK(pthread_create(&worker, NULL, wait_for_timeout, &wait) == 0);
    int observed_wait = 0;
    for (unsigned attempt = 0; attempt < 1000 && now_ns() < deadline; ++attempt) {
        CHECK(!atomic_load_explicit(&wait.done, memory_order_acquire));
        if (atomic_load_explicit(&wait.started, memory_order_acquire)) {
            thread_basic_info_data_t info;
            mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
            // pthread_mach_thread_np returns pthread's borrowed thread name.
            CHECK(thread_info(pthread_mach_thread_np(worker), THREAD_BASIC_INFO,
                              (thread_info_t)&info, &count) == KERN_SUCCESS && count == THREAD_BASIC_INFO_COUNT);
            if (info.run_state == TH_STATE_WAITING) { observed_wait = 1; break; }
        }
        usleep(1000);
    }
    CHECK(observed_wait);
    CHECK(mach_port_deallocate(task, wait.semaphore) == KERN_SUCCESS);
    mach_port_type_t type = 0;
    CHECK(mach_port_type(task, wait.semaphore, &type) == KERN_INVALID_NAME);
    CHECK(!atomic_load_explicit(&wait.done, memory_order_acquire));
    int finished = 0;
    for (unsigned attempt = 0; attempt < 5000 && now_ns() < deadline; ++attempt) {
        if (atomic_load_explicit(&wait.done, memory_order_acquire)) { finished = 1; break; }
        usleep(1000);
    }
    CHECK(finished && wait.result == KERN_OPERATION_TIMED_OUT);
    CHECK(wait.end_ns - wait.begin_ns >= UINT64_C(1800000000));
    CHECK(pthread_join(worker, NULL) == 0);
    puts("semaphore transfer: blocked waiter survives last send release and times out with 49");
    return 0;
}

int main(void) {
    const task_t task = mach_task_self();
    CHECK(round_trip_and_destroy(task) == 0);
    CHECK(destroy_unread_queue(task) == 0);
    CHECK(last_send_during_wait(task) == 0);
    puts("semaphore transfer: COPY_SEND, MOVE_SEND, unread discard and destroy lifetime verified");
    puts("semaphore transfer: transfer, destroy and blocked last-send lifetime verified");
    return 0;
}
