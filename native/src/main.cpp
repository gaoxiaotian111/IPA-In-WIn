// ipa-runner: loads an IPA / .app into a native guest process and runs it.
//
//   ipa-runner <app.ipa|App.app> [options] [-- guest-args...]
//     --report FILE     write a JSON report
//     --load-only       map and fix up images, run nothing
//     --no-init         skip C/C++ initializers
//     --preload PATH    also load a bundle-relative Mach-O (like dlopen) after main
//     --call SYMBOL [N...]  call an exported function with integer args
//                       instead of main (repeat with --repeat K, timed)
//     --repeat K        repetitions for --call (default 1)
//     --trace-hle       log every host function call to stderr
//     --fast-faults     do not halt exactly at faulting loads/stores
//     --host-cache DIR  keep translated guest code and unpacked archives between launches
//     --profile FILE    sample guest threads (scripts/profile_report.py)
//     --dyld-start      kernel exec using on-disk dyld, which enters the cache
//     --dyld-bootstrap FILE  original /usr/lib/dyld (default: beside the cache)
//     --dyld-entry-only diagnose direct cache entry without its predecessor
//     --insert-dylib PATH  insert a bundle-relative dylib into the application (client when paired)
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <charconv>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "layout.h"
#include "shared_cache.h"
#include "display_settings.h"
#include "device_identity.h"
#include "guest_process.h"
#include "exec.h"
#include "profiler.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <timeapi.h>
#endif

using namespace ipa;

namespace {

using Clock = std::chrono::steady_clock;
double ms_since(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

std::string json_escape(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        switch (c) {
        case '"': o += "\\\""; break;
        case '\\': o += "\\\\"; break;
        case '\n': o += "\\n"; break;
        case '\r': o += "\\r"; break;
        case '\t': o += "\\t"; break;
        default:
            if (c < 0x20) {
                char b[8];
                std::snprintf(b, sizeof b, "\\u%04x", c);
                o += b;
            } else {
                o += char(c);
            }
        }
    }
    return o;
}
std::string q(const std::string& s) { return "\"" + json_escape(s) + "\""; }
std::string hexs(uint64_t v) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%llx", (unsigned long long)v);
    return b;
}

struct Args {
    std::string path, report, call;
    std::vector<uint64_t> call_args;
    std::vector<std::string> guest_args;
    std::vector<std::string> preload;
    std::string dyld_cache;                 // route B experiment
    std::vector<std::string> cache_call;    // IMAGE SYMBOL [arg tokens...]
    std::vector<std::string> cache_init;    // images whose initializers run first
    std::string shim;                       // host path of IPAShim.dylib (DYLD_INSERT_LIBRARIES)
    std::string display_settings;
    uint32_t exec_timeout_ms = 0;
    int repeat = 1;
    bool load_only = false, no_init = false;
    bool dyld_start = false;
    bool renew_device_udid = false;
    bool dyld_entry_only = false;
    std::string dyld_bootstrap;
    std::string client_app; // launch alongside this job in its bootstrap domain
    ExecInput exec_input;
    Options opts;
};

bool parse_args(const std::vector<std::string>& a, Args& out) {
    for (size_t i = 1; i < a.size(); ++i) {
        const std::string& s = a[i];
        if (s == "--") {
            out.guest_args.assign(a.begin() + long(i) + 1, a.end());
            break;
        } else if (s == "--report" && i + 1 < a.size()) {
            out.report = a[++i];
        } else if (s == "--dyld-cache" && i + 1 < a.size()) {
            out.dyld_cache = a[++i];
        } else if (s == "--cache-init" && i + 1 < a.size()) {
            out.cache_init.push_back(a[++i]);
        } else if (s == "--trace-kernel") {
            out.opts.trace_kernel = true;
        } else if (s == "--network") {
            out.opts.network = true;
        } else if (s == "--mute-audio") {
            out.opts.mute_audio = true;
        } else if (s == "--trace-network") {
            out.opts.trace_network = true;
        } else if (s == "--frame-changes") {
            out.opts.frame_changes = true;
        } else if (s == "--host-cache" && i + 1 < a.size()) {
            out.opts.host_cache = std::filesystem::u8path(a[++i]);
        } else if (s == "--profile" && i + 1 < a.size()) {
            profiler::start(std::filesystem::u8path(a[++i]));
        } else if (s == "--strict-signatures") {
            out.opts.signature_policy = SignaturePolicy::Strict;
        } else if (s == "--no-user-session") {
            out.opts.user_session = false;
        } else if (s == "--dyld-start") {
            out.dyld_start = true;
        } else if (s == "--client-app" && i + 1 < a.size() && out.client_app.empty()) {
            out.client_app = a[++i];
        } else if (s == "--exec-path" && i + 1 < a.size()) {
            const auto& path = a[++i];
            if (!out.exec_input.guest_path.empty() || !path.starts_with('/') || path.ends_with('/') ||
                path.find("//") != path.npos || path.find("/../") != path.npos || path.ends_with("/..") ||
                path.find("/./") != path.npos || path.ends_with("/.")) return false;
            out.exec_input.guest_path = path;
        } else if (s == "--static-trust-cache" && i + 1 < a.size()) {
            out.exec_input.static_trust_cache = a[++i];
            if (out.exec_input.static_trust_cache.empty()) return false;
        } else if (s == "--cryptex-trust-cache" && i + 1 < a.size()) {
            out.exec_input.cryptex_trust_cache = a[++i];
            if (out.exec_input.cryptex_trust_cache.empty()) return false;
        } else if (s == "--launchd-service" && i + 1 < a.size()) {
            const auto& name = a[++i];
            auto& services = out.exec_input.mach_services;
            if (name.empty() || std::find(services.begin(), services.end(), name) != services.end()) return false;
            services.push_back(name);
        } else if (s == "--display-settings" && i + 1 < a.size()) {
            out.display_settings = a[++i];
        } else if (s == "--window" || s == "--hidden-window") {
            out.opts.show_window = true;
            out.opts.hide_window = s == "--hidden-window";
        } else if (s == "--window-icon" && i + 1 < a.size()) {
            out.opts.window_icon = std::filesystem::u8path(a[++i]);
        } else if (s == "--window-color" && i + 1 < a.size()) {
            const auto& color = a[++i]; // RRGGBB
            if (color.size() != 6 || color.find_first_not_of("0123456789abcdefABCDEF") != color.npos) return false;
            out.opts.window_tint = uint32_t(std::stoul(color, nullptr, 16));
        } else if (s == "--device-state" && i + 1 < a.size()) {
            out.opts.device_state = std::filesystem::u8path(a[++i]);
            out.opts.persist_data_volume = true;
        } else if (s == "--renew-device-udid") {
            out.renew_device_udid = true;
        } else if (s == "--capture-frame" && i + 1 < a.size()) {
            out.opts.capture_frame = std::filesystem::u8path(a[++i]);
            if (out.opts.capture_frame.extension() != ".bmp") return false;
        } else if (s == "--frame-summary") {
            out.opts.frame_summary = true;
        } else if (s == "--frame-timings" && i + 1 < a.size()) {
            out.opts.frame_timings = std::filesystem::u8path(a[++i]);
            if (out.opts.frame_timings.empty()) return false;
        } else if ((s == "--capture-frame-count" || s == "--capture-frame-start" || s == "--capture-frame-step" ||
                    s == "--exec-timeout-ms") && i + 1 < a.size()) {
            const auto& n = a[++i];
            if (n.empty() || n.find_first_not_of("0123456789") != n.npos || n.size() > 9) return false;
            auto value = uint32_t(std::stoul(n));
            if (!value) return false;
            if (s == "--exec-timeout-ms") out.exec_timeout_ms = value;
            else if (s == "--capture-frame-count") out.opts.capture_frame_count = value;
            else if (s == "--capture-frame-step") out.opts.capture_frame_step = value;
            else out.opts.capture_frame_start = value;
        } else if (s == "--shim" && i + 1 < a.size()) {
            out.shim = a[++i];
        } else if (s == "--diag-amfi-policy" && i + 1 < a.size()) {
            out.opts.diag_amfi_policy = std::stoull(a[++i], nullptr, 0);
        } else if (s == "--backtrace-syscall" && i + 1 < a.size()) {
            out.opts.backtrace_syscalls.push_back(std::stoll(a[++i], nullptr, 0));
        } else if (s == "--exec-env" && i + 1 < a.size()) {
            const auto& variable = a[++i];
            const auto equals = variable.find('=');
            if (equals == 0 || equals == variable.npos) return false;
            out.exec_input.environment.push_back(variable);
        } else if (s == "--insert-dylib" && i + 1 < a.size()) {
            out.exec_input.insert_libraries.push_back(a[++i]);
        } else if (s == "--dyld-entry-only") {
            out.dyld_start = true;
            out.dyld_entry_only = true;
        } else if (s == "--dyld-bootstrap" && i + 1 < a.size()) {
            out.dyld_bootstrap = a[++i];
        } else if (s == "--syscall-enosys") {
            out.opts.syscall_enosys = true;
        } else if (s == "--cache-call" && i + 2 < a.size()) {
            out.cache_call = {a[i + 1], a[i + 2]};
            i += 2;
            while (i + 1 < a.size() && a[i + 1].rfind("--", 0) != 0) out.cache_call.push_back(a[++i]);
        } else if (s == "--preload" && i + 1 < a.size()) {
            out.preload.push_back(a[++i]);
        } else if (s == "--load-only") {
            out.load_only = true;
        } else if (s == "--no-init") {
            out.no_init = true;
        } else if (s == "--trace-hle") {
            out.opts.trace_hle = true;
        } else if (s == "--fast-faults") {
            out.opts.precise_faults = false;
        } else if (s == "--repeat" && i + 1 < a.size()) {
            out.repeat = std::max(1, std::stoi(a[++i]));
        } else if (s == "--call" && i + 1 < a.size()) {
            out.call = a[++i];
            auto is_number = [](const std::string& v) {
                const size_t d = !v.empty() && v[0] == '-' ? 1 : 0;  // "-5" yes, "--repeat" no
                return v.size() > d && std::isdigit(uint8_t(v[d]));
            };
            while (i + 1 < a.size() && is_number(a[i + 1])) {
                const std::string& v = a[++i];
                out.call_args.push_back(v[0] == '-' ? uint64_t(std::stoll(v, nullptr, 0)) : std::stoull(v, nullptr, 0));
            }
        } else if (out.path.empty() && s.rfind("--", 0) != 0) {
            out.path = s;
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", s.c_str());
            return false;
        }
    }
    if (out.exec_timeout_ms && !out.dyld_start) return false;
    return !out.path.empty() || ((!out.cache_call.empty() || !out.cache_init.empty()) && !out.dyld_cache.empty());
}

// Builds argv/envp/apple in guest memory. Returns {argc, argv, envp, apple}.
std::array<uint64_t, 4> build_args(Process& p, const std::string& exe, const std::vector<std::string>& extra) {
    auto put = [&](const std::string& s) {
        const uint64_t a = p.heap.alloc(s.size() + 1);
        std::memcpy(p.mem.ptr(a), s.c_str(), s.size() + 1);
        return a;
    };
    const std::string app = "/private/var/containers/Bundle/Application/00000000-0000-0000-0000-000000000000/" +
                            p.bundle->app_name;
    std::vector<uint64_t> argv{put(app + "/" + exe)};
    for (auto& s : extra) argv.push_back(put(s));
    const uint64_t argv_addr = p.heap.alloc((argv.size() + 1) * 8, 16, true);
    for (size_t i = 0; i < argv.size(); ++i) p.mem.store<uint64_t>(argv_addr + i * 8, argv[i]);
    const uint64_t envp = p.heap.alloc(8, 16, true);
    const uint64_t apple = p.heap.alloc(16, 16, true);
    p.mem.store<uint64_t>(apple, put("executable_path=" + app + "/" + exe));
    return {argv.size(), argv_addr, envp, apple};
}

}  // namespace

// --cache-call IMAGE SYMBOL [args]: calls a function of the real system
// library inside the shared cache. Argument tokens:
//   123 / 0x7b / -5     integer
//   s:TEXT              pointer to a NUL-terminated guest copy of TEXT
//   buf:N               pointer to a zeroed N-byte guest buffer, printed after the call
//   va:ITEM,ITEM,...    pointer to a Darwin va_list (8-byte slots); items are integers or s:TEXT
// Runs the C/C++ initializers of cache images the way dyld does
// (argc, argv, envp, apple, ProgramVars*). Returns false when the guest stopped.
static bool run_cache_initializers(Process& proc, GuestThread& thread, const std::vector<std::string>& images) {
    auto put = [&](const std::string& s) {
        const uint64_t a = proc.heap.alloc(s.size() + 1);
        std::memcpy(proc.mem.ptr(a), s.c_str(), s.size() + 1);
        return a;
    };
    const std::string exe = "/private/var/containers/Bundle/Application/00000000-0000-0000-0000-000000000000/Probe.app/Probe";
    // apple[] strings as xnu exec_add_apple_strings provides them (values are
    // fixed so runs are reproducible; ptr_munge/stack_guard must be non-zero).
    char buf[160];
    std::vector<std::string> apple_strings{"executable_path=" + exe};
    std::snprintf(buf, sizeof buf, "ptr_munge=0x%llx", 0x5a3c7e19d2b46f01ull);
    apple_strings.push_back(buf);
    const uint64_t top = thread.stack_low + thread.stack_size;
    std::snprintf(buf, sizeof buf, "main_stack=0x%llx,0x%llx,0x%llx,0x%llx", (unsigned long long)top,
                  (unsigned long long)thread.stack_size, (unsigned long long)thread.stack_low,
                  (unsigned long long)thread.stack_size);
    apple_strings.push_back(buf);
    std::snprintf(buf, sizeof buf, "th_port=0x%x", proc.kernel.thread_port(thread.pthread_self()));
    apple_strings.push_back(buf);
    apple_strings.push_back("stack_guard=0x7c3f8a21e95d4600");
    apple_strings.push_back("malloc_entropy=0x2f6b9d1c84e3a057,0x91d4c6e27b0f3a58");
    apple_strings.push_back("arm64e_abi=os");
    const uint64_t argv = proc.heap.alloc(16, 16, true), envp = proc.heap.alloc(16, 16, true);
    const uint64_t apple = proc.heap.alloc((apple_strings.size() + 1) * 8, 16, true);
    proc.mem.store<uint64_t>(argv, put(exe));
    for (size_t i = 0; i < apple_strings.size(); ++i) proc.mem.store<uint64_t>(apple + i * 8, put(apple_strings[i]));
    const uint64_t cells = proc.heap.alloc(64, 16, true);  // argc, argv, environ, progname storage
    proc.mem.store<uint64_t>(cells, 1);
    proc.mem.store<uint64_t>(cells + 8, argv);
    proc.mem.store<uint64_t>(cells + 16, envp);
    proc.mem.store<uint64_t>(cells + 24, put("Probe"));
    for (const auto& name : images) {
        auto idx = proc.cache->image_index(name);
        if (!idx) {
            std::fprintf(stderr, "no cache image matching %s\n", name.c_str());
            return false;
        }
        const CacheImage& img = proc.cache->images()[size_t(*idx)];
        auto d = proc.cache->details(img);
        std::vector<uint64_t> inits;
        for (auto& s : d->segments)
            for (auto& sec : s.sections) {
                if ((sec.flags & 0xff) == 0x9)
                    for (uint64_t o = 0; o + 8 <= sec.size; o += 8) inits.push_back(proc.mem.load<uint64_t>(sec.addr + o).value_or(0));
                if ((sec.flags & 0xff) == 0x16)
                    for (uint64_t o = 0; o + 4 <= sec.size; o += 4) inits.push_back(img.address + proc.mem.load<uint32_t>(sec.addr + o).value_or(0));
            }
        // ProgramVars: mh, &NXArgc, &NXArgv, &environ, &__progname
        const uint64_t vars = proc.heap.alloc(40, 16, true);
        const uint64_t vals[5] = {img.address, cells, cells + 8, cells + 16, cells + 24};
        for (int k = 0; k < 5; ++k) proc.mem.store<uint64_t>(vars + k * 8, vals[k]);
        std::fprintf(stderr, "[cache-init] %s: %zu initializer(s)\n", img.path.c_str(), inits.size());
        for (uint64_t fn : inits) {
            const auto t = Clock::now();
            RunResult r = thread.call(fn, {1, argv, envp, apple, vars});
            if (r.stop != Stop::Returned) {
                auto f = thread.fault ? thread.fault : proc.first_fault();
                std::fprintf(stderr, "[cache-init] initializer %s stopped: %s\n  pc=%s\n  lr=%s\nbacktrace:\n%s",
                             proc.describe(fn).c_str(), f ? f->what.c_str() : "?", f ? proc.describe(f->pc).c_str() : "?",
                             f ? proc.describe(f->lr).c_str() : "?", f ? f->backtrace.c_str() : "");
                return false;
            }
            std::fprintf(stderr, "[cache-init] initializer %s returned (%.1f ms)\n", proc.describe(fn).c_str(), ms_since(t));
        }
    }
    return true;
}

// An allocator that ran out of address space looks like any other fault.
static void print_memory(Process& proc) {
    std::map<std::pair<std::string, unsigned>, std::pair<uint64_t, unsigned>> kinds;
    uint64_t total = 0, hole = 0, at = layout::kMmapBase;
    for (const auto& r : proc.mem.regions(layout::kMmapBase, proc.map_limit())) {
        auto& k = kinds[{r.tag, r.alias}];
        k.first += r.size;
        ++k.second;
        total += r.size;
        if (r.start > at) hole = std::max(hole, r.start - at);
        at = r.start + r.size;
    }
    hole = std::max(hole, proc.map_limit() - std::min(at, proc.map_limit()));
    std::fprintf(stderr, "[exec] application memory: %llu MB mapped, largest hole %llu MB\n",
                 (unsigned long long)(total >> 20), (unsigned long long)(hole >> 20));
    for (const auto& [kind, sum] : kinds)
        if (sum.first >= 16 << 20) std::fprintf(stderr, "  %6llu MB in %u regions: %s, VM tag %u\n",
            (unsigned long long)(sum.first >> 20), sum.second, kind.first.c_str(), kind.second);
}

static void print_syscalls(Process& proc) {
    for (auto& [num, e] : proc.syscalls_seen())
        std::fprintf(stderr, "[syscall] %6lld x%-6llu %s\n", (long long)num, (unsigned long long)e.first, e.second.c_str());
}

static int run_cache_call(Process& proc, const Args& args) {
    std::string error;
    auto thread = proc.create_thread(args.opts.main_stack, error);
    if (!thread) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 3;
    }
    GuestThread::current = thread.get();
    if (!args.cache_init.empty()) {
        const bool ok = run_cache_initializers(proc, *thread, args.cache_init);
        print_syscalls(proc);
        if (!ok) return 134;
    }
    if (args.cache_call.empty()) return 0;
    const std::string& image = args.cache_call[0];
    const std::string symbol = args.cache_call[1][0] == '_' ? args.cache_call[1] : "_" + args.cache_call[1];
    auto idx = proc.cache->image_index(image);
    if (!idx) {
        std::fprintf(stderr, "no cache image matching %s\n", image.c_str());
        return 4;
    }
    auto fn = proc.cache->find_export(*idx, symbol);
    if (!fn) {
        std::fprintf(stderr, "%s does not export %s\n", proc.cache->images()[size_t(*idx)].path.c_str(), symbol.c_str());
        return 4;
    }
    auto put_string = [&](const std::string& s) {
        const uint64_t a = proc.heap.alloc(s.size() + 1);
        std::memcpy(proc.mem.ptr(a), s.c_str(), s.size() + 1);
        return a;
    };
    auto number = [](const std::string& s) {
        return s[0] == '-' ? uint64_t(std::stoll(s, nullptr, 0)) : uint64_t(std::stoull(s, nullptr, 0));
    };
    std::vector<uint64_t> regs;
    std::vector<std::pair<uint64_t, uint64_t>> buffers;
    for (size_t i = 2; i < args.cache_call.size() && regs.size() < 8; ++i) {
        const std::string& tok = args.cache_call[i];
        if (tok.rfind("s:", 0) == 0) {
            regs.push_back(put_string(tok.substr(2)));
        } else if (tok.rfind("buf:", 0) == 0) {
            const uint64_t n = number(tok.substr(4));
            const uint64_t a = proc.heap.alloc(n, 16, true);
            buffers.push_back({a, n});
            regs.push_back(a);
        } else if (tok.rfind("va:", 0) == 0) {
            std::vector<uint64_t> slots;
            std::string rest = tok.substr(3);
            size_t p = 0;
            while (p <= rest.size()) {
                const size_t q = rest.find(',', p);
                const std::string item = rest.substr(p, q == std::string::npos ? std::string::npos : q - p);
                if (!item.empty()) slots.push_back(item.rfind("s:", 0) == 0 ? put_string(item.substr(2)) : number(item));
                if (q == std::string::npos) break;
                p = q + 1;
            }
            const uint64_t a = proc.heap.alloc(std::max<size_t>(slots.size(), 1) * 8, 16, true);
            for (size_t k = 0; k < slots.size(); ++k) proc.mem.store<uint64_t>(a + k * 8, slots[k]);
            regs.push_back(a);
        } else {
            regs.push_back(number(tok));
        }
    }
    regs.resize(8, 0);
    std::fprintf(stderr, "[cache-call] %s %s at %s\n", proc.cache->images()[size_t(*idx)].path.c_str(), symbol.c_str(),
                 proc.describe(*fn).c_str());
    std::vector<double> times;
    RunResult r;
    for (int k = 0; k < args.repeat; ++k) {
        for (auto& [a, n] : buffers) std::memset(proc.mem.ptr(a), 0, n);
        const auto t = Clock::now();
        r = thread->call(*fn, {regs[0], regs[1], regs[2], regs[3], regs[4], regs[5], regs[6], regs[7]});
        times.push_back(ms_since(t));
        if (r.stop != Stop::Returned) break;
    }
    if (r.stop != Stop::Returned) {
        auto f = thread->fault ? thread->fault : proc.first_fault();
        std::fprintf(stderr, "guest stopped (%s): %s\n  pc=%s\n  lr=%s\n",
                     r.stop == Stop::Fault ? "fault" : "exit", f ? f->what.c_str() : "?",
                     f ? proc.describe(f->pc).c_str() : "?", f ? proc.describe(f->lr).c_str() : "?");
        return 134;
    }
    std::sort(times.begin(), times.end());
    std::printf("%s -> %lld (0x%llx)\n", symbol.c_str(), (long long)r.x0, (unsigned long long)r.x0);
    for (auto& [a, n] : buffers) {
        const char* s = reinterpret_cast<const char*>(proc.mem.ptr(a));
        std::printf("buffer: \"%.*s\"\n", int(strnlen(s, size_t(n))), s);
    }
    std::fprintf(stderr, "[cache-call] x%d median %.4f ms, first %.4f ms (includes JIT compile)\n", args.repeat,
                 times[times.size() / 2], times.front());
    auto counts = proc.hle.call_counts();
    for (auto& c : counts) std::fprintf(stderr, "[cache-call] host function %s called %llu time(s)\n", c.name.c_str(),
                                        (unsigned long long)c.calls);
    return 0;
}

struct RootResult {
    std::shared_ptr<const RootVolume> volume; // null: this device image has no archive
    std::string error;
};
// The device's sealed system volume, kept as an archive (see root_volume.h).
static RootResult open_root_volume(const std::string& cache) {
    const auto rootfs = std::filesystem::u8path(cache).parent_path() / "rootfs.tar";
    std::error_code ec;
    if (!std::filesystem::exists(rootfs, ec)) return {};
    const auto t0 = Clock::now();
    auto archive = std::make_shared<RootVolume>();
    RootResult result;
    if (!archive->open(rootfs, result.error)) return result;
    std::fprintf(stderr, "[rootfs] %zu entries, %.0f MiB, %.0f ms\n", archive->entry_count(),
                 double(archive->archive_bytes()) / 1048576.0, ms_since(t0));
    result.volume = std::move(archive);
    return result;
}

static bool map_system(Process& proc, const std::string& cache, std::string& error, std::shared_future<RootResult> volume) {
    proc.cache = std::make_unique<DyldCache>();
    SharedCacheStats cs;
    if (!proc.cache->open(std::filesystem::u8path(cache), error) ||
        !map_shared_cache(proc.mem, *proc.cache, cs, error, proc.opts.signature_policy) || !map_commpage(proc.mem, error)) return false;
    if (const auto& opened = volume.get(); !opened.error.empty()) { error = opened.error; return false; }
    else proc.rootfs = opened.volume;
    // Supplemental on-disk system files from this device/build. dyld still
    // opens them through the read-only vnode layer and performs its own dlopen.
    const auto root = std::filesystem::u8path(cache).parent_path() / "root";
    std::error_code ec;
    if (std::filesystem::exists(root, ec)) {
        std::filesystem::recursive_directory_iterator it(root, ec), end;
        while (!ec && it != end) {
            const auto status = it->symlink_status(ec);
            if (ec) break;
            if (std::filesystem::is_symlink(status)) it.disable_recursion_pending();
            if (std::filesystem::is_regular_file(status)) {
                const auto rel = it->path().lexically_relative(root).generic_u8string();
                const std::string guest = "/" + std::string(rel.begin(), rel.end());
                std::ifstream in(it->path(), std::ios::binary);
                if (!in) { error = "cannot open system vnode " + guest; return false; }
                std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), {});
                if (in.bad()) { error = "cannot read system vnode " + guest; return false; }
                proc.files.add_file(guest, std::move(bytes));
            }
            it.increment(ec);
        }
    }
    if (ec) { error = "cannot read system vnode directory: " + ec.message(); return false; }
    // APFS links are imported as guest metadata. Resolve them in the guest VFS,
    // without following reparse points or requiring Windows symlink privileges.
    const auto manifest = root.parent_path() / "cryptex-symlinks.tsv";
    if (std::filesystem::exists(manifest, ec)) {
        std::ifstream input(manifest);
        if (!input) { error = "cannot open Cryptex symlink manifest"; return false; }
        for (std::string line; std::getline(input, line);) {
            const auto tab = line.find('\t');
            const auto target = tab == std::string::npos ? std::string{} : line.substr(tab + 1);
            const auto path = line.substr(0, tab);
            if (!path.starts_with("/private/preboot/Cryptexes/OS/") || target.empty() ||
                target == "." || target == ".." || target.find_first_of("/\\\t\r") != std::string::npos ||
                !proc.files.add_system_symlink(path, target)) {
                error = "invalid or conflicting Cryptex symlink: " + path;
                return false;
            }
        }
        if (input.bad()) { error = "cannot read Cryptex symlink manifest"; return false; }
    }
    if (ec) { error = "cannot inspect Cryptex symlink manifest: " + ec.message(); return false; }
    const auto permissions = root.parent_path() / "cryptex-modes.tsv";
    if (std::filesystem::exists(permissions, ec)) {
        std::ifstream input(permissions);
        if (!input) { error = "cannot open Cryptex file modes"; return false; }
        for (std::string line; std::getline(input,line);) {
            std::istringstream fields(line);
            uint32_t mode, owner, group;
            std::string path;
            if (!(fields >> std::oct >> mode >> std::dec >> owner >> group) || fields.get() != '\t' ||
                !std::getline(fields,path) || !path.starts_with("/private/preboot/Cryptexes/OS/") ||
                !proc.files.set_system_file_mode(path, mode, owner, group)) {
                error = "invalid or conflicting Cryptex file mode: " + path;
                return false;
            }
        }
        if (input.bad()) { error = "cannot read Cryptex file modes"; return false; }
    }
    if (ec) { error = "cannot inspect Cryptex file modes: " + ec.message(); return false; }
    std::fprintf(stderr, "[cache] %s, %zu images, %llu mappings, %.0f MiB, slide info v%u: %llu plain + %llu auth pointers, %.0f ms\n",
                 proc.cache->magic.c_str(), proc.cache->images().size(), (unsigned long long)cs.mappings,
                 double(cs.bytes) / 1048576.0, cs.slide_info_version, (unsigned long long)cs.plain_pointers,
                 (unsigned long long)cs.auth_pointers, cs.ms);
    return true;
}

struct ExecResult {
    int code;
    std::optional<Fault> fault;
    std::string main_backtrace;
};

static ExecResult start_exec(Process& proc, GuestThread& thread, const ExecImage& image, uint32_t timeout_ms = 0) {
    GuestThread::current = &thread;
    std::fprintf(stderr, "[exec] %s mh=%s dyld=%s entry=%s sp=%s pid=%u\n", image.executable.c_str(),
                 hexs(image.header).c_str(), hexs(image.dyld_header).c_str(), hexs(image.entry).c_str(),
                 hexs(image.stack).c_str(), proc.pid);
    thread.exec_main_thread = true;
    // One file per task, named after its bundle.
    if (!proc.opts.host_cache.empty()) {
        const auto& name = proc.bundle_identifier;
        if (!name.empty() && name.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-_") == name.npos)
            proc.translations.keep_in(proc.opts.host_cache / "translations" / (name + ".bin"));
    }
    bool timed_out = false;
    std::jthread watchdog;
    if (timeout_ms) {
        watchdog = std::jthread([&](std::stop_token stop) {
            std::mutex mutex;
            std::unique_lock lock(mutex);
            std::condition_variable_any changed;
            changed.wait_for(lock, stop, std::chrono::milliseconds(timeout_ms), [] { return false; });
            if (!stop.stop_requested()) timed_out = proc.request_exit(124);
        });
    }
    auto result = thread.start(image.entry, image.stack);
    if (result.stop == Stop::ThreadExit) proc.wait_after_main_thread_exit(thread);
    if (watchdog.joinable()) {
        watchdog.request_stop();
        watchdog.join();
    }
    proc.translations.finish();
    auto fault = thread.fault ? thread.fault : proc.first_fault();
    if (fault) std::fprintf(stderr, "[exec] stopped: %s\n  pc=%s\n  lr=%s\nbacktrace:\n%s", fault->what.c_str(),
                            proc.describe(fault->pc).c_str(), proc.describe(fault->lr).c_str(), fault->backtrace.c_str());
    if (fault) print_memory(proc);
    print_syscalls(proc);
    const bool exited = result.stop == Stop::Exit || result.stop == Stop::ThreadExit;
    std::string main_backtrace;
    if (timed_out || (fault && !thread.fault && result.stop != Stop::ThreadExit)) {
        main_backtrace = thread.stopped_backtrace();
        if (timed_out) std::fprintf(stderr, "[exec] host time limit %u ms reached\n", timeout_ms);
        std::fprintf(stderr, "[exec] main thread at process stop:\n%s", main_backtrace.c_str());
    }
    return {fault ? 134 : exited ? proc.exit_code.load() : 5, std::move(fault), std::move(main_backtrace)};
}

// A sealed Application XPC service lives in a separate task in its client's
// domain. Keep task storage until the launcher exits, just like SceneHost:
// secondary guest threads may still be unwinding after task termination.
class ApplicationServices {
public:
    ApplicationServices(std::shared_ptr<IpcDomain> domain, std::string cache, std::string bootstrap,
                        std::string trust, std::string cryptex_trust)
        : domain_(std::move(domain)), cache_(std::move(cache)), bootstrap_(std::move(bootstrap)),
          trust_(std::move(trust)), cryptex_trust_(std::move(cryptex_trust)) {}

    std::string launch(Process& owner, const LaunchdServiceBundle& definition, const std::shared_ptr<Port>& listener) {
        auto options = owner.opts;
        options.persist_data_volume = false;
        options.show_window = options.hide_window = options.frame_summary = false;
        options.frame_timings.clear();
        options.capture_frame.clear();
        options.host_cache.clear();
        auto service = std::make_unique<Process>(options,domain_);
        std::promise<RootResult> root;
        root.set_value({owner.rootfs, {}});
        std::string error;
        if (!map_system(*service,cache_,error,root.get_future().share())) return error;
        service->bundle_identifier = definition.identifier;
        ExecInput input;
        input.guest_path = definition.executable;
        input.static_trust_cache = trust_;
        input.cryptex_trust_cache = cryptex_trust_;
        if (definition.system || !definition.role_account.empty()) {
            if (auto failure = configure_role(*service, definition, input); !failure.empty()) return failure;
        }
        auto thread = service->create_thread(options.main_stack,error);
        ExecImage image;
        if (!thread || !prepare_exec(*service,*thread,{},bootstrap_,input,{},image,error)) return error;
        service->kernel.attach_service(definition,listener,owner.audit_token);
        std::lock_guard lock(mutex_);
        if (stopping_ || owner.exiting) return "requester is exiting";
        auto& job = jobs_.emplace_back();
        job.task = std::move(service);
        job.worker = std::thread([task=job.task.get(), thread, image=std::move(image), &owner] {
            auto result = start_exec(*task,*thread,image);
            task->request_exit(result.code);
            task->kernel.terminate_space();
            if (result.fault && !owner.exiting) {
                auto fault = *result.fault;
                fault.what = "XPC service " + task->bundle_identifier + ": " + fault.what;
                owner.record_fault(fault);
                owner.request_exit(134);
            }
        });
        return {};
    }

    void stop() {
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
        }
        for (auto& job : jobs_) job.task->request_exit(0);
        for (auto& job : jobs_) if (job.worker.joinable()) job.worker.join();
    }

private:
    static std::string configure_role(const Process& task, const LaunchdServiceBundle& definition, ExecInput& input) {
        // 21D61 launchd 0x1000070f0 parses _RoleAccount; the passwd entry
        // supplies the environment and IDs at 0x100012744..281c. Read the
        // guest's account database, never the Windows account or App container.
        if (definition.role_account.empty()) return "System XPC service without an explicit role account";
        auto entry = task.rootfs ? task.rootfs->find("/private/etc/passwd") : std::nullopt;
        if (!entry || entry->type != RootVolume::Type::File) return "guest passwd database unavailable";
        std::string_view database(reinterpret_cast<const char*>(task.rootfs->data(*entry)), size_t(entry->size));
        while (!database.empty()) {
            const auto newline = database.find('\n');
            auto line = database.substr(0, newline);
            database.remove_prefix(newline == database.npos ? database.size() : newline + 1);
            if (line.empty() || line.front() == '#') continue;
            std::array<std::string_view, 7> fields;
            for (size_t i = 0; i < fields.size(); ++i) {
                const auto split = line.find(':');
                fields[i] = line.substr(0, split);
                if (split == line.npos) break;
                line.remove_prefix(split + 1);
            }
            if (fields[0] != definition.role_account) continue;
            uint32_t uid = 0, gid = 0;
            auto parse_id = [](std::string_view text, uint32_t& id) {
                if (text.empty()) return false;
                auto result = std::from_chars(text.data(), text.data() + text.size(), id);
                return result.ec == std::errc{} && result.ptr == text.data() + text.size();
            };
            if (!parse_id(fields[2], uid) || !parse_id(fields[3], gid) || fields[5].empty() || fields[6].empty())
                return "invalid guest passwd record for " + definition.role_account;
            // The current guest credential and its VFS checks support mobile
            // credentials. Never start a job under a different effective identity.
            if (uid != task.audit_token[1] || gid != task.audit_token[2] ||
                uid != task.audit_token[3] || gid != task.audit_token[4])
                return "unsupported guest credentials for role " + definition.role_account;
            input.environment = {"LOGNAME=" + definition.role_account, "USER=" + definition.role_account,
                                 "HOME=" + std::string(fields[5]), "SHELL=" + std::string(fields[6])};
            if (uid >= 501 && uid != uint32_t(-2)) input.environment.push_back("TMPDIR=" + std::string(fields[5]) + "/tmp");
            return {};
        }
        return "guest role account not found: " + definition.role_account;
    }
    struct Job { std::unique_ptr<Process> task; std::thread worker; };
    std::shared_ptr<IpcDomain> domain_;
    std::string cache_, bootstrap_, trust_, cryptex_trust_;
    std::mutex mutex_;
    std::list<Job> jobs_;
    bool stopping_ = false;
};

static std::string dyld_bundle_images(Process& proc) {
    // dyld-1122.1.2 include/mach-o/dyld_images.h, dyld/ExternallyViewableState.cpp.
    // Read the published list in the stopped guest. NULL means unavailable
    // or being updated; an empty JSON array is reserved for a readable list.
    if (proc.files.bundle_root.empty() || proc.kernel.dyld_info_size < 16) return "null";
    const auto address = proc.kernel.dyld_info_address;
    const auto count = proc.mem.load<uint32_t>(address + 4);
    const auto array = proc.mem.load<uint64_t>(address + 8);
    if (!count || !array || !*array || !proc.mem.check(*array, uint64_t(*count) * 24, kProtRead)) return "null";
    std::string entries;
    for (uint32_t i = 0; i < *count; ++i) {
        const auto entry = *array + uint64_t(i) * 24;
        const auto mh = proc.mem.load<uint64_t>(entry);
        const auto name = proc.mem.load<uint64_t>(entry + 8);
        if (!mh || !name) return "null";
        const auto path = proc.mem.cstring(*name, 4096);
        if (!path) return "null";
        if (!path->starts_with(proc.files.bundle_root + "/")) continue;
        if (!entries.empty()) entries += ", ";
        entries += "{\"path\": " + q(path->substr(proc.files.bundle_root.size() + 1)) +
                   ", \"header\": " + q(hexs(*mh)) + "}";
    }
    return "[" + entries + "]";
}

static std::string exec_result(Process& proc, const ExecResult& result) {
    const auto& fault = result.fault;
    std::string samples = "[";
#if defined(_WIN32)
    {
        std::lock_guard lock(proc.metal_mutex);
        for (auto frame : proc.captured_frames) {
            if (samples.size() > 1) samples += ", ";
            samples += "{\"source\":" + q(frame.metal ? "CAMetalLayer" : "UIWindow")
                     + ",\"completed_us\":" + std::to_string(frame.completed_us)
                     + ",\"present_us\":" + std::to_string(frame.present_us) + "}";
        }
    }
#endif
    samples += "]";
    return "{\"exit_code\": " + std::to_string(result.code) + ", \"stdout\": " + q(proc.stdout_snapshot()) +
           ", \"fault\": " + (fault ? q(fault->what) : "null") + ", \"pc\": " +
           (fault ? q(proc.describe(fault->pc)) : "null") + ", \"backtrace\": " +
             (fault ? q(fault->backtrace) : "null") + ", \"main_backtrace\": " +
             (result.main_backtrace.empty() ? "null" : q(result.main_backtrace)) +
             ", \"presented_frames\": " + std::to_string(proc.presented_frames.load()) +
             ", \"first_present_us\": " + (proc.presented_frames ? std::to_string(proc.first_present_us.load()) : "null") +
             ", \"captured_frame_times\": " + samples +
#if defined(_WIN32)
             ", \"audio_submitted_frames\": " + std::to_string(proc.audio.submitted_frames.load()) +
             ", \"audio_non_silent_frames\": " + std::to_string(proc.audio.non_silent_frames.load()) +
             ", \"audio_played_frames\": " + std::to_string(proc.audio.played_frames.load()) +
             ", \"audio_empty_queue_refills\": " + std::to_string(proc.audio.empty_queue_refills.load()) +
             ", \"audio_muted\": " + (proc.opts.mute_audio ? "true" : "false") +
#endif
             ", \"dyld_bundle_images\": " + dyld_bundle_images(proc) + "}";
}

static int run(const std::vector<std::string>& argv) {
    Args args;
#ifdef _WIN32
    LARGE_INTEGER ticks, frequency;
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&frequency);
    args.opts.runner_start_qpc_us = static_cast<int64_t>(double(ticks.QuadPart) / double(frequency.QuadPart) * 1.0e6);
#endif
    if (!parse_args(argv, args)) {
        std::fprintf(stderr, "usage: ipa-runner <app.ipa|App.app> [--report FILE] [--load-only] [--no-init] "
                             "[--call SYMBOL [args...]] [--repeat K] [--trace-hle] [--fast-faults] [--network] [--trace-network] [--mute-audio] [--renew-device-udid] [-- guest args]\n"
                             "       ipa-runner <Mach-O> --exec-path /guest/path --dyld-cache CACHE --dyld-start "
                             "[--strict-signatures] [--exec-timeout-ms N] [--exec-env NAME=VALUE] [--launchd-service NAME] [--static-trust-cache IMG4] [--cryptex-trust-cache IM4P] [--client-app APP] [--window | --hidden-window] [--window-icon FILE.ico] [--window-color RRGGBB] [--fast-faults] [--host-cache DIR] [--profile FILE] [--device-state DIR] [--capture-frame FILE.bmp] [--capture-frame-count N] [--capture-frame-start N] [--capture-frame-step N] [--frame-summary] [--frame-timings FILE.csv] [--frame-changes] [-- guest args]\n");
        return 2;
    }

    // The host installation can carry its verified system trust input beside
    // the runner, just as it carries the original dyld/cache resources. The
    // normal exec path still checks the pinned IM4P payload and CodeDirectory;
    // discovering a file never grants an entitlement by itself. An explicit
    // --cryptex-trust-cache remains authoritative, including its errors.
    if (args.dyld_start && args.exec_input.cryptex_trust_cache.empty()) {
        const auto sidecar = std::filesystem::absolute(std::filesystem::u8path(argv[0])).parent_path() / "cryptex.trustcache";
        std::error_code ec;
        const auto status = std::filesystem::status(sidecar, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            std::fprintf(stderr, "cannot inspect Cryptex trust cache: %s\n", ec.message().c_str());
            return 3;
        }
        if (std::filesystem::exists(status)) {
            const auto utf8 = sidecar.u8string();
            args.exec_input.cryptex_trust_cache.assign(reinterpret_cast<const char*>(utf8.data()), utf8.size());
        }
    }

    std::ostringstream rep;
    rep << "{\n  \"tool\": \"ipa-runner\",\n  \"input\": " << q(args.path) << ",\n";
    rep << "  \"network_enabled\": " << (args.opts.network ? "true" : "false") << ",\n";
    auto write_report = [&](const std::string& tail) {
        if (args.report.empty()) return;
        std::ofstream f(std::filesystem::u8path(args.report), std::ios::binary);
        f << rep.str() << tail << "}\n";
    };

    const auto t_load = Clock::now();
    auto domain = std::make_shared<IpcDomain>();
    if (args.dyld_start || !args.shim.empty()) {
        PlistStringArrays arrays;
        if (args.dyld_start && (!args.client_app.empty() || args.exec_input.guest_path.empty())) {
            std::string bundle_error;
            auto app = Bundle::open(args.client_app.empty() ? args.path : args.client_app, bundle_error);
            if (app) {
                if (auto info = app->read("Info.plist")) read_info_plist(*info, &arrays);
            }
        }
        int orientation;
        args.opts.display = load_display_settings(std::filesystem::u8path(argv[0]), std::filesystem::u8path(args.display_settings),
                                                  arrays, orientation, args.opts.window_scale);
        if (!args.client_app.empty())
            args.exec_input.environment.push_back("IPA_SCENE_INTERFACE_ORIENTATION=" + std::to_string(orientation));
        args.opts.oriented_scene = !args.client_app.empty() && std::find(args.exec_input.mach_services.begin(),
            args.exec_input.mach_services.end(), "com.apple.frontboard.systemappservices") != args.exec_input.mach_services.end();
    }
    if (args.dyld_start && args.opts.device_state.empty())
        args.opts.device_state = library_directory(std::filesystem::u8path(argv[0])) / "device-state";
#ifdef _WIN32
    if (args.dyld_start) args.opts.device_udid = device_udid(args.opts.device_state, args.renew_device_udid);
    else if (args.renew_device_udid) { std::fprintf(stderr, "--renew-device-udid requires --dyld-start\n"); return 2; }
#endif
    auto server_opts = args.opts;
    if (!args.client_app.empty()) server_opts.frame_summary = false;
    if (!args.client_app.empty()) server_opts.frame_timings.clear();
    Process proc(server_opts, domain);
    std::string error;
    if (!args.client_app.empty() && (!args.dyld_start || args.dyld_entry_only)) {
        std::fprintf(stderr, "--client-app requires a full --dyld-start launch\n");
        return 2;
    }
    if ((!args.exec_input.guest_path.empty() || !args.exec_input.environment.empty() || !args.exec_input.insert_libraries.empty() ||
         !args.exec_input.static_trust_cache.empty() || !args.exec_input.cryptex_trust_cache.empty() ||
         !args.exec_input.mach_services.empty()) && !args.dyld_start) {
        std::fprintf(stderr, "exec path, environment, launchd services and static trust cache require a dyld exec launch\n");
        return 2;
    }
    if (!args.opts.user_session && !args.dyld_start) {
        std::fprintf(stderr, "--no-user-session requires a dyld exec launch\n");
        return 2;
    }
    if ((!args.dyld_start && !args.dyld_bootstrap.empty()) || (args.dyld_entry_only && !args.dyld_bootstrap.empty())) {
        std::fprintf(stderr, "--dyld-bootstrap requires --dyld-start and cannot be used with --dyld-entry-only\n");
        return 2;
    }
    if (args.dyld_start && (args.path.empty() || args.dyld_cache.empty() || args.load_only || args.no_init ||
        !args.preload.empty() || !args.call.empty() || !args.cache_call.empty() || !args.cache_init.empty() || args.opts.syscall_enosys)) {
        std::fprintf(stderr, "--dyld-start requires an App and --dyld-cache, without diagnostic loading/call options\n");
        return 2;
    }
    std::vector<uint8_t> shim_bytes;
    std::unique_ptr<Process> client_task;
    std::future<bool> client_mapped;
    std::string client_error;
    if (!args.dyld_cache.empty()) {
        std::shared_future<RootResult> root = std::async(std::launch::async, open_root_volume, args.dyld_cache).share();
        if (!args.client_app.empty()) {
            auto client_options = args.opts;
            client_options.persist_data_volume = true;
            client_task = std::make_unique<Process>(client_options, domain);
            client_mapped = std::async(std::launch::async, [&, root] { return map_system(*client_task, args.dyld_cache, client_error, root); });
        }
        if (!map_system(proc, args.dyld_cache, error, root)) {
            std::fprintf(stderr, "shared cache: %s\n", error.c_str());
            return 3;
        }
        if (!args.shim.empty()) {
            // IPAShim lives in the runner's own namespace (no Apple path is
            // impersonated) and is inserted by the real dyld.
            constexpr const char* kShimGuestPath = "/usr/lib/ipaworkbench/IPAShim.dylib";
            std::ifstream in(std::filesystem::u8path(args.shim), std::ios::binary);
            std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), {});
            if (!in.good() && !in.eof() || bytes.empty()) {
                std::fprintf(stderr, "cannot read shim %s\n", args.shim.c_str());
                return 3;
            }
            // A --client-app (the App hosted by a scene host job) gets the same
            // shim: both tasks read the virtual display through it.
            shim_bytes = bytes;
            proc.files.add_file(kShimGuestPath, std::move(bytes));
            args.exec_input.environment.push_back(std::string("DYLD_INSERT_LIBRARIES=") + kShimGuestPath);
        }
        if (!args.cache_call.empty() || !args.cache_init.empty()) {
            const int rc = run_cache_call(proc, args);
            if (proc.frame_summary) proc.frame_summary->finish(stderr);
            std::fflush(stdout);
            std::fflush(stderr);
            std::_Exit(rc);
        }
    }
    if (args.dyld_start) {
        // SceneHost is a separate process. User libraries belong only to its client.
        std::vector<std::string> client_libraries;
        if (!args.client_app.empty()) client_libraries.swap(args.exec_input.insert_libraries);
        const auto default_bootstrap = (std::filesystem::u8path(args.dyld_cache).parent_path() / "dyld").u8string();
        const std::string bootstrap = args.dyld_entry_only ? std::string() : !args.dyld_bootstrap.empty()
            ? args.dyld_bootstrap : std::string(reinterpret_cast<const char*>(default_bootstrap.data()), default_bootstrap.size());
        ApplicationServices services(domain,args.dyld_cache,bootstrap,args.exec_input.static_trust_cache,
                                     args.exec_input.cryptex_trust_cache);
        if (!args.dyld_entry_only) {
            domain->start_service = [&](Process& owner, const LaunchdServiceBundle& service, const std::shared_ptr<Port>& port) {
                return services.launch(owner,service,port);
            };
        }
        auto thread = proc.create_thread(args.opts.main_stack, error);
        ExecImage image;
        if (!thread || !prepare_exec(proc, *thread, args.path, bootstrap, args.exec_input, args.guest_args, image, error)) {
            std::fprintf(stderr, "exec: %s\n", error.c_str());
            write_report("  \"mode\": \"dyld-start\",\n  \"result\": {\"status\": \"exec_failed\", \"error\": " + q(error) + "}\n");
            return 3;
        }
        if (!args.client_app.empty()) {
            Process& client = *client_task;
            ExecInput client_input;
            client_input.insert_libraries = std::move(client_libraries);
            client_input.static_trust_cache = args.exec_input.static_trust_cache;
            client_input.cryptex_trust_cache = args.exec_input.cryptex_trust_cache;
            ExecImage client_image;
            auto client_thread = client.create_thread(args.opts.main_stack, error);
            const bool mapped = client_mapped.get() && client_thread;
            if (!client_error.empty()) error = client_error;
            if (mapped && !shim_bytes.empty()) {
                client.files.add_file("/usr/lib/ipaworkbench/IPAShim.dylib", shim_bytes);
                client_input.environment.push_back("DYLD_INSERT_LIBRARIES=/usr/lib/ipaworkbench/IPAShim.dylib");
            }
            if (!mapped ||
                !prepare_exec(client, *client_thread, args.client_app, bootstrap, client_input, {}, client_image, error)) {
                std::fprintf(stderr, "client exec: %s\n", error.c_str());
                write_report("  \"mode\": \"dyld-pair\",\n  \"result\": {\"status\": \"client_exec_failed\", \"error\": " + q(error) + "}\n");
                return 3;
            }

            ExecResult server_result{};
            std::thread server([&] {
                server_result = start_exec(proc, *thread, image);
                proc.request_exit(server_result.code);
                if (!proc.kernel.terminate_space()) {
                    server_result = {134, Fault{"port-destroyed notification could not schedule receiver during task exit"}};
                }
                if (server_result.code) client.request_exit(server_result.code);
            });
            auto client_result = start_exec(client, *client_thread, client_image, args.exec_timeout_ms);
            client.request_exit(client_result.code);
            if (!client.kernel.terminate_space())
                client_result = {134, Fault{"port-destroyed notification could not schedule receiver during task exit"}};
            const bool stopped_server = proc.request_exit(0);
            server.join();
            services.stop();
            if (client.frame_summary) client.frame_summary->finish(stderr);
            profiler::finish();
            if (!client.files.save_data_volume())
                client_result = {134, Fault{"failed to commit client application data"}};
            if (!proc.files.save_data_volume())
                server_result = {134, Fault{"failed to commit scene host data"}};
            write_report("  \"mode\": \"dyld-pair\",\n  \"server_stopped_by_host\": " +
                         std::string(stopped_server ? "true" : "false") + ",\n  \"server\": " + exec_result(proc, server_result) +
                         ",\n  \"client\": " + exec_result(client, client_result) + "\n");
            std::fflush(stdout); std::fflush(stderr);
            std::_Exit(server_result.code ? server_result.code : client_result.code);
        }
        auto result = start_exec(proc, *thread, image, args.exec_timeout_ms);
        proc.request_exit(result.code);
        services.stop();
        if (proc.frame_summary) proc.frame_summary->finish(stderr);
        profiler::finish();
        if (!proc.files.save_data_volume()) result = {134, Fault{"failed to commit application data"}};
        write_report("  \"mode\": " + q(args.dyld_entry_only ? "dyld-entry-only" : "dyld-start") +
                     ",\n  \"dyld_entry\": " + q(hexs(image.entry)) +
                     ",\n  \"cache_dyld_entry\": " + q(hexs(proc.cache->dyld_entry)) +
                     ",\n  \"result\": " + exec_result(proc, result) + "\n");
        std::fflush(stdout); std::fflush(stderr); std::_Exit(result.code);
    }
    bool loaded = proc.open(args.path, error);
    // --preload: bundle-relative images loaded like dlopen() right after the
    // main executable (e.g. a framework the app normally loads via NSBundle).
    for (size_t i = 0; loaded && i < args.preload.size(); ++i)
        loaded = proc.loader->load_path(args.preload[i], error).has_value();
    const double load_ms = ms_since(t_load);

    // Image table (also printed when loading fails, for diagnosis).
    rep << "  \"load_ms\": " << load_ms << ",\n";
    if (proc.loader) {
        rep << "  \"executable\": " << q(proc.loader->executable) << ",\n";
        rep << "  \"bundle_id\": " << q(proc.loader->info_plist["CFBundleIdentifier"]) << ",\n";
        rep << "  \"images\": [\n";
        auto& images = proc.loader->images();
        for (size_t i = 0; i < images.size(); ++i) {
            auto& im = images[i];
            const auto& s = im.stats;
            rep << "    {\"path\": " << q(im.path) << ", \"state\": " << q(im.state) << ", \"error\": " << q(im.error)
                << ", \"base\": " << q(hexs(im.base)) << ", \"slide\": " << q(hexs(uint64_t(im.slide)))
                << ", \"size\": " << (im.vm_end - im.vm_start) << ", \"exports\": " << im.exports.size()
                << ", \"initializers\": " << im.initializers.size()
                << ", \"chained\": " << (im.mach && im.mach->chained_fixups.present() ? "true" : "false")
                << ", \"fixup_ms\": " << im.fixup_ms << ", \"stats\": {\"rebases\": " << s.rebases
                << ", \"binds\": " << s.binds << ", \"lazy_binds\": " << s.lazy_binds << ", \"weak_binds\": " << s.weak_binds
                << ", \"chained_rebases\": " << s.chained_rebases << ", \"chained_binds\": " << s.chained_binds
                << ", \"bound_to_bundle\": " << s.bound_to_bundle << ", \"bound_to_system\": " << s.bound_to_system
                << ", \"missing_strong\": " << s.missing_strong << ", \"missing_weak\": " << s.missing_weak << "}}"
                << (i + 1 < images.size() ? "," : "") << "\n";
            std::fprintf(stderr, "[load] %-60s %s base=%s rebase=%llu bind=%llu lazy=%llu chained=%llu/%llu missing=%llu %.1fms\n",
                         im.path.c_str(), im.state.c_str(), hexs(im.base).c_str(), (unsigned long long)s.rebases,
                         (unsigned long long)s.binds, (unsigned long long)s.lazy_binds,
                         (unsigned long long)s.chained_rebases, (unsigned long long)s.chained_binds,
                         (unsigned long long)s.missing_strong, im.fixup_ms);
        }
        rep << "  ],\n";
        const auto& names = proc.loader->traps().names();
        rep << "  \"missing_symbol_count\": " << names.size() << ",\n  \"missing_symbols\": [";
        for (size_t i = 0; i < names.size(); ++i) rep << (i ? ", " : "") << q(names[i]);
        rep << "],\n";
    }
    rep << "  \"guest_mapped_bytes\": " << proc.mem.mapped_bytes() << ",\n";
    if (!loaded) {
        std::fprintf(stderr, "load failed: %s\n", error.c_str());
        write_report("  \"result\": {\"status\": \"load_failed\", \"error\": " + q(error) + "}\n");
        return 3;
    }
    std::fprintf(stderr, "[load] %zu image(s), %zu missing strong symbol(s), %.1f ms\n", proc.loader->images().size(),
                 proc.loader->traps().count(), load_ms);
    if (args.load_only) {
        write_report("  \"result\": {\"status\": \"loaded\"}\n");
        return 0;
    }

    auto main_thread = proc.create_thread(args.opts.main_stack, error);
    if (!main_thread) {
        std::fprintf(stderr, "cannot create main thread: %s\n", error.c_str());
        return 3;
    }
    GuestThread::current = main_thread.get();
    const auto gargs = build_args(proc, proc.loader->executable, args.guest_args);

    std::string status = "exited";
    int exit_code = 0;
    double init_ms = 0, run_ms = 0;
    std::ostringstream extra;
    auto finish_fault = [&]() {
        auto f = main_thread->fault ? main_thread->fault : proc.first_fault();
        status = "fault";
        exit_code = 134;
        if (f) {
            std::fprintf(stderr, "guest fault: %s\n  pc=%s\n  lr=%s\n", f->what.c_str(), proc.describe(f->pc).c_str(),
                         proc.describe(f->lr).c_str());
            extra << "    \"fault\": {\"what\": " << q(f->what) << ", \"pc\": " << q(proc.describe(f->pc))
                  << ", \"lr\": " << q(proc.describe(f->lr)) << "},\n";
        }
    };
    auto handle_stop = [&](const RunResult& r) -> bool {  // true = keep going
        if (r.stop == Stop::Returned) return true;
        if (r.stop == Stop::Exit && !proc.first_fault()) {
            exit_code = proc.exit_code;
            return false;
        }
        finish_fault();
        return false;
    };

    bool go = true;
    const auto t_init = Clock::now();
    size_t init_count = 0;
    if (!args.no_init) {
        for (int idx : proc.loader->init_order()) {
            auto& im = proc.loader->images()[size_t(idx)];
            for (uint64_t fn : im.initializers) {
                ++init_count;
                RunResult r = main_thread->call(fn, {gargs[0], gargs[1], gargs[2], gargs[3], 0});
                if (!handle_stop(r)) {
                    go = false;
                    extra << "    \"failed_initializer\": " << q(proc.describe(fn)) << ",\n";
                    break;
                }
            }
            if (!go) break;
        }
    }
    init_ms = ms_since(t_init);

    if (go) {
        const auto t_run = Clock::now();
        if (!args.call.empty()) {
            std::optional<uint64_t> fn;
            const std::string sym = args.call[0] == '_' ? args.call : "_" + args.call;
            for (size_t i = 0; i < proc.loader->images().size() && !fn; ++i) fn = proc.loader->find_export(int(i), sym);
            if (!fn) {
                std::fprintf(stderr, "symbol not exported: %s\n", sym.c_str());
                status = "symbol_not_found";
                exit_code = 4;
            } else {
                uint64_t a[8] = {};
                for (size_t i = 0; i < args.call_args.size() && i < 8; ++i) a[i] = args.call_args[i];
                std::vector<double> times;
                RunResult r;
                for (int k = 0; k < args.repeat && go; ++k) {
                    const auto t = Clock::now();
                    r = main_thread->call(*fn, {a[0], a[1], a[2], a[3], a[4], a[5], a[6], a[7]});
                    times.push_back(ms_since(t));
                    go = handle_stop(r);
                }
                if (go) {
                    std::sort(times.begin(), times.end());
                    const double median = times[times.size() / 2];
                    std::printf("%s -> %llu (0x%llx)\n", sym.c_str(), (unsigned long long)r.x0, (unsigned long long)r.x0);
                    std::fprintf(stderr, "[call] %s x%d: median %.4f ms, min %.4f ms\n", sym.c_str(), args.repeat, median,
                                 times.front());
                    extra << "    \"call\": {\"symbol\": " << q(sym) << ", \"result\": " << r.x0 << ", \"repeat\": "
                          << args.repeat << ", \"median_ms\": " << median << ", \"min_ms\": " << times.front() << "},\n";
                    status = "returned";
                }
            }
        } else if (auto entry = proc.loader->main_entry()) {
            RunResult r = main_thread->call(*entry, {gargs[0], gargs[1], gargs[2], gargs[3]});
            if (handle_stop(r)) exit_code = int(r.x0);
        } else {
            status = "no_entry_point";
            exit_code = 5;
        }
        run_ms = ms_since(t_run);
    }

    // atexit handlers run on normal exit, newest first.
    if (status == "exited" || status == "returned") {
        std::vector<Process::AtExit> handlers;
        {
            std::lock_guard lock(proc.atexit_mutex);
            handlers = proc.atexit_handlers;
        }
        proc.exiting = false;
        for (auto it = handlers.rbegin(); it != handlers.rend(); ++it) {
            RunResult r = it->has_arg ? main_thread->call(it->fn, {it->arg}) : main_thread->call(it->fn, {});
            if (r.stop == Stop::Fault) {
                finish_fault();
                break;
            }
        }
    }

    std::fprintf(stderr, "[run] status=%s exit=%d init=%zu (%.1f ms) run=%.1f ms threads-left=%zu\n", status.c_str(),
                 exit_code, init_count, init_ms, run_ms, proc.thread_count() - 1);
    std::ostringstream tail;
    tail << "  \"init_ms\": " << init_ms << ",\n  \"run_ms\": " << run_ms << ",\n  \"initializers_run\": " << init_count
         << ",\n  \"hle_calls\": {";
    auto counts = proc.hle.call_counts();
    std::sort(counts.begin(), counts.end(), [](auto& a, auto& b) { return a.calls > b.calls; });
    for (size_t i = 0; i < counts.size() && i < 64; ++i) tail << (i ? ", " : "") << q(counts[i].name) << ": " << counts[i].calls;
    tail << "},\n  \"guest_stdout\": " << q(proc.captured_stdout) << ",\n  \"result\": {\n" << extra.str()
         << "    \"status\": " << q(status) << ", \"exit_code\": " << exit_code << "}\n";
    write_report(tail.str());
    if (proc.frame_summary) proc.frame_summary->finish(stderr);
    std::fflush(stdout);
    std::fflush(stderr);
    // Detached guest threads may still be running or blocked: leave without
    // destructors, like a real process exit.
    std::_Exit(exit_code);
}

#ifdef _WIN32
// A game paces itself in milliseconds. Keep the timer resolution and the full
// clock speed also while the window is not in the foreground.
static void configure_scheduling() {
    timeBeginPeriod(1);
    PROCESS_POWER_THROTTLING_STATE throttling{PROCESS_POWER_THROTTLING_CURRENT_VERSION};
    throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | 0x4 /* IGNORE_TIMER_RESOLUTION, SDK 10.0.22000 */;
    if (!SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof throttling)) {
        throttling.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &throttling, sizeof throttling);
    }
}

int wmain(int argc, wchar_t** wargv) {
    std::setvbuf(stdout, nullptr, _IOFBF, 1 << 16); // Process::guest_write flushes it
    SetConsoleOutputCP(CP_UTF8);
    std::set_terminate([] {
        std::string reason = "unknown";
        try { if (const auto error = std::current_exception()) std::rethrow_exception(error); }
        catch (const std::exception& e) { reason = e.what(); }
        catch (...) {}
        std::fprintf(stderr, "[exec] stopped: unhandled host exception: %s\n", reason.c_str());
        report_host_memory(0);
        std::fflush(stdout);
        std::fflush(stderr);
        std::abort();
    });
    configure_scheduling();
    std::vector<std::string> argv;
    for (int i = 0; i < argc; ++i) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(size_t(std::max(n, 1)) - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        argv.push_back(std::move(s));
    }
    try {
        return run(argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "ipa-runner: %s\n", e.what());
        return 2;
    }
}
#else
int main(int argc, char** argv) { return run(std::vector<std::string>(argv, argv + argc)); }
#endif
