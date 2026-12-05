// xnu-10002.81.5 pthread_workqueue.c bsdthread_set_self and
// kern/thread.c thread_set_voucher_name / thread_get_mach_voucher.
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_voucher.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>

extern int __bsdthread_ctl(int, uintptr_t, uintptr_t, uintptr_t);

static int adopt(mach_port_t name, unsigned flags) {
    return __bsdthread_ctl(0x100, 0, name, flags) == -1 ? errno : 0;
}

static void *other_thread(void *arg) {
    mach_port_t own = MACH_PORT_DEAD, parent = MACH_PORT_NULL;
    if (thread_get_mach_voucher(pthread_mach_thread_np(pthread_self()), 0, &own) || own)
        return (void *)1;
    if (thread_get_mach_voucher(*(mach_port_t *)arg, 0, &parent) || !MACH_PORT_VALID(parent))
        return (void *)2;
    uint32_t pid = 0;
    mach_msg_type_number_t size = sizeof(pid);
    if (mach_voucher_attr_command(parent, MACH_VOUCHER_ATTR_KEY_BANK, 1, NULL, 0,
                                  (uint8_t *)&pid, &size) || size != sizeof(pid) || pid != getpid())
        return (void *)3;
    return (void *)(uintptr_t)mach_port_deallocate(mach_task_self(), parent);
}

int main(void) {
    mach_port_t task = mach_task_self(), thread = pthread_mach_thread_np(pthread_self());
    mach_port_t voucher, queried = MACH_PORT_DEAD;
    uint32_t recipe[] = {MACH_VOUCHER_ATTR_KEY_BANK, 610, 0, 0};
    if (thread_get_mach_voucher(thread, 0, &queried) || queried ||
        host_create_mach_voucher(mach_host_self(), (uint8_t *)recipe, sizeof(recipe), &voucher))
        return 1;
    if (adopt(voucher, 2) || adopt(MACH_PORT_DEAD, 2) != ENOENT || adopt(task, 2) != ENOENT ||
        adopt(task, 3) != EBADMSG || thread_get_mach_voucher(thread, 0, &queried) || queried != voucher)
        return 2;
    if (mach_port_deallocate(task, queried) || mach_port_deallocate(task, voucher) ||
        adopt(voucher, 2) != ENOENT)
        return 3;
    pthread_t worker;
    void *result;
    if (pthread_create(&worker, NULL, other_thread, &thread) || pthread_join(worker, &result) || result)
        return 4;
    // Invalid QoS does not prevent the valid voucher clear in a combined call.
    if (adopt(MACH_PORT_NULL, 3) != EINVAL || thread_get_mach_voucher(thread, 0, &queried) || queried ||
        adopt(MACH_PORT_NULL, 2))
        return 5;
    puts("voucher retained after deallocation, peer isolated, cleared; errno=2,94,22");
    return 0;
}
