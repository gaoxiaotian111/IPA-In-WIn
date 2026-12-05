// Real guest/JIT concurrency for XNU-10002.81.5 VM_SHARE exports and object-wide
// VM_PURGABLE_EMPTY. The writer publishes completed stores outside the exported
// allocation, so a host copy/remap must preserve every acknowledged write.
#include <mach/mach.h>
#include <mach/vm_purgable.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <inttypes.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

extern kern_return_t mach_make_memory_entry_64(mach_port_t, memory_object_size_t *,
                                               memory_object_offset_t, vm_prot_t,
                                               mach_port_t *, mach_port_t);
extern kern_return_t mach_vm_allocate(mach_port_t, mach_vm_address_t *, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(mach_port_t, mach_vm_address_t, mach_vm_size_t);
extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mach_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "memory entry concurrent line %d: %s\n", __LINE__, #x); return 1; \
} } while (0)

enum { Share = 0x400000, AllocatePurgable = 2, EmptyRounds = 64 };
#define TIMEOUT_NS UINT64_C(30000000000)
#define MARKER UINT64_C(0xa7a7a7a7a7a7a7a7)

static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

static int wait_at_least(_Atomic uint64_t *value, uint64_t expected, uint64_t deadline) {
    // Both the iteration cap and monotonic deadline bound a stalled guest.
    for (unsigned attempt = 0; attempt < 30000; ++attempt) {
        if (atomic_load_explicit(value, memory_order_acquire) >= expected) return 0;
        if (now() >= deadline) return 1;
        usleep(1000);
    }
    return 1;
}

static uint64_t pattern(uint64_t slot) {
    return UINT64_C(0x91e10da5c79e7b1d) ^ (slot * UINT64_C(0x9e3779b97f4a7c15));
}

struct export_context {
    _Atomic uint64_t *slots;
    uint64_t count, deadline;
    _Atomic uint64_t start, progress, export_returned, finished;
    _Atomic uint64_t marker_stores, final_slot_zero, error;
};

static void *export_writer(void *argument) {
    struct export_context *context = argument;
    uint64_t final_zero = pattern(0);
    atomic_store_explicit(&context->slots[0], final_zero, memory_order_relaxed);
    atomic_store_explicit(&context->progress, 1, memory_order_release);
    if (wait_at_least(&context->start, 1, context->deadline)) {
        atomic_store_explicit(&context->error, 1, memory_order_relaxed);
        goto finished;
    }

    const uint64_t middle = context->count / 2;
    for (uint64_t i = 1; i < middle; ++i) {
        atomic_store_explicit(&context->slots[i], pattern(i), memory_order_relaxed);
        if ((i & 63) == 63) atomic_store_explicit(&context->progress, i + 1, memory_order_release);
        if ((i & 4095) == 4095 && now() >= context->deadline) {
            atomic_store_explicit(&context->error, 2, memory_order_relaxed);
            goto finished;
        }
    }
    atomic_store_explicit(&context->progress, middle, memory_order_release);

    // If this thread reaches the midpoint before export returns, keep issuing
    // real JIT stores to a changing sentinel. Do not rewrite the earlier unique
    // slots: doing that could repair and conceal a store lost during migration.
    for (uint64_t stores = 1; !atomic_load_explicit(&context->export_returned, memory_order_acquire); ++stores) {
        final_zero = MARKER ^ stores;
        atomic_store_explicit(&context->slots[0], final_zero, memory_order_relaxed);
        atomic_store_explicit(&context->marker_stores, stores, memory_order_release);
        if ((stores & 4095) == 0 && (now() >= context->deadline || stores >= (UINT64_C(1) << 30))) {
            atomic_store_explicit(&context->error, 3, memory_order_relaxed);
            goto finished;
        }
    }
    // This half starts only after the export has returned. Together with the
    // untouched prefix it distinguishes pre-export and post-export contents.
    for (uint64_t i = middle; i < context->count; ++i) {
        atomic_store_explicit(&context->slots[i], pattern(i), memory_order_relaxed);
        if ((i & 63) == 63) atomic_store_explicit(&context->progress, i + 1, memory_order_release);
        if ((i & 4095) == 4095 && now() >= context->deadline) {
            atomic_store_explicit(&context->error, 4, memory_order_relaxed);
            goto finished;
        }
    }
    atomic_store_explicit(&context->progress, context->count, memory_order_release);
finished:
    atomic_store_explicit(&context->final_slot_zero, final_zero, memory_order_relaxed);
    atomic_store_explicit(&context->finished, 1, memory_order_release);
    return NULL;
}

static int concurrent_export(void) {
    const mach_port_t task = mach_task_self();
    const mach_vm_size_t span = 16 * 1024 * 1024;
    mach_vm_address_t source = 0, alias = 0;
    CHECK(mach_vm_allocate(task, &source, span, VM_FLAGS_ANYWHERE) == KERN_SUCCESS);
    // Static storage also remains valid if a timed-out CHECK exits this phase
    // while its guest worker is still unwinding before process exit.
    static struct export_context context;
    context.slots = (_Atomic uint64_t *)source;
    context.count = span / sizeof(uint64_t);
    context.deadline = now() + TIMEOUT_NS;
    puts("memory entry concurrent: starting 16 MiB ordinary export with a guest writer"); fflush(stdout);
    pthread_t writer;
    CHECK(pthread_create(&writer, NULL, export_writer, &context) == 0);
    CHECK(wait_at_least(&context.progress, 1, context.deadline) == 0);
    atomic_store_explicit(&context.start, 1, memory_order_release);
    CHECK(wait_at_least(&context.progress, 4096, context.deadline) == 0);
    const uint64_t before = atomic_load_explicit(&context.progress, memory_order_acquire);
    CHECK(before < context.count && !atomic_load_explicit(&context.finished, memory_order_acquire));
    memory_object_size_t size = span;
    mach_port_t entry = MACH_PORT_NULL;
    CHECK(mach_make_memory_entry_64(task, &size, source, Share | VM_PROT_DEFAULT,
                                    &entry, MACH_PORT_NULL) == KERN_SUCCESS);
    const uint64_t during = atomic_load_explicit(&context.progress, memory_order_acquire);
    atomic_store_explicit(&context.export_returned, 1, memory_order_release);
    CHECK(entry != MACH_PORT_NULL && size == span);
    CHECK(wait_at_least(&context.finished, 1, context.deadline) == 0);
    CHECK(pthread_join(writer, NULL) == 0);
    CHECK(!atomic_load_explicit(&context.error, memory_order_relaxed));
    CHECK(atomic_load_explicit(&context.progress, memory_order_acquire) == context.count);
    CHECK(mach_vm_map(task, &alias, span, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                     VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);
    const uint64_t final_zero = atomic_load_explicit(&context.final_slot_zero, memory_order_relaxed);
    _Atomic uint64_t *mapped = (_Atomic uint64_t *)alias;
    for (uint64_t i = 0; i < context.count; ++i) {
        const uint64_t expected = i ? pattern(i) : final_zero;
        const uint64_t source_value = atomic_load_explicit(&context.slots[i], memory_order_relaxed);
        const uint64_t alias_value = atomic_load_explicit(&mapped[i], memory_order_relaxed);
        if (source_value != expected || alias_value != expected) {
            fprintf(stderr, "memory entry concurrent: slot=%" PRIu64 " source=%016" PRIx64
                    " alias=%016" PRIx64 " expected=%016" PRIx64 "\n", i, source_value, alias_value, expected);
            return 1;
        }
    }
    CHECK(mach_vm_deallocate(task, alias, span) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task, source, span) == KERN_SUCCESS);
    printf("memory entry concurrent: export preserved all %" PRIu64
           " confirmed slots; before=%" PRIu64 " returned=%" PRIu64 " sentinel-stores=%" PRIu64 "\n",
           context.count, before, during, atomic_load_explicit(&context.marker_stores, memory_order_relaxed));
    return 0;
}

struct empty_context {
    _Atomic uint64_t *source, *alias;
    uint64_t count, deadline;
    _Atomic uint64_t rounds, stop, finished, error;
};

static int allowed_value(uint64_t value) { return value == 0 || value == MARKER; }

static void *empty_worker(void *argument) {
    struct empty_context *context = argument;
    for (uint64_t round = 0; round < (UINT64_C(1) << 24); ++round) {
        if (atomic_load_explicit(&context->stop, memory_order_acquire)) break;
        // Use both aliases for loads and stores. A reset can race any one
        // access, so only 0 or the complete marker is a valid observation.
        for (uint64_t i = 0; i < 256; ++i) {
            const uint64_t slot = (round * 257 + i * 17) % context->count;
            _Atomic uint64_t *destination = (i & 1) ? context->source : context->alias;
            atomic_store_explicit(&destination[slot], MARKER, memory_order_relaxed);
            const uint64_t source_value = atomic_load_explicit(&context->source[slot], memory_order_relaxed);
            const uint64_t alias_value = atomic_load_explicit(&context->alias[slot], memory_order_relaxed);
            if (!allowed_value(source_value) || !allowed_value(alias_value)) {
                fprintf(stderr, "memory entry concurrent: EMPTY slot=%" PRIu64 " source=%016" PRIx64
                        " alias=%016" PRIx64 "\n", slot, source_value, alias_value);
                atomic_store_explicit(&context->error, 1, memory_order_relaxed);
                goto finished;
            }
        }
        atomic_store_explicit(&context->rounds, round + 1, memory_order_release);
        if (now() >= context->deadline) {
            atomic_store_explicit(&context->error, 2, memory_order_relaxed);
            goto finished;
        }
    }
    if (!atomic_load_explicit(&context->stop, memory_order_acquire))
        atomic_store_explicit(&context->error, 3, memory_order_relaxed);
finished:
    atomic_store_explicit(&context->finished, 1, memory_order_release);
    return NULL;
}

static int concurrent_empty(void) {
    const mach_port_t task = mach_task_self();
    const mach_vm_size_t span = 4 * vm_page_size;
    mach_vm_address_t source = 0, alias = 0;
    CHECK(mach_vm_allocate(task, &source, span, VM_FLAGS_ANYWHERE | AllocatePurgable) == KERN_SUCCESS);
    memory_object_size_t size = span;
    mach_port_t entry = MACH_PORT_NULL;
    CHECK(mach_make_memory_entry_64(task, &size, source, Share | VM_PROT_DEFAULT,
                                    &entry, MACH_PORT_NULL) == KERN_SUCCESS);
    CHECK(entry != MACH_PORT_NULL && size == span);
    CHECK(mach_vm_map(task, &alias, span, 0, VM_FLAGS_ANYWHERE, entry, 0, FALSE,
                     VM_PROT_DEFAULT, VM_PROT_DEFAULT, VM_INHERIT_NONE) == KERN_SUCCESS);
    CHECK(mach_port_deallocate(task, entry) == KERN_SUCCESS);
    static struct empty_context context;
    context.source = (_Atomic uint64_t *)source;
    context.alias = (_Atomic uint64_t *)alias;
    context.count = span / sizeof(uint64_t);
    context.deadline = now() + TIMEOUT_NS;
    puts("memory entry concurrent: starting EMPTY resets with guest alias loads and stores"); fflush(stdout);
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, empty_worker, &context) == 0);
    for (unsigned round = 0; round < EmptyRounds; ++round) {
        const uint64_t previous = atomic_load_explicit(&context.rounds, memory_order_acquire);
        CHECK(wait_at_least(&context.rounds, previous + 1, context.deadline) == 0);
        int state = VM_PURGABLE_NONVOLATILE;
        CHECK(vm_purgable_control(task, (vm_address_t)source, VM_PURGABLE_SET_STATE, &state) == KERN_SUCCESS);
        CHECK(state == (round ? VM_PURGABLE_EMPTY : VM_PURGABLE_NONVOLATILE));
        state = VM_PURGABLE_EMPTY;
        CHECK(vm_purgable_control(task, (vm_address_t)alias, VM_PURGABLE_SET_STATE, &state) == KERN_SUCCESS);
        CHECK(state == VM_PURGABLE_NONVOLATILE);
    }
    // Require a completed batch after the final reset, then stop before doing
    // the deterministic final EMPTY check without a competing writer.
    const uint64_t previous = atomic_load_explicit(&context.rounds, memory_order_acquire);
    CHECK(wait_at_least(&context.rounds, previous + 1, context.deadline) == 0);
    atomic_store_explicit(&context.stop, 1, memory_order_release);
    CHECK(wait_at_least(&context.finished, 1, context.deadline) == 0);
    CHECK(pthread_join(worker, NULL) == 0);
    CHECK(!atomic_load_explicit(&context.error, memory_order_relaxed));
    int state = VM_PURGABLE_NONVOLATILE;
    CHECK(vm_purgable_control(task, (vm_address_t)source, VM_PURGABLE_SET_STATE, &state) == KERN_SUCCESS);
    CHECK(state == VM_PURGABLE_EMPTY);
    state = VM_PURGABLE_EMPTY;
    CHECK(vm_purgable_control(task, (vm_address_t)source, VM_PURGABLE_SET_STATE, &state) == KERN_SUCCESS);
    CHECK(state == VM_PURGABLE_NONVOLATILE);
    for (uint64_t i = 0; i < context.count; ++i) {
        CHECK(atomic_load_explicit(&context.source[i], memory_order_relaxed) == 0);
        CHECK(atomic_load_explicit(&context.alias[i], memory_order_relaxed) == 0);
    }
    CHECK(mach_vm_deallocate(task, alias, span) == KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task, source, span) == KERN_SUCCESS);
    printf("memory entry concurrent: %d EMPTY resets with %" PRIu64 " guest read/write batches verified\n",
           EmptyRounds, atomic_load_explicit(&context.rounds, memory_order_relaxed));
    return 0;
}

int main(void) {
    CHECK(concurrent_export() == 0);
    CHECK(concurrent_empty() == 0);
    puts("memory entry concurrent: JIT export writes and concurrent EMPTY aliases verified");
    return 0;
}
