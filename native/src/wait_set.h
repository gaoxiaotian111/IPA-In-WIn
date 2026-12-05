// Blocking on kernel state guarded by one mutex.
//
// A waiter registers the condition it waits for. notify_all(), called with the
// mutex held, evaluates the conditions and wakes only the threads that can
// proceed: one event does not send every blocked guest thread after the lock.
#pragma once
#include <chrono>
#include <condition_variable>
#include <list>
#include <mutex>
#include <optional>
#ifdef _WIN32
#include <memory>
#endif

namespace ipa {
#ifdef _WIN32
// Per host thread: an auto-reset event and a high resolution timer. Condition
// variables round a timeout up to the next scheduler tick.
class PreciseWait {
public:
    PreciseWait();
    ~PreciseWait();
    static PreciseWait& current();
    // Returns on signal() or when the deadline passes.
    void wait(const std::chrono::steady_clock::time_point* deadline);
    void signal();
private:
    void* event_;
    void* timer_;
};
#endif

class WaitSet {
public:
    using Lock = std::unique_lock<std::mutex>;
    using Time = std::chrono::steady_clock::time_point;

    // `ready` must only read state guarded by the mutex: it also runs on the
    // thread that calls notify_all().
    template<class Ready>
    void wait(Lock& lock, Ready ready) {
        while (!ready()) block(lock, condition(ready), nullptr);
    }
    template<class Ready>
    bool wait_until(Lock& lock, Time deadline, Ready ready) {
        while (!ready()) {
            if (std::chrono::steady_clock::now() >= deadline) return ready();
            block(lock, condition(ready), &deadline);
        }
        return true;
    }
    template<class Rep, class Period, class Ready>
    bool wait_for(Lock& lock, std::chrono::duration<Rep, Period> time, Ready ready) {
        return wait_until(lock, std::chrono::steady_clock::now() + time, ready);
    }
    // For a condition that changes state: evaluated by the waiting thread only,
    // which therefore wakes at every event.
    template<class Ready>
    void wait_self(Lock& lock, Ready ready) {
        while (!ready()) block(lock, {}, nullptr);
    }
    template<class Ready>
    bool wait_self_until(Lock& lock, Time deadline, Ready ready) {
        while (!ready()) {
            if (std::chrono::steady_clock::now() >= deadline) return ready();
            block(lock, {}, &deadline);
        }
        return true;
    }
    // Interchangeable threads, such as idle workers: an event wakes the most
    // recent one. After consuming its work a thread calls notify_all() again.
    template<class Ready>
    void wait_any(Lock& lock, const void* group, Ready ready) {
        while (!ready()) block(lock, condition(ready), nullptr, group);
    }
    void notify_all();

private:
    struct Condition {
        bool (*evaluate)(void*) = nullptr;
        void* context = nullptr;
    };
    template<class Ready>
    static Condition condition(Ready& ready) {
        return {[](void* context) { return bool((*static_cast<Ready*>(context))()); }, &ready};
    }
    struct Waiter {
        Condition condition;
        const void* group;
        bool signaled = false;
#ifdef _WIN32
        PreciseWait* thread;
#else
        std::condition_variable wake;
#endif
    };
    void block(Lock& lock, Condition ready, const Time* deadline, const void* group = nullptr);
    std::list<Waiter*> waiters_;
};

// One service thread sleeping until a deadline or a notification.
class AlarmClock {
public:
    void wait(std::unique_lock<std::mutex>& lock, const std::chrono::steady_clock::time_point* deadline);
    void notify_one(); // mutex held
private:
#ifdef _WIN32
    PreciseWait* thread_ = nullptr;
#else
    std::condition_variable wake_;
#endif
};
} // namespace ipa
