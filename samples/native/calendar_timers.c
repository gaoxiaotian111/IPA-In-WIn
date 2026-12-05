#include <errno.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

// xnu-10002.81.5 sys/event_private.h kevent_qos_s, kern_event.c
// filt_timervalidate, filt_timerattach and filt_timerprocess.
struct qos_event {
    uint64_t ident;
    int16_t filter;
    uint16_t flags;
    int32_t qos;
    uint64_t udata;
    uint32_t fflags, xflags;
    int64_t data;
    uint64_t ext[4];
};
extern int kevent_qos(int, const struct qos_event*, int, struct qos_event*, int, void*, size_t*, unsigned);

static uint64_t wall_ns(void) {
    struct timeval now;
    gettimeofday(&now, NULL);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_usec * 1000;
}

int main(void) {
    int fd = kqueue();
    if (fd < 0) return 1;
    struct qos_event arm = {.ident=42, .filter=EVFILT_TIMER, .flags=EV_ADD | EV_ENABLE,
                            .udata=99, .fflags=NOTE_ABSOLUTE | NOTE_LEEWAY};
    struct qos_event out;
    const unsigned units[] = {0, NOTE_SECONDS, NOTE_USECONDS, NOTE_NSECONDS};
    const uint64_t scales[] = {1000000, 1000000000, 1000, 1};
    for (unsigned i = 0; i < 4; ++i) {
        arm.fflags = NOTE_ABSOLUTE | NOTE_LEEWAY | units[i];
        arm.data = 1; // already in the past
        arm.ext[1] = 125;
        if (kevent_qos(fd, &arm, 1, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE) != 1 ||
            out.ident != 42 || out.udata != 99 || out.fflags || out.data != 1 ||
            (out.flags & (EV_ONESHOT | EV_CLEAR)) != (EV_ONESHOT | EV_CLEAR) ||
            out.ext[0] || out.ext[1] != 3 * scales[i]) return 2;
        if (kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE)) return 3;
    }
    arm.fflags = NOTE_ABSOLUTE | NOTE_SECONDS | NOTE_USECONDS;
    if (kevent_qos(fd, &arm, 1, NULL, 0, NULL, NULL, 0) != -1 || errno != EINVAL) return 4;
    arm.fflags = NOTE_ABSOLUTE | NOTE_LEEWAY | NOTE_SECONDS;
    arm.ext[1] = UINT64_MAX;
    if (kevent_qos(fd, &arm, 1, NULL, 0, NULL, NULL, 0) != -1 || errno != ERANGE) return 5;
    arm.ext[1] = 0;
    arm.data = INT64_MAX;
    if (kevent_qos(fd, &arm, 1, NULL, 0, NULL, NULL, 0) != -1 || errno != ERANGE) return 6;
    arm.fflags = NOTE_ABSOLUTE | NOTE_NSECONDS | NOTE_LEEWAY | NOTE_MACH_CONTINUOUS_TIME;
    arm.data = wall_ns() + 5000000000;
    if (kevent_qos(fd, &arm, 1, NULL, 0, NULL, NULL, 0)) return 7;
    arm.data = wall_ns() + 75000000;
    if (kevent_qos(fd, &arm, 1, NULL, 0, NULL, NULL, 0) ||
        kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, 0) != 1 || out.data != 1 ||
        wall_ns() + 1000 < (uint64_t)arm.data) return 8;
    arm.fflags = NOTE_ABSOLUTE | NOTE_MACHTIME | NOTE_MACH_CONTINUOUS_TIME;
    arm.data = mach_continuous_time();
    if (kevent_qos(fd, &arm, 1, &out, 1, NULL, NULL, 0) != 1 || out.data != 1) return 9;
    const unsigned priorities[] = {NOTE_BACKGROUND, NOTE_CRITICAL, NOTE_CRITICAL | NOTE_BACKGROUND};
    mach_timebase_info_data_t timebase;
    if (mach_timebase_info(&timebase)) return 10;
    for (unsigned i = 0; i < 3; ++i) {
        arm.fflags = NOTE_ABSOLUTE | NOTE_MACHTIME | NOTE_LEEWAY | priorities[i];
        uint64_t interval = 20000000ull * timebase.denom / timebase.numer;
        arm.data = mach_absolute_time() + interval;
        arm.ext[1] = interval;
        if (kevent_qos(fd, &arm, 1, &out, 1, NULL, NULL, 0) != 1 ||
            mach_absolute_time() < (uint64_t)arm.data || out.ident != arm.ident ||
            out.data != 1 || out.fflags || out.ext[0] || out.ext[1] != interval ||
            kevent_qos(fd, NULL, 0, &out, 1, NULL, NULL, KEVENT_FLAG_IMMEDIATE)) return 11;
    }
    puts("background and critical Mach deadlines verified");
    puts("absolute wall and continuous timers: units, leeway, rearm, overflow and one-shot verified");
    return close(fd) != 0;
}
