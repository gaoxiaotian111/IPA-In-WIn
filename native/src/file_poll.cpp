#include "kernel_files.h"
#include "guest_process.h"
#include <algorithm>
#include <chrono>
#include <functional>

// select, pselect and poll. xnu-10002.81.5 bsd/kern/sys_generic.c.
namespace ipa {
namespace {
constexpr int16_t poll_in = 1, poll_pri = 2, poll_out = 4, poll_err = 8, poll_hup = 0x10, poll_nval = 0x20;
constexpr int16_t readable = poll_in | 0x40 /* POLLRDNORM */, writable = poll_out; // POLLWRNORM is POLLOUT
struct PollFd { int32_t fd; int16_t events, revents; };
}

// poll(2) bits of a descriptor, or -1 for a kind without an implementation.
int KernelFiles::ready_events(int fd) const {
    const auto it = descriptors_.find(fd);
    if (it == descriptors_.end()) return poll_nval;
    const auto& file = *it->second.file;
    if (file.node) return readable | writable; // vn_select: seltrue
    if (file.pipe) {
        const auto& p = *file.pipe;
        if (!(file.flags & 3)) return (p.used ? readable : 0) | (p.writer_open ? 0 : readable | poll_hup);
        if (!p.reader_open) return writable | poll_hup;
        return Pipe::max_capacity - p.used >= Pipe::atomic_write ? writable : 0;
    }
    // sys_socket.c soo_select, uipc_socket2.c sowriteable. A stream needs a
    // connection first; nothing can arrive without a network.
    if (file.socket) {
        if (file.socket->domain == 32) return (file.socket->control_replies.empty()?0:readable) | writable;
        if (file.socket->local) {
            const auto s = file.socket->local->state();
            return (s.queued_bytes || s.eof || s.error ? readable : 0) | (s.error ? poll_err : 0) | (s.space || s.broken ? writable : 0) |
                (s.eof && s.broken ? poll_hup : 0);
        }
        if (file.socket->host) {
            const auto state = file.socket->host->state();
            return (state.readable ? readable : 0) | (state.writable ? writable : 0) |
                   (state.error ? poll_err : 0) | (state.eof ? poll_hup : 0);
        }
        return file.socket->type == 2 ? writable : 0;
    }
    return -1;
}

int KernelFiles::wait_ready(const std::function<int()>& scan, int64_t timeout_ns, std::unique_lock<std::mutex>& lock, int& error) {
    using Clock = std::chrono::steady_clock;
    const auto begin = Clock::now();
    const auto stop = file_wait_stop_.get_token();
    for (;;) {
        const int found = scan();
        if (found || timeout_ns == 0) return found;
        auto deadline = Clock::time_point::max();
        if (timeout_ns > 0) {
            const auto left = std::chrono::nanoseconds(timeout_ns) - (Clock::now() - begin);
            if (left.count() <= 0) return 0;
            deadline = Clock::now() + left;
        }
        // Socket events, pipe I/O and close all advance this generation under
        // the descriptor lock. No lost wakeup and no fixed one-ms polling.
        const auto generation = readiness_generation_;
        file_locks_changed_.wait_until(lock, stop, deadline,
            [&] { return generation != readiness_generation_; });
        if (stop.stop_requested()) { error = 4; return 0; }
    }
}

bool KernelFiles::poll_call(Cpu& c, int64_t syscall, std::unique_lock<std::mutex>& lock) {
    const auto fail = [&](int e) { c.set_x(0, e); c.set_pstate(c.pstate() | (1u << 29)); return true; };
    const auto done = [&](uint64_t v) { c.set_x(0, v); c.set_pstate(c.pstate() & ~(1u << 29)); return true; };
    const auto unsupported = [&](int fd) {
        c.fault("select or poll on descriptor " + std::to_string(fd) + " (kqueue, NECP or semaphore)", c.pc() - 4, 0);
        return true;
    };
    auto& mem = c.proc.mem;
    int error = 0, odd = -1;
    if (syscall == 230 || syscall == 417) {
        const uint32_t count = uint32_t(c.x(1));
        if (count > nofile_limits_[0] && count > 1024) return fail(22);
        std::vector<PollFd> fds(count);
        if (count && !mem.read(c.x(0), fds.data(), count * sizeof(PollFd))) return fail(14);
        const auto scan = [&] {
            int found = 0;
            for (auto& p : fds) {
                p.revents = 0;
                if (p.fd < 0) continue;
                const int state = ready_events(p.fd);
                if (state < 0) odd = p.fd;
                else p.revents = int16_t(state & (p.events | poll_err | poll_hup | poll_nval));
                found += p.revents != 0;
            }
            return odd >= 0 ? 1 : found;
        };
        const auto ms = int32_t(c.x(2));
        const int found = wait_ready(scan, ms < 0 ? -1 : int64_t(ms) * 1000000, lock, error);
        if (odd >= 0) return unsupported(odd);
        if (error) return fail(error);
        return count && !mem.write(c.x(0), fds.data(), count * sizeof(PollFd)) ? fail(14) : done(found);
    }
    // select (93, 407) takes a timeval, pselect (394, 395) a timespec and a signal mask.
    const bool precise = syscall == 394 || syscall == 395;
    const auto limit = int32_t(c.x(0));
    if (limit < 0) return fail(22);
    const int count = std::min(limit, std::max(descriptor_capacity_, 3));
    if (precise && c.x(5)) {
        c.fault("pselect with a signal mask is not implemented", c.pc() - 4, 0);
        return true;
    }
    int64_t timeout = -1;
    if (c.x(4)) {
        auto value = mem.load<std::array<int64_t, 2>>(c.x(4));
        if (!value) return fail(14);
        auto [seconds, part] = *value;
        if (!precise) part = int64_t(int32_t(part)) * 1000;
        if (seconds < 0 || part < 0 || part >= 1000000000) return fail(22);
        timeout = seconds > INT64_MAX / 2000000000 ? -1 : seconds * 1000000000 + part;
    }
    const size_t words = (size_t(count) + 31) / 32;
    std::array<std::vector<uint32_t>, 3> wanted, result;
    for (int set = 0; set < 3; ++set) {
        wanted[set].resize(words);
        if (c.x(1 + set) && words && !mem.read(c.x(1 + set), wanted[set].data(), words * 4)) return fail(14);
    }
    bool bad = false;
    const auto scan = [&] {
        int found = 0;
        for (auto& r : result) r.assign(words, 0);
        for (int fd = 0; fd < count; ++fd) {
            const uint32_t bit = 1u << (fd % 32);
            if (!((wanted[0][fd / 32] | wanted[1][fd / 32] | wanted[2][fd / 32]) & bit)) continue;
            const int state = ready_events(fd);
            if (state < 0) { odd = fd; return 1; }
            if (state & poll_nval) { bad = true; return 1; }
            const std::array<int, 3> bits{poll_in | poll_hup | poll_err, poll_out | poll_hup | poll_err, poll_pri};
            for (int set = 0; set < 3; ++set)
                if ((wanted[set][fd / 32] & bit) && (state & bits[set])) {
                    result[set][fd / 32] |= bit;
                    ++found;
                }
        }
        return found;
    };
    const int found = wait_ready(scan, timeout, lock, error);
    if (odd >= 0) return unsupported(odd);
    if (bad) return fail(9);
    if (error) return fail(error);
    for (int set = 0; set < 3; ++set)
        if (c.x(1 + set) && words && !mem.write(c.x(1 + set), result[set].data(), words * 4)) return fail(14);
    return done(found);
}
}
