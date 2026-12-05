#include "kernel_files.h"
#include "guest_process.h"
#include <algorithm>

namespace ipa {
// xnu-10002.81.5 bsd/sys/fcntl.h::flock (Darwin ARM64).
struct GuestFlock {
    int64_t start, length;
    int32_t pid;
    int16_t type, whence;
};
static_assert(sizeof(GuestFlock) == 24);

void KernelFiles::release_file_locks(OpenFile& file, const void* owner) {
    if (file.node && std::erase_if(file.node->locks, [&](const FileLock& held) { return held.owner == owner; }))
        file_locks_changed_.notify_all();
}

int KernelFiles::whole_file_lock(Cpu& c, OpenFile& file, uint32_t operation, std::unique_lock<std::mutex>& lock) {
    // xnu-10002.81.5 kern_descrip.c sys_flock: LOCK_SH 1, LOCK_EX 2, LOCK_NB 4,
    // LOCK_UN 8. The open description owns the lock, whatever its access mode.
    constexpr int16_t read_lock = 1, write_lock = 3;
    if (!file.node) return 45; // ENOTSUP
    auto& locks = file.node->locks;
    if (operation & 8) {
        release_file_locks(file, &file);
        return 0;
    }
    if (!(operation & 3)) return 9;
    const int16_t type = operation & 2 ? write_lock : read_lock;
    auto available = [&] {
        return std::none_of(locks.begin(), locks.end(), [&](const FileLock& held) {
            return held.owner != &file && (type == write_lock || held.type == write_lock);
        });
    };
    if (!available()) {
        if (operation & 4) return 35; // EWOULDBLOCK
        // A change of the type gives up the old lock while it waits.
        release_file_locks(file, &file);
        if (!file_locks_changed_.wait(lock, file_wait_stop_.get_token(), available)) return 4;
    }
    std::erase_if(locks, [&](const FileLock& held) { return held.owner == &file; });
    locks.push_back({0, UINT64_MAX, &file, int32_t(c.proc.pid), type});
    std::stable_sort(locks.begin(), locks.end(), [](const FileLock& a, const FileLock& b) { return a.begin < b.begin; });
    file_locks_changed_.notify_all();
    return 0;
}

int KernelFiles::record_lock(Cpu& c, OpenFile& file, int command, std::unique_lock<std::mutex>& lock) {
    constexpr int16_t read_lock = 1, unlock = 2, write_lock = 3;
    // F_GETLK 7, F_SETLK 8, F_SETLKW 9, F_SETLKWTIMEOUT 10: the process owns these.
    const bool posix = command < 90;
    const bool query = command == 92 || command == 7;
    const void* owner = posix ? static_cast<const void*>(this) : &file;
    if (!file.node) return 9;
    auto request = c.proc.mem.load<GuestFlock>(c.x(2));
    if (!request) return 14;
    auto& fl = *request;
    using Clock = std::chrono::steady_clock;
    auto deadline = Clock::time_point::max();
    if (command == 93 || command == 10) {
        // kern_descrip.c copies struct flocktimeout; kern_synch.c::msleep
        // interprets a zero timespec as no deadline, otherwise a relative interval.
        auto timeout = c.proc.mem.load<std::array<int64_t,2>>(c.x(2) + sizeof(GuestFlock));
        if (!timeout) return 14;
        if ((*timeout)[0] || (*timeout)[1]) {
            uint64_t ns = uint64_t((*timeout)[0]) * 1000000000 + uint64_t((*timeout)[1]);
            auto now = Clock::now();
            if (ns < uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(deadline - now).count()))
                deadline = now + std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(ns));
        }
    }
    // kern_descrip.c::check_file_seek_range, fcntl_nocancel. SEEK_CUR
    // adjusts l_start even when GETLK finds no conflict and copies it back.
    if (fl.whence == 1) {
        if (fl.start > INT64_MAX - int64_t(file.offset)) return 84;
        fl.start += int64_t(file.offset);
    }
    auto check_range = [&] (int64_t start) {
        if (start < 0 || fl.length < -start) return 22;
        if (fl.length > 0 && fl.length - 1 > INT64_MAX - start) return 84;
        return 0;
    };
    if (fl.whence == 0 || fl.whence == 1)
        if (int error = check_range(fl.start)) return error;
    if (fl.type != read_lock && fl.type != write_lock && fl.type != unlock) return 22;
    if (query && (fl.whence < 0 || fl.whence > 2)) return 22;
    if (!query && ((fl.type == read_lock && (file.flags & 3) == 1) ||
                   (fl.type == write_lock && !(file.flags & 3)))) return 9;
    auto& locks = file.node->locks;
    auto reply = [&] { return c.proc.mem.store(c.x(2), fl) ? 0 : 14; };
    // kern_lockf.c::lf_advlock returns before SEEK_END resolution when an
    // unlock or query encounters an inode without locks.
    if (locks.empty() && (query || fl.type == unlock)) {
        fl.type = unlock;
        return query ? reply() : 0;
    }
    if (fl.whence < 0 || fl.whence > 2) return 22;
    int64_t start = fl.start;
    if (fl.whence == 2) {
        const auto size = file.node->size();
        if (size > INT64_MAX || start > INT64_MAX - int64_t(size)) return 84;
        start += int64_t(size);
        if (int error = check_range(start)) return error;
    }
    uint64_t begin = uint64_t(start), end = UINT64_MAX;
    if (fl.length < 0) {
        end = begin;
        begin = uint64_t(start + fl.length);
    } else if (fl.length > 0) {
        end = begin + uint64_t(fl.length);
    }
    // lf_getblock/lf_getlock: only different fileglobs conflict. The pid
    // is meaningful for an OFD lock acquired on a confined description.
    if (query || fl.type != unlock) {
        auto conflicting = [&] {
            return std::find_if(locks.begin(), locks.end(), [&](const FileLock& held) {
                return held.owner != owner && end > held.begin && begin < held.end &&
                       (fl.type == write_lock || held.type == write_lock);
            });
        };
        if (auto hit = conflicting(); hit != locks.end() && query) {
            const auto& held = *hit;
            fl.type = held.type;
            fl.whence = 0;
            fl.start = int64_t(held.begin);
            fl.length = held.end == UINT64_MAX || held.end - held.begin > INT64_MAX
                ? 0 : int64_t(held.end - held.begin);
            fl.pid = held.pid;
            return reply();
        }
        if (query) {
            fl.type = unlock;
            return reply();
        }
        if (conflicting() != locks.end()) {
            if (command == 90 || command == 8) return 35; // nonblocking, EAGAIN
            auto stop = file_wait_stop_.get_token();
            auto available = [&] { return conflicting() == locks.end(); };
            bool ready = deadline == Clock::time_point::max() ?
                file_locks_changed_.wait(lock, stop, available) :
                file_locks_changed_.wait_until(lock, stop, deadline, available);
            // kern_lockf.c::lf_setlock converts EWOULDBLOCK to ETIMEDOUT.
            if (!ready) return stop.stop_requested() ? 4 : 60;
        }
    }
    // lf_setlock / lf_clearlock / lf_coalesce_adjacent. Replace only this
    // owner's requested bytes, preserving both outside fragments on split.
    std::vector<FileLock> next;
    for (const auto& held : locks) {
        if (held.owner != owner || end <= held.begin || begin >= held.end) {
            next.push_back(held);
            continue;
        }
        if (held.begin < begin) next.push_back({held.begin, begin, held.owner, held.pid, held.type});
        if (held.end > end) next.push_back({end, held.end, held.owner, held.pid, held.type});
    }
    if (fl.type != unlock) {
        int32_t pid = posix || file.confined ? int32_t(c.proc.pid) : -1;
        std::erase_if(next, [&](const FileLock& held) {
            if (held.owner != owner || held.type != fl.type) return false;
            if (held.end == begin) { begin = held.begin; return true; }
            if (held.begin == end) { end = held.end; return true; }
            return false;
        });
        next.push_back({begin, end, owner, pid, fl.type});
    }
    std::stable_sort(next.begin(), next.end(), [](const FileLock& a, const FileLock& b) {
        return a.begin < b.begin;
    });
    locks.swap(next);
    file_locks_changed_.notify_all();
    return 0;
}
}
