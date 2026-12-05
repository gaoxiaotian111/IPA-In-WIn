// Exercise libdispatch's global worker pool and wait for all guest callbacks.
#include <dispatch/dispatch.h>
#include <mach/mach.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread/qos.h>
#include <dlfcn.h>
#include <errno.h>
#include <string.h>

static _Atomic int completed, on_main;
static pthread_t main_thread;
static pthread_mutex_t callback_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t callback_cond = PTHREAD_COND_INITIALIZER;
static int coop_done, coop_error;
static void cooperative_job(unsigned long priority) {
    // libpthread-519 pthread.c::_pthread_wqthread passes COOPERATIVE in the
    // callback argument and keeps the ordinary encoded priority in TSD.
    int (*set)(unsigned, unsigned long, unsigned) = dlsym(RTLD_DEFAULT, "_pthread_set_properties_self");
    int error = pthread_main_np() || priority != 0x080008ff || !set ||
                set(1, 0x04ff, 0) != EINVAL || set(1, 0x080004ff, 0);
    pthread_mutex_lock(&callback_lock);
    coop_error |= error;
    ++coop_done;
    pthread_cond_signal(&callback_cond);
    pthread_mutex_unlock(&callback_lock);
}

static int cooperative_pool(void) {
    int (*setup)(void (*)(unsigned long), int, int) = dlsym(RTLD_DEFAULT, "_pthread_workqueue_init");
    int (*request)(int, unsigned long) = dlsym(RTLD_DEFAULT, "_pthread_workqueue_add_cooperativethreads");
    if (!setup || !request || setup(cooperative_job, 0, 0) || request(0, 0x08ff) != EINVAL ||
        request(2, 0x08ff) != ENOTSUP || request(1, 0x800008ff) != EINVAL) return 1;
    for (int i = 0; i < 12; ++i) if (request(1, 0x08ff)) return 2;
    pthread_mutex_lock(&callback_lock);
    while (coop_done < 12) pthread_cond_wait(&callback_cond, &callback_lock);
    pthread_mutex_unlock(&callback_lock);
    printf("cooperative callbacks=%d errors=%d\n", coop_done, coop_error);
    return coop_error;
}
static void run_job(void *unused) {
    (void)unused;
    if (pthread_equal(pthread_self(), main_thread)) atomic_store(&on_main, 1);
    atomic_fetch_add(&completed, 1);
}

static _Atomic unsigned snapshot_jobs;

static void quick_job(unsigned long priority) {
    atomic_fetch_add(&snapshot_jobs, 1);
}

static int worker_snapshots(void) {
    int (*setup)(void (*)(unsigned long), int, int) = dlsym(RTLD_DEFAULT, "_pthread_workqueue_init");
    int (*request)(int, unsigned long) = dlsym(RTLD_DEFAULT, "_pthread_workqueue_addthreads");
    if (!setup || !request || setup(quick_job, 0, 0) || request(16, 0x800008ff)) return 1;
    unsigned snapshots = 0, initial = 0;
    for (unsigned pass = 0; pass < 3; ++pass) {
        thread_act_array_t threads;
        mach_msg_type_number_t n;
        if (task_threads(mach_task_self(), &threads, &n)) return 2;
        for (unsigned i = 0; i < n; ++i) {
            arm_thread_state64_t regs;
            mach_msg_type_number_t words = ARM_THREAD_STATE64_COUNT;
            kern_return_t kr = thread_get_state(threads[i], ARM_THREAD_STATE64, (thread_state_t)&regs, &words);
            if (kr == KERN_SUCCESS) {
                if (words != ARM_THREAD_STATE64_COUNT) return 3;
                if (!regs.__pc) {
                    if (regs.__sp || regs.__lr || regs.__fp) return 4;
                    for (unsigned j = 0; j < 29; ++j) if (regs.__x[j]) return 5;
                    ++initial;
                }
                ++snapshots;
            } else if (kr != KERN_TERMINATED) return 6;
            if (mach_port_deallocate(mach_task_self(), threads[i])) return 7;
        }
        if (vm_deallocate(mach_task_self(), (vm_address_t)threads, n * sizeof(*threads))) return 8;
    }
    for (unsigned wait = 0; atomic_load(&snapshot_jobs) < 16 && wait < 500; ++wait) usleep(10000);
    printf("workqueue register snapshots=%u initial=%u callbacks=%u\n", snapshots, initial, atomic_load(&snapshot_jobs));
    return snapshots < 2 || atomic_load(&snapshot_jobs) != 16;
}

static int verify_qos(qos_class_t expected, int relative) {
    qos_class_t actual;
    int importance;
    return pthread_get_qos_class_np(pthread_self(), &actual, &importance) ||
           actual != expected || importance != relative;
}

static void change_worker_qos(void *out) {
    // libpthread-519 src/qos.c _pthread_set_properties_self, and
    // xnu bsd/pthread/priority_private.h: class bit + (relative - 1).
    int (*set)(unsigned, unsigned long, unsigned) = dlsym(RTLD_DEFAULT, "_pthread_set_properties_self");
    int *error = out;
    *error = !set || set(1, 0x800004f0, 0) || verify_qos(QOS_CLASS_UTILITY, -15) ||
             set(1, 0x080008ff, 0) != EINVAL || verify_qos(QOS_CLASS_UTILITY, -15) ||
             set(1, 0x08ff, 0) || verify_qos(QOS_CLASS_DEFAULT, 0);
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "snapshots")) return worker_snapshots();
    if (argc == 2 && !strcmp(argv[1], "cooperative")) return cooperative_pool();
    if (argc == 2 && !strcmp(argv[1], "qos")) {
        if (verify_qos(QOS_CLASS_USER_INTERACTIVE, 0) ||
            pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, -3) ||
            verify_qos(QOS_CLASS_UTILITY, -3)) return 2;
        int error = -1;
        dispatch_group_t group = dispatch_group_create();
        dispatch_group_async_f(group, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), &error, change_worker_qos);
        if (dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) return 3;
        dispatch_release(group);
        if (error || verify_qos(QOS_CLASS_UTILITY, -3)) return 4;
        puts("QoS main=utility/-3 worker=utility/-15,default/0 cooperative=EINVAL");
        return 0;
    }
    main_thread = pthread_self();
    dispatch_group_t group = dispatch_group_create();
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0);
    for (int i = 0; i < 16; ++i) dispatch_group_async_f(group, queue, NULL, run_job);
    long timed_out = dispatch_group_wait(group, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
    dispatch_release(group);
    printf("jobs=%d on_main=%d timeout=%ld\n", completed, on_main, timed_out);
    return completed == 16 && !on_main && !timed_out ? 0 : 1;
}
