// One guest process: address space, loaded images, HLE tables, threads.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include <dynarmic/interface/exclusive_monitor.h>

#include "bundle.h"
#include "code_signature.h"
#include "dyld_cache.h"
#include "root_volume.h"
#include "cpu.h"
#include "fair_mutex.h"
#include "guest_memory.h"
#include "heap.h"
#include "layout.h"
#include "hle.h"
#include "kernel.h"
#include "display_settings.h"
#include "frame_summary.h"
#include "kernel_files.h"
#include "loader.h"
#include "translations.h"
#if defined(_WIN32)
#include "process_clock.h"
#include "audio_output.h"
#endif

namespace ipa {

class MetalGraphics;
class D3D12Surface;
struct WindowOverlay;
class RenderWindow;
struct KeychainDatabase;
struct Options {
    IPADisplayConfig display{};
    bool oriented_scene = false;
    IPADisplayConfig panel_display() const {
        auto panel = display;
        if (oriented_scene && panel.width_points > panel.height_points)
            std::swap(panel.width_points, panel.height_points);
        return panel;
    }
    bool show_window = false;
    bool hide_window = false;
    double window_scale = 1.0;
    std::filesystem::path window_icon;   // .ico of the application
    std::optional<uint32_t> window_tint; // 0xRRGGBB, the title bar of the window
    bool mute_audio = false;
    std::filesystem::path capture_frame;
    std::filesystem::path frame_timings;
    bool frame_summary = false;
    int64_t runner_start_qpc_us = 0;
    bool frame_changes = false; // read every Metal frame back and record how much of it is new
    uint32_t capture_frame_start = 1;
    uint32_t capture_frame_count = 1;
    uint32_t capture_frame_step = 1;
    std::filesystem::path device_state;
    std::string device_udid; // persistent virtual hardware identity, shared by resident jobs
    bool persist_data_volume = false;
    // Stop exactly at a faulting load/store (dynarmic check_halt_on_memory_access).
    // Off: the faulting block finishes first, which is faster but less exact.
    bool precise_faults = true;
    size_t code_cache_mb = 1536;       // address space for translated code, committed as it fills
    std::filesystem::path host_cache; // translated code and unpacked archives kept between launches
    bool trace_hle = false;
    uint64_t main_stack = 8 << 20;     // iOS main thread: 8 MiB (1 MiB on device for secondary)
    uint64_t thread_stack = 512 << 10; // iOS secondary thread default
    // Diagnostic only: unimplemented syscalls return ENOSYS/KERN_FAILURE and
    // are logged instead of stopping the guest.
    bool syscall_enosys = false;
    // Log every kernel entry (svc #0x80) with arguments and result.
    bool trace_kernel = false;
    bool network = false; // Explicit opt-in; ordinary regression tests remain offline.
    bool trace_network = false; // Endpoint/status diagnostics only; never log payloads.
    // Print the guest call stack whenever one of these kernel entries is made
    // (BSD numbers positive, Mach traps negative). Diagnostics only.
    std::vector<int64_t> backtrace_syscalls;
    // Development device profile (SignaturePolicy::Development): OS Developer Mode
    // on, and the App treated as development re-signed like sideloading tools do
    // (CS_GET_TASK_ALLOW in its csflags). No IPA bytes change. Together these
    // select 21D61 AMFI's debuggable-app dyld policy (bsd.cpp, call 90).
    bool developer_mode = true;
    bool development_get_task_allow = true;
    // Diagnostics only: replaces the AMFI dyld policy word (dyld-1122 AMFI_DYLD_OUTPUT_*).
    std::optional<uint64_t> diag_amfi_policy;
    SignaturePolicy signature_policy = SignaturePolicy::Development;
    bool user_session = true; // launch the App in the foreground mobile user domain
};

struct Process {
    static constexpr size_t kMaxCpus = 2560; // config/MASTER CONFIG_THREAD_MAX

    explicit Process(Options options, std::shared_ptr<IpcDomain> domain = std::make_shared<IpcDomain>());
    ~Process();

    Options opts;
    // xnu-10002.81.5 kern_fork.c forkproc and kern_exec.c proc_setpidversion:
    // each launch allocates one uniqueid and consumes a fork and an exec version.
    const uint64_t unique_id;
    const uint32_t pid, pid_version;
    // bsd/kern/kern_prot.c set_security_token for the mobile login session.
    const std::array<uint32_t, 8> audit_token;
    GuestMemory mem;
    // kern_exec.c exec_copyout_strings: range of live strings above argv,
    // starting just after "executable_path=" for KERN_PROCARGS2.
    uint64_t exec_args_start = 0, exec_args_length = 0;
    int32_t exec_argc = 0;
    Translations translations;
    Dynarmic::ExclusiveMonitor monitor{kMaxCpus};
    Hle hle;
    Heap heap;
    std::unique_ptr<Bundle> bundle;
    std::string bundle_identifier;
    std::string display_name;
    std::unique_ptr<Loader> loader;
    std::unique_ptr<DyldCache> cache;  // route B: real system libraries (optional)
    std::shared_ptr<const RootVolume> rootfs;  // sealed archive and its immutable directory index
    bool shim_attached = false;          // IPAShim reported in over the bridge (bridge.cpp)
#if defined(_WIN32)
    ProcessClock cpu_clock;
    uint64_t peak_resident = 0; // under the IPC domain mutex
    AudioOutput audio;
    std::mutex metal_mutex;
    FairMutex present_mutex; // the composition of the window, taken before metal_mutex
    std::unique_ptr<MetalGraphics> metal;
    std::unique_ptr<RenderWindow> render_window;
    std::unique_ptr<D3D12Surface> software_surface;
    std::unique_ptr<WindowOverlay> window_overlay;
    std::vector<uint8_t> software_upload;
    uint32_t surface_width = 0, surface_height = 0;
    struct FrameSample { bool metal; int64_t completed_us, present_us; };
    std::chrono::steady_clock::time_point frame_epoch = std::chrono::steady_clock::now();
    std::vector<FrameSample> captured_frames;
    std::unique_ptr<std::FILE, decltype(&std::fclose)> timing_stream{nullptr, &std::fclose};
    uint64_t window_layer = 0;
#endif
    std::atomic<uint64_t> presented_frames{0}, first_present_us{0};
    std::unique_ptr<FrameSummary> frame_summary;
    Kernel kernel;                     // route B: Darwin kernel layer
    KernelFiles files;
    std::mutex keychain_mutex;
    std::shared_ptr<KeychainDatabase> keychain_database;
    struct TaskEvents {
        std::atomic<uint64_t> faults{0}, syscalls_mach{0}, syscalls_unix{0};
        // Mach message accounting is serialized by the IPC domain lock.
        uint64_t messages_sent = 0, messages_received = 0;
    } task_events;
    std::array<uint8_t, 16> executable_uuid{};
    uint32_t executable_platform = 0, executable_sdk = 0;
    bool executable_has_code_signature = false;
    bool native_exec = false, exec_signature_flags_inherited = false;
    bool jumbo_map = false;
    bool jit_entitled = false;
    uint64_t map_limit() const {
        if (!native_exec) return GuestMemory::kAddressLimit;
        return jumbo_map ? layout::kJumboMapEnd : layout::kAppMapEnd;
    }
    std::optional<VerifiedCode> executable_signature;
    std::atomic<bool> invalid_code_pages{false}; // kern_cs.c cs_invalid_page clears CS_VALID for the process
    std::optional<bool> static_trust;
    std::optional<bool> cryptex_trust;
    std::atomic<bool> allow_low_space_writes{false};
    std::atomic<bool> materialize_dataless{false};
    // kern_fork.c -> kern_proc.c pinsertchild -> memorystatus_add: unmanaged
    // jobs begin with P_MEMSTAT_FREEZE_DISABLED. Guarded by the IPC domain mutex.
    bool freeze_disabled = true;
    int64_t start_time_us;
    struct ExecMapping { uint64_t start, size, header; std::string path; };
    std::vector<ExecMapping> exec_mappings;

    // Lifecycle.
    bool open(const std::string& path, std::string& error);
    std::atomic<bool> exiting{false};
    std::atomic<int> exit_code{0};
    bool request_exit(int code);
    void record_fault(const Fault& f);
    std::optional<Fault> first_fault();

    // Threads.
    std::shared_ptr<GuestThread> create_thread(uint64_t stack_size, std::string& error);
    std::shared_ptr<GuestThread> attach_pthread(uint64_t stack);
    std::shared_ptr<GuestThread> find_thread(uint64_t pthread);
    void forget_thread(uint64_t pthread);
    void wait_after_main_thread_exit(GuestThread& main_thread);
    size_t thread_count();
    std::vector<std::shared_ptr<GuestThread>> threads();

    // Describes a guest address: image+offset, HLE stub or missing symbol.
    std::string describe(uint64_t addr);

    // Guest stdout/stderr.
    void guest_write(int fd, const char* data, size_t n);
    bool guest_write_vectors(int fd, std::span<const GuestIoVec> vectors);
    std::string stdout_snapshot();
    uint64_t stdout_file = 0, stderr_file = 0;
    std::string captured_stdout;

    // Kernel entries seen (diagnostics): number -> (count, first description).
    void note_syscall(int64_t number, const std::string& what);
    std::map<int64_t, std::pair<uint64_t, std::string>> syscalls_seen();

    // atexit / __cxa_atexit handlers (fn, arg, has_arg).
    struct AtExit { uint64_t fn, arg; bool has_arg; };
    std::mutex atexit_mutex;
    std::vector<AtExit> atexit_handlers;

private:
    std::mutex threads_mutex_;
    std::map<uint64_t, std::shared_ptr<GuestThread>> threads_;
    std::condition_variable threads_changed_;
    std::vector<int> free_cpu_ids_;
    uint64_t next_thread_block_;
    uint64_t next_stack_;
    std::mutex fault_mutex_;
    std::optional<Fault> fault_;
    std::mutex io_mutex_;
    std::mutex syscall_mutex_;
    std::map<int64_t, std::pair<uint64_t, std::string>> syscalls_;
};

// Registers the minimal libsystem / libc / pthread functions (libsystem.cpp).
void register_libsystem(Process& proc);

}  // namespace ipa
