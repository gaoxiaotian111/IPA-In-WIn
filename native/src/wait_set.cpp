#include "wait_set.h"

#include <algorithm>
#include <stdexcept>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
#endif

namespace ipa {
#ifdef _WIN32
PreciseWait::PreciseWait()
    : event_(CreateEventW(nullptr, FALSE, FALSE, nullptr)),
      timer_(CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS)) {
    if (!timer_) timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS); // before Windows 10 1803
    if (!event_ || !timer_) throw std::runtime_error("cannot create a guest wait object");
}
PreciseWait::~PreciseWait() {
    CloseHandle(event_);
    CloseHandle(timer_);
}
PreciseWait& PreciseWait::current() {
    thread_local PreciseWait instance;
    return instance;
}
void PreciseWait::signal() { SetEvent(event_); }
void PreciseWait::wait(const std::chrono::steady_clock::time_point* deadline) {
    if (!deadline) {
        WaitForSingleObject(event_, INFINITE);
        return;
    }
    const auto remaining = std::chrono::duration_cast<std::chrono::nanoseconds>(*deadline - std::chrono::steady_clock::now()).count();
    if (remaining <= 0) {
        WaitForSingleObject(event_, 0);
        return;
    }
    LARGE_INTEGER due;
    due.QuadPart = -std::max<long long>(1, remaining / 100); // relative, 100 ns units
    if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
        WaitForSingleObject(event_, DWORD(std::min<long long>(remaining / 1000000 + 1, 60000)));
        return;
    }
    const HANDLE handles[] = {event_, timer_};
    WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    CancelWaitableTimer(timer_);
}

void WaitSet::block(Lock& lock, Condition ready, const Time* deadline, const void* group) {
    Waiter waiter{ready, group, false, &PreciseWait::current()};
    const auto position = waiters_.insert(waiters_.begin(), &waiter);
    lock.unlock();
    waiter.thread->wait(deadline);
    lock.lock();
    waiters_.erase(position);
}
void WaitSet::notify_all() {
    // A group whose previous wakeup has not been consumed needs no other one.
    const void* pending[8];
    size_t groups = 0;
    const auto handled = [&](const void* group) { return std::find(pending, pending + groups, group) != pending + groups; };
    for (auto* waiter : waiters_)
        if (waiter->group && waiter->signaled && !handled(waiter->group) && groups < 8) pending[groups++] = waiter->group;
    for (auto* waiter : waiters_) {
        if (waiter->signaled || (waiter->group && handled(waiter->group))) continue;
        if (waiter->condition.evaluate && !waiter->condition.evaluate(waiter->condition.context)) continue;
        waiter->signaled = true;
        waiter->thread->signal();
        if (waiter->group && groups < 8) pending[groups++] = waiter->group;
    }
}

void AlarmClock::wait(std::unique_lock<std::mutex>& lock, const std::chrono::steady_clock::time_point* deadline) {
    thread_ = &PreciseWait::current();
    lock.unlock();
    thread_->wait(deadline);
    lock.lock();
}
void AlarmClock::notify_one() { if (thread_) thread_->signal(); }
#else
void WaitSet::block(Lock& lock, Condition ready, const Time* deadline, const void* group) {
    Waiter waiter{ready, group, false, {}};
    const auto position = waiters_.insert(waiters_.begin(), &waiter);
    if (deadline) waiter.wake.wait_until(lock, *deadline);
    else waiter.wake.wait(lock);
    waiters_.erase(position);
}
void WaitSet::notify_all() {
    for (auto* waiter : waiters_) {
        if (waiter->signaled || (waiter->condition.evaluate && !waiter->condition.evaluate(waiter->condition.context))) continue;
        waiter->signaled = true;
        waiter->wake.notify_one();
    }
}
void AlarmClock::wait(std::unique_lock<std::mutex>& lock, const std::chrono::steady_clock::time_point* deadline) {
    if (deadline) wake_.wait_until(lock, *deadline);
    else wake_.wait(lock);
}
void AlarmClock::notify_one() { wake_.notify_one(); }
#endif
} // namespace ipa
