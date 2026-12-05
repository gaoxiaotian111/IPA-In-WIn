// BSD system calls (svc #0x80 with x16 > 0), Darwin arm64 convention:
// success clears PSTATE.C and returns in x0 (and x1); failure sets C and
// returns the errno in x0. Numbers follow xnu bsd/kern/syscalls.master.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <optional>
#include <map>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#else
#include <random>
#include <openssl/hmac.h>
#endif
#include "device_identity.h"

#include "cpu.h"
#include "guest_process.h"
#include "network_interfaces.h"
#include "kernel.h"
#include "layout.h"

namespace ipa {

namespace {

// Darwin errno values (sys/errno.h); not the host's.
constexpr int kDarwinENOENT = 2, kDarwinEFAULT = 14, kDarwinEINVAL = 22, kDarwinENOMEM = 12, kDarwinENOTSUP = 45;

void ok(Cpu& c, uint64_t v0, uint64_t v1 = 0) {
    c.set_x(0, v0);
    c.set_x(1, v1);
    c.set_pstate(c.pstate() & ~(1u << 29));
}

void fail(Cpu& c, int err) {
    c.set_x(0, uint64_t(err));
    c.set_pstate(c.pstate() | (1u << 29));
}

std::string mib_text(const std::vector<int32_t>& mib) {
    std::string s;
    for (size_t i = 0; i < mib.size(); ++i) s += (i ? "." : "") + std::to_string(mib[i]);
    return s;
}

// Value of a sysctl: integer, 64-bit integer, string or raw bytes.
struct SysctlValue {
    std::vector<uint8_t> bytes;
    static SysctlValue i32(int32_t v) { return {std::vector<uint8_t>(reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4)}; }
    static SysctlValue i64(int64_t v) { return {std::vector<uint8_t>(reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 8)}; }
};

SysctlValue str0(const std::string& s) {
    SysctlValue v;
    v.bytes.assign(s.begin(), s.end());
    v.bytes.push_back(0);
    return v;
}

// The host kernel implementation is linked into the runner. Its PE CodeView
// RSDS GUID is a per-build identity, independent of the guest app or device.
std::optional<std::string> kernel_build_uuid() {
#ifdef _WIN32
    const auto* image = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    if (!image) return {};
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0) return {};
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DEBUG)
        return {};
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    const auto image_size = nt->OptionalHeader.SizeOfImage;
    if (!dir.VirtualAddress || dir.VirtualAddress >= image_size || dir.Size > image_size - dir.VirtualAddress)
        return {};
    const auto* entries = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(image + dir.VirtualAddress);
    for (size_t i = 0; i < dir.Size / sizeof(*entries); ++i) {
        const auto& entry = entries[i];
        if (entry.Type != IMAGE_DEBUG_TYPE_CODEVIEW || entry.SizeOfData < 24 || !entry.AddressOfRawData ||
            entry.AddressOfRawData >= image_size || entry.SizeOfData > image_size - entry.AddressOfRawData) continue;
        const auto* data = image + entry.AddressOfRawData;
        if (std::memcmp(data, "RSDS", 4)) continue;
        GUID id;
        std::memcpy(&id, data + 4, sizeof(id));
        if (id == GUID{}) continue;
        char uuid[37];
        std::snprintf(uuid, sizeof(uuid), "%08lX-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X",
                      id.Data1, id.Data2, id.Data3, id.Data4[0], id.Data4[1], id.Data4[2], id.Data4[3],
                      id.Data4[4], id.Data4[5], id.Data4[6], id.Data4[7]);
        return uuid;
    }
#endif
    return {};
}

}  // namespace

// kern_mib.c leaves below hw with OID_AUTO. The features are those of the
// commpage. The virtual device has one kind of cores.
struct HardwareLeaf { const char* name; int64_t value; bool wide = false, cpus = false; };
constexpr int64_t feature(uint64_t bit) { return (layout::kCpuCapabilities & bit) != 0; }
constexpr int32_t kHardwareLeaf = 200;
constexpr int64_t kPhysicalBytes = int64_t(6) << 30;
constexpr int32_t kArgMax = 256 * 1024; // xnu-10002.81.5 bsd/sys/syslimits.h, iOS
constexpr HardwareLeaf hardware_leaves[] = {
    {"physicalcpu", 0, false, true}, {"logicalcpu", 0, false, true}, {"cpu64bit_capable", 1}, {"packages", 1},
    {"cachelinesize", 128, true}, {"l1icachesize", 131072, true}, {"l1dcachesize", 65536, true}, {"l2cachesize", 4194304, true},
    {"tbfrequency", 24000000, true}, {"pagesize32", 16384, true}, {"nperflevels", 1},
    {"perflevel0.physicalcpu", 0, false, true}, {"perflevel0.physicalcpu_max", 0, false, true},
    {"perflevel0.logicalcpu", 0, false, true}, {"perflevel0.logicalcpu_max", 0, false, true},
    {"perflevel0.l1icachesize", 131072}, {"perflevel0.l1dcachesize", 65536}, {"perflevel0.l2cachesize", 4194304},
    {"perflevel0.cpusperl2", 0, false, true},
    {"optional.floatingpoint", 1}, {"optional.arm64", 1}, {"optional.watchpoint", 0}, {"optional.breakpoint", 0},
    {"optional.neon", feature(0x100)}, {"optional.AdvSIMD", feature(0x100)},
    {"optional.neon_hpfp", feature(0x200)}, {"optional.AdvSIMD_HPFPCvt", feature(0x200)},
    {"optional.neon_fp16", feature(8)}, {"optional.arm.FEAT_FP16", feature(8)},
    {"optional.armv8_crc32", feature(0x4000000)}, {"optional.armv8_gpi", feature(0x0000800000000000)},
    {"optional.armv8_1_atomics", feature(0x2000000)}, {"optional.arm.FEAT_LSE", feature(0x2000000)},
    {"optional.arm.FEAT_LSE2", feature(0x0040000000000000)},
    {"optional.armv8_2_fhm", feature(0x4000)}, {"optional.arm.FEAT_FHM", feature(0x4000)},
    {"optional.armv8_2_sha512", feature(0x80000000)}, {"optional.arm.FEAT_SHA512", feature(0x80000000)},
    {"optional.armv8_2_sha3", feature(0x100000000)}, {"optional.arm.FEAT_SHA3", feature(0x100000000)},
    {"optional.armv8_3_compnum", feature(0x200000000)}, {"optional.arm.FEAT_FCMA", feature(0x200000000)},
    {"optional.arm.FEAT_SHA1", feature(0x1000000)}, {"optional.arm.FEAT_SHA256", feature(0x1000000)},
    {"optional.arm.FEAT_AES", feature(0x1000000)}, {"optional.arm.FEAT_PMULL", feature(0x1000000)},
    {"optional.arm.FEAT_FlagM", feature(0x0000010000000000)}, {"optional.arm.FEAT_FlagM2", feature(0x0000020000000000)},
    {"optional.arm.FEAT_DotProd", feature(0x0000040000000000)}, {"optional.arm.FEAT_RDM", feature(0x0000080000000000)},
    {"optional.arm.FEAT_SPECRES", feature(0x0000100000000000)}, {"optional.arm.FEAT_SB", feature(0x0000200000000000)},
    {"optional.arm.FEAT_FRINTTS", feature(0x0000400000000000)}, {"optional.arm.FEAT_LRCPC", feature(0x0001000000000000)},
    {"optional.arm.FEAT_LRCPC2", feature(0x0002000000000000)}, {"optional.arm.FEAT_JSCVT", feature(0x0004000000000000)},
    {"optional.arm.FEAT_PAuth", feature(0x0008000000000000)}, {"optional.arm.FEAT_DPB", feature(0x0010000000000000)},
    {"optional.arm.FEAT_DPB2", feature(0x0020000000000000)}, {"optional.arm.FEAT_CSV2", feature(0x0080000000000000)},
    {"optional.arm.FEAT_CSV3", feature(0x0100000000000000)}, {"optional.arm.FEAT_DIT", feature(0x0200000000000000)},
    {"optional.arm.FEAT_BF16", 0}, {"optional.arm.FEAT_I8MM", 0}, {"optional.arm.FEAT_PAuth2", 0},
    {"optional.arm.FEAT_FPAC", 0}, {"optional.arm.FEAT_ECV", 0},
};

// MIB lookup. Values describe the virtual device (see docs: not a hardware
// emulation of a specific iPhone model).
static std::optional<SysctlValue> sysctl_value(Cpu& c, const std::vector<int32_t>& mib) {
    Process& p = c.proc;
    const int32_t ncpu = int32_t(std::max(1u, std::min(8u, std::thread::hardware_concurrency())));
    if (mib == std::vector<int32_t>{0, 100}) return SysctlValue::i32(1); // sysctl.proc_native (OID_AUTO)
    if (mib == std::vector<int32_t>{0, 101}) return SysctlValue::i32(0x100000c); // sysctl.proc_cputype
    if (mib.size() == 2 && mib[0] == 1) {  // CTL_KERN
        switch (mib[1]) {
        case 1: return str0("Darwin");                                     // KERN_OSTYPE
        case 2: return str0("23.3.0");                                     // KERN_OSRELEASE (iOS 17.3)
        case 3: return SysctlValue::i32(199506);                           // KERN_OSREV
        case 4: return str0("Darwin Kernel Version 23.3.0: ipa-runner");   // KERN_VERSION
        case 10: return str0("ipa-runner");                                // KERN_HOSTNAME
        case 14: break;                                                    // KERN_PROC: needs arguments
        case 7: return SysctlValue::i32(10240);                            // KERN_MAXFILES
        case 29: return SysctlValue::i32(KernelFiles::max_files_per_process); // KERN_MAXFILESPERPROC
        case 59: return SysctlValue::i64(int64_t(c.thread.stack_low + c.thread.stack_size));  // KERN_USRSTACK64
        case 65: return str0("21D61");                                     // KERN_OSVERSION
        case 8: return SysctlValue::i32(kArgMax);                          // KERN_ARGMAX
        case 17: return SysctlValue::i32(200112);                          // KERN_POSIX1
        case 18: return SysctlValue::i32(16);                              // KERN_NGROUPS
        case 19: case 20: return SysctlValue::i32(1);                      // KERN_JOB_CONTROL, KERN_SAVED_IDS
        default: break;
        }
    }
    if (mib.size() == 2 && mib[0] == 6) {  // CTL_HW
        switch (mib[1]) {
        case 1: return str0(p.opts.display.product_type[0] ? p.opts.display.product_type : device_model); // HW_MACHINE
        case 2: return str0(p.opts.display.hardware_model[0] ? p.opts.display.hardware_model : "D84AP"); // HW_MODEL
        case 3: return SysctlValue::i32(ncpu);                             // HW_NCPU
        case 4: return SysctlValue::i32(1234);                             // HW_BYTEORDER (little endian)
        // XNU 10002.81.5 kern_mib.c registers HW_PHYSMEM with SYSCTL_COMPAT_UINT.
        // sysctl_handle_int reads the low word of arm64 mem_size.
        case 5: return SysctlValue::i32(static_cast<int32_t>(kPhysicalBytes)); // HW_PHYSMEM
        case 7: return SysctlValue::i32(16384);                            // HW_PAGESIZE
        // ARM ml_cpu_get_info_type (machine_routines_common.c): the legacy
        // vector_unit field is zero and ARMv8 l2_settings is one.
        case 13: return SysctlValue::i32(0);
        case 19: return SysctlValue::i32(1);
        case 24: return SysctlValue::i64(kPhysicalBytes);                   // HW_MEMSIZE
        case 25: return SysctlValue::i32(ncpu);                            // HW_AVAILCPU
        case 100: return SysctlValue::i64(16384);                         // kern_mib.c pagesize (OID_AUTO, QUAD)
        case 16: return SysctlValue::i32(128);                             // HW_CACHELINE
        case 17: return SysctlValue::i32(131072);                          // HW_L1ICACHESIZE, of the efficiency cores
        case 18: return SysctlValue::i32(65536);                           // HW_L1DCACHESIZE
        case 20: return SysctlValue::i32(4194304);                         // HW_L2CACHESIZE
        case 23: return SysctlValue::i32(24000000);                        // HW_TB_FREQ
        default: break;
        }
        if (mib[1] >= kHardwareLeaf && size_t(mib[1] - kHardwareLeaf) < std::size(hardware_leaves)) {
            const auto& leaf = hardware_leaves[mib[1] - kHardwareLeaf];
            if (leaf.cpus) return SysctlValue::i32(ncpu);
            return leaf.wide ? SysctlValue::i64(leaf.value) : SysctlValue::i32(int32_t(leaf.value));
        }
    }
    (void)p;
    return std::nullopt;
}

constexpr uint32_t kLaunchd = 1; // the parent of every App

static SysctlValue process_info(Cpu& c) {
    // xnu-10002.81.5 bsd/kern/kern_sysctl.c fill_user64_{externproc,eproc}:
    // begin with a zeroed user64_kinfo_proc. arm64 offsets from
    // bsd/sys/{proc_internal,sysctl}.h, checked with clang's record layout.
    SysctlValue v{std::vector<uint8_t>(648)};
    auto put = [&](size_t at, auto value) { std::memcpy(v.bytes.data() + at, &value, sizeof value); };
    put(0, c.proc.start_time_us / 1000000);
    put(8, int32_t(c.proc.start_time_us % 1000000));
    put(32, uint32_t(0x4004)); // proc.h P_EXEC | P_LP64
    put(36, uint8_t(2));       // SRUN
    put(40, int32_t(c.proc.pid));
    uint32_t ignored = 0, caught = 0;
    {
        std::lock_guard lock(c.proc.kernel.bsd_mutex);
        // bsd/kern/kern_sig.c siginit/setsigvec, bsd/sys/signalvar.h sigprop.
        for (unsigned sig = 1; sig < 32; ++sig) {
            auto handler = c.proc.kernel.sigactions[sig].handler;
            if (signal_ignored(sig, handler)) ignored |= 1u << (sig - 1);
            if (handler > 1) caught |= 1u << (sig - 1);
        }
    }
    put(232, ignored);
    put(236, caught);
    const auto& path = c.proc.files.executable_path;
    auto name = path.substr(path.find_last_of('/') + 1);
    std::memcpy(v.bytes.data() + 243, name.data(), std::min<size_t>(16, name.size()));
    // One guest credential, mobile uid/gid with one group, no controlling tty.
    for (auto at : {392, 396, 400, 404, 420, 428}) put(at, uint32_t(501));
    put(416, uint32_t(1));
    put(424, int16_t(1));
    put(560, kLaunchd); // e_ppid
    put(572, int32_t(-1)); // NODEV
    return v;
}

static std::optional<std::vector<int32_t>> sysctl_oid(const std::string& key);

// kern_sysctl.c sysctl_procargsx(argc_yes=1). Read the calling task's live
// exec string area. The short-buffer ABI returns a suffix with page-dependent
// trailing zeros, not a prefix of argv.
static bool self_procargs(Cpu& c, IpcDomain& domain, const std::vector<int32_t>& mib) {
    if (c.x(4)) return fail(c, 1 /* EPERM */), true;
    if (mib.size() < 3) return fail(c, kDarwinEINVAL), true;
    if (uint32_t(mib[2]) != c.proc.pid) {
        std::lock_guard lock(domain.mutex);
        if (!domain.live_tasks.contains(uint32_t(mib[2]))) return fail(c, kDarwinEINVAL), true;
        c.fault("kern.procargs2 for another live task is not implemented", c.pc()-4, 0);
        return true;
    }
    const auto payload = c.proc.exec_args_length;
    if (!payload) return fail(c, kDarwinEINVAL), true;
    uint64_t length = (payload + sizeof(int32_t) + 3) & ~uint64_t(3);
    const auto out = c.x(2), lenp = c.x(3);
    if (out) {
        auto capacity = lenp ? c.proc.mem.load<uint64_t>(lenp) : std::optional<uint64_t>{0};
        if (!capacity) return fail(c, kDarwinEFAULT), true;
        if (*capacity <= 4 || *capacity - 4 > kArgMax) return fail(c, kDarwinEINVAL), true;
        const uint64_t n = std::min(payload, *capacity - 4);
        std::vector<uint8_t> result(4 + n);
        std::memcpy(result.data(), &c.proc.exec_argc, 4);
        const auto padding = n == payload ? 0 : std::min(n, GuestMemory::page_ceil(n) - n);
        if (n > padding && !c.proc.mem.read(c.proc.exec_args_start + payload - n, result.data()+4, n-padding))
            return fail(c, 5 /* EIO */), true;
        length = result.size();
        if (!c.proc.mem.write(out, result.data(), length)) return fail(c, kDarwinEFAULT), true;
    }
    if (lenp && !c.proc.mem.store(lenp, length)) return fail(c, kDarwinEFAULT), true;
    ok(c, 0);
    return true;
}

static bool do_sysctl(Cpu& c, IpcDomain& domain, std::vector<int32_t> mib) {
    const uint64_t oldp = c.x(2), oldlenp = c.x(3), newp = c.x(4);
    std::optional<SysctlValue> v;
    if (mib.size() >= 2 && mib[0] == 1 && mib[1] == 49) return self_procargs(c, domain, mib);
    // kern_mib.c and the 21D61 CTL_HW OID table omit DISKNAMES, DISKSTATS,
    // FLOATINGPT and MACHINE_ARCH. Lookup fails before checking write access.
    if (mib.size() >= 2 && mib[0] == 6 && (mib[1] == 8 || mib[1] == 9 || mib[1] == 11 || mib[1] == 12))
        return fail(c, kDarwinENOENT), true;
    // The fixed CTL_HW leaves in kern_mib.c are all read-only. A leaf with
    // extra components gives EISDIR in kern_newsysctl.c before dispatch.
    if (mib.size() >= 2 && mib[0] == 6 && mib[1] >= 1 && mib[1] <= 27) {
        if (mib.size() != 2) return fail(c, 21 /* EISDIR */), true;
        if (newp) return fail(c, 1 /* EPERM */), true;
        // IOPlatformExpert.cpp PEGetPlatformEpoch returns -1 without a
        // platform expert. kern_mib.c returns EINVAL for that case and for
        // the ARM ml_cpu_get_info_type L3 size sentinel UINT32_MAX.
        if (mib[1] == 10 || mib[1] == 21 || mib[1] == 22) return fail(c, kDarwinEINVAL), true;
        // sysctl_bus_frequency and sysctl_cpu_frequency on arm64 RELEASE.
        if (mib[1] == 14 || mib[1] == 15) return fail(c, kDarwinENOENT), true;
    }
    if (mib == std::vector<int32_t>{1, 8} && newp) return fail(c, 1 /* EPERM */), true;
    if (mib == std::vector<int32_t>{0, 3}) {
        // xnu-10002.81.5 kern_newsysctl.c sysctl_sysctl_name2oid(): input
        // is counted, need not be NUL terminated; one trailing dot is allowed.
        const auto length = c.x(5);
        if (!length) return fail(c, kDarwinENOENT), true;
        if (length >= 1024) return fail(c, 63), true;
        std::string key(size_t(length), '\0');
        if (!c.proc.mem.read(newp, key.data(), key.size())) return fail(c, kDarwinEFAULT), true;
        const auto oid = sysctl_oid(key);
        if (!oid) {
            c.fault("sysctl name '" + key + "' is not implemented", c.pc() - 4, 0);
            return true;
        }
        if (oid->empty()) return fail(c, kDarwinENOENT), true;
        const auto* data = reinterpret_cast<const uint8_t*>(oid->data());
        v = SysctlValue{{data, data + oid->size() * sizeof(int32_t)}};
    } else if (mib.size() >= 4 && mib[0] == 100 && mib[1] == 100 && mib[2] == 101 && mib[3] == 100) {
        // 21D61 com.apple.security.sandbox: read-only CTLTYPE_STRING OID at
        // 0xfffffff02a769c80, arg1 0xfffffff027d933c0, arg2 13. Initialization
        // at 0xfffffff02a1605d4..608 fills the .sb-XXXXXXXX suffix with a
        // random uint32 formatted as %08x. The namespace is shared by this
        // virtual kernel; it is neither a device identifier nor a token.
        if (mib.size() != 4) return fail(c, 21 /* EISDIR */), true;
        if (newp) return fail(c, 1 /* EPERM */), true;
        std::lock_guard lock(domain.mutex);
        if (!domain.sandbox_sentinel) {
            uint32_t random;
#ifdef _WIN32
            if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&random), sizeof random, BCRYPT_USE_SYSTEM_PREFERRED_RNG)) {
                c.fault("cannot generate sandbox extension sentinel", c.pc() - 4, 0);
                return true;
            }
#else
            random = std::random_device{}();
#endif
            std::array<char, 13> sentinel{};
            std::snprintf(sentinel.data(), sentinel.size(), ".sb-%08x", random);
            domain.sandbox_sentinel = sentinel;
        }
        v = str0(domain.sandbox_sentinel->data());
    } else if (mib == std::vector<int32_t>{100,100,100}) {
        // xnu-10002.81.5 bsd/kern/lockdown_mode.c sets this read-only int
        // from NVRAM at boot, initially zero. This virtual device has no
        // lockdown-mode NVRAM setting.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(0);
    } else if (mib.size() >= 3 && mib[0] == 1 && mib[1] == 14) {
        // kern_sysctl.c sysctl_prochandle and its filters: one argument, or
        // none for KERN_PROC_ALL (0); whole records only, five extra slots on a
        // size query. An App sees only itself.
        if (newp) return fail(c, 1), true;
        const int command = mib[2];
        if (command < 0 || command == 3 || command > 7) return fail(c, kDarwinENOENT), true; // SESSION has no node
        if (mib.size() != 4 && !(mib.size() == 3 && !command)) return fail(c, kDarwinEINVAL), true;
        if (command == 7) return fail(c, 45 /* ENOTSUP */), true; // LCID
        const int wanted = mib.size() == 4 ? mib[3] : 0;
        const bool listed = !command || (command == 1 && wanted == int(c.proc.pid)) || (command == 2 && !wanted) || // ALL, PID, PGRP
                            ((command == 5 || command == 6) && wanted == 501); // UID, RUID
        v = listed ? process_info(c) : SysctlValue{}; // TTY (4): no controlling terminal
        if (!oldp) v->bytes.resize(v->bytes.size() + 5 * 648);
    } else if (mib == std::vector<int32_t>{7, 100, 100}) {
        // xnu-10002.81.5 bsd/dev/arm64/sysctl.c::make_brand_string.
        // Both machdep.cpu and its brand_string leaf use OID_AUTO. The guest
        // has neither a /product/product-soc-name nor a modeled MIDR
        // implementor, so use XNU's unknown-implementor description.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = str0("ARM architecture processor");
    } else if (mib == std::vector<int32_t>{6, 6}) {
        // kern_mib.c sysctl_hw_generic(HW_USERMEM): legacy 32-bit mem_size
        // minus wired pages. Use the same live VM ledger as HOST_VM_INFO.
        std::array<uint64_t, 15> counts{};
        uint64_t external = 0;
        std::lock_guard lock(domain.mutex);
        if (!domain.count_vm(counts, external))
            return c.fault("hw.usermem: could not count guest VM pages", c.pc() - 4, 0), true;
        v = SysctlValue::i32(static_cast<int32_t>(kPhysicalBytes - counts[3] * GuestMemory::kPage));
    } else if (mib == std::vector<int32_t>{6,106} || mib == std::vector<int32_t>{6,107}) {
        // kern_mib.c HW_LOCAL_CPUTYPE / HW_LOCAL_CPUSUBTYPE use the boot CPU.
        // Match mach/machine.h and the HOST_BASIC_INFO returned by this kernel.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(mib[1] == 106 ? 0x0100000c : 2);
    } else if (mib == std::vector<int32_t>{6, 105}) {
        // xnu-10002.81.5 bsd/kern/kern_mib.c: HW_LOCAL_CPUFAMILY returns
        // a read-only int. mach/machine.h CPUFAMILY_ARM_BLIZZARD_AVALANCHE
        // (LLVM TargetParser/Host.cpp: A15/M2) and CPUFAMILY_ARM_COLL (A17 Pro).
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(ipa_device_is_m2_ipad(&c.proc.opts.display) ? int32_t(0xda33d83du) : 0x2876f5b5);
    } else if (mib == std::vector<int32_t>{6, 103} || mib == std::vector<int32_t>{6, 104}) {
        // xnu-10002.81.5 kern_mib.c::sysctl_hw_generic reads logical_cpu_max
        // or physical_cpu_max from HOST_BASIC_INFO. Each virtual core has one thread.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = sysctl_value(c, {6, 3});
    } else if (mib.size() == 6 && mib[0] == 4 && mib[1] == 17 &&
               (mib[4] == 1 || mib[4] == 3 || mib[4] == 6 || mib[4] == 7 || (mib[4] == 2 && mib[5] == 2))) {
        // xnu-10002.81.5 bsd/net/rtsock.c::sysctl_rtsock dispatches
        // NET_RT_IFLIST / NET_RT_IFLIST2 (route.h). Both walk ifnet_head
        // and SYSCTL_OUT actual record bytes. This offline kernel has no
        // attached interfaces, so the second pass copies zero bytes.
        if (newp) return fail(c, 1 /* EPERM */), true;
        const int family = uint8_t(mib[3]);
        const bool route_table = mib[4] != 3 && mib[4] != 6;
        if (route_table && family != 0 && family != 2 && family != 30) return fail(c, kDarwinEINVAL), true;
        if (c.proc.opts.network) {
            try { v = SysctlValue{route_table ? network_route_list(family, mib[4] == 2, mib[4] == 7) :
                network_interface_list(family, uint32_t(mib[5]), mib[4] == 6)}; }
            catch (const std::exception& e) { c.fault(e.what(), c.pc() - 4, 0); return true; }
        } else {
            v = SysctlValue{};
        }
        if (oldp && oldlenp) {
            const auto capacity = c.proc.mem.load<uint64_t>(oldlenp);
            if (!capacity) return fail(c, kDarwinEFAULT), true;
            if (*capacity < v->bytes.size()) {
                // rtsock.c issues one SYSCTL_OUT per routing message.
                // ENOMEM preserves messages already returned and their byte count.
                size_t used = 0;
                while (used < v->bytes.size()) {
                    uint16_t count;
                    std::memcpy(&count, v->bytes.data() + used, sizeof count);
                    if (count > *capacity - used) break;
                    if (!c.proc.mem.write(oldp + used, v->bytes.data() + used, count))
                        return fail(c, kDarwinEFAULT), true;
                    used += count;
                }
                return fail(c, c.proc.mem.store<uint64_t>(oldlenp, used) ? kDarwinENOMEM : kDarwinEFAULT), true;
            }
        }
    } else if (mib == std::vector<int32_t>{6, 26}) {
        // xnu-10002.81.5 bsd/sys/sysctl.h: HW_TARGET=26. kern_mib.c
        // sysctl_hw_generic copies PEGetTargetName including its NUL.
        // IODTPlatformExpert::getTargetName delegates to getModelName on arm64.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = sysctl_value(c, {6, 2});
    } else if (mib == std::vector<int32_t>{6, 27}) {
        // xnu-10002.81.5 bsd/sys/sysctl.h HW_PRODUCT and bsd/kern/kern_mib.c
        // sysctl_hw_generic: read-only PEGetProductName, including the NUL.
        // IOPlatformExpert.cpp IODTPlatformExpert::getProductName delegates to
        // getMachineName on arm64. Reuse HW_MACHINE for this boot environment.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = sysctl_value(c, {6, 1});
    } else if (mib == std::vector<int32_t>{6, 102}) {
        // xnu-10002.81.5 sys/sysctl.h sysctl_oid layout, kern_newsysctl.c
        // OID_AUTO registration. 21D61 kernel OID name at 0xfffffff02797e368,
        // kind 0x81e00003 (RD, STRING). Handler 0xfffffff0284ea83c zeroes
        // the buffer; absent provider/property at a84c/a884 branches to a8cc
        // and performs SYSCTL_OUT(strlen(buffer)+1). No provider in this boot.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = str0("");
    } else if (mib == std::vector<int32_t>{6, 101}) {
        // xnu-10002.81.5 bsd/kern/kern_mib.c sysctl_ephemeral_storage:
        // this kernel has no /chosen/ephemeral-storage device-tree property.
        // The read-only OID resolves; the handler returns EINVAL on read.
        return fail(c, newp ? 1 /* EPERM */ : kDarwinEINVAL), true;
    } else if (mib == std::vector<int32_t>{1, 21}) {
        // xnu-10002.81.5 bsd/kern/kern_sysctl.c sysctl_boottime and
        // bsd/sys/_types/_user64_timeval.h: seconds, useconds, zero padding.
        // Anchor the virtual 24 MHz uptime counter to the guest wall clock.
        if (newp) return fail(c, 1), true; // kern_newsysctl.c: CTLFLAG_RD -> EPERM
        static const int64_t boot_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() - int64_t(c.GetCNTPCT() / 24);
        struct { int64_t sec; int32_t usec, pad; } tv{boot_us / 1000000, int32_t(boot_us % 1000000), 0};
        const auto bytes = reinterpret_cast<const uint8_t*>(&tv);
        v = SysctlValue{{bytes, bytes + sizeof tv}};
    } else if (mib == std::vector<int32_t>{1, 100}) {
        // kern_sysctl.c sysctl_dyld_flags(): only pid 1 can write it.
        // This process is an App, never launchd. Initial value 0
        // is from TUNABLE_WRITEABLE(..., "dyld_flags", 0).
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i64(0);
    } else if (mib.size() >= 2 && mib[0] == 1 && mib[1] == 111) {
        // xnu-10002.81.5 kern_sysctl.c SYSCTL_STRING(bootsessionuuid,
        // CTLFLAG_RD). IOPMrootDomain::initializeBootSessionUUID calls
        // uuid_generate / uuid_unparse_upper once for each boot. An IpcDomain
        // is our virtual boot lifetime, including the App and its services.
        // OID_AUTO uses our own registration number, not a device's number.
        if (mib.size() != 2) return fail(c, 21 /* EISDIR */), true;
        if (newp) return fail(c, 1 /* EPERM */), true;
        std::lock_guard lock(domain.mutex);
        if (!domain.boot_session_uuid) {
            std::array<uint8_t, 16> bytes;
#ifdef _WIN32
            if (BCryptGenRandom(nullptr, bytes.data(), ULONG(bytes.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG)) {
                c.fault("cannot generate virtual boot session UUID", c.pc() - 4, 0);
                return true;
            }
#else
            std::random_device random;
            for (auto& byte : bytes) byte = uint8_t(random());
#endif
            // libkern/uuid/uuid.c uuid_generate_random, RFC 4122 variant 1/v4.
            bytes[6] = (bytes[6] & 0x0f) | 0x40;
            bytes[8] = (bytes[8] & 0x3f) | 0x80;
            std::array<char, 37> text{};
            constexpr char hex[] = "0123456789ABCDEF";
            size_t at = 0;
            for (size_t i = 0; i < bytes.size(); ++i) {
                if (i == 4 || i == 6 || i == 8 || i == 10) text[at++] = '-';
                text[at++] = hex[bytes[i] >> 4];
                text[at++] = hex[bytes[i] & 15];
            }
            domain.boot_session_uuid = text;
        }
        v = str0(domain.boot_session_uuid->data());
    } else if (mib.size() >= 2 && mib[0] == 1 && mib[1] == 112) {
        // xnu-10002.81.5 kern_memorystatus.c registers the read-only uint.
        // vm_page.h VM_CHECK_MEMORYSTATUS: pageable external + free +
        // non-swapped purgeable pages; vm_pageout.c vm_pressure_response
        // reports this as a percentage of total pages. This guest has no
        // secluded pool or swap. Use the same live ledger as HOST_VM_INFO.
        if (mib.size() != 2) return fail(c, 21 /* EISDIR */), true;
        if (newp) return fail(c, 1 /* EPERM */), true;
        std::array<uint64_t, 15> counts{};
        uint64_t external = 0;
        std::lock_guard lock(domain.mutex);
        if (!domain.count_vm(counts, external))
            return c.fault("kern.memorystatus_level: could not count guest VM pages", c.pc() - 4, 0), true;
        constexpr auto total = uint64_t(kPhysicalBytes) / GuestMemory::kPage;
        v = SysctlValue::i32(int32_t(std::min(total, counts[0] + external + counts[12]) * 100 / total));
    } else if (mib == std::vector<int32_t>{1, 110}) {
        // XNU 10002.81.5 kern_sysctl.c::sysctl_iossupportversion. The node
        // exists on iOS. The 21D61 SystemVersion.plist has no iOSSupportVersion
        // entry, leaving the launchd-initialized buffer at its empty default.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = str0("");
    } else if (mib == std::vector<int32_t>{1, 109}) {
        // hvg_sysctl.c sysctl_vmm_present: ARM64 reads the device-tree
        // vmm-present default, initially zero. This boot has no such property.
        if (newp) return fail(c, 1), true;
        v = SysctlValue::i32(0);
    } else if (mib == std::vector<int32_t>{1, 108}) {
        // xnu-10002.81.5 kern_sysctl.c: SYSCTL_STRING(_kern, OID_AUTO, uuid,
        // CTLFLAG_RD). kern/debug.c uses uuid_unparse_upper for the kernel image.
        if (newp) return fail(c, 1 /* EPERM */), true;
        static const auto uuid = kernel_build_uuid();
        if (!uuid) {
            c.fault("kern.uuid unavailable: this kernel build has no PE CodeView GUID", c.pc() - 4, 0);
            return true;
        }
        v = str0(*uuid);
    } else if (mib == std::vector<int32_t>{1, 107}) {
        // xnu-10002.81.5 libkern/c++/OSKext.cpp::sysctl_willuserspacereboot
        // passes a local int old_value = 0 to sysctl_io_number on every read.
        // The write triggers a kext notification and requires root.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(0);
    } else if (mib == std::vector<int32_t>{1, 106}) {
        // xnu-10002.81.5 IOPMrootDomain.cpp registers this permanent OID_AUTO
        // leaf independently of IOPMrootDomain::start. sysctl_willshutdown
        // returns ENOENT until the root domain starts; our IOService tree has
        // no power root domain. kern_newsysctl.c checks mobile writes before
        // calling the handler because this RW leaf lacks CTLFLAG_ANYBODY.
        return fail(c, newp ? 1 /* EPERM */ : kDarwinENOENT), true;
    } else if (mib == std::vector<int32_t>{1, 105}) {
        // xnu-10002.81.5 bsd/kern/kern_sysctl.c sysctl_osproductversion:
        // OID_AUTO, initialized once by launchd from SystemVersion.plist.
        // iOS uses the NUL-terminated ProductVersion (build 21D61).
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = str0("17.3.1");
    } else if (mib == std::vector<int32_t>{1, 104}) {
        // xnu-10002.81.5 bsd/vm/vm_unix.c: read-only integer, OID_AUTO.
        // config/MASTER.arm64.iPhoneOS enables SECURE_KERNEL for BSD_RELEASE.
        if (newp) return fail(c, 1 /* EPERM */), true;
        v = SysctlValue::i32(1);
    } else if (mib == std::vector<int32_t>{1, 103}) {
        // xnu-10002.81.5 kern_sysctl.c SYSCTL_STRING(_kern, ... osbuildconfig)
        // exposes config/version.c.template's CURRENT_KERNEL_CONFIG_LC
        // (config/newvers.pl). This virtual kernel implements the release profile.
        if (newp) return fail(c, 1 /* EPERM: read-only */), true;
        v = str0("release");
    } else if (mib == std::vector<int32_t>{1, 102}) {
        // xnu-10002.81.5 kern_sysctl.c sysctl_osvariant_status: OID_AUTO,
        // initial uint64_t value 0. No pid 1 has written it in this kernel.
        if (newp) return fail(c, 1 /* EPERM: only pid 1 can set it */), true;
        v = SysctlValue::i64(0);
    } else if (mib == std::vector<int32_t>{1, 101}) {
        // kern_sysctl.c sysctl_sysctl_bootargs(): PE_boot_args() as a
        // NUL-terminated string. This virtual kernel has no boot arguments.
        if (newp) return fail(c, 1 /* read-only node */), true;
        v = str0("");
    } else if (newp) {
        c.fault("sysctl write to " + mib_text(mib) + " is not implemented", c.pc() - 4, 0);
        return true;
    } else v = sysctl_value(c, mib);
    if (!v) {
        c.fault("sysctl " + mib_text(mib) + " is not implemented", c.pc() - 4, 0);
        return true;
    }
    if (oldlenp) {
        auto len = c.proc.mem.load<uint64_t>(oldlenp);
        if (!len) return fail(c, kDarwinEFAULT), true;
        if (oldp) {
            if (*len < v->bytes.size()) {
                // kern_newsysctl.c::sysctl_old_user rejects a short buffer
                // before incrementing oldidx. __sysctl copies oldidx back on
                // ENOMEM. These leaves emit a single SYSCTL_OUT record.
                return fail(c, c.proc.mem.store<uint64_t>(oldlenp, 0) ? kDarwinENOMEM : kDarwinEFAULT), true;
            }
            if (!v->bytes.empty() && !c.proc.mem.write(oldp, v->bytes.data(), v->bytes.size()))
                return fail(c, kDarwinEFAULT), true;
        }
        if (!c.proc.mem.store<uint64_t>(oldlenp, v->bytes.size())) return fail(c, kDarwinEFAULT), true;
    }
    ok(c, 0);
    return true;
}

// The MIB of a name. Empty: this kernel has no such node. No value: not implemented.
static std::optional<std::vector<int32_t>> sysctl_oid(const std::string& name) {
    std::string key(name.c_str());
    if (!key.empty() && key.back() == '.') key.pop_back();
    // Fixed MIBs: bsd/sys/sysctl.h. Dynamic OIDs start at OID_AUTO_START
    // (100), assigned by sysctl_register_oid(): dyld_flags is our first
    // dynamic kern node; pagesize is our first dynamic hw node.
    // Names follow kern_sysctl.c/kern_mib.c registrations, not the
    // numeric compatibility macro names in sysctl.h.
    static const std::map<std::string, std::vector<int32_t>> names = {
        {"kern.procargs2", {1,49}}, {"kern.argmax", {1,8}},
        {"kern.proc.all", {1,14,0}}, {"kern.proc.pid", {1,14,1}}, {"kern.proc.pgrp", {1,14,2}}, {"kern.proc.tty", {1,14,4}},
        {"kern.proc.uid", {1,14,5}}, {"kern.proc.ruid", {1,14,6}}, {"kern.ostype", {1,1}}, {"kern.osrelease", {1,2}}, {"kern.osrevision", {1,3}},
        {"kern.boottime", {1,21}}, // xnu-10002.81.5 bsd/sys/sysctl.h KERN_BOOTTIME
        {"kern.version", {1,4}}, {"kern.maxfiles", {1,7}}, {"kern.hostname", {1,10}},
        {"kern.maxfilesperproc", {1,29}}, {"kern.usrstack64", {1,59}}, {"kern.osversion", {1,65}},
        {"kern.dyld_flags", {1,100}}, {"kern.bootargs", {1,101}},
        {"kern.osvariant_status", {1,102}},
        {"kern.osbuildconfig", {1,103}}, {"kern.secure_kernel", {1,104}},
        {"kern.osproductversion", {1,105}}, {"kern.willshutdown", {1,106}},
        {"kern.willuserspacereboot", {1,107}},
        {"kern.uuid", {1,108}},
        {"kern.hv_vmm_present", {1,109}},
        {"kern.iossupportversion", {1,110}},
        {"kern.bootsessionuuid", {1,111}},
        {"kern.memorystatus_level", {1,112}},
        {"machdep.cpu.brand_string", {7,100,100}},
        {"hw.machine", {6,1}}, {"hw.model", {6,2}}, {"hw.ncpu", {6,3}}, {"hw.machine_arch", {}},
        {"hw.target", {6,26}}, {"hw.product", {6,27}},
        {"hw.epoch", {6,10}}, {"hw.vectorunit", {6,13}}, {"hw.busfrequency_compat", {6,14}},
        {"hw.cpufrequency_compat", {6,15}}, {"hw.l2settings", {6,19}},
        {"hw.l3settings", {6,21}}, {"hw.l3cachesize_compat", {6,22}},
        {"sysctl.proc_native", {0,100}}, {"sysctl.proc_cputype", {0,101}}, {"hw.byteorder", {6,4}}, {"hw.pagesize_compat", {6,7}}, {"hw.pagesize", {6,100}},
        {"hw.ephemeral_storage", {6,101}}, {"hw.targettype", {6,102}},
        {"hw.logicalcpu_max", {6,103}}, {"hw.physicalcpu_max", {6,104}},
        {"hw.cpufamily", {6,105}},
        {"hw.cputype", {6,106}}, {"hw.cpusubtype", {6,107}},
        {"hw.physmem", {6,5}}, {"hw.usermem", {6,6}}, {"hw.memsize", {6,24}}, {"hw.activecpu", {6,25}},
        // mac_base.c declares security and mac with OID_AUTO. This is
        // the first dynamic child at each level in our registered tree.
        {"security.mac.lockdown_mode_state", {100,100,100}},
        {"security.mac.sandbox.sentinel", {100,100,101,100}}
    };
    if (const auto found = names.find(key); found != names.end()) return found->second;
    // xnu-10002.81.5 kern_mib.c:979 registers hw.features as an
    // extensible node. No hardware driver registers children in this
    // virtual kernel. kern_newsysctl.c name2oid returns ENOENT when
    // traversal reaches the end of its child list.
    if (key.starts_with("hw.features.")) return std::vector<int32_t>{};
    // xnu-10002.81.5 bsd/vm/vm_unix.c registers this OID only for
    // DEVELOPMENT/DEBUG kernels. Our 21D61 release has no such node.
    if (key == "vm.footprint_suspend") return std::vector<int32_t>{};
    if (key.starts_with("hw."))
        for (size_t i = 0; i < std::size(hardware_leaves); ++i)
            if (key.substr(3) == hardware_leaves[i].name) return std::vector<int32_t>{6, kHardwareLeaf + int32_t(i)};
    // Names of other hardware and the frequencies, which sysctl_cpu_frequency hides on arm64.
    for (const char* absent : {"hw.cpufrequency", "hw.cpufrequency_min", "hw.cpufrequency_max", "hw.busfrequency", "hw.busfrequency_min",
                               "hw.busfrequency_max", "hw.optional.mmx", "hw.optional.sse", "hw.optional.sse2", "hw.optional.sse3",
                               "hw.optional.supplementalsse3", "hw.optional.sse4_1", "hw.optional.sse4_2", "hw.optional.x86_64",
                               "hw.optional.aes", "hw.optional.avx1_0", "hw.optional.avx2_0", "hw.optional.fma", "hw.optional.avx512f",
                               "hw.perflevel1.physicalcpu", "hw.perflevel1.physicalcpu_max", "hw.perflevel1.logicalcpu",
                               "hw.perflevel1.logicalcpu_max", "sysctl.proc_translated", "hw.cputhreadtype"})
        if (key == absent) return std::vector<int32_t>{};
    return std::nullopt;
}

static bool sysctl_by_mib(Cpu& c, IpcDomain& domain) { // __sysctl(name, namelen, oldp, oldlenp, newp, newlen)
    const uint32_t count = uint32_t(c.x(1));
    if (count < 1 || count > 12) return fail(c, kDarwinEINVAL), true;
    std::vector<int32_t> mib(count);
    if (!c.proc.mem.read(c.x(0), mib.data(), count * 4)) return fail(c, kDarwinEFAULT), true;
    return do_sysctl(c, domain, std::move(mib));
}

static bool sysctl_by_name(Cpu& c, IpcDomain& domain) { // __sysctlbyname(name, namelen, oldp, oldlenp, newp, newlen)
    const uint64_t length = c.x(1);
    if (length >= 1024) return fail(c, 63), true; // ENAMETOOLONG
    std::string key(size_t(length), '\0');
    if (!c.proc.mem.read(c.x(0), key.data(), key.size())) return fail(c, kDarwinEFAULT), true;
    const auto mib = sysctl_oid(key);
    if (!mib) return c.fault("sysctl name '" + key + "' is not implemented", c.pc() - 4, 0), true;
    if (mib->empty()) return fail(c, kDarwinENOENT), true;
    return do_sysctl(c, domain, *mib);
}

// bsdthread_register(threadstart, wqthread, pthsize, pthread_init_data, init_data_size, dispatchqueue_offset)
static bool do_bsdthread_register(Cpu& c, Kernel::PthreadRegistration& reg) {
    if (reg.registered) return fail(c, kDarwinEINVAL), true;  // xnu: EINVAL on second registration
    reg.threadstart = c.x(0);
    reg.wqthread = c.x(1);
    reg.pthread_size = uint32_t(c.x(2));
    reg.dispatch_queue_offset = uint32_t(c.x(5));
    const uint64_t data = c.x(3), size = c.x(4);
    // struct _pthread_registration_data (packed): version@0 dispatch_queue_offset@8 main_qos@16
    // tsd_offset@24 return_to_kernel_offset@28 mach_thread_self_offset@32 stack_addr_hint@36
    // mutex_default_policy@44 joinable_offset_bits@48
    if (data && size >= 52) {
        uint8_t d[52];
        if (!c.proc.mem.read(data, d, sizeof d)) return fail(c, kDarwinEFAULT), true;
        std::memcpy(&reg.tsd_offset, d + 24, 4);
        std::memcpy(&reg.return_to_kernel_offset, d + 28, 4);
        std::memcpy(&reg.mach_thread_self_offset, d + 32, 4);
        // xnu-10002.81.5 task_policy.c task_compute_main_thread_qos (app /
        // standard daemon), priority_private.h _pthread_priority_make_from_thread_qos.
        // libpthread-519 kern_support.c _bsdthread_register returns relpri 0 as 0xff.
        const uint64_t main_qos = c.proc.bundle ? 0x20ff : 0x08ff;
        const uint64_t stack_hint = layout::kStackBase + 0x100000000ull;
        const uint32_t mutex_policy = 3;           // PTHREAD_MUTEX_POLICY_FIRSTFIT_NP (xnu default)
        std::memcpy(d + 16, &main_qos, 8);
        std::memcpy(d + 36, &stack_hint, 8);
        std::memcpy(d + 44, &mutex_policy, 4);
        if (!c.proc.mem.write(data, d, sizeof d)) return fail(c, kDarwinEFAULT), true;
        c.thread.pthread_priority = uint32_t(main_qos);
    }
    reg.registered = true;
    // PTHREAD_FEATURE_SUPPORTED: DISPATCHFUNC FINEPRIO BSDTHREADCTL SETSELF QOS_MAINTENANCE KEVENT WORKLOOP QOS_DEFAULT
    ok(c, 0x400000DFull);
    return true;
}

static constexpr int kDarwinEBADF = 9, kDarwinEPERM = 1;
static constexpr uint64_t kRlimInfinity = 0x7FFFFFFFFFFFFFFFull;

// how: SIG_BLOCK 1, SIG_UNBLOCK 2, SIG_SETMASK 3. SIGKILL(9)/SIGSTOP(17) cannot be blocked.
static bool do_sigmask(Cpu& c) {
    const uint64_t how = c.x(0), set = c.x(1), oset = c.x(2);
    const uint32_t old = c.thread.sigmask;
    if (set) {
        auto s = c.proc.mem.load<uint32_t>(set);
        if (!s) return fail(c, kDarwinEFAULT), true;
        uint32_t m = old;
        switch (how) {
        case 1: m |= *s; break;
        case 2: m &= ~*s; break;
        case 3: m = *s; break;
        default: return fail(c, kDarwinEINVAL), true;
        }
        c.thread.sigmask = m & ~((1u << (9 - 1)) | (1u << (17 - 1)));
    }
    if (oset && !c.proc.mem.store<uint32_t>(oset, old)) return fail(c, kDarwinEFAULT), true;
    ok(c, 0);
    return true;
}

// 21D61 Sandbox 0xfffffff02a1760bc..6214. The public token carries a
// 64-character authenticator and a semicolon-delimited resource description.
// The virtual kernel uses its own boot-scoped HMAC instead of Apple's
// hardware-keyed digest (0xfffffff02a176538).
static int issue_extension(IpcDomain& domain, Cpu& c, const std::string& extension_class,
                           const std::string& resource, const KernelFiles::ExtensionFile* file, uint64_t output) {
    char description[2048 - 64];
    // No target process, policy constraint or vnode category on these mounts.
    const int header = std::snprintf(description, sizeof description,
        ";%02x;00000000;00000000;00000000;%016llx;%s", file ? 0u : 1u,
        static_cast<unsigned long long>(extension_class.size()), extension_class.c_str());
    if (header < 0 || size_t(header) >= sizeof description) return kDarwinEINVAL;
    const size_t remaining = sizeof description - header;
    // At 0xfffffff02a176168 the file case emits vnode attributes. At
    // 0xfffffff02a1761b8 the Mach case appends only the resource name.
    const int tail = file
        ? std::snprintf(description + header, remaining, ";%02x;%08x;%016llx;00;%s", unsigned(file->exists),
                        file->device, static_cast<unsigned long long>(file->inode), file->path.c_str())
        : std::snprintf(description + header, remaining, ";%s", resource.c_str());
    if (tail < 0 || size_t(tail) >= remaining) return kDarwinEINVAL;
    const size_t size = size_t(header + tail);
    std::array<uint8_t, 32> digest;
    {
        std::lock_guard lock(domain.mutex);
        if (!domain.sandbox_signing_key) {
            std::array<uint8_t, 64> key;
#ifdef _WIN32
            if (BCryptGenRandom(nullptr, key.data(), ULONG(key.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG))
                return 5; // EIO
#else
            std::random_device random;
            for (auto& byte : key) byte = uint8_t(random());
#endif
            domain.sandbox_signing_key = key;
        }
        auto& key = *domain.sandbox_signing_key;
        // Include the trailing NUL as at 0xfffffff02a1761ec..6200.
        auto bytes = reinterpret_cast<unsigned char*>(description);
#ifdef _WIN32
        if (BCryptHash(BCRYPT_HMAC_SHA256_ALG_HANDLE, key.data(), ULONG(key.size()), bytes,
                       ULONG(size + 1), digest.data(), ULONG(digest.size()))) return 5;
#else
        if (!HMAC(EVP_sha256(), key.data(), int(key.size()), bytes, size + 1, digest.data(), nullptr)) return 5;
#endif
    }
    constexpr char hex[] = "0123456789abcdef";
    std::string token;
    token.reserve(64 + size);
    for (auto byte : digest) {
        token.push_back(hex[byte >> 4]);
        token.push_back(hex[byte & 15]);
    }
    token.append(description, size);
    return c.proc.mem.write(output, token.c_str(), token.size() + 1) ? 0 : kDarwinEFAULT;
}

bool Kernel::sandbox_query(Cpu& c) {
    // xnu-10002.81.5 security/mac_policy.h mpo_policy_syscall(proc, call,
    // arg). The private payload layouts and copyin/copyout ordering come
    // from the matching 21D61 com.apple.security.sandbox policy vector.
    // This exec has no Seatbelt credential label or global Seatbelt profile.
    auto& mem = c.proc.mem;
    const int call = int32_t(c.x(1));
    if (call == 5) {
        // 21D61 Sandbox 0xfffffff02a175bc4 copies seven user_addr_t words.
        // It validates the full-width type before copying either string.
        uint64_t request[7];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        const auto type = request[1], flags = request[3];
        if (type > 6) return fail(c, kDarwinEINVAL), true;
        // 0xfffffff02a175c78..5d04: class string (256 bytes including NUL),
        // followed by the optional resource string (1024 bytes including NUL).
        auto copy_error = [&](uint64_t address, size_t limit, std::optional<std::string>& out) {
            out = mem.cstring(address, limit);
            if (out) return 0;
            return mem.check(address, limit, kProtRead) ? 63 /* ENAMETOOLONG */ : kDarwinEFAULT;
        };
        std::optional<std::string> extension_class, resource;
        if (const int error = copy_error(request[0], 256, extension_class)) return fail(c, error), true;
        if (request[2]) {
            if (const int error = copy_error(request[2], 1024, resource)) return fail(c, error), true;
        }
        // 0xfffffff02a175d38..5d70: these flag/type combinations have no
        // supported issue operation. Do not expose paths or token contents.
        if (((flags & 4) && !type) || ((flags & 8) && type)) return fail(c, kDarwinENOTSUP), true;
        if (type == 1 && !flags) {
            // 21D61 libsystem_sandbox 0x1f1e2b5ec (sandbox_extension_issue_mach).
            // 0xfffffff02a175dbc requires a resource for this type. Issuance
            // does not look up or register the service in the Mach namespace.
            if (!resource) return fail(c, kDarwinEINVAL), true;
            if (const int error = issue_extension(*domain_, c, *extension_class, *resource, nullptr, request[4]))
                return fail(c, error), true;
            return ok(c, 0), true;
        }
        if (!type && (flags == 0 || flags == 2)) {
            // 0xfffffff02a175db8 requires a resource. The file case at 5ef4
            // resolves the vnode, then 0xfffffff02a176024 compares the exact
            // length and bytes with the caller's claimed canonical path.
            if (!resource) return fail(c,kDarwinEINVAL), true;
            KernelFiles::ExtensionFile file;
            if (const int error = c.proc.files.canonical_extension_path(c, *resource, file))
                return fail(c,error), true;
            if ((flags & 2) && *resource != file.path) return fail(c,kDarwinEPERM), true;
            if (const int error = issue_extension(*domain_, c, *extension_class, file.path, &file, request[4]))
                return fail(c, error), true;
            return ok(c, 0), true;
        }
        c.fault("Sandbox extension issuance type " + std::to_string(type) +
                " flags " + std::to_string(flags) + " is not implemented", c.pc() - 4, 0);
        return true;
    }
    if (call == 6) {
        // 21D61 Sandbox 0xfffffff02a176710..6748 and 67a8..67c0.
        // With no label there is no extension table to update. Only the
        // request and the eight-byte handle output are accessed.
        uint64_t request[3];
        if (!mem.read(c.x(2), request, sizeof request) || !mem.store<uint64_t>(request[2], 0))
            return fail(c, kDarwinEFAULT), true;
        return ok(c, 0), true;
    }
    if (call == 7) {
        // 21D61 Sandbox 0xfffffff02a176ecc..6ed0 -> 6f10. The credential
        // label is looked up before copying in the handle or file request.
        return ok(c, 0), true;
    }
    if (call == 4) {
        // 21D61 Sandbox 0xfffffff02a173658 copies 40 bytes. Its lookup at
        // 0xfffffff02a154770 uses proc_find and checks proc_pidversion when
        // bit 0 of flags is set (xnu-10002.81.5 bsd/kern/kern_proc.c).
        uint64_t request[5];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        auto version = c.proc.kernel.resident_pid_version(request[0]);
        if (!version || ((request[4] & 1) && request[1] != *version))
            return fail(c, 3 /* ESRCH, 0xfffffff02a17372c */), true;
        // All resident tasks use the same mobile credentials. With no
        // Seatbelt container label, 0xfffffff02a173778 branches to ENOTSUP
        // before touching the output buffer. This differs from a VFS path.
        return fail(c, kDarwinENOTSUP), true;
    }
    if (call == 65) {
        // 21D61 Sandbox 0xfffffff02a15fd4c (sandbox_enable_state_flag):
        // copy the 24-byte request, then copyinstr(name, 255), then resolve
        // the full PID/version. The string helper at 0xfffffff02a16444c
        // rejects NULL with EINVAL before copyinstr.
        uint64_t request[3];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        if (!request[2]) return fail(c, kDarwinEINVAL), true;
        const auto name = mem.cstring(request[2], 255);
        if (!name) return fail(c, mem.check(request[2], 255, kProtRead) ? 63 /* ENAMETOOLONG */ : kDarwinEFAULT), true;
        const auto version = resident_pid_version(request[0]);
        if (!version || request[1] != uint64_t(int64_t(int32_t(*version))))
            return fail(c, 3 /* ESRCH */), true;
        // 0xfffffff02a15fe40 -> ff44/ff4c: no target Seatbelt label means
        // EINVAL, before checking flag entitlements or changing state. This
        // kernel has no such labels; do not claim to have enabled the flag.
        return fail(c, kDarwinEINVAL), true;
    }
    if (call == 67) {
        // 21D61 handler 0xfffffff02a173a70: initialize both values to zero,
        // update from the label when present, copy each optional uint64_t
        // separately in order. A later EFAULT leaves an earlier copyout.
        uint64_t outputs[2];
        if (!mem.read(c.x(2), outputs, sizeof outputs)) return fail(c, kDarwinEFAULT), true;
        for (auto out : outputs)
            if (out && !mem.store<uint64_t>(out, 0)) return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    if (call == 2) {
        // 21D61 handler 0xfffffff02a17a228 copies 128 bytes, then looks up
        // the target process. With no process/global profile the branch at
        // 0xfffffff02a17a5ac writes zero. If lookup fails it writes ESRCH
        // to the result (not the syscall errno). Extra reply modes have
        // separate copyouts and require their own implementation.
        uint64_t request[16];
        if (!mem.read(c.x(2), request, sizeof request)) return fail(c, kDarwinEFAULT), true;
        // ImageIO's extension-filter query uses bits 0, 2 and 29. In the
        // PID lookup mode (bits 30:31 clear), the provider resolves the PID
        // at 0xfffffff02a17a408. With no profile, 0xfffffff02a17a5b8 falls
        // through to copyout before the operation or filter is copied in.
        // Bit 29 is input only. Extra result modes 28/27/25 are separate.
        // 21D61 0xfffffff02a17a408..41c passes request[6] as pidversion
        // when the top bits are 01. The helper at 0xfffffff02a1547a4
        // compares the full value against the sign-extended proc_pidversion.
        constexpr uint64_t match_version = 1u << 30;
        constexpr uint64_t supported_flags = 1u | 4u | (1u << 29) | match_version;
        if (request[5] & ~supported_flags) {
            c.fault("Sandbox check flags " + std::to_string(request[5]) + " are not implemented", c.pc() - 4, 0);
            return true;
        }
        const auto version = c.proc.kernel.resident_pid_version(request[1]);
        const bool resident = version && (!(request[5] & match_version) ||
            request[6] == uint64_t(int64_t(int32_t(*version))));
        if (!mem.store<uint64_t>(request[0], resident ? 0 : 3))
            return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    c.fault("Sandbox policy call " + std::to_string(call) + " is not implemented", c.pc() - 4, 0);
    return true;
}

bool Kernel::named_semaphore_call(Cpu& c, int64_t number) {
    // xnu-10002.81.5 bsd/kern/posix_sem.c::sem_open, sem_unlink, sem_close,
    // sem_wait_nocancel, sem_trywait and sem_post. A name retains the object
    // until unlink; open descriptors retain it independently (including dup).
    if (number == 268 || number == 270) {
        auto name = c.proc.mem.cstring(c.x(0), 1024);
        if (!name) {
            // copyinstr returns ENAMETOOLONG when all MAXPATHLEN bytes are
            // readable without a terminator, otherwise EFAULT.
            uint8_t probe[1024];
            fail(c, c.proc.mem.read(c.x(0), probe, sizeof probe) ? 63 : 14);
            return true;
        }
        if (name->size() + 1 > 31) return fail(c, 63), true; // posix_sem.h PSEMNAMLEN
        const uint32_t flags = uint32_t(c.x(1));
        if (number == 268 && (flags & ~(3u | 0x200u | 0x800u) || (flags & 3u) == 3u)) {
            c.fault("sem_open flags " + std::to_string(flags) + " are not implemented", c.pc() - 4, 0);
            return true;
        }
        auto& names = domain_->named_semaphores;
        std::lock_guard lock(domain_->named_semaphore_mutex);
        auto it = names.find(*name);
        const bool create = number == 268 && (c.x(1) & 0x200);
        const int value = int(c.x(3));
        if (create && (value < 0 || value > 32767)) return fail(c, 22), true; // sys/semaphore.h
        if (it == names.end() && !create) return fail(c, 2), true;
        if (it != names.end()) {
            if (create && (c.x(1) & 0x800)) return fail(c, 17), true;
            // psem_access and kern_credential.c::posix_cred_access. Every
            // process in this virtual login uses the same mobile uid and gid.
            const uint32_t mode = it->second.mode;
            const uint32_t fmode = number == 270 ? mode : uint32_t(c.x(1)) + 1;
            const uint32_t rights = ((fmode & 1) ? 0400 : 0) | ((fmode & 2) ? 0200 : 0);
            if (((mode & 0700) & rights) != rights && (((mode & 0070) << 3) & rights) != rights)
                return fail(c, 13), true;
            if (number == 270) {
                names.erase(it);
                return ok(c, 0), true;
            }
        }
        bool added = it == names.end();
        if (added) {
            // posix_sem.c::psem_cache_add, default posix_sem_max.
            if (names.size() >= 10000) return fail(c, 28), true;
            auto semaphore = std::make_shared<Port>();
            semaphore->kind = PortKind::Semaphore;
            semaphore->sem_count = value;
            it = names.emplace(*name, IpcDomain::NamedSemaphore{uint32_t(c.x(2)) & 07777u, semaphore}).first;
        }
        const int fd = c.proc.files.open_semaphore(it->second.object, flags & 3u);
        if (fd < 0) {
            if (added) names.erase(it);
            return fail(c, 24), true;
        }
        return ok(c, fd), true;
    }
    auto object = c.proc.files.semaphore_fd(int(c.x(0)), number == 269);
    if (!object) return fail(c, 9), true;
    if (number == 269) return ok(c, 0), true;
    std::unique_lock lock(mutex_);
    auto kr = number == 273 ? post_semaphore(*object, false)
                            : wait_on_semaphore(c, lock, object, {}, number == 272, 0, 0, number == 271, nullptr);
    if (kr == 49 && number == 272) fail(c, 35); // timed trywait -> EAGAIN
    else if (kr == 14) fail(c, 4); // KERN_ABORTED -> EINTR
    else if (kr) fail(c, 22);
    else ok(c, 0);
    return true;
}

bool Kernel::bsd(Cpu& c, int64_t number) {
    // xnu-10002.81.5 bsd/kern/{sys_generic,kern_descrip,uipc_syscalls}.c
    // and bsd/vfs/vfs_syscalls.c: cancellable file entry points call
    // __pthread_testcancel(1) before examining their arguments.
    if (c.thread.cancellation_requested()) {
        switch (number) {
        case 3: case 4: case 5: case 6: case 92: case 98: case 111: case 121: case 153: case 271: case 463:
            fail(c, 4); // EINTR
            return true;
        }
    }
    if ((number >= 268 && number <= 273) || number == 420) return named_semaphore_call(c, number);
    if (number == 446) {
        // xnu-10002.81.5 bsd/kern/kern_resource.c::proc_rlimit_control
        // resolves the task before flavor/argument validation. All resident
        // jobs run as mobile. No interrupt-wakeups ledger limit has been
        // installed for these tasks. osfmk/kern/task.c::task_wakeups_monitor_ctl
        // returns DISABLE/-1 on GET and prioritizes GET over ENABLE/DISABLE.
        int32_t pid = int32_t(c.x(0));
        if (pid == -1) pid = int32_t(c.proc.pid);
        if (!resident_pid_version(uint32_t(pid))) return fail(c, 3), true;
        int32_t flavor = int32_t(c.x(1));
        if (flavor < 1 || flavor > 4) return fail(c, 22), true;
        if (flavor != 1) {
            c.fault("proc_rlimit_control flavor " + std::to_string(flavor), c.pc() - 4, 0);
            return true;
        }
        struct WakeupMonitor { uint32_t flags; int32_t rate; };
        auto args = c.proc.mem.load<WakeupMonitor>(c.x(2));
        if (!args) return fail(c, 14), true;
        if (args->flags & 4) *args = {2, -1};
        else if (args->flags & 1) {
            if (!(args->flags & 8) && args->rate <= 0) return fail(c, 22), true;
            c.fault("proc_rlimit_control enable interrupt wakeups monitor", c.pc() - 4, 0);
            return true;
        }
        if (!c.proc.mem.store(c.x(2), *args)) return fail(c, 14), true;
        return ok(c, 0), true;
    }
    if (number == 534) { // bsd/kern/kern_memorystatus.c::memorystatus_available_memory
        return ok(c, c.proc.mem.task_usage().available_memory()), true;
    }
    if (number == 440) {
        // xnu-10002.81.5 kern_memorystatus.c::memorystatus_control permits
        // freezer preference/status queries without the outer entitlement
        // check, with the usual 64 KiB buffer limit. The individual commands
        // have different PID lookup and authorization orders below.
        const uint32_t command = uint32_t(c.x(0));
        // Commands 18/19/24 (SET/GET_PROCESS_IS_FREEZABLE, GET_PROCESS_IS_FROZEN)
        // skip the authorization check; every other command needs root or the
        // com.apple.private.memorystatus entitlement, else EPERM before any
        // argument is examined. Jobs here run as mobile (uid 501).
        if (command != 18 && command != 19 && command != 24) {
            const auto& sig = c.proc.executable_signature;
            const auto entitled = sig ? signed_boolean_entitlement(*sig, "com.apple.private.memorystatus")
                                      : std::optional<bool>(false);
            if (!entitled.has_value()) {
                c.fault("memorystatus_control cannot decode the verified task entitlements", c.pc() - 4, 0);
                return true;
            }
            if (!*entitled) return fail(c, 1 /* EPERM */), true;
            if (command == 8) { // MEMORYSTATUS_CMD_GET_MEMLIMIT_PROPERTIES
                // kern_memorystatus.c memorystatus_cmd_get_memlimit_properties:
                // authorization precedes validation, proc_find precedes copyout.
                // kern_memorystatus.h v1/v2 are 16/24 bytes; flags are unused.
                const uint32_t pid = uint32_t(c.x(1));
                const uint64_t buffer = c.x(3), size = c.x(4);
                if (size > 65536 || !pid || !buffer || (size != 16 && size != 24))
                    return fail(c, kDarwinEINVAL), true;
                {
                    std::unique_lock lock(mutex_);
                    if (!domain_->live_tasks.contains(pid)) return fail(c, 3 /* ESRCH */), true;
                }
                // No task in this kernel has configured Jetsam limits or fatal
                // limit flags. kern_fork.c initializes these fields to zero;
                // task.c task_convert_phys_footprint_limit(-1) converts the
                // absent max_task_footprint to -1 MB (LEDGER_LIMIT_INFINITY).
                // Release XNU leaves both optional v2 increase fields zero.
                const std::array<uint32_t, 6> properties{UINT32_MAX, 0, UINT32_MAX, 0, 0, 0};
                if (!c.proc.mem.write(buffer, properties.data(), size)) return fail(c, kDarwinEFAULT), true;
                return ok(c, 0), true;
            }
            c.fault("memorystatus_control command " + std::to_string(command) + " for an entitled task is not implemented",
                    c.pc() - 4, 0);
            return true;
        }
        const uint32_t pid = uint32_t(c.x(1));
        if (c.x(4) > 65536 || !pid) return fail(c, kDarwinEINVAL), true;
        if (command == 24) {
            // memorystatus_get_process_is_frozen never proc_find()s a foreign
            // PID: even an absent one gets EPERM rather than ESRCH.
            if (pid != c.proc.pid) return fail(c, kDarwinEPERM), true;
            return ok(c, 0), true; // No freezer has set P_MEMSTAT_FROZEN.
        }
        if (command == 19) {
            // memorystatus_get_process_is_freezable resolves the PID first,
            // then permits only current_proc, even for an entitled caller.
            std::unique_lock lock(mutex_);
            auto target = domain_->live_tasks.find(pid);
            if (target == domain_->live_tasks.end()) return fail(c, 3 /* ESRCH */), true;
            if (target->second != &c.proc) return fail(c, kDarwinEPERM), true;
            return ok(c, target->second->freeze_disabled ? 0 : 1), true;
        }
        // memorystatus_set_process_is_freezable: flags is a boolean, not a
        // bitmask. Enabling requires privilege before PID lookup; disabling
        // one's own task requires no entitlement at all. Buffers are ignored.
        const bool enable = uint32_t(c.x(2)) != 0;
        auto has_privilege = [&]() -> std::optional<bool> {
            const auto& sig = c.proc.executable_signature;
            auto entitled = sig ? signed_boolean_entitlement(*sig, "com.apple.private.memorystatus")
                                : std::optional<bool>(false);
            if (!entitled.has_value())
                c.fault("memorystatus_control cannot decode the verified task entitlements", c.pc() - 4, 0);
            return entitled;
        };
        std::optional<bool> privileged;
        if (enable) {
            privileged = has_privilege();
            if (!privileged.has_value()) return true;
            if (!*privileged) return fail(c, kDarwinEPERM), true;
        }
        std::unique_lock lock(mutex_);
        auto target = domain_->live_tasks.find(pid);
        if (target == domain_->live_tasks.end()) return fail(c, 3 /* ESRCH */), true;
        if (target->second != &c.proc) {
            if (!privileged.has_value()) {
                privileged = has_privilege();
                if (!privileged.has_value()) return true;
            }
            // Each launched task currently owns its own Jetsam coalition;
            // no foreign task qualifies for the coalition-leader exception.
            if (!*privileged) return fail(c, kDarwinEPERM), true;
        }
        target->second->freeze_disabled = !enable;
        return ok(c, 0), true;
    }
    if (number == 494) {
        // xnu-10002.81.5 bsd/kern/sys_persona.c::kpersona_get_syscall looks
        // up current_persona_get_id() before copyout. Jobs in this domain
        // have no assigned persona (same state as the bank voucher provider).
        if (uint32_t(c.x(0)) == 4) fail(c, 3); // sys/persona.h PERSONA_OP_GET, ESRCH
        else if (uint32_t(c.x(0)) == 5) {
            // sys_persona.c::kpersona_info_syscall copies in the ID before
            // authorizing a foreign identity; lookup precedes any output.
            auto id = c.proc.mem.load<uint32_t>(c.x(3));
            if (!id) return fail(c, kDarwinEFAULT), true;
            if (*id && *id != UINT32_MAX) {
                const auto& sig = c.proc.executable_signature;
                auto allowed = sig ? signed_boolean_entitlement(*sig, "com.apple.private.persona-mgmt")
                                   : std::optional<bool>(false);
                if (!allowed) { c.fault("persona_info cannot decode entitlements", c.pc()-4, 0); return true; }
                if (!*allowed) return fail(c, kDarwinEPERM), true;
            }
            fail(c, 3);
        }
        else c.fault("persona operation " + std::to_string(c.x(0)) + " is not implemented", c.pc()-4, 0);
        return true;
    }
    if (number == 374 || number == 375) return kevent(c, number == 375);
    if (number == 363) return kevent(c, false, true);
    if (number == 117) {
        // xnu-10002.81.5 bsd/kern/kern_resource.c getrusage: RUSAGE_SELF (0)
        // fills ru_utime/ru_stime from calcru (all threads of the task),
        // RUSAGE_CHILDREN (-1) copies p_cru (no children here: zeros), other
        // values EINVAL; the 64-bit user_rusage is 144 bytes (two 16-byte
        // timevals, 14 longs). calcru here sums the host CPU time of this
        // task's guest threads that are running; the remaining counters
        // (faults, signals, context switches...) are not tracked and stay 0.
        const int who = int32_t(c.x(0));
        if (who != 0 && who != -1) return fail(c, kDarwinEINVAL), true;
        uint8_t usage[144]{};
        if (who == 0) {
            uint64_t user100ns = 0, kernel100ns = 0;
            auto add = [&](HANDLE h) {
                FILETIME created, exited, kernel, user;
                if (!GetThreadTimes(h, &created, &exited, &kernel, &user)) return;
                user100ns += (uint64_t(user.dwHighDateTime) << 32) | user.dwLowDateTime;
                kernel100ns += (uint64_t(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
            };
            for (const auto& t : c.proc.threads()) {
                if (t.get() == &c.thread) add(GetCurrentThread());
                else if (t->host.joinable() && !t->finished) add(t->host.native_handle());
            }
            auto timeval = [&](size_t at, uint64_t ticks) {
                const int64_t sec = int64_t(ticks / 10000000);
                const int32_t usec = int32_t((ticks % 10000000) / 10);
                std::memcpy(usage + at, &sec, 8);
                std::memcpy(usage + at + 8, &usec, 4);
            };
            timeval(0, user100ns);
            timeval(16, kernel100ns);
        }
        if (!c.proc.mem.write(c.x(1), usage, sizeof usage)) return fail(c, kDarwinEFAULT), true;
        return ok(c, 0), true;
    }
    if (number == 530) {
        const int error = workloop_ctl(c);
        if (error) fail(c, error); else ok(c, 0);
        return true;
    }
    if (number == 367 || number == 368) return workqueue_call(c, number);
    if (number == 301 || number == 302) return psynch_mutex(c, number == 302);
    if ((number >= 303 && number <= 305) || number == 312) return psynch_condition(c, number);
    if (number >= 306 && number <= 308) return psynch_rwlock(c, number);
    if (number == 515 || number == 516 || number == 544) return ulock(c, number);
    if (c.proc.files.handle(c, number) || process_call(c, number)) return true;
    if (number == 322) {
        // xnu-10002.81.5 bsd/kern/kern_resource.c iopolicysys,
        // iopolicysys_vfs_allow_lowspace_writes; bsd/sys/resource.h.
        struct { int32_t scope, type, policy; } args{};
        if (!c.proc.mem.read(c.x(1), &args, sizeof args)) { fail(c, kDarwinEFAULT); return true; }
        if (args.type == 3) {
            // xnu-10002.81.5 kern_resource.c::iopolicysys_vfs_materialize_dataless_files
            // and get/set_{proc,thread}_materialize_policy. All local vnodes
            // have contents; this policy controls faults on dataless vnodes only.
            if (args.scope != 0 && args.scope != 1) return fail(c, kDarwinEINVAL), true;
            if (int32_t(c.x(0)) == 1) {
                args.policy = args.scope ? c.thread.dataless_policy : (c.proc.materialize_dataless.load() ? 2 : 1);
                if (!c.proc.mem.write(c.x(1), &args, sizeof args)) return fail(c, kDarwinEFAULT), true;
            } else if (int32_t(c.x(0)) == 2 && args.policy >= 0 && args.policy <= 2) {
                if (args.scope) c.thread.dataless_policy = args.policy;
                else c.proc.materialize_dataless.store(args.policy == 2);
            } else return fail(c, kDarwinEINVAL), true;
            return ok(c, 0), true;
        }
        if (args.type != 9) {
            c.fault("iopolicysys type " + std::to_string(args.type) + " is not implemented", c.pc() - 4, 0);
            return true;
        }
        if (args.scope != 0) { fail(c, kDarwinEINVAL); return true; }
        if (int32_t(c.x(0)) == 1) { // IOPOL_CMD_GET
            args.policy = c.proc.allow_low_space_writes.load() ? 1 : 0;
            if (!c.proc.mem.write(c.x(1), &args, sizeof args)) fail(c, kDarwinEFAULT);
            else ok(c, 0);
            return true;
        }
        const auto& sig = c.proc.executable_signature;
        const auto entitlement = sig ? signed_boolean_entitlement(*sig, "com.apple.private.vfs.allow-low-space-writes")
                                     : std::optional<bool>(false);
        if (!entitlement.has_value()) {
            c.fault("iopolicysys cannot decode the verified task entitlements", c.pc() - 4, 0); return true;
        }
        if (!*entitlement) { fail(c, kDarwinEPERM); return true; }
        if (!c.proc.static_trust.has_value()) {
            c.fault("iopolicysys private entitlement requires the device static trust cache", c.pc() - 4, 0);
            return true;
        }
        if (!*c.proc.static_trust) {
            if (sig->cms_signed) {
                c.fault("iopolicysys non-static CMS entitlement policy is not implemented", c.pc() - 4, 0);
            } else fail(c, kDarwinEPERM);
            return true;
        }
        // This particular xnu handler falls through for non-GET commands;
        // after checking the entitlement, an unknown policy changes no bit.
        if (args.policy == 0 || args.policy == 1) c.proc.allow_low_space_writes.store(args.policy == 1);
        if (c.proc.opts.trace_kernel)
            std::fprintf(stderr, "[iopolicy] static trust, low-space writes=%d\n", int(c.proc.allow_low_space_writes.load()));
        ok(c, 0);
        return true;
    }
    if (number == 381) {
        // xnu-10002.81.5 security/mac_base.c __mac_syscall: copyinstr the
        // MAC_MAX_POLICY_NAME (security/mac.h: 32), dispatch by exact name.
        // A missing policy returns ENOPOLICY without inspecting its arguments.
        std::string name;
        for (uint64_t i = 0; i < 32; ++i) {
            const auto ch = c.proc.mem.load<uint8_t>(c.x(0) + i);
            if (!ch) return fail(c, kDarwinEFAULT), true;
            if (!*ch) {
                if (name == "Sandbox") return sandbox_query(c);
                if (name == "AMFI" && c.proc.native_exec) {
                    // xnu-10002.81.5 security/mac_base.c __mac_syscall.
                    // 21D61 AppleMobileFileIntegrity mpo_policy_syscall case 90
                    // (0xfffffff02904b138): copyin two words and copyout eight
                    // bytes via the second word. dyld-1122.1.2 DyldDelegates.cpp.
                    if (int32_t(c.x(1)) != 90) {
                        c.fault("AMFI policy call " + std::to_string(int32_t(c.x(1))) +
                                " is not implemented", c.pc() - 4, 0);
                        return true;
                    }
                    if (!c.x(2)) return fail(c, kDarwinEINVAL), true;
                    uint64_t req[2];
                    if (!c.proc.mem.read(c.x(2), req, sizeof req)) return fail(c, kDarwinEFAULT), true;
                    // 21D61 policy at 0xfffffff02904c4b4 for an ordinary,
                    // unentitled process with developer mode off: 0x49;
                    // cs_require_lv() on this build adds bit 5 at +0x9c.
                    // For ordinary App jobs the development profile disables
                    // global and per-job LV independently of OS Developer Mode.
                    // 21D61 0xfffffff02904c550 ORs cs_require_lv() into bit 5.
                    // 21D61 AMFI 0xfffffff02904c4b4 (disassembled from the local kext):
                    //   restricted proc (proc+0x454 bit 8)                 -> 0x49
                    //   developer mode && CS_GET_TASK_ALLOW (csflags bit 2) -> 0x5f, plus 0x100
                    //   swift-playgrounds-app.development-build entitlement -> 0x5b
                    //   otherwise                                          -> 0x49
                    //   | cs_require_lv() << 5
                    // dyld-1122 AMFI_DYLD_OUTPUT_*: 0x5f = AT_PATH | PATH_VARS | CUSTOM_SHARED_CACHE |
                    // FALLBACK_PATHS | PRINT_VARS | LIBRARY_INTERPOSING. Guest jobs are never restricted.
                    const bool strict = c.proc.opts.signature_policy == SignaturePolicy::Strict;
                    const bool debuggable = !strict && c.proc.opts.developer_mode && c.proc.opts.development_get_task_allow;
                    uint64_t policy = debuggable ? 0x15f : 0x49;
                    if (strict) policy |= 0x20; // cs_require_lv() in the strict profile
                    // Diagnostics only (--diag-amfi-policy): e.g. allow DYLD_PRINT_* to see dyld's own logs.
                    if (c.proc.opts.diag_amfi_policy) policy = *c.proc.opts.diag_amfi_policy;
                    if (!c.proc.mem.store<uint64_t>(req[1], policy)) return fail(c, kDarwinEFAULT), true;
                    if (c.proc.opts.trace_kernel) std::fprintf(stderr, "[amfi] dyld policy=%#llx\n", (unsigned long long)policy);
                    ok(c, 0);
                    return true;
                }
                return fail(c, 103 /* ENOPOLICY */), true;
            }
            name.push_back(char(*ch));
        }
        return fail(c, 63 /* ENAMETOOLONG */), true;
    }
    if (number == 73) {
        // xnu-10002.81.5 bsd/kern/kern_mman.c munmap(): page-aligned
        // start, nonzero rounded length, reject wrap and out-of-map range.
        const uint64_t address = c.x(0), length = c.x(1);
        if ((address & (GuestMemory::kPage - 1)) || !length || address >= GuestMemory::kAddressLimit ||
            length > GuestMemory::kAddressLimit - address) return fail(c, kDarwinEINVAL), true;
        if (!c.proc.mem.unmap(address, GuestMemory::page_ceil(length))) return fail(c, kDarwinEINVAL), true;
        ok(c, 0);
        return true;
    }
    if (number == 203 || number == 204) {
        int error = c.proc.mem.wire_pages(c.x(0), c.x(1), number == 203);
        if (error) fail(c, error); else ok(c, 0);
        return true;
    }
    if (number == 75) {
        // xnu-10002.81.5 syscalls.master BSD 75; kern_mman.c madvise,
        // vm_user.c mach_vm_behavior_set rounds reusable advice to hardware pages.
        const auto start = c.x(0), size = c.x(1);
        const int advice = int32_t(c.x(2));
        if (advice < 0 || advice > 10) return fail(c, kDarwinEINVAL), true;
        if (advice == 10) return fail(c, 45 /* ENOTSUP on release kernels */), true;
        if (advice <= 3) {
            // xnu-10002.81.5 kern_mman.c madvise maps NORMAL/RANDOM/SEQUENTIAL
            // to VM_BEHAVIOR_DEFAULT/RANDOM/SEQUENTIAL; vm_user.c rounds
            // nonempty ranges to map pages. vm_map_behavior_set preserves data.
            if (!size) return ok(c, 0), true; // vm_map_range_overflows and mach_vm_behavior_set
            if (start >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - start)
                return fail(c, kDarwinEINVAL), true;
            const auto lo = GuestMemory::page_floor(start), hi = GuestMemory::page_ceil(start + size);
            const bool mapped = advice == 3 ? c.proc.mem.will_need(lo, hi)
                                            : c.proc.mem.set_access_behavior(lo, hi, uint8_t(advice));
            if (!mapped) return fail(c, kDarwinEINVAL), true;
            return ok(c, 0), true;
        }
        if (advice == 5) {
            // kern_mman.c madvise: arm64 rejects a nonempty range beginning
            // at NULL. mach_vm_behavior_set then rounds to map pages.
            if (!size) return ok(c, 0), true;
            if (!start || start >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - start)
                return fail(c, kDarwinEINVAL), true;
            auto result = c.proc.mem.free_pages(GuestMemory::page_floor(start), GuestMemory::page_ceil(start + size));
            if (!result) c.fault("madvise MADV_FREE backing unsupported or host reset failed", c.pc()-4, start);
            else if (*result) ok(c, 0);
            else fail(c, kDarwinEINVAL);
            return true;
        }
        if (advice == 4) {
            // vm_user.c: DONTNEED is vm_map_msync(VM_SYNC_DEACTIVATE | VM_SYNC_CONTIGUOUS).
            // Darwin keeps the contents, unlike Linux. A hole is KERN_INVALID_ADDRESS.
            if (!size) return ok(c, 0), true;
            const auto lo = GuestMemory::page_floor(start);
            const bool mapped = start < GuestMemory::kAddressLimit && size <= GuestMemory::kAddressLimit - start &&
                                c.proc.mem.check(lo, GuestMemory::page_ceil(start + size) - lo, kProtNone);
            return mapped ? ok(c, 0) : fail(c, kDarwinEINVAL), true;
        }
        if (advice < 7) {
            c.fault("madvise behavior " + std::to_string(advice) + " is not implemented", c.pc() - 4, start);
            return true;
        }
        if (start >= GuestMemory::kAddressLimit || size > GuestMemory::kAddressLimit - start ||
            (!start && size && advice == 7)) return fail(c, kDarwinEINVAL), true;
        const auto result = c.proc.mem.advise_reusable(GuestMemory::page_floor(start),
                                                      GuestMemory::page_ceil(start + size), advice);
        if (!result.has_value()) c.fault("madvise: reusable backing unsupported or discard failed", c.pc() - 4, start);
        else if (*result) ok(c, 0);
        else fail(c, kDarwinEINVAL);
        return true;
    }
    if (number == 74) {
        // xnu-10002.81.5 bsd/kern/kern_mman.c mprotect() -> mach_vm_protect:
        // aligned address, rounded length; EINVAL on overflow, ENOMEM on a
        // hole, EACCES when requested protection exceeds the mapping maximum.
        const uint64_t address = c.x(0), length = c.x(1);
        uint64_t requested = c.x(2);
        if ((address & (GuestMemory::kPage - 1)) || address >= GuestMemory::kAddressLimit ||
            length > GuestMemory::kAddressLimit - address) return fail(c, kDarwinEINVAL), true;
        if (requested & ~uint64_t(7)) {
            c.fault("mprotect extended protection flags are not implemented", c.pc() - 4, address);
            return true;
        }
        // kern_mman.c mprotect(): write/execute also imply read (#if 3936456).
        if (requested & (kProtWrite | kProtExec)) requested |= kProtRead;
        const auto size = GuestMemory::page_ceil(length);
        for (uint64_t at = address; at < address + size;) {
            const auto region = c.proc.mem.region_at(at);
            if (!region) return fail(c, kDarwinENOMEM), true;
            if (requested & ~uint64_t(region->max_prot)) return fail(c, 13 /* sys/errno.h EACCES */), true;
            at = region->start + region->size;
        }
        if (size && !c.proc.mem.protect(address, size, int(requested))) return fail(c, kDarwinENOMEM), true;
        ok(c, 0);
        return true;
    }
    if (number == 294) {
        // xnu-10002.81.5 bsd/vm/vm_unix.c shared_region_check_np():
        // first mapping's base; EINVAL for no region, EFAULT on copyout.
        std::lock_guard lock(bsd_mutex);
        if (c.x(0) == ~uint64_t(0)) { // mach/dyld_pager.h DYLD_VM_END_MWL
            disallow_map_with_linking = true;
            ok(c, 0);
            return true;
        }
        if (!c.proc.cache || shared_region_detached) return fail(c, kDarwinEINVAL), true;
        if (!c.x(0)) {
            // vm_shared_region_remove has the kernel-only overwrite_immutable flag.
            for (const auto& mapping : c.proc.cache->mappings()) c.proc.mem.unmap(mapping.address, mapping.size, true);
            if (c.proc.cache->dynamic_data_max_size)
                c.proc.mem.unmap(c.proc.cache->dynamic_data_address, GuestMemory::kPage, true);
            shared_region_detached = true;
            ok(c, 0);
            return true;
        }
        if (c.proc.cache->mappings().empty()) return fail(c, kDarwinENOMEM), true;
        if (!c.proc.mem.store<uint64_t>(c.x(0), c.proc.cache->mappings().front().address))
            return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    if (number == 336) {
        if (int32_t(c.x(0)) == 8) {
            // xnu-10002.81.5 proc_info.c proc_dirtycontrol, proc_info.h and
            // kern_memorystatus.c memorystatus_validate_track_flags/dirty_{set,get,clear}.
            constexpr uint32_t track = 1, allow_idle_exit = 2, defer = 4, launching = 8, defer_always = 16;
            const uint32_t pid = uint32_t(c.x(1)), flavor = uint32_t(c.x(2)), control = uint32_t(c.x(3));
            std::unique_lock lock(mutex_);
            const auto entry = domain_->live_tasks.find(pid);
            if (entry == domain_->live_tasks.end()) return fail(c, 3 /* ESRCH */), true;
            auto& target = *entry->second;
            auto& state = target.kernel;
            if (flavor == 3) {
                uint32_t flags = state.activity_tracked ? track : 0;
                if (state.activity_dirty) flags |= 4; // PROC_DIRTY_IS_DIRTY
                if (state.launch_in_progress) flags |= launching;
                return ok(c,flags), true;
            }
            if (flavor < 1 || flavor > 4) return ok(c,0), true; // no matching case in proc_dirtycontrol
            if (target.exiting) return fail(c,16 /* EBUSY */), true;
            if (flavor == 1) {
                // In this process domain the common parent is launchd (PID 1).
                if (pid != c.proc.pid) return fail(c,kDarwinEPERM), true;
                if (((control & (allow_idle_exit | launching)) && !(control & track)) ||
                    ((control & defer) && (control & defer_always)) ||
                    ((control & (defer | defer_always)) && !(control & allow_idle_exit)))
                    return fail(c,kDarwinEINVAL), true;
                if (control & allow_idle_exit) {
                    lock.unlock();
                    c.fault("memorystatus idle-exit priority and deferral are not implemented",c.pc()-4,0);
                    return true;
                }
                state.activity_tracked |= (control & track) != 0;
                state.launch_in_progress |= (control & launching) != 0;
                return ok(c,0), true;
            }
            if (!state.activity_tracked) return fail(c,kDarwinEINVAL), true;
            if (flavor == 4) {
                if (!(control & (launching | defer | defer_always))) return fail(c,kDarwinEINVAL), true;
                if (control & launching) state.launch_in_progress = false;
                return ok(c,0), true;
            }
            if (pid != c.proc.pid) {
                lock.unlock();
                c.fault("memorystatus external dirty shutdown signal is not implemented",c.pc()-4,0);
                return true;
            }
            if (state.activity_dirty == bool(control)) return fail(c,37 /* EALREADY */), true;
            state.activity_dirty = bool(control);
            return ok(c,0), true;
        }
        // xnu-10002.81.5 bsd/kern/proc_info.c proc_setcontrol,
        // PROC_SELFSET_THREADNAME, bsd_setthreadname. Only the caller's
        // uthread changes. Stage copyin so failure preserves its old name.
        if (int32_t(c.x(0)) == 5) {
            if (int32_t(c.x(1)) != c.proc.pid) return fail(c, kDarwinEINVAL), true;
            if (int32_t(c.x(2)) != 2) {
                c.fault("proc_setcontrol flavor " + std::to_string(int32_t(c.x(2))) + " is not implemented",
                        c.pc() - 4, 0);
                return true;
            }
            decltype(c.thread.bsd_name) name{};
            const auto size = uint32_t(c.x(5));
            if (size >= name.size()) return fail(c, 63 /* ENAMETOOLONG */), true;
            if (size && !c.proc.mem.read(c.x(4), name.data(), size)) return fail(c, kDarwinEFAULT), true;
            // strncpy in bsd_setthreadname zero-fills after an embedded NUL.
            std::fill(std::find(name.begin(), name.end(), '\0'), name.end(), '\0');
            c.thread.bsd_name = name;
            ok(c, 0);
            return true;
        }
        // xnu-10002.81.5 bsd/sys/proc_info_private.h,
        // bsd/kern/proc_info.c proc_pidinfo and proc_piduniqidentifierinfo.
        if (int32_t(c.x(0)) == 2) {
            const auto flavor = int32_t(c.x(2));
            if (flavor == 11) {
                // PROC_PIDPATHINFO: proc_info.c proc_pidinfo sizes it at
                // MAXPATHLEN (smaller buffers get ENOMEM), caps it at
                // PROC_PIDPATHINFO_MAXSIZE (EOVERFLOW) and performs no
                // same-user check; proc_pidpathinfo copies the whole zeroed
                // buffer holding the text vnode's path (vn_getpath: ENOSPC
                // when it does not fit). Other tasks resolve through the
                // shared job table (this runner launched them).
                const uint32_t size = uint32_t(c.x(5));
                if (size < 1024) return fail(c, kDarwinENOMEM), true;
                if (size > 4 * 1024) return fail(c, 84 /* EOVERFLOW */), true;
                std::string path;
                const auto pid = uint32_t(c.x(1));
                if (int32_t(pid) == c.proc.pid) path = c.proc.files.executable_path;
                else {
                    std::lock_guard lock(mutex_);
                    if (auto job = domain_->jobs.find(pid); job != domain_->jobs.end()) path = job->second.program;
                }
                if (path.empty()) return fail(c, 3 /* ESRCH */), true;
                if (path.size() + 1 > size) return fail(c, 28 /* ENOSPC */), true;
                std::vector<char> buffer(size, 0);
                std::memcpy(buffer.data(), path.data(), path.size());
                if (!c.proc.mem.write(c.x(4), buffer.data(), size)) return fail(c, kDarwinEFAULT), true;
                ok(c, 0);
                return true;
            }
            if (flavor == 7 || flavor == 8 || flavor == 22 || flavor == 23 || flavor == 31) return region_information(c, uint32_t(flavor));
            if (flavor == 5 || flavor == 6 || flavor == 15 || flavor == 28) return thread_information(c, uint32_t(flavor));
            if (flavor != 2 && flavor != 3 && flavor != 4 && flavor != 9 && flavor != 13 && flavor != 17 && flavor != 19 && flavor != 30) {
                c.fault("proc_pidinfo flavor " + std::to_string(flavor) + " is not implemented", c.pc() - 4, 0);
                return true;
            }
            auto copy_info = [&](const auto& info) {
                if (uint32_t(c.x(5)) < sizeof info) return fail(c, kDarwinENOMEM), true;
                if (int32_t(c.x(1)) != c.proc.pid) return fail(c, 3 /* ESRCH */), true;
                if (!c.proc.mem.write(c.x(4), &info, sizeof info)) return fail(c, kDarwinEFAULT), true;
                ok(c, sizeof info);
                return true;
            };
            if (flavor == 19) return copy_info(std::array<uint32_t, 2>{0x100000c, 0}); // proc_archinfo: arm64
            if (flavor == 30) return copy_info(uint32_t(2));                          // PLATFORM_IOS
            if (flavor == 9) { // proc_vnodepathinfo: the working directory and no chroot
                std::array<uint8_t, 2 * KernelFiles::kPathInfo> paths{};
                if (!c.proc.files.path_information(c.proc, c.proc.files.working_directory(), paths.data())) return fail(c, kDarwinENOENT), true;
                return copy_info(paths);
            }
            if (flavor == 2 || flavor == 3 || flavor == 4 || flavor == 13) {
                // bsd/sys/proc_info.h proc_bsdshortinfo, proc_info.c
                // proc_pidshortbsdinfo: copy p_comm then NUL its last byte.
                // Our foreground task inherits pgrp0, uses the mobile uid/gid,
                // is SRUN (proc.h), LP64 and has executed its main image.
                struct {
                    uint32_t pid, ppid, pgid, status;
                    char comm[16];
                    uint32_t flags, uid, gid, ruid, rgid, svuid, svgid, reserved;
                } info{c.proc.pid, kLaunchd, 0, 2, {}, 0x4010, 501, 501, 501, 501, 501, 501, 0};
                static_assert(sizeof info == 64);
                const auto& path = c.proc.files.executable_path;
                auto name = path.substr(path.find_last_of('/') + 1);
                std::memcpy(info.comm, name.data(), std::min(name.size(), sizeof info.comm - 1));
                if (flavor == 13) return copy_info(info);
                // xnu-10002.81.5 bsd/sys/proc_info.h proc_bsdinfo and
                // proc_info.c proc_pidbsdinfo: fd_nfiles is allocated capacity.
                // The guest has no controlling terminal (NODEV) or job-control children.
                struct {
                    uint32_t flags, status, xstatus, pid, ppid, uid, gid, ruid, rgid, svuid, svgid, reserved;
                    char comm[16], name[32];
                    uint32_t nfiles, pgid, jobc, tdev, tpgid;
                    int32_t nice;
                    uint64_t sec, usec;
                } full{info.flags, info.status, 0, info.pid, info.ppid, info.uid, info.gid,
                       info.ruid, info.rgid, info.svuid, info.svgid};
                static_assert(sizeof full == 136);
                std::memcpy(full.comm, info.comm, sizeof full.comm);
                std::memcpy(full.name, name.data(), std::min(name.size(), sizeof full.name - 1));
                full.nfiles = c.proc.files.descriptor_capacity();
                full.pgid = info.pgid;
                full.tdev = UINT32_MAX;
                full.sec = c.proc.start_time_us / 1000000;
                full.usec = c.proc.start_time_us % 1000000;
                if (flavor == 2 || flavor == 4) {
                    // proc_info.c PROC_PIDTASKALLINFO: BSD info followed by
                    // the 96-byte proc_taskinfo from bsd_kern.c fill_taskprocinfo.
                    struct TaskInfo {
                        uint64_t virtual_size, resident_size, total_user, total_system, threads_user, threads_system;
                        int32_t policy, faults, pageins, cow, sent, received, mach, unix_calls, csw, threads, runnable, priority;
                    } task{};
                    struct { decltype(full) bsd; TaskInfo task; } all{full, {}};
                    static_assert(sizeof all == 232);
                    if (uint32_t(c.x(5)) < (flavor == 4 ? sizeof all.task : sizeof all)) return fail(c, kDarwinENOMEM), true;
                    if (int32_t(c.x(1)) != c.proc.pid) return fail(c, 3), true;
#ifdef _WIN32
                    auto time = c.proc.cpu_clock.snapshot();
                    if (!time || !c.proc.mem.resident_size(task.virtual_size, task.resident_size)) return fail(c, 5), true;
                    // recount_times_mach uses mach absolute time, here 24 MHz.
                    auto ticks = [](uint64_t t) { return (t / 5) * 12 + (t % 5) * 12 / 5; };
                    task.total_user = ticks(time->total.user); task.total_system = ticks(time->total.system);
                    task.threads_user = ticks(time->live.user); task.threads_system = ticks(time->live.system);
                    task.threads = time->threads; task.runnable = time->runnable;
                    task.policy = 1; task.priority = 31; // POLICY_TIMESHARE, BASEPRI_DEFAULT
                    auto clamp = [](uint64_t n) { return int32_t(std::min<uint64_t>(n, INT32_MAX)); };
                    task.faults = clamp(c.proc.task_events.faults.load());
                    task.mach = clamp(c.proc.task_events.syscalls_mach.load());
                    task.unix_calls = clamp(c.proc.task_events.syscalls_unix.load());
                    {
                        std::lock_guard guard(mutex_);
                        task.sent = clamp(c.proc.task_events.messages_sent);
                        task.received = clamp(c.proc.task_events.messages_received);
                    }
                    // As in TASK_EVENTS_INFO: no guest pager, COW faults or CPU dispatcher.
                    all.task = task;
                    return flavor == 4 ? copy_info(task) : copy_info(all);
#else
                    c.fault("task process statistics require host accounting", c.pc()-4, 0); return true;
#endif
                }
                return copy_info(full);
            }
            struct {
                std::array<uint8_t, 16> uuid;
                uint64_t unique_id, parent_id;
                uint32_t version, reserved2;
                uint64_t reserved3, reserved4;
            } info{c.proc.executable_uuid, c.proc.unique_id, kLaunchd, c.proc.pid_version, 0, 0, 0};
            static_assert(sizeof info == 56);
            return copy_info(info);
        }
        // xnu-10002.81.5 syscalls.master; bsd/kern/proc_info.c
        // proc_set_dyld_images(), osfmk/kern/task.c task_set_dyld_info().
        // bsd/sys/proc_info_private.h: PROC_INFO_CALL_SET_DYLD_IMAGES = 15.
        if (c.x(0) != 15) {
            c.fault("proc_info call " + std::to_string(c.x(0)) + " is not implemented", c.pc() - 4, 0);
            return true;
        }
        std::lock_guard lock(bsd_mutex);
        const uint64_t address = c.x(4);
        const uint32_t size = uint32_t(c.x(5));
        if (c.x(1) != c.proc.pid || !address || address + size < address || dyld_info_final)
            return fail(c, kDarwinEINVAL), true;
        dyld_info_final = dyld_info_address != 0 || dyld_info_size != 0;
        dyld_info_address = address;
        dyld_info_size = size;
        ok(c, 0);
        return true;
    }
    switch (number) {
    case 1:
        // xnu-10002.81.5 bsd/kern/syscalls.master #1 and kern_exit.c exit()
        // -> exit1(W_EXITCODE(rval, 0)): no return to the caller. The runner
        // exposes the low eight bits as the host process status (sys/wait.h).
        c.proc.request_exit(int(uint32_t(c.x(0)) & 0xff));
        c.stop(Stop::Exit);
        return true;
    case 169: case 170: {
        // xnu-10002.81.5 bsd/kern/kern_proc.c csops_internal, CS_OPS_STATUS.
        // pid 0 denotes self. STATUS permits any target pid and copies exactly
        // four bytes when uaddr is non-null, regardless of usersize.
        if (number == 170 && !c.x(4)) return fail(c, kDarwinEINVAL), true;
        const auto op = int32_t(c.x(1));
        if (op != 0 && op != 11 && op != 14 && op != 16) {
            c.fault("csops operation " + std::to_string(int32_t(c.x(1))) + " is not implemented", c.pc() - 4, 0);
            return true;
        }
        if (int32_t(c.x(0)) != 0 && int32_t(c.x(0)) != c.proc.pid) return fail(c, 3 /* ESRCH */), true;
        // kern_proc.c csops_audittoken / csops_internal validate only the
        // token's pid and pidversion after proc_find and before the operation.
        if (number == 170) {
            std::array<uint32_t, 8> token;
            if (!c.proc.mem.read(c.x(4), token.data(), sizeof token)) return fail(c, kDarwinEFAULT), true;
            if (token[5] != c.proc.audit_token[5] || token[7] != c.proc.pid_version)
                return fail(c, 3 /* ESRCH */), true;
        }
        if (c.proc.executable_has_code_signature && !c.proc.executable_signature) {
            c.fault("csops for an unevaluated executable signature is not implemented", c.pc() - 4, 0);
            return true;
        }
        const auto& sig = c.proc.executable_signature;
        const bool valid = sig && !c.proc.invalid_code_pages;
        if (op == 11 || op == 14) {
            // xnu-10002.81.5 kern_proc.c csops_internal CS_OPS_IDENTITY/TEAMID.
            if (c.x(3) < 8) return fail(c, 34), true;
            if (!valid) return fail(c, kDarwinEINVAL), true;
            if (op == 14 && sig->team.empty()) return fail(c, 2), true;
            const auto& identity = op == 14 ? sig->team : sig->identifier;
            const uint32_t size = uint32_t(8 + identity.size() + 1);
            const uint8_t header[8]{0, 0, 0, 0, uint8_t(size >> 24), uint8_t(size >> 16), uint8_t(size >> 8), uint8_t(size)};
            if (!c.proc.mem.write(c.x(2), header, sizeof header)) return fail(c, kDarwinEFAULT), true;
            if (c.x(3) < size) return fail(c, 34), true;
            if (!c.proc.mem.write(c.x(2) + 8, identity.c_str(), size - 8)) return fail(c, kDarwinEFAULT), true;
            ok(c, 0);
            return true;
        }
        if (op == 16) {
            // bsd/sys/codesign.h CS_OPS_DER_ENTITLEMENTS_BLOB;
            // kern_proc.c csops_copy_token; ubc_subr.c csblob_get_der_entitlements.
            if (!valid) return fail(c, kDarwinEINVAL), true; // no CS_VALID or CS_DEBUGGED
            const auto& blob = sig->der_entitlements;
            if (blob.empty()) {
                if (sig->has_xml_entitlements) {
                    c.fault("csops conversion of XML entitlements to DER is not implemented", c.pc() - 4, 0);
                    return true;
                }
                // csops_internal exits without csops_copy_token when both
                // the DER slot and OS entitlements object are absent.
                ok(c, 0);
                return true;
            }
            if (c.x(3) < 8) return fail(c, 34 /* ERANGE */), true;
            if (c.x(3) < blob.size()) {
                uint8_t header[8]{};
                std::memcpy(header + 4, blob.data() + 4, 4); // big-endian length
                if (!c.proc.mem.write(c.x(2), header, sizeof header)) return fail(c, kDarwinEFAULT), true;
                return fail(c, 34), true;
            }
            if (!c.proc.mem.write(c.x(2), blob.data(), blob.size())) return fail(c, kDarwinEFAULT), true;
            ok(c, 0);
            return true;
        }
        // kern_exec.c exec_mach_imgact transfers signing flags only for a
        // validated image. With no LC_CODE_SIGNATURE, attached signature,
        // inherited exec flags, or process signing enforcement in this guest,
        // none of the flags from kern_cs.c cs_process_enforcement or the
        // platform-binary/path queries apply.
        // ubc_subr.c csb_flags, kern_exec.c exec_mach_imgact and
        // osfmk/kern/cs_blobs.h: allow only the signed-image flags inherited
        // by exec, never team, entitlements or platform status from raw hashes.
        constexpr uint32_t inherited = 0x20000 | 0x10000 | 0x2000 | 0x1000 | 0x800 | 0x200 | 0x100;
        const bool strict = c.proc.opts.signature_policy == SignaturePolicy::Strict;
        // Development job has no forced global enforcement/LV, CS_HARD or
        // CS_KILL. kern_cs.c cs_invalid_page clears validity, not the blob.
        uint32_t status = c.proc.exec_signature_flags_inherited ? 0x20000000u | (valid ? 1u : 0u) |
            (sig->flags & (strict ? inherited : 0x30800u)) : 0;
        if (strict && sig) status |= 0x1000u;
        // osfmk/kern/cs_blobs.h CS_GET_TASK_ALLOW: development (sideload) profile.
        // Only a validated image carries signing flags (kern_exec.c exec_mach_imgact).
        if (!strict && sig && c.proc.exec_signature_flags_inherited && c.proc.opts.development_get_task_allow)
            status |= 0x4u;
        if (c.x(2) && !c.proc.mem.store<uint32_t>(c.x(2), status)) return fail(c, kDarwinEFAULT), true;
        if (c.proc.opts.trace_kernel) std::fprintf(stderr, "[csops] status=%#x\n", status);
        ok(c, 0);
        return true;
    }
    case 535:
        // Public xnu-10002.81.5 bsd/kern/syscalls.master has a placeholder.
        // In the 21D61 arm64e sysent, objc_bp_assist_cfg_np(adr, ctl) at
        // 0xfffffff0282fd028 tests current_proc() == initproc before reading
        // either argument. See bsd/kern/bsd_stubs.c current_proc(), osfmk/kern/
        // thread.h thread_ro.tro_proc and bsd/kern/bsd_init.c initproc=proc_find(1)
        // (21D61 0xfffffff028217bbc). Our App process is a regular job. The
        // non-init branch at 0xfffffff0282fd070 returns EIO (bsd/sys/errno.h)
        // without accessing the privileged branch-predictor configuration.
        fail(c, 5);
        return true;
    case 478: {  // xnu-10002.81.5 bsd/pthread/pthread_workqueue.c bsdthread_ctl
        const uint64_t cmd = c.x(0);
        switch (cmd) {
        case 0x10:    // BSDTHREAD_CTL_SET_QOS
            return fail(c, kDarwinENOTSUP), true; // removed operation in this tag
        case 0x40: case 0x80: {
            int error = change_explicit_qos(c, cmd == 0x40);
            if (error) fail(c, error); else ok(c, 0);
            return true;
        }
        case 0x200: case 0x400: { // QOS_OVERRIDE_RESET / QOS_OVERRIDE_DISPATCH
            int error = dispatch_qos_override(c, cmd == 0x200);
            if (error) fail(c, error); else ok(c, 0);
            return true;
        }
        case 0x100: { // BSDTHREAD_CTL_SET_SELF
            const auto flags = uint32_t(c.x(3));
            if (flags & ~0x1fu) {
                c.fault("bsdthread_ctl SET_SELF with flags " + std::to_string(c.x(3)) +
                        " is not implemented", c.pc() - 4, 0);
                return true;
            }
            // bsd/pthread/bsdthread_private.h, pthread_workqueue.c
            // bsdthread_set_self: voucher adoption still runs after a QoS error.
            const int unbind = (flags & 0x10) ? unbind_workqueue_event(c) : 0;
            const int qos = (flags & 1) ? set_self_qos(c, uint32_t(c.x(1))) : 0;
            const int voucher = (flags & 2) ? set_self_voucher(c, uint32_t(c.x(2))) : 0;
            // WORKQ_SET_SELF_FIXEDPRIORITY_FLAG (4) / TIMESHARE_FLAG (8):
            // THREAD_EXTENDED_POLICY, skipped after a QoS error, ENOTSUP on
            // workqueue threads. The host scheduler does not model the policy;
            // it is recorded on the thread.
            int fixedpri = 0;
            if (!qos && (flags & 0xc)) {
                if (c.thread.workqueue_thread) fixedpri = 45; // ENOTSUP
                else if (c.thread.set_time_constraint(c.thread, {})) fixedpri = 22;
                else c.thread.timeshare = !(flags & 4);
            }
            if (qos && voucher) fail(c, 94); // EBADMSG
            else if (unbind) fail(c, unbind); // preceding errors win after both updates ran
            else if (qos || voucher || fixedpri) fail(c, qos ? qos : voucher ? voucher : fixedpri);
            else ok(c, 0);
            return true;
        }
        case 0x1000:  // BSDTHREAD_CTL_WORKQ_ALLOW_KILL
            if (c.x(2) || c.x(3)) return fail(c, kDarwinEINVAL), true;
            if (c.thread.workqueue_thread) c.thread.workqueue_kill_allowed = bool(c.x(1));
            ok(c, 0);
            return true;
        case 0x800: { // bsdthread_get_max_parallelism; flags in bsdthread_private.h
            const uint8_t qos = uint8_t(c.x(1)); // mach/thread_policy_private.h thread_qos_t
            const auto flags = c.x(2);
            if (c.x(3) || (flags & ~uint64_t(7))) return fail(c, kDarwinEINVAL), true;
            if (flags & 4) return fail(c, kDarwinENOTSUP), true;
            if ((flags & 2) ? qos != 0 : (qos == 0 || qos >= 7)) return fail(c, kDarwinEINVAL), true;
            // osfmk/kern/sched_prim.c sched_qos_max_parallelism: HOST_BASIC_INFO
            // logical/physical CPU counts are equal in this virtual machine.
            ok(c, std::max(1u, std::min(8u, std::thread::hardware_concurrency())));
            return true;
        }
        default:
            c.fault("bsdthread_ctl command 0x" + [&] { char b[20]; std::snprintf(b, sizeof b, "%llx", (unsigned long long)cmd); return std::string(b); }() + " is not implemented", c.pc() - 4, 0);
            return true;
        }
    }
    case 500: {  // getentropy(buffer, size): at most 256 bytes per call
        const uint64_t n = c.x(1);
        if (n > 256) return fail(c, kDarwinEINVAL), true;
        std::vector<uint8_t> b(n);
#ifdef _WIN32
        if (n && BCryptGenRandom(nullptr, b.data(), ULONG(n), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return fail(c, kDarwinEINVAL), true;
#else
        std::random_device rd;
        for (auto& x : b) x = uint8_t(rd());
#endif
        if (n && !c.proc.mem.write(c.x(0), b.data(), n)) return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    case 266: {  // shm_open(name, oflag, mode)
        // POSIX shm namespace of this process. Nothing creates system segments
        // (e.g. com.apple.featureflags.shm comes from a daemon on a device), so an
        // open without O_CREAT finds nothing, exactly as the kernel would answer.
        auto name = c.proc.mem.cstring(c.x(0), 1024);
        if (!name) return fail(c, kDarwinEFAULT), true;
        constexpr uint64_t O_CREAT = 0x200;
        if (c.x(1) & O_CREAT) {
            c.fault("shm_open(O_CREAT) of " + *name + " needs file descriptors and mmap, not implemented yet", c.pc() - 4, 0);
            return true;
        }
        fail(c, kDarwinENOENT);
        return true;
    }
    case 20: ok(c, c.proc.pid); return true;                   // getpid
    case 39: ok(c, kLaunchd); return true;                     // getppid
    case 0: {
        // xnu-10002.81.5 arm64/sleh.c handle_svc, bsd/dev/arm/systemcalls.c:
        // syscall(number, ...) has the number in x0 and the arguments from x1 on.
        // arm_get_syscall_number returns unsigned short, including indirect calls.
        const auto real = uint16_t(c.x(0));
        if (!real) return false;
        std::array<uint64_t, 9> saved;
        for (int i = 0; i < 9; ++i) saved[i] = c.x(i);
        for (int i = 0; i < 8; ++i) c.set_x(i, saved[i + 1]);
        const bool handled = handle(c, real);
        for (int i = handled ? 2 : 0; i < 9; ++i) c.set_x(i, saved[i]); // the results are in x0 and x1
        return handled;
    }
    case 78: { // mincore(addr, length, vec)
        const uint64_t at = GuestMemory::page_floor(c.x(0)), size = GuestMemory::page_ceil(c.x(1));
        if (size < c.x(1) || at + size < at) return fail(c, kDarwinEINVAL), true;
        if (at + size > GuestMemory::kAddressLimit) return fail(c, kDarwinEFAULT), true;
        const auto pages = c.proc.mem.residency(at, size);
        if (!pages) return c.fault("mincore: host residency query failed", c.pc() - 4, at), true;
        if (!pages->empty() && !c.proc.mem.write(c.x(2), pages->data(), pages->size())) return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    case 37: { // xnu-10002.81.5 bsd/kern/syscalls.master, kern_sig.c kill/psignal_internal
        const int32_t pid = int32_t(c.x(0));
        const auto sig = uint32_t(c.x(1));
        if (sig >= signal_posts_.size()) return fail(c, kDarwinEINVAL), true;
        if (pid <= 0) {
            c.fault("kill process group is not implemented", c.pc() - 4, 0);
            return true;
        }
        if (uint32_t(pid) != c.proc.audit_token[5]) return fail(c, 3 /* ESRCH */), true;
        ok(c, 0);
        if (sig && !raise_signal(c, sig)) c.fault("signal " + std::to_string(sig) + " that is blocked or stops the process is not implemented", c.pc() - 4, 0);
        return true;
    }
    case 328: { // kern_sig.c __pthread_kill(thread port, signal)
        const auto sig = uint32_t(c.x(1));
        std::shared_ptr<GuestThread> target;
        {
            std::lock_guard lock(mutex_);
            const auto* e = entry(uint32_t(c.x(0)));
            if (e && e->send_refs && e->port && e->port->kind == PortKind::Thread) target = e->port->thread_object.lock();
        }
        if (!target || target->finished) return fail(c, 3), true; // ESRCH
        if (sig >= signal_posts_.size()) return fail(c, kDarwinEINVAL), true;
        if (target->no_thread_signals) return fail(c, 45), true; // ENOTSUP
        if (!sig) return ok(c, 0), true;
        if (target.get() != &c.thread) {
            uint64_t handler = 0;
            {
                std::lock_guard lock(bsd_mutex);
                handler = sigactions[sig].handler;
            }
            if (!signal_ignored(sig, handler)) c.fault("pthread_kill of another thread with signal " + std::to_string(sig) + " is not implemented", c.pc() - 4, 0);
            return ok(c, 0), true;
        }
        ok(c, 0);
        if (!raise_signal(c, sig)) c.fault("signal " + std::to_string(sig) + " that is blocked or stops the process is not implemented", c.pc() - 4, 0);
        return true;
    }
    case 286:
        // xnu-10002.81.5 bsd/kern/kern_prot.c gettid: an ordinary thread
        // without a settid credential override returns ESRCH before copyout.
        fail(c, 3);
        return true;
    case 334: case 423: {
        // xnu-10002.81.5 bsd/kern/kern_sig.c __semwait_signal{,_nocancel}
        // and __posix_sem_syscall_return. The Mach timeout uses unsigned
        // seconds. An oversized timeout changes a synchronous success to EINTR;
        // a blocked waiter returns through the continuation without this flag.
        const bool timed = uint32_t(c.x(2)) != 0;
        const bool truncated = timed && (c.x(4) >> 32);
        uint32_t sec = truncated ? UINT32_MAX : uint32_t(c.x(4));
        int32_t nsec = truncated ? 0 : int32_t(c.x(5));
        if (timed && !uint32_t(c.x(3))) {
            using namespace std::chrono;
            const auto now = duration_cast<nanoseconds>(system_clock::now().time_since_epoch()).count();
            const auto now_sec = now / 1000000000;
            const auto now_nsec = now % 1000000000;
            if (now_sec > sec || (now_sec == sec && now_nsec > nsec)) {
                sec = 0;
                nsec = 0;
            } else {
                sec -= uint32_t(now_sec);
                nsec = int32_t(int64_t(nsec) - now_nsec);
                if (nsec < 0) { --sec; nsec += 1000000000; }
            }
        }
        std::optional<uint32_t> signal;
        if (uint32_t(c.x(1))) signal = uint32_t(c.x(1));
        bool blocked = false;
        std::unique_lock lock(mutex_);
        const auto result = semaphore_wait(c, lock, uint32_t(c.x(0)), signal, timed, sec, uint32_t(nsec),
                                            number == 334, &blocked);
        if (result == 0 && (!truncated || blocked)) ok(c, 0);
        else if (result == 0 || result == 14) fail(c, 4); // KERN_ABORTED -> EINTR
        else if (result == 49) fail(c, 60); // KERN_OPERATION_TIMED_OUT -> ETIMEDOUT
        else fail(c, kDarwinEINVAL);
        return true;
    }
    case 24: case 25: case 43: case 47: ok(c, 501); return true;  // getuid geteuid getegid getgid
    case 327: ok(c, 0); return true;                      // issetugid
    case 331: { // xnu-10002.81.5 bsd/kern/kern_sig.c __disable_threadsignal ignores value.
        std::lock_guard lock(mutex_);
        c.thread.no_thread_signals = c.thread.cancel_disabled = true;
        ok(c, 0);
        return true;
    }
    case 332: { // kern_sig.c __pthread_markcancel, port_name_to_thread in current task.
        std::lock_guard lock(mutex_);
        auto* e = entry(uint32_t(c.x(0)));
        if (!e || !e->send_refs || !e->port || !e->port->active || e->port->kind != PortKind::Thread)
            return fail(c, 3), true; // ESRCH
        auto target = c.proc.find_thread(e->port->object);
        if (!target) return fail(c, 3), true;
        if (!target->cancel_pending && !target->cancel_consumed) {
            target->no_thread_signals = true;
            target->cancel_pending = true;
            cv_.notify_all(); // only cancellable waits consult the pending bit
        }
        ok(c, 0);
        return true;
    }
    case 333: { // kern_sig.c __pthread_canceled: enable, disable, else consume pending once.
        std::lock_guard lock(mutex_);
        const int32_t action = int32_t(c.x(0));
        if (action == 1 || action == 2) c.thread.cancel_disabled = action == 2;
        else if (c.thread.cancellation_requested()) {
            c.thread.cancel_pending = false;
            c.thread.cancel_consumed = c.thread.no_thread_signals = true;
        } else return fail(c, kDarwinEINVAL), true;
        ok(c, 0);
        return true;
    }
    case 111: case 410: {
        // xnu-10002.81.5 bsd/kern/kern_sig.c sigsuspend{,_nocancel},
        // sigcontinue and postsig_locked; kern_synch.c tsleep0(PPAUSE | PCATCH).
        // The mask is passed by value. SIG_IGN only posts a knote. A caught
        // signal needs sendsig/sigreturn; the signal sender currently faults there.
        const uint32_t mask = uint32_t(c.x(0)) & ~((1u << (9-1)) | (1u << (17-1)));
        std::unique_lock lock(mutex_);
        c.thread.sigsuspend_oldmask = c.thread.sigmask;
        c.thread.sigmask = mask;
        if (c.proc.opts.trace_kernel)
            std::fprintf(stderr, "[sigsuspend] syscall=%lld mask=%#x oldmask=%#x\n",
                         (long long)number, mask, *c.thread.sigsuspend_oldmask);
        cv_.wait(lock, [&] { return c.proc.exiting || (number == 111 && c.thread.cancellation_requested()); });
        // postsig_locked consumes the saved mask upon delivery of a caught
        // signal. sigcontinue itself returns EINTR without restoring it.
        fail(c, 4);
        return true;
    }
    case 48: case 329: return do_sigmask(c);              // sigprocmask, __pthread_sigmask
    case 184: {
        // xnu-10002.81.5 bsd/dev/arm/unix_signal.c sigreturn: _longjmp only
        // updates SS_ONSTACK, with UC_SET_ALT_STACK or UC_RESET_ALT_STACK.
        const auto style = uint32_t(c.x(1));
        if (style == 0x40000000) c.thread.signal_stack.flags |= 1;
        else if (style == 0x80000000) c.thread.signal_stack.flags &= ~1u;
        else return (style == 1 || style == 0x1e) && signal_return(c);
        ok(c, 0);
        return true;
    }
    case 53: { // xnu-10002.81.5 bsd/kern/kern_sig.c::sigaltstack (64-bit ABI).
        auto& current = c.thread.signal_stack;
        static_assert(sizeof(current) == 24);
        if (c.x(1) && !c.proc.mem.store(c.x(1), current)) return fail(c, kDarwinEFAULT), true;
        if (c.x(0)) {
            auto stack = c.proc.mem.load<GuestThread::AltStack>(c.x(0));
            if (!stack) return fail(c, kDarwinEFAULT), true;
            if (stack->flags & ~4u) return fail(c, kDarwinEINVAL), true;
            if (current.flags & 1) return fail(c, stack->flags ? kDarwinEINVAL : 1), true;
            if (stack->flags == 4) current.flags = 4; // preserve last size and base
            else {
                if (stack->size < 8192) return fail(c, 12), true; // OLDMINSIGSTKSZ
                current = {stack->address, stack->size, 0, 0};
            }
        }
        ok(c, 0);
        return true;
    }
    case 46: {  // sigaction(sig, const struct __sigaction *nsa, struct sigaction *osa)
        const int sig = int(c.x(0));
        if (sig <= 0 || sig >= 32) return fail(c, kDarwinEINVAL), true;
        std::lock_guard lock(bsd_mutex);
        SigAction& a = sigactions[sig];
        if (c.x(2)) {  // struct sigaction: handler(8) mask(4) flags(4)
            uint8_t o[16];
            std::memcpy(o, &a.handler, 8);
            std::memcpy(o + 8, &a.mask, 4);
            std::memcpy(o + 12, &a.flags, 4);
            if (!c.proc.mem.write(c.x(2), o, sizeof o)) return fail(c, kDarwinEFAULT), true;
        }
        if (c.x(1)) {  // struct __sigaction: handler(8) tramp(8) mask(4) flags(4)
            if (sig == 9 || sig == 17) return fail(c, kDarwinEINVAL), true;
            uint8_t n[24];
            if (!c.proc.mem.read(c.x(1), n, sizeof n)) return fail(c, kDarwinEFAULT), true;
            std::memcpy(&a.handler, n, 8);
            std::memcpy(&a.tramp, n + 8, 8);
            std::memcpy(&a.mask, n + 16, 4);
            std::memcpy(&a.flags, n + 20, 4);
        }
        ok(c, 0);
        return true;
    }
    case 372: {  // thread_selfid
        std::lock_guard lock(bsd_mutex);
        if (!c.thread.thread_id) c.thread.thread_id = next_thread_id++;
        ok(c, c.thread.thread_id);
        return true;
    }
    case 194: case 195: {  // getrlimit / setrlimit(resource, struct rlimit {cur, max})
        const uint32_t res = uint32_t(c.x(0)) & ~0x1000u; // sys/resource.h _RLIMIT_POSIX_FLAG
        if (res > 8) return fail(c, kDarwinEINVAL), true;
        if (number == 195) {
            // xnu-10002.81.5 bsd/kern/kern_resource.c setrlimit/dosetrlimit
            // updates the limits under lock and can change VM stack protection.
            c.fault("setrlimit for resource " + std::to_string(res) + " is not implemented", c.pc() - 4, 0);
            return true;
        }
        uint64_t lim[2] = {kRlimInfinity, kRlimInfinity};
        if (res == 3) lim[0] = lim[1] = c.proc.opts.main_stack;  // RLIMIT_STACK
        if (res == 4) lim[0] = 0;                                 // RLIMIT_CORE
        if (!c.proc.mem.write(c.x(1), lim, sizeof lim)) return fail(c, kDarwinEFAULT), true;
        ok(c, 0);
        return true;
    }
    case 116: {  // gettimeofday(struct timeval *tp, void *tzp, uint64_t *mach_absolute_time)
        const auto now = std::chrono::system_clock::now().time_since_epoch();
        const int64_t usec = std::chrono::duration_cast<std::chrono::microseconds>(now).count();
        const int64_t sec = usec / 1000000, us = usec % 1000000;
        if (c.x(2)) c.proc.mem.store<uint64_t>(c.x(2), c.GetCNTPCT());
        if (c.x(0)) {
            const int64_t tv[2] = {sec, us};  // timeval: tv_sec(8) tv_usec(4, padded)
            if (!c.proc.mem.write(c.x(0), tv, sizeof tv)) return fail(c, kDarwinEFAULT), true;
            ok(c, 0);
        } else {
            ok(c, uint64_t(sec), uint64_t(us));
        }
        return true;
    }
    case 274: return sysctl_by_name(c, *domain_);
    case 202: return sysctl_by_mib(c, *domain_);  // __sysctl(name, namelen, oldp, oldlenp, newp, newlen)
    case 360: { // xnu-10002.81.5 bsd/pthread/pthread_shims.c -> libpthread-519 kern/kern_support.c _bsdthread_create
        auto flags = uint32_t(c.x(4));
        if (!pthread_reg.registered || !(flags & 0x01000000)) return fail(c, kDarwinEINVAL), true;
        // libpthread-519 kern/kern_support.c::_bsdthread_create: SETSCHED
        // takes precedence over QOSCLASS; strip SUSPENDED before the upcall.
        const bool explicit_sched = flags & 0x02000000, suspended = flags & 0x20000000;
        flags &= ~0x20000000u;
        const bool set_qos = !explicit_sched && (flags & 0x08000000);
        const uint32_t qos = set_qos ? flags & 0xffffff : 0;
        if (set_qos) {
            // bsd/pthread/priority_private.h and osfmk/mach/thread_policy_private.h.
            const int relative = int(int8_t(qos & 255)) + 1;
            if (!(qos & 0x3f00) || relative > 0 || relative < -15)
                return fail(c, kDarwinEINVAL), true;
        }
        const uint64_t stack = c.x(2), user = c.x(3), fn = c.x(0), arg = c.x(1);
        const uint64_t tsd = user + pthread_reg.tsd_offset;
        auto child = c.proc.attach_pthread(stack);
        if (!child) return fail(c, kDarwinENOMEM), true;
        const auto port = thread_port(child->pthread_self());
        auto rollback = [&] {
            {
                std::lock_guard lock(mutex_);
                port_deallocate(task_port_, port);
            }
            // Thread teardown releases exception rights under the IPC lock.
            c.proc.forget_thread(child->pthread_self());
        };
        child->tpidrro_el0 = 0;
        if (pthread_reg.tsd_offset && tsd >= user && tsd < GuestMemory::kAddressLimit) {
            child->tpidrro_el0 = tsd;
            flags |= 0x10000000; // PTHREAD_START_TSD_BASE_SET
        }
        if (pthread_reg.mach_thread_self_offset && pthread_reg.tsd_offset &&
            (tsd < user || tsd >= GuestMemory::kAddressLimit ||
             !c.proc.mem.store<uint64_t>(tsd + pthread_reg.mach_thread_self_offset, port))) {
            rollback();
            return fail(c, kDarwinEFAULT), true;
        }
        child->pthread_priority = qos;
        if (explicit_sched) {
            child->timeshare = ((flags >> 16) & 0xff) == 1; // POLICY_TIMESHARE
            child->importance = int(flags & 0xffff) - 31;   // BASEPRI_DEFAULT
        }
        child->sigmask = c.thread.sigmask;
        const auto entry = pthread_reg.threadstart;
        child->prepare_pthread({{user, port, fn, arg, stack, flags}, stack, entry, 0, 1}, suspended);
        // arm_thread_state64_t in _bsdthread_create: libpthread's registered
        // bootstrap gets x0..x5, SP supplied by libpthread and a zero LR.
        try {
            std::thread([child, entry, stack, user, port, fn, arg, flags] {
                GuestThread::current = child.get();
                try {
                    child->start(entry, stack, {user, port, fn, arg, stack, flags});
                } catch (const std::exception& e) {
                    child->fault = Fault{e.what(), entry};
                }
                if (child->fault) {
                    child->proc.record_fault(*child->fault);
                    child->proc.request_exit(134);
                }
                child->proc.forget_thread(child->pthread_self());
                GuestThread::current = nullptr;
            }).detach();
        } catch (const std::system_error&) {
            rollback();
            return fail(c, kDarwinENOMEM), true;
        }
        ok(c, user);
        return true;
    }
    case 361: { // pthread_shims.c -> libpthread-519 kern_support.c _bsdthread_terminate
        const auto base = c.x(0), size = c.x(1);
        if (base && size && base < GuestMemory::kAddressLimit && size <= GuestMemory::kAddressLimit - base) {
            const auto low = GuestMemory::page_floor(base);
            if (c.thread.exec_main_thread) {
                // libpthread-519 kern/kern_support.c _bsdthread_terminate,
                // THREAD_TAG_MAINTHREAD. xnu-10002.81.5 vm/vm_user.c
                // mach_vm_behavior_set rounds the resulting range to pages.
                const auto length = GuestMemory::page_floor(size - 1);
                if (length) {
                    const auto bytes = GuestMemory::page_ceil(base + length) - low;
                    const bool reusable = c.proc.mem.mark_reusable(low, bytes);
                    const bool protected_stack = reusable && c.proc.mem.protect(low, bytes, kProtNone);
                    if (c.proc.opts.trace_kernel)
                        std::fprintf(stderr, "[main-thread] stack=%#llx bytes=%#llx reusable=%d protected=%d\n",
                                     (unsigned long long)low, (unsigned long long)bytes, int(reusable), int(protected_stack));
                }
            } else {
                c.proc.mem.unmap(low, GuestMemory::page_ceil(base + size) - low);
            }
        }
        std::lock_guard lock(mutex_);
        auto thread_name = thread_ports_.find(c.thread.pthread_self());
        if (thread_name != thread_ports_.end()) {
            if (auto* e = entry(thread_name->second)) e->port->active = false;
            thread_ports_.erase(thread_name);
        }
        if (c.x(3)) semaphore_signal(uint32_t(c.x(3)), false);
        if (c.x(2)) port_deallocate(task_port_, uint32_t(c.x(2)));
        c.stop(Stop::ThreadExit);
        return true;
    }
    case 366: return do_bsdthread_register(c, pthread_reg);
    default: return false;
    }
    (void)kDarwinENOENT;
    (void)kDarwinENOTSUP;
}

}  // namespace ipa
