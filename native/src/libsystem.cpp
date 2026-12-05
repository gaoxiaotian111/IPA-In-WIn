// Minimal host implementation of libSystem functions (route A bootstrap).
//
// This is deliberately small: enough for self-built test programs and to
// reach the first missing symbol of real apps. Every function either does
// the real work or fails explicitly; nothing returns a fake success.
#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "cpu.h"
#include "guest_process.h"

namespace ipa {

namespace {

constexpr int kEINVAL = 22, kENOMEM = 12, kESRCH = 3, kEBUSY = 16, kEDEADLK = 11, kEPERM = 1;

// ---- guest memory helpers ----------------------------------------------------

bool readable(Cpu& c, uint64_t a, uint64_t n) {
    if (n == 0) return true;
    if (c.proc.mem.check(a, n, kProtRead)) return true;
    c.fault("libsystem read of invalid memory at " + c.proc.describe(a), c.pc(), a);
    return false;
}

bool writable(Cpu& c, uint64_t a, uint64_t n) {
    if (n == 0) return true;
    if (c.proc.mem.check(a, n, kProtWrite)) return true;
    c.fault("libsystem write to invalid memory at " + c.proc.describe(a), c.pc(), a);
    return false;
}

std::optional<std::string> cstr(Cpu& c, uint64_t a) {
    auto s = c.proc.mem.cstring(a);
    if (!s) c.fault("libsystem read of invalid string at " + c.proc.describe(a), c.pc(), a);
    return s;
}

void set_errno(Cpu& c, int e) { c.proc.mem.store<int32_t>(c.thread.errno_address(), e); }

// ---- printf -----------------------------------------------------------------

// Darwin arm64 passes every variadic argument in its own 8-byte stack slot
// (doubles included); va_list is a plain pointer to the next slot.
struct VaList {
    Cpu& c;
    uint64_t p;
    bool ok = true;
    uint64_t next() {
        uint64_t v = 0;
        if (!c.proc.mem.check(p, 8, kProtRead)) {
            ok = false;
            return 0;
        }
        std::memcpy(&v, c.proc.mem.ptr(p), 8);
        p += 8;
        return v;
    }
};

// Supports flags -+ #0, width/precision (incl. *), length hh h l ll z j t q L,
// conversions d i u o x X c s p f F e E g G a A %. %n is refused.
std::optional<std::string> format(Cpu& c, const std::string& fmt, VaList& va) {
    std::string out;
    for (size_t i = 0; i < fmt.size(); ++i) {
        if (fmt[i] != '%') {
            out += fmt[i];
            continue;
        }
        std::string spec = "%";
        ++i;
        while (i < fmt.size() && std::strchr("-+ #0'", fmt[i])) spec += fmt[i++];
        auto number = [&]() {
            if (i < fmt.size() && fmt[i] == '*') {
                spec += std::to_string(int32_t(va.next()));
                ++i;
                return;
            }
            while (i < fmt.size() && std::isdigit(uint8_t(fmt[i]))) spec += fmt[i++];
        };
        number();
        if (i < fmt.size() && fmt[i] == '.') {
            spec += fmt[i++];
            number();
        }
        int longs = 0;
        bool size_t_like = false, half = false, quarter = false;
        while (i < fmt.size() && std::strchr("hlzjtqL", fmt[i])) {
            const char m = fmt[i++];
            if (m == 'l' || m == 'q' || m == 'L') ++longs;
            else if (m == 'z' || m == 'j' || m == 't') size_t_like = true;
            else if (m == 'h') { if (half) quarter = true; half = true; }
        }
        if (i >= fmt.size()) break;
        const char conv = fmt[i];
        char buf[512];
        switch (conv) {
        case '%': out += '%'; break;
        case 'd': case 'i': {
            int64_t v = int64_t(va.next());
            if (!longs && !size_t_like) v = quarter ? int8_t(v) : half ? int16_t(v) : int32_t(v);
            std::snprintf(buf, sizeof buf, (spec + "lld").c_str(), (long long)v);
            out += buf;
            break;
        }
        case 'u': case 'o': case 'x': case 'X': {
            uint64_t v = va.next();
            if (!longs && !size_t_like) v = quarter ? uint8_t(v) : half ? uint16_t(v) : uint32_t(v);
            std::snprintf(buf, sizeof buf, (spec + "ll" + conv).c_str(), (unsigned long long)v);
            out += buf;
            break;
        }
        case 'c':
            std::snprintf(buf, sizeof buf, (spec + "c").c_str(), int(uint8_t(va.next())));
            out += buf;
            break;
        case 'p':
            std::snprintf(buf, sizeof buf, "0x%llx", (unsigned long long)va.next());
            out += buf;
            break;
        case 's': {
            const uint64_t a = va.next();
            std::string s = "(null)";
            if (a) {
                auto v = cstr(c, a);
                if (!v) return std::nullopt;
                s = *v;
            }
            // Width/precision on strings: format via host with a temporary.
            std::vector<char> big(s.size() + 1024);
            std::snprintf(big.data(), big.size(), (spec + "s").c_str(), s.c_str());
            out += big.data();
            break;
        }
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            const uint64_t bits = va.next();
            double d;
            std::memcpy(&d, &bits, 8);
            std::snprintf(buf, sizeof buf, (spec + conv).c_str(), d);
            out += buf;
            break;
        }
        case 'n':
            c.fault("printf %n is not supported", c.pc(), 0);
            return std::nullopt;
        default:
            c.fault(std::string("printf conversion %") + conv + " is not supported", c.pc(), 0);
            return std::nullopt;
        }
        if (!va.ok) {
            c.fault("printf argument outside the stack", c.pc(), va.p);
            return std::nullopt;
        }
    }
    return out;
}

int fd_for_stream(Process& p, uint64_t stream) {
    if (stream == p.stdout_file) return 1;
    if (stream == p.stderr_file) return 2;
    return -1;
}

// ---- mutexes ----------------------------------------------------------------

// Darwin pthread_mutex_t is 64 bytes: a signature followed by opaque state.
// The host keeps the real lock, keyed by the guest address.
struct HostMutex {
    std::recursive_mutex m;
    bool recursive = false;
    std::atomic<uint64_t> owner{0};  // read by other threads
    int depth = 0;                   // only touched by the owner
};

class MutexTable {
public:
    HostMutex& get(uint64_t addr) {
        std::lock_guard lock(mutex_);
        auto& p = table_[addr];
        if (!p) p = std::make_unique<HostMutex>();
        return *p;
    }
    void erase(uint64_t addr) {
        std::lock_guard lock(mutex_);
        table_.erase(addr);
    }

private:
    std::mutex mutex_;
    std::unordered_map<uint64_t, std::unique_ptr<HostMutex>> table_;
};

constexpr uint32_t kMutexSig = 0x32AAABA7;        // _PTHREAD_MUTEX_SIG
constexpr uint32_t kMutexSigInit = 0x32AAABA7;    // PTHREAD_MUTEX_INITIALIZER
constexpr uint32_t kRecursiveSigInit = 0x32AAABA2;  // PTHREAD_RECURSIVE_MUTEX_INITIALIZER
constexpr int kPthreadMutexRecursive = 2;

void thread_main(std::shared_ptr<GuestThread> t, uint64_t fn, uint64_t arg) {
    GuestThread::current = t.get();
    RunResult r = t->call(fn, {arg});
    Process& p = t->proc;
    if (r.stop == Stop::Returned) {
        t->exit_value = r.x0;
    } else if (r.stop == Stop::Fault) {
        if (t->fault) p.record_fault(*t->fault);
        p.request_exit(134);
    }
    t->finished = true;
    p.kernel.release_thread_exception_ports(*t);
    if (t->detached) p.forget_thread(t->pthread_self());
}

}  // namespace

void register_libsystem(Process& proc) {
    Hle& h = proc.hle;
    auto mutexes = std::make_shared<MutexTable>();

    // FILE objects for stdout/stderr: opaque guest storage, recognised by address.
    std::vector<uint8_t> file_obj(0x98, 0);
    proc.stdout_file = h.add_data("<stdout FILE>", file_obj.size(), file_obj.data());
    proc.stderr_file = h.add_data("<stderr FILE>", file_obj.size(), file_obj.data());
    h.add_data("___stdoutp", 8, &proc.stdout_file, 8);
    h.add_data("___stderrp", 8, &proc.stderr_file, 8);
    const uint64_t guard = 0x5f3c9a2e7d10b4c8ull;  // fixed so runs are reproducible
    h.add_data("___stack_chk_guard", 8, &guard, 8);

    // ---- memory ----
    h.add_function("_malloc", [](Cpu& c) { c.ret(c.proc.heap.alloc(c.x(0))); });
    h.add_function("_calloc", [](Cpu& c) {
        const uint64_t n = c.x(0), s = c.x(1);
        if (s && n > ~uint64_t(0) / s) return c.ret(0);
        c.ret(c.proc.heap.alloc(n * s, 16, true));
    });
    h.add_function("_free", [](Cpu& c) {
        if (!c.proc.heap.free(c.x(0))) c.fault("free() of a pointer that is not a live malloc block: " + c.proc.describe(c.x(0)), c.pc(), c.x(0));
    });
    h.add_function("_malloc_size", [](Cpu& c) { c.ret(c.proc.heap.usable_size(c.x(0)).value_or(0)); });
    h.add_function("_realloc", [](Cpu& c) {
        const uint64_t old = c.x(0), size = c.x(1);
        if (!old) return c.ret(c.proc.heap.alloc(size));
        auto old_size = c.proc.heap.usable_size(old);
        if (!old_size) return c.fault("realloc() of a pointer that is not a live malloc block", c.pc(), old);
        if (size <= *old_size && size > *old_size / 2) return c.ret(old);
        const uint64_t p = c.proc.heap.alloc(size);
        if (!p) return c.ret(0);
        std::memcpy(c.proc.mem.ptr(p), c.proc.mem.ptr(old), std::min(size, *old_size));
        c.proc.heap.free(old);
        c.ret(p);
    });
    h.add_function("_posix_memalign", [](Cpu& c) {
        const uint64_t out = c.x(0), align = c.x(1), size = c.x(2);
        if (align < 8 || (align & (align - 1))) return c.ret(kEINVAL);
        const uint64_t p = c.proc.heap.alloc(size, align);
        if (!p) return c.ret(kENOMEM);
        if (!writable(c, out, 8)) return;
        c.proc.mem.store<uint64_t>(out, p);
        c.ret(0);
    });

    // ---- string / memory functions ----
    auto memmove_fn = [](Cpu& c) {
        const uint64_t d = c.x(0), s = c.x(1), n = c.x(2);
        if (!readable(c, s, n) || !writable(c, d, n)) return;
        std::memmove(c.proc.mem.ptr(d), c.proc.mem.ptr(s), n);
        c.ret(d);
    };
    h.add_function("_memcpy", memmove_fn);
    h.add_function("_memmove", memmove_fn);
    h.add_function("___memcpy_chk", memmove_fn);
    h.add_function("___memmove_chk", memmove_fn);
    auto memset_fn = [](Cpu& c) {
        const uint64_t d = c.x(0), n = c.x(2);
        if (!writable(c, d, n)) return;
        std::memset(c.proc.mem.ptr(d), int(c.x(1) & 0xFF), n);
        c.ret(d);
    };
    h.add_function("_memset", memset_fn);
    h.add_function("___memset_chk", memset_fn);
    auto bzero_fn = [](Cpu& c) {
        const uint64_t d = c.x(0), n = c.x(1);
        if (!writable(c, d, n)) return;
        std::memset(c.proc.mem.ptr(d), 0, n);
    };
    h.add_function("_bzero", bzero_fn);
    h.add_function("___bzero", bzero_fn);
    h.add_function("_memcmp", [](Cpu& c) {
        const uint64_t a = c.x(0), b = c.x(1), n = c.x(2);
        if (!readable(c, a, n) || !readable(c, b, n)) return;
        const int r = std::memcmp(c.proc.mem.ptr(a), c.proc.mem.ptr(b), n);
        c.ret(uint64_t(int64_t(r < 0 ? -1 : r > 0 ? 1 : 0)));
    });
    h.add_function("_strlen", [](Cpu& c) {
        if (auto s = cstr(c, c.x(0))) c.ret(s->size());
    });
    h.add_function("_strcmp", [](Cpu& c) {
        auto a = cstr(c, c.x(0));
        if (!a) return;
        auto b = cstr(c, c.x(1));
        if (!b) return;
        const int r = std::strcmp(a->c_str(), b->c_str());
        c.ret(uint64_t(int64_t(r < 0 ? -1 : r > 0 ? 1 : 0)));
    });
    h.add_function("_strncmp", [](Cpu& c) {
        const uint64_t n = c.x(2);
        auto a = c.proc.mem.cstring(c.x(0), n);
        auto b = c.proc.mem.cstring(c.x(1), n);
        // cstring(max) fails when no NUL within n; compare raw bytes then.
        std::string sa = a ? *a : std::string(reinterpret_cast<const char*>(c.proc.mem.ptr(c.x(0))), readable(c, c.x(0), n) ? n : 0);
        std::string sb = b ? *b : std::string(reinterpret_cast<const char*>(c.proc.mem.ptr(c.x(1))), readable(c, c.x(1), n) ? n : 0);
        const int r = std::strncmp(sa.c_str(), sb.c_str(), n);
        c.ret(uint64_t(int64_t(r < 0 ? -1 : r > 0 ? 1 : 0)));
    });
    h.add_function("_strcpy", [](Cpu& c) {
        auto s = cstr(c, c.x(1));
        if (!s || !writable(c, c.x(0), s->size() + 1)) return;
        std::memcpy(c.proc.mem.ptr(c.x(0)), s->c_str(), s->size() + 1);
        c.ret(c.x(0));
    });
    h.add_function("_strchr", [](Cpu& c) {
        auto s = cstr(c, c.x(0));
        if (!s) return;
        const char ch = char(c.x(1));
        if (ch == 0) return c.ret(c.x(0) + s->size());
        const size_t p = s->find(ch);
        c.ret(p == std::string::npos ? 0 : c.x(0) + p);
    });
    h.add_function("_strrchr", [](Cpu& c) {
        auto s = cstr(c, c.x(0));
        if (!s) return;
        const char ch = char(c.x(1));
        if (ch == 0) return c.ret(c.x(0) + s->size());
        const size_t p = s->rfind(ch);
        c.ret(p == std::string::npos ? 0 : c.x(0) + p);
    });
    h.add_function("_strdup", [](Cpu& c) {
        auto s = cstr(c, c.x(0));
        if (!s) return;
        const uint64_t p = c.proc.heap.alloc(s->size() + 1);
        if (!p) return c.ret(0);
        std::memcpy(c.proc.mem.ptr(p), s->c_str(), s->size() + 1);
        c.ret(p);
    });

    // ---- stdio ----
    h.add_function("_write", [](Cpu& c) {
        const int fd = int(c.x(0));
        const uint64_t buf = c.x(1), n = c.x(2);
        if (fd != 1 && fd != 2) {
            set_errno(c, 9);  // EBADF: no file descriptors besides stdout/stderr yet
            return c.ret(uint64_t(-1));
        }
        if (!readable(c, buf, n)) return;
        c.proc.guest_write(fd, reinterpret_cast<const char*>(c.proc.mem.ptr(buf)), n);
        c.ret(n);
    });
    h.add_function("_puts", [](Cpu& c) {
        auto s = cstr(c, c.x(0));
        if (!s) return;
        *s += '\n';
        c.proc.guest_write(1, s->data(), s->size());
        c.ret(1);
    });
    h.add_function("_putchar", [](Cpu& c) {
        const char ch = char(c.x(0));
        c.proc.guest_write(1, &ch, 1);
        c.ret(uint8_t(ch));
    });
    h.add_function("_printf", [](Cpu& c) {
        auto f = cstr(c, c.x(0));
        if (!f) return;
        VaList va{c, c.sp()};
        auto s = format(c, *f, va);
        if (!s) return;
        c.proc.guest_write(1, s->data(), s->size());
        c.ret(s->size());
    });
    h.add_function("_vprintf", [](Cpu& c) {
        auto f = cstr(c, c.x(0));
        if (!f) return;
        VaList va{c, c.x(1)};
        auto s = format(c, *f, va);
        if (!s) return;
        c.proc.guest_write(1, s->data(), s->size());
        c.ret(s->size());
    });
    h.add_function("_fprintf", [](Cpu& c) {
        const int fd = fd_for_stream(c.proc, c.x(0));
        if (fd < 0) return c.fault("fprintf to a FILE other than stdout/stderr is not supported", c.pc(), c.x(0));
        auto f = cstr(c, c.x(1));
        if (!f) return;
        VaList va{c, c.sp()};
        auto s = format(c, *f, va);
        if (!s) return;
        c.proc.guest_write(fd, s->data(), s->size());
        c.ret(s->size());
    });
    auto snprintf_impl = [](Cpu& c, uint64_t va_ptr) {
        const uint64_t buf = c.x(0), size = c.x(1);
        auto f = cstr(c, c.x(2));
        if (!f) return;
        VaList va{c, va_ptr};
        auto s = format(c, *f, va);
        if (!s) return;
        if (size) {
            const uint64_t n = std::min<uint64_t>(s->size(), size - 1);
            if (!writable(c, buf, n + 1)) return;
            std::memcpy(c.proc.mem.ptr(buf), s->data(), n);
            c.proc.mem.ptr(buf)[n] = 0;
        }
        c.ret(s->size());
    };
    h.add_function("_snprintf", [snprintf_impl](Cpu& c) { snprintf_impl(c, c.sp()); });
    h.add_function("_vsnprintf", [snprintf_impl](Cpu& c) { snprintf_impl(c, c.x(3)); });
    h.add_function("_fputs", [](Cpu& c) {
        const int fd = fd_for_stream(c.proc, c.x(1));
        if (fd < 0) return c.fault("fputs to a FILE other than stdout/stderr is not supported", c.pc(), c.x(1));
        auto s = cstr(c, c.x(0));
        if (!s) return;
        c.proc.guest_write(fd, s->data(), s->size());
        c.ret(1);
    });
    h.add_function("_fflush", [](Cpu& c) { c.ret(0); });

    // ---- process ----
    h.add_function("_exit", [](Cpu& c) {
        c.proc.request_exit(int(c.x(0)));
        c.stop(Stop::Exit);
    });
    h.add_function("__exit", [](Cpu& c) {
        c.proc.request_exit(int(c.x(0)));
        c.stop(Stop::Exit);
    });
    h.add_function("_abort", [](Cpu& c) { c.fault("abort() called from " + c.proc.describe(c.x(30)), c.pc(), 0); });
    h.add_function("___stack_chk_fail", [](Cpu& c) { c.fault("stack buffer overflow detected (__stack_chk_fail)", c.pc(), 0); });
    h.add_function("_atexit", [](Cpu& c) {
        std::lock_guard lock(c.proc.atexit_mutex);
        c.proc.atexit_handlers.push_back({c.x(0), 0, false});
        c.ret(0);
    });
    h.add_function("___cxa_atexit", [](Cpu& c) {
        std::lock_guard lock(c.proc.atexit_mutex);
        c.proc.atexit_handlers.push_back({c.x(0), c.x(1), true});
        c.ret(0);
    });
    h.add_function("_getpid", [](Cpu& c) { c.ret(c.proc.pid); });
    h.add_function("___error", [](Cpu& c) { c.ret(c.thread.errno_address()); });
    h.add_function("dyld_stub_binder", [](Cpu& c) {
        c.fault("dyld_stub_binder reached: lazy binding should have been resolved at load", c.pc(), 0);
    });

    // ---- time ----
    h.add_function("_mach_absolute_time", [](Cpu& c) { c.ret(c.GetCNTPCT()); });
    h.add_function("_mach_timebase_info", [](Cpu& c) {
        if (!writable(c, c.x(0), 8)) return;
        c.proc.mem.store<uint32_t>(c.x(0), 125);  // 24 MHz ticks -> ns
        c.proc.mem.store<uint32_t>(c.x(0) + 4, 3);
        c.ret(0);
    });
    h.add_function("_usleep", [](Cpu& c) {
        std::this_thread::sleep_for(std::chrono::microseconds(c.x(0) & 0xFFFFFFFF));
        c.ret(0);
    });
    h.add_function("_sched_yield", [](Cpu& c) {
        std::this_thread::yield();
        c.ret(0);
    });

    // ---- pthread ----
    h.add_function("_pthread_self", [](Cpu& c) { c.ret(c.thread.pthread_self()); });
    h.add_function("_pthread_create", [](Cpu& c) {
        const uint64_t out = c.x(0), fn = c.x(2), arg = c.x(3);
        if (!writable(c, out, 8)) return;
        std::string error;
        auto t = c.proc.create_thread(c.proc.opts.thread_stack, error);
        if (!t) return c.ret(11);  // EAGAIN
        c.proc.mem.store<uint64_t>(out, t->pthread_self());
        t->host = std::thread(thread_main, t, fn, arg);
        c.ret(0);
    });
    h.add_function("_pthread_join", [](Cpu& c) {
        const uint64_t id = c.x(0), out = c.x(1);
        if (id == c.thread.pthread_self()) return c.ret(kEDEADLK);
        auto t = c.proc.find_thread(id);
        if (!t || t->detached) return c.ret(kESRCH);
        if (t->host.joinable()) t->host.join();
        if (out) {
            if (!writable(c, out, 8)) return;
            c.proc.mem.store<uint64_t>(out, t->exit_value);
        }
        c.proc.forget_thread(id);
        c.ret(0);
    });
    h.add_function("_pthread_detach", [](Cpu& c) {
        auto t = c.proc.find_thread(c.x(0));
        if (!t) return c.ret(kESRCH);
        t->detached = true;
        if (t->finished) {
            if (t->host.joinable()) t->host.join();
            c.proc.forget_thread(c.x(0));
        } else if (t->host.joinable()) {
            t->host.detach();
        }
        c.ret(0);
    });
    h.add_function("_pthread_exit", [](Cpu& c) {
        c.thread.exit_value = c.x(0);
        if (c.depth != 0) return c.fault("pthread_exit from a nested host->guest call is not supported", c.pc(), 0);
        c.stop(Stop::ThreadExit);
    });
    h.add_function("_pthread_mutexattr_init", [](Cpu& c) {
        if (!writable(c, c.x(0), 16)) return;
        c.proc.mem.store<uint64_t>(c.x(0), 0x4D545841);  // _PTHREAD_MUTEX_ATTR_SIG
        c.proc.mem.store<uint64_t>(c.x(0) + 8, 0);
        c.ret(0);
    });
    h.add_function("_pthread_mutexattr_settype", [](Cpu& c) {
        if (!writable(c, c.x(0), 16)) return;
        c.proc.mem.store<uint64_t>(c.x(0) + 8, c.x(1));
        c.ret(0);
    });
    h.add_function("_pthread_mutexattr_destroy", [](Cpu& c) { c.ret(0); });
    h.add_function("_pthread_mutex_init", [mutexes](Cpu& c) {
        const uint64_t m = c.x(0), attr = c.x(1);
        if (!writable(c, m, 64)) return;
        int type = 0;
        if (attr) {
            if (!readable(c, attr, 16)) return;
            type = int(c.proc.mem.load<uint64_t>(attr + 8).value_or(0));
        }
        c.proc.mem.store<uint64_t>(m, kMutexSig);
        mutexes->erase(m);
        mutexes->get(m).recursive = type == kPthreadMutexRecursive;
        c.ret(0);
    });
    h.add_function("_pthread_mutex_destroy", [mutexes](Cpu& c) {
        mutexes->erase(c.x(0));
        c.ret(0);
    });
    auto lock_fn = [mutexes](Cpu& c, bool try_only) {
        const uint64_t m = c.x(0);
        if (!readable(c, m, 8)) return;
        const uint32_t sig = uint32_t(c.proc.mem.load<uint64_t>(m).value_or(0));
        HostMutex& hm = mutexes->get(m);
        if (sig == kRecursiveSigInit) hm.recursive = true;
        else if (sig != kMutexSig && sig != kMutexSigInit) return c.ret(kEINVAL);
        const uint64_t me = c.thread.pthread_self();
        if (hm.owner == me && hm.depth > 0) {
            if (!hm.recursive) return c.ret(try_only ? kEBUSY : kEDEADLK);
            hm.m.lock();
            ++hm.depth;
            return c.ret(0);
        }
        if (try_only) {
            if (!hm.m.try_lock()) return c.ret(kEBUSY);
        } else {
            hm.m.lock();
        }
        hm.owner = me;
        hm.depth = 1;
        c.ret(0);
    };
    h.add_function("_pthread_mutex_lock", [lock_fn](Cpu& c) { lock_fn(c, false); });
    h.add_function("_pthread_mutex_trylock", [lock_fn](Cpu& c) { lock_fn(c, true); });
    h.add_function("_pthread_mutex_unlock", [mutexes](Cpu& c) {
        HostMutex& hm = mutexes->get(c.x(0));
        if (hm.owner != c.thread.pthread_self() || hm.depth == 0) return c.ret(kEPERM);
        if (--hm.depth == 0) hm.owner = 0;
        hm.m.unlock();
        c.ret(0);
    });
}

}  // namespace ipa
