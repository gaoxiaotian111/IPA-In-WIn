#include "cpu.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <sstream>

#include "bridge.h"
#include "layout.h"
#include "guest_process.h"
#include "profiler.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <intrin.h>
#include <windows.h>
#endif

namespace ipa {

using Dynarmic::HaltReason;
using Dynarmic::A64::Exception;
using Dynarmic::A64::VAddr;
using Dynarmic::A64::Vector;

namespace {

constexpr HaltReason kHaltReturned = HaltReason::UserDefined1;
constexpr HaltReason kHaltExit = HaltReason::UserDefined2;
constexpr HaltReason kHaltFault = HaltReason::UserDefined3;
constexpr HaltReason kHaltThreadExit = HaltReason::UserDefined4;
constexpr HaltReason kHaltResetPcs = HaltReason::UserDefined5;
constexpr HaltReason kHaltSuspend = HaltReason::UserDefined6;
constexpr uint32_t kTimebaseHz = 24000000;  // iOS arm64 mach_absolute_time frequency

std::string hex(uint64_t v) {
    std::ostringstream s;
    s << "0x" << std::hex << v;
    return s.str();
}

#ifdef _WIN32
// The task's main thread decides the frame rate of an app. Windows 10 places
// threads on a hybrid CPU without regard to that. Only this thread is steered:
// the others are short-lived or wait for it.
void prefer_performance_cores() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
    ULONG size = 0;
    GetSystemCpuSetInformation(nullptr, 0, &size, GetCurrentProcess(), 0);
    std::vector<uint8_t> bytes(size);
    if (!size || !GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(bytes.data()), size, &size,
                                             GetCurrentProcess(), 0)) return;
    BYTE fastest = 0, slowest = 255;
    std::vector<ULONG> ids;
    for (int pass = 0; pass < 2; ++pass)
        for (size_t at = 0; at < size;) {
            const auto* info = reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION*>(bytes.data() + at);
            at += info->Size;
            if (info->Type != CpuSetInformation) continue;
            if (!pass) {
                fastest = std::max(fastest, info->CpuSet.EfficiencyClass);
                slowest = std::min(slowest, info->CpuSet.EfficiencyClass);
            } else if (info->CpuSet.EfficiencyClass == fastest) ids.push_back(info->CpuSet.Id);
        }
    if (fastest != slowest) SetThreadSelectedCpuSets(GetCurrentThread(), ids.data(), ULONG(ids.size()));
}
#endif

}  // namespace

thread_local GuestThread* GuestThread::current = nullptr;

// --- Cpu -------------------------------------------------------------------

Cpu::Cpu(Process& p, GuestThread& t, int d) : proc(p), thread(t), depth(d) {
    Dynarmic::A64::UserConfig cfg;
    cfg.callbacks = this;
    cfg.processor_id = size_t(t.processor_id);
    cfg.global_monitor = &p.monitor;
    cfg.fastmem_pointer = reinterpret_cast<uintptr_t>(p.mem.base());
    cfg.fastmem_address_space_bits = GuestMemory::kAddressBits;
    // Precise: an address outside the guest map reports a fault. Otherwise its
    // unused high bits are dropped with the pointer tag in one instruction.
    cfg.silently_mirror_fastmem = !p.opts.precise_faults;
    cfg.fastmem_exclusive_access = true;
    cfg.recompile_on_fastmem_failure = true;
    cfg.recompile_on_exclusive_fastmem_failure = true;
    cfg.tpidrro_el0 = &t.tpidrro_el0;
    cfg.tpidr_el0 = &t.tpidr_el0;
    cfg.enable_cycle_counting = false;
    cfg.wall_clock_cntpct = true;
    cfg.cntfrq_el0 = kTimebaseHz;
    cfg.check_halt_on_memory_access = p.opts.precise_faults;
    cfg.define_unpredictable_behaviour = true;
    cfg.code_cache_size = p.opts.code_cache_mb * 1024 * 1024;
    // One translation of each guest block for all threads of the process.
    cfg.shared_code = p.translations.get(cfg);
    jit_ = std::make_unique<Dynarmic::A64::Jit>(cfg);
}

Cpu::~Cpu() = default;

double Cpu::d(int i) const {
    const Vector v = jit_->GetVector(size_t(i));
    double out;
    std::memcpy(&out, &v[0], 8);
    return out;
}

void Cpu::set_d(int i, double value) {
    Vector v{};
    std::memcpy(&v[0], &value, 8);
    jit_->SetVector(size_t(i), v);
}

void Cpu::stop(Stop reason) {
    pending_ = reason;
    switch (reason) {
    case Stop::Returned: jit_->HaltExecution(kHaltReturned); break;
    case Stop::Exit: jit_->HaltExecution(kHaltExit); break;
    case Stop::ThreadExit: jit_->HaltExecution(kHaltThreadExit); break;
    case Stop::Fault: jit_->HaltExecution(kHaltFault | HaltReason::MemoryAbort); break;
    }
}

void Cpu::request_exit() { jit_->HaltExecution(kHaltExit); }
void Cpu::request_reset_pcs() { jit_->HaltExecution(kHaltResetPcs); }
void Cpu::request_suspend() { jit_->HaltExecution(kHaltSuspend); }
void Cpu::apply_restartable_recovery() {
    if (const auto recovery = proc.kernel.restartable_recovery(jit_->GetPC())) jit_->SetPC(*recovery);
}
ArmThreadState64 Cpu::register_state() const {
    // arm64/status.c::machine_thread_state_convert_to_user, JOP disabled.
    return {jit_->GetRegisters(), sp(), pc(), pstate(), 1};
}

VectorState Cpu::vector_state() const { return {jit_->GetVectors(), jit_->GetFpsr(), jit_->GetFpcr(), 0}; }
void Cpu::set_state(const ArmThreadState64& registers, const VectorState& vectors) {
    jit_->SetRegisters(registers.x);
    jit_->SetSP(registers.sp);
    jit_->SetPC(registers.pc);
    jit_->SetPstate(registers.cpsr);
    jit_->SetVectors(vectors.v);
    jit_->SetFpsr(vectors.fpsr);
    jit_->SetFpcr(vectors.fpcr);
}

void Cpu::fault(const std::string& what, uint64_t pc, uint64_t addr) {
    if (!thread.fault) {
        Fault f;
        f.what = what;
        f.pc = pc;
        f.addr = addr;
        f.lr = jit_->GetRegister(30);
        f.backtrace = backtrace(pc) + "registers:";
        for (int i = 0; i < 29; ++i) f.backtrace += (i % 6 ? " x" : "\n  x") + std::to_string(i) + "=" + hex(x(i));
        f.backtrace += " sp=" + hex(jit_->GetSP()) + "\n";
        thread.fault = f;
    }
    stop(Stop::Fault);
}

std::string Cpu::backtrace(uint64_t pc) const {
    uint64_t fp = x(29);
    std::string frames = "  #0 " + proc.describe(pc) + "\n  #1 " + proc.describe(x(30)) + "\n";
    for (int i = 2; i < 64 && fp && (fp & 7) == 0; ++i) {
        auto next = proc.mem.load<uint64_t>(fp);
        auto ret = proc.mem.load<uint64_t>(fp + 8);
        if (!next || !ret || !*ret) break;
        frames += "  #" + std::to_string(i) + " " + proc.describe(*ret & 0x0000007FFFFFFFFFull) + "\n";
        if (*next <= fp) break;
        fp = *next;
    }
    return frames;
}

RunResult Cpu::run(uint64_t pc, uint64_t sp, std::initializer_list<uint64_t> args, bool exec) {
    size_t i = 0;
    for (uint64_t a : args) {
        if (i >= 8) break;
        jit_->SetRegister(i++, a);
    }
    jit_->SetRegister(30, exec ? 0 : proc.hle.return_trap());
    // xnu kern_exec.c passes the pointer-sized KernelArgs stack to dyld;
    // dyldStartup.s itself saves this pointer before aligning SP to 16 bytes.
    jit_->SetSP(exec ? sp : sp & ~uint64_t(15));
    jit_->SetPC(pc);
    pending_ = Stop::Returned;
    for (;;) {
        thread.suspension_point(*this);
        if (proc.exiting) return {Stop::Exit, 0};
        const HaltReason hr = jit_->Run();
        if (memory_abort_) {
            // The precise memory-abort exit restores the instruction PC before
            // a signal frame is made. Never change JIT state in its callback.
            const auto abort = std::move(*memory_abort_);
            memory_abort_.reset();
            if (abort.pc) jit_->SetPC(abort.pc);
            const uint64_t at = jit_->GetPC(), link = x(30);
            if (thread.fault || !proc.kernel.memory_exception(*this, abort.address, abort.code, abort.syndrome)) {
                if (!thread.fault) fault(abort.description, at, abort.address);
                return {Stop::Fault, 0};
            }
            // A crash handler usually ends the process itself, without a report here.
            static std::atomic<unsigned> reported = 0;
            if (reported.fetch_add(1, std::memory_order_relaxed) < 8)
                std::fprintf(stderr, "[signal] the handler of the application gets: %s\n  pc=%s\n  lr=%s\n", abort.description.c_str(),
                             proc.describe(at).c_str(), proc.describe(link).c_str());
            if (proc.exiting) return {Stop::Exit, 0};
            // The other reasons of this halt still apply to the first instruction of the handler.
        } else if (Dynarmic::Has(hr, kHaltFault) || Dynarmic::Has(hr, HaltReason::MemoryAbort)) {
            if (!thread.fault) thread.fault = Fault{"memory abort", jit_->GetPC(), 0, jit_->GetRegister(30)};
            return {Stop::Fault, 0};
        }
        if (Dynarmic::Has(hr, kHaltExit)) return {Stop::Exit, 0};
        if (Dynarmic::Has(hr, kHaltThreadExit)) return {Stop::ThreadExit, 0};
        if (Dynarmic::Has(hr, kHaltReturned)) return {Stop::Returned, jit_->GetRegister(0), d(0)};
        if (Dynarmic::Has(hr, kHaltResetPcs)) {
            // restartable.c thread_reset_pcs_ast: a PC inside a registered
            // range restarts at its recovery address; then acknowledge.
            apply_restartable_recovery();
            thread.reset_pcs_pending = false;
        }
        // CacheInvalidation or a spurious halt: keep running.
    }
}

void Cpu::memory_fault(const char* kind, uint64_t addr, size_t size, uint64_t pc) {
    // An atomic operation reads and then writes through these callbacks before the
    // JIT stops. Its first fault counts.
    if (memory_abort_) return;
    proc.task_events.faults.fetch_add(1, std::memory_order_relaxed);
    if (proc.opts.trace_kernel) {
        std::ostringstream regs;
        regs << "[memory fault] pid=" << proc.pid << " thread=" << thread.processor_id << " " << kind
             << std::hex << " address=0x" << addr << " pc=0x" << jit_->GetPC()
             << " sp=0x" << jit_->GetSP() << '\n';
        for (unsigned i = 0; i < 31; ++i)
            regs << 'x' << std::dec << i << "=0x" << std::hex << x(i) << (i % 4 == 3 || i == 30 ? '\n' : ' ');
        std::fputs(regs.str().c_str(), stderr);
    }
    std::string what = std::string(kind) + " fault at " + proc.describe(addr) + " size " + std::to_string(size);
    if (!proc.opts.precise_faults) { fault(what, pc ? pc : jit_->GetPC(), addr); return; }
    const bool write = std::strstr(kind, "write") || std::strcmp(kind, "atomic") == 0;
    const int need = write ? kProtWrite : kProtRead;
    // An access across a page boundary fails at the first byte that is not permitted.
    const uint64_t next = GuestMemory::page_floor(addr) + GuestMemory::kPage;
    if (addr + size > next && proc.mem.permits(addr, next - addr, need)) size -= next - addr, addr = next;
    // arm64/proc_reg.h: DABORT_EL0, IL, WNR, alignment, level-3 translation and
    // permission faults; mach/arm/exception.h EXC_ARM_DA_ALIGN. A mapped, permitted
    // page that cannot be paged in is a memory error.
    const uint32_t code = !proc.mem.permits(addr, size, kProtNone) ? 1u : !proc.mem.permits(addr, size, need) ? 2u :
        std::strstr(kind, "misaligned") ? 0x101u : 10u;
    // WNR is clear for an atomic operation when its read already fails.
    const bool wnr = write && (std::strcmp(kind, "atomic") || proc.mem.permits(addr, size, kProtRead));
    const uint32_t syndrome = (0x24u << 26) | (1u << 25) | (wnr ? 1u << 6 : 0) |
        (code == 1 ? 7u : code == 2 ? 15u : code == 0x101 ? 0x21u : 16u);
    memory_abort_ = MemoryAbort{std::move(what), addr, code, syndrome, pc};
    jit_->HaltExecution(HaltReason::MemoryAbort);
}

// xnu-10002.81.5 arm64/proc_reg.h TCR_TBI0_TOPBYTE_IGNORED
static constexpr uint64_t untagged(uint64_t addr) { return addr & 0x00ffffffffffffffULL; }

template <typename T>
T Cpu::read(uint64_t addr) {
    addr = untagged(addr);
    T v{};
    if (!proc.mem.read(addr, &v, sizeof(T))) {
        memory_fault("read", addr, sizeof(T));
        return v;
    }
    return v;
}

template <typename T>
void Cpu::write(uint64_t addr, T value) {
    addr = untagged(addr);
    if (!proc.mem.write(addr, &value, sizeof(T))) {
        memory_fault("write", addr, sizeof(T));
        return;
    }
}

template <typename T>
bool Cpu::write_exclusive(uint64_t addr, T value, T expected) {
    if (memory_abort_) return false; // its value comes from a read that failed
    addr = untagged(addr);
    auto access = proc.mem.lock_access(addr, sizeof(T), kProtWrite);
    if (!access) {
        memory_fault("exclusive write", addr, sizeof(T));
        return false;
    }
    if (addr % sizeof(T)) {
        access.reset();
        memory_fault("misaligned exclusive write", addr, sizeof(T));
        return false;
    }
    std::atomic_ref<T> ref(*reinterpret_cast<T*>(access->data));
    return ref.compare_exchange_strong(expected, value);
}

std::optional<std::uint32_t> Cpu::MemoryReadCode(VAddr vaddr) {
    std::uint32_t word;
    if (!MemoryReadCodeWords(vaddr, &word, 1)) return {};
    return word;
}

bool Cpu::MemoryReadCodeWords(VAddr vaddr, std::uint32_t* out, size_t count) {
    return proc.mem.fetch_instructions(vaddr, out, count);
}

std::uint8_t Cpu::MemoryRead8(VAddr a) { return read<uint8_t>(a); }
std::uint16_t Cpu::MemoryRead16(VAddr a) { return read<uint16_t>(a); }
std::uint32_t Cpu::MemoryRead32(VAddr a) { return read<uint32_t>(a); }
std::uint64_t Cpu::MemoryRead64(VAddr a) { return read<uint64_t>(a); }
Vector Cpu::MemoryRead128(VAddr a) {
    a = untagged(a);
    Vector v{};
    if (!proc.mem.read(a, v.data(), 16)) {
        memory_fault("read", a, 16);
        return v;
    }
    return v;
}
void Cpu::MemoryWrite8(VAddr a, std::uint8_t v) { write(a, v); }
void Cpu::MemoryWrite16(VAddr a, std::uint16_t v) { write(a, v); }
void Cpu::MemoryWrite32(VAddr a, std::uint32_t v) { write(a, v); }
void Cpu::MemoryWrite64(VAddr a, std::uint64_t v) { write(a, v); }
void Cpu::MemoryWrite128(VAddr a, Vector v) {
    a = untagged(a);
    if (!proc.mem.write(a, v.data(), 16)) {
        memory_fault("write", a, 16);
        return;
    }
}
bool Cpu::MemoryWriteExclusive8(VAddr a, std::uint8_t v, std::uint8_t e) { return write_exclusive(a, v, e); }
bool Cpu::MemoryWriteExclusive16(VAddr a, std::uint16_t v, std::uint16_t e) { return write_exclusive(a, v, e); }
bool Cpu::MemoryWriteExclusive32(VAddr a, std::uint32_t v, std::uint32_t e) { return write_exclusive(a, v, e); }
bool Cpu::MemoryWriteExclusive64(VAddr a, std::uint64_t v, std::uint64_t e) { return write_exclusive(a, v, e); }
bool Cpu::MemoryWriteExclusive128(VAddr a, Vector v, Vector e) {
    if (memory_abort_) return false;
    a = untagged(a);
    auto access = proc.mem.lock_access(a, 16, kProtWrite);
    if (!access || a % 16) {
        access.reset();
        memory_fault(a % 16 ? "misaligned exclusive write" : "exclusive write", a, 16);
        return false;
    }
#ifdef _WIN32
    long long cmp[2] = {static_cast<long long>(e[0]), static_cast<long long>(e[1])};
    return _InterlockedCompareExchange128(reinterpret_cast<volatile long long*>(access->data),
                                          static_cast<long long>(v[1]), static_cast<long long>(v[0]), cmp) != 0;
#else
    unsigned __int128 expected = (unsigned __int128)e[1] << 64 | e[0];
    unsigned __int128 desired = (unsigned __int128)v[1] << 64 | v[0];
    return __atomic_compare_exchange_n(reinterpret_cast<unsigned __int128*>(access->data), &expected, desired, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
#endif
}

void Cpu::InterpreterFallback(VAddr pc, size_t num_instructions) {
    uint32_t insn = 0;
    proc.mem.fetch_instructions(pc, &insn, 1);
    fault("instruction not supported by the JIT (" + hex(insn) + ", " + std::to_string(num_instructions) +
              " instruction(s)) at " + proc.describe(pc),
          pc, 0);
}

namespace {

// LD<op>/SWP on a naturally aligned host location; returns the old value.
template <typename T>
uint64_t lse_rmw(T* p, unsigned opc, bool swp, T s) {
    using S = std::make_signed_t<T>;
    std::atomic_ref<T> a(*p);
    if (swp) return a.exchange(s);
    switch (opc) {
    case 0: return a.fetch_add(s);
    case 1: return a.fetch_and(T(~s));  // LDCLR
    case 2: return a.fetch_xor(s);
    case 3: return a.fetch_or(s);       // LDSET
    default: break;
    }
    T old = a.load();
    for (;;) {
        T next;
        switch (opc) {
        case 4: next = S(old) > S(s) ? old : s; break;  // LDSMAX
        case 5: next = S(old) < S(s) ? old : s; break;  // LDSMIN
        case 6: next = old > s ? old : s; break;        // LDUMAX
        default: next = old < s ? old : s; break;       // LDUMIN
        }
        if (a.compare_exchange_weak(old, next)) return old;
    }
}

template <typename T>
uint64_t lse_cas(T* p, T expected, T desired) {
    std::atomic_ref<T> a(*p);
    a.compare_exchange_strong(expected, desired);
    return expected;  // holds the old memory value either way
}

}  // namespace

// Executes the LSE instruction at PC-4 (see native/dynarmic_ext/ipa_a64_ext.cpp).
void Cpu::host_atomic() {
    const uint64_t pc = jit_->GetPC() - 4;
    uint32_t w = 0;
    if (!proc.mem.fetch_instructions(pc, &w, 1)) return fault("host atomic: cannot read instruction", pc, pc);
    auto reg = [&](unsigned r) -> uint64_t { return r >= 31 ? 0 : jit_->GetRegister(r); };
    auto set = [&](unsigned r, uint64_t v) {
        if (r < 31) jit_->SetRegister(r, v);
    };
    const unsigned Rn = (w >> 5) & 31, Rt = w & 31, Rs = (w >> 16) & 31;
    // xnu-10002.81.5 arm64/proc_reg.h TCR_TBI0_TOPBYTE_IGNORED:
    // LSE uses the same user data address translation as JIT loads/stores.
    const uint64_t addr = (Rn == 31 ? jit_->GetSP() : jit_->GetRegister(Rn)) & 0x00ffffffffffffffULL;
    std::optional<GuestMemory::LockedAccess> locked_access;
    auto access = [&](uint64_t bytes) -> uint8_t* {
        if (addr % bytes) {
            fault("misaligned atomic access at " + proc.describe(addr) + " by " + hex(w) + " at " + proc.describe(pc), pc,
                  addr);
            return nullptr;
        }
        locked_access = proc.mem.lock_access(addr, bytes, kProtRead | kProtWrite);
        if (!locked_access) {
            memory_fault("atomic", addr, size_t(bytes), pc); // the JIT is already at the next instruction
            return nullptr;
        }
        return locked_access->data;
    };
    if ((w & 0x3F200C00) == 0x38200000) {  // LD<op> / SWP, sizes B/H/W/X
        const unsigned size = w >> 30;
        const unsigned opc = (w >> 12) & 7;
        const bool swp = (w >> 15) & 1;
        uint8_t* p = access(uint64_t(1) << size);
        if (!p) return;
        const uint64_t s = reg(Rs);
        uint64_t old = 0;
        switch (size) {
        case 0: old = lse_rmw(reinterpret_cast<uint8_t*>(p), opc, swp, uint8_t(s)); break;
        case 1: old = lse_rmw(reinterpret_cast<uint16_t*>(p), opc, swp, uint16_t(s)); break;
        case 2: old = lse_rmw(reinterpret_cast<uint32_t*>(p), opc, swp, uint32_t(s)); break;
        default: old = lse_rmw(reinterpret_cast<uint64_t*>(p), opc, swp, s); break;
        }
        set(Rt, old);
        return;
    }
    if ((w & 0x3FA07C00) == 0x08A07C00) {  // CAS{B,H}, CAS (W/X)
        const unsigned size = w >> 30;
        uint8_t* p = access(uint64_t(1) << size);
        if (!p) return;
        const uint64_t e = reg(Rs), d = reg(Rt);
        uint64_t old = 0;
        switch (size) {
        case 0: old = lse_cas(reinterpret_cast<uint8_t*>(p), uint8_t(e), uint8_t(d)); break;
        case 1: old = lse_cas(reinterpret_cast<uint16_t*>(p), uint16_t(e), uint16_t(d)); break;
        case 2: old = lse_cas(reinterpret_cast<uint32_t*>(p), uint32_t(e), uint32_t(d)); break;
        default: old = lse_cas(reinterpret_cast<uint64_t*>(p), e, d); break;
        }
        set(Rs, old);
        return;
    }
    if ((w & 0xBFA07C00) == 0x08207C00) {  // CASP (W pair / X pair)
        if ((Rs & 1) || (Rt & 1)) return fault("CASP with odd register " + hex(w), pc, 0);
        if (!((w >> 30) & 1)) {
            uint8_t* p = access(8);
            if (!p) return;
            const uint64_t e = (reg(Rs) & 0xFFFFFFFF) | (reg(Rs + 1) << 32);
            const uint64_t d = (reg(Rt) & 0xFFFFFFFF) | (reg(Rt + 1) << 32);
            const uint64_t old = lse_cas(reinterpret_cast<uint64_t*>(p), e, d);
            set(Rs, old & 0xFFFFFFFF);
            set(Rs + 1, old >> 32);
            return;
        }
        uint8_t* p = access(16);
        if (!p) return;
#ifdef _WIN32
        long long cmp[2] = {static_cast<long long>(reg(Rs)), static_cast<long long>(reg(Rs + 1))};
        _InterlockedCompareExchange128(reinterpret_cast<volatile long long*>(p), static_cast<long long>(reg(Rt + 1)),
                                       static_cast<long long>(reg(Rt)), cmp);
        set(Rs, uint64_t(cmp[0]));
        set(Rs + 1, uint64_t(cmp[1]));
#else
        unsigned __int128 e = (unsigned __int128)reg(Rs + 1) << 64 | reg(Rs);
        const unsigned __int128 d = (unsigned __int128)reg(Rt + 1) << 64 | reg(Rt);
        __atomic_compare_exchange_n(reinterpret_cast<unsigned __int128*>(p), &e, d, false, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST);
        set(Rs, uint64_t(e));
        set(Rs + 1, uint64_t(e >> 64));
#endif
        return;
    }
    fault("host atomic trap for unknown instruction " + hex(w) + " at " + proc.describe(pc), pc, 0);
}

void Cpu::CallSVC(std::uint32_t swi) {
    if (swi == kHostAtomicSvc) {
        host_atomic();
        return;
    }
    if (swi == Hle::kSvcImm) {
        const uint64_t id = jit_->GetRegister(16);
        if (id == Hle::kReturnId) {
            stop(Stop::Returned);
            return;
        }
        proc.hle.dispatch(*this, id);
        return;
    }
    if (swi == kBridgeSvc) {  // IPAShim bridge (bridge.cpp)
        bridge_call(*this);
        return;
    }
    // xnu-10002.81.5 osfmk/arm64/sleh.c dispatches every ESR_EC_SVC_64
    // to handle_svc(state), without checking the instruction's immediate.
    // The syscall selector is x16. Host bridge immediates were handled above.
    {
        // While in the kernel this thread cannot be inside a restartable range.
        struct InKernel {
            GuestThread& t;
            explicit InKernel(Cpu& cpu) : t(cpu.thread) { t.enter_kernel(cpu); }
            ~InKernel() { t.leave_kernel(); }
        } in_kernel(*this);
        // Darwin kernel entry: x16 > 0 BSD syscall, x16 < 0 Mach trap;
        // 0x80000000 selects the ARM platform calls (xnu arm64/sleh.c).
        // Unknown interfaces stop except in the explicit ENOSYS diagnostic.
        const int64_t num = int64_t(jit_->GetRegister(16));
        // xnu-10002.81.5 osfmk/arm64/sleh.c handle_svc: the platform and
        // ARM time traps return before the ordinary syscall statistics.
        const auto trap = int32_t(num);
        if (uint32_t(trap) != 0x80000000u && trap != -3 && trap != -4) {
            auto& counter = trap < 0 ? proc.task_events.syscalls_mach : proc.task_events.syscalls_unix;
            counter.fetch_add(1, std::memory_order_relaxed);
        }
        const uint64_t at = jit_->GetPC() - 4;
        // Diagnostics: guest call stack at selected kernel entries.
        if (!proc.opts.backtrace_syscalls.empty() &&
            std::find(proc.opts.backtrace_syscalls.begin(), proc.opts.backtrace_syscalls.end(), num) !=
                proc.opts.backtrace_syscalls.end())
            std::fprintf(stderr, "[backtrace] %s %lld x0=%llx x1=%llx\n%s", num < 0 ? "trap" : "sys",
                         (long long)(num < 0 ? -num : num), (unsigned long long)jit_->GetRegister(0),
                         (unsigned long long)jit_->GetRegister(1), backtrace(at).c_str());
        if (proc.opts.trace_kernel) {
            const uint64_t a0 = jit_->GetRegister(0), a1 = jit_->GetRegister(1), a2 = jit_->GetRegister(2);
            uint32_t msg_id = 0;
            if (num == -47) msg_id = uint32_t(jit_->GetRegister(4) >> 32);
            const bool handled = proc.kernel.handle(*this, num);
            std::fprintf(stderr, "[kernel] %s %lld (%llx %llx %llx)%s -> x0=%llx%s from %s\n", num < 0 ? "trap" : "sys",
                         (long long)(num < 0 ? -num : num), (unsigned long long)a0, (unsigned long long)a1,
                         (unsigned long long)a2, msg_id ? (" msgh_id=" + std::to_string(msg_id)).c_str() : "",
                         (unsigned long long)jit_->GetRegister(0), handled ? "" : " UNHANDLED",
                         proc.describe(jit_->GetRegister(30)).c_str());
            if (handled) return;
        } else if (proc.kernel.handle(*this, num)) {
            return;
        }
        const std::string what = (num >= 0 ? "BSD syscall #" + std::to_string(num) : "Mach trap #" + std::to_string(-num)) +
                                 " (x0=" + hex(jit_->GetRegister(0)) + " x1=" + hex(jit_->GetRegister(1)) + ") at " +
                                 proc.describe(at) + ", LR " + proc.describe(jit_->GetRegister(30));
        std::string detail;
        if (num == -47 || num == -31) {  // mach_msg2 / mach_msg: name the MIG routine
            const uint64_t msg = jit_->GetRegister(0);
            auto id = proc.mem.load<int32_t>(msg + 20);
            auto remote = proc.mem.load<uint32_t>(msg + 8);
            if (id && remote) detail = " msgh_id=" + std::to_string(*id) + " remote_port=" + hex(*remote);
        }
        proc.note_syscall(num, what + detail);
        if (!proc.opts.syscall_enosys) return fault("unimplemented " + what + detail, at, 0);
        if (num >= 0) {
            jit_->SetRegister(0, 78);                             // ENOSYS
            jit_->SetPstate(jit_->GetPstate() | (1u << 29));      // carry = error
        } else {
            jit_->SetRegister(0, 5);  // KERN_FAILURE
        }
        return;
    }
}

void Cpu::ExceptionRaised(VAddr pc, Exception exception) {
    switch (exception) {
    case Exception::NoExecuteFault:
        if (auto name = proc.loader ? proc.loader->traps().name_at(pc) : std::nullopt)
            fault("call to missing symbol " + *name + " from " + proc.describe(jit_->GetRegister(30) - 4), pc, pc);
        else
            fault("execute fault at " + proc.describe(pc) + " (LR " + proc.describe(jit_->GetRegister(30)) + ")", pc, pc);
        return;
    case Exception::Breakpoint: {
        uint32_t insn = 0;
        proc.mem.fetch_instructions(pc, &insn, 1);
        fault("brk #" + hex((insn >> 5) & 0xFFFF) + " (trap) at " + proc.describe(pc), pc, 0);
        return;
    }
    case Exception::UnallocatedEncoding:
    case Exception::ReservedValue:
    case Exception::UnpredictableInstruction: {
        uint32_t insn = 0;
        proc.mem.fetch_instructions(pc, &insn, 1);
        fault("undefined/unsupported instruction " + hex(insn) + " at " + proc.describe(pc), pc, 0);
        return;
    }
    default:
        // Hints (WFE, YIELD, SEV...) are not hooked; nothing to do.
        return;
    }
}

uint64_t Cpu::counter_ticks() {
#ifdef _WIN32
    static const uint64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return uint64_t(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    const uint64_t t = uint64_t(c.QuadPart);
    return (t / freq) * kTimebaseHz + (t % freq) * kTimebaseHz / freq;
#else
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    return uint64_t(ns / 125) * 3 + uint64_t(ns % 125) * 3 / 125;
#endif
}

// --- GuestThread -------------------------------------------------------------

GuestThread::GuestThread(Process& p, int id, uint64_t low, uint64_t size, uint64_t block_addr)
    : proc(p),
      processor_id(id),
      stack_low(low),
      stack_size(size),
      block(block_addr),
      tsd(block_addr + kPthreadOffset + kTsdOffset),
      tpidrro_el0(block_addr + kPthreadOffset + kTsdOffset) {}

GuestThread::~GuestThread() {
#ifdef _WIN32
    detach_host();
#endif
    if (host.joinable()) host.detach();
}

uint64_t GuestThread::errno_address() const { return block; }

RunResult GuestThread::call(uint64_t fn, std::initializer_list<uint64_t> args) {
    const int d = depth_ + 1;
    if (d >= 32) {
        fault = Fault{"host->guest call nesting too deep", fn, 0, 0};
        return {Stop::Fault, 0};
    }
    {
        std::lock_guard lock(cpus_mutex_);
        if (size_t(d) >= cpus_.size()) cpus_.push_back(std::make_unique<Cpu>(proc, *this, d));
        depth_ = d;
    }
    // Nested calls run below the interrupted frame (skip the 128-byte red zone).
    const uint64_t sp = d == 0 ? stack_low + stack_size : cpus_[size_t(d - 1)]->sp() - 256;
    RunResult r = cpus_[size_t(d)]->run(fn, sp, args);
    {
        std::lock_guard lock(cpus_mutex_);
        --depth_;
        suspension_changed_.notify_all();
    }
    return r;
}

RunResult GuestThread::start(uint64_t entry, uint64_t stack, std::initializer_list<uint64_t> args) {
    if (depth_ != -1) throw std::runtime_error("exec on an active guest thread");
    {
        std::unique_lock lock(cpus_mutex_);
        // A task_threads observer can already hold this worker while it has
        // no running Cpu. Keep the saved context available until release.
        suspension_changed_.wait(lock, [&] { return !user_stop_count_ || proc.exiting; });
        if (proc.exiting) return {Stop::Exit, 0};
        if (cpus_.empty()) cpus_.push_back(std::make_unique<Cpu>(proc, *this, 0));
        depth_ = 0;
    }
#if defined(_WIN32)
    // A workqueue thread can re-enter start() for multiple batches before exit.
    std::optional<ProcessClock::Execution> executing;
    if (!workqueue_thread) executing.emplace(proc.cpu_clock);
    attach_host();
#endif
    profiler::ThreadScope profiled(*this);
#ifdef _WIN32
    if (exec_main_thread) prefer_performance_cores();
#endif
    RunResult result = cpus_[0]->run(entry, stack, args, true);
    {
        std::lock_guard lock(cpus_mutex_);
        saved_state_ = cpus_[0]->register_state();
        depth_ = -1;
        reset_pcs_pending = false;
        suspension_changed_.notify_all();
    }
    // Main-thread exit can wait for workers without going through
    // Process::forget_thread. Workqueue start() returns between batches and
    // must keep the same registration until the actual worker is retired.
    if (!workqueue_thread) {
        finished = true;
        proc.kernel.release_thread_exception_ports(*this);
    }
    return result;
}

void GuestThread::request_exit() {
    std::lock_guard lock(cpus_mutex_);
    for (auto& c : cpus_) c->request_exit();
    suspension_changed_.notify_all();
}

bool GuestThread::request_reset_pcs() {
    std::lock_guard lock(cpus_mutex_);
    if (depth_ < 0) return false; // not executing guest code yet
    cpus_[size_t(depth_)]->request_reset_pcs();
    if (parked_) suspension_changed_.notify_all();
    return true;
}

// xnu-10002.81.5 kern/thread_act.c::thread_suspend/thread_resume,
// thread_hold/thread_release. A remote caller waits for the AST boundary.
// A thread inside a syscall cannot return to guest execution while held.
int GuestThread::suspend(bool self) {
    std::unique_lock lock(cpus_mutex_);
    if (finished || proc.exiting) return 37; // KERN_TERMINATED
    if (++user_stop_count_ == 1 && depth_ >= 0 && !in_kernel)
        cpus_[size_t(depth_)]->request_suspend();
    if (!self)
        suspension_changed_.wait(lock, [&] { return depth_ < 0 || in_kernel || parked_ || proc.exiting; });
    return 0;
}

int GuestThread::resume() {
    std::lock_guard lock(cpus_mutex_);
    if (finished || proc.exiting) return 37;
    if (!user_stop_count_) return 5; // KERN_FAILURE
    if (!--user_stop_count_) suspension_changed_.notify_all();
    return 0;
}

void GuestThread::enter_kernel(Cpu& cpu) {
    std::lock_guard lock(cpus_mutex_);
    // Like the EL0 exception frame: capture arguments before kernel code
    // changes return registers, including when a wait releases the IPC lock.
    saved_state_ = cpu.register_state();
    in_kernel = true;
    if (user_stop_count_) suspension_changed_.notify_all();
}

void GuestThread::leave_kernel() {
    std::unique_lock lock(cpus_mutex_);
    if (user_stop_count_)
        suspension_changed_.wait(lock, [&] { return !user_stop_count_ || proc.exiting; });
    in_kernel = false;
}

void GuestThread::suspension_point(Cpu& cpu) {
    std::unique_lock lock(cpus_mutex_);
    if (!user_stop_count_) return;
    parked_ = true;
    suspension_changed_.notify_all();
    while (user_stop_count_ && !proc.exiting) {
        // A stopped thread may still need to acknowledge AST_RESET_PCS.
        if (reset_pcs_pending) {
            cpu.apply_restartable_recovery();
            reset_pcs_pending = false;
        }
        suspension_changed_.wait(lock, [&] { return !user_stop_count_ || proc.exiting || reset_pcs_pending; });
    }
    parked_ = false;
}

std::optional<ArmThreadState64> GuestThread::stopped_state() {
    std::lock_guard lock(cpus_mutex_);
    if (parked_ && depth_ >= 0) return cpus_[size_t(depth_)]->register_state();
    if (in_kernel || depth_ < 0) return saved_state_;
    return {};
}

VectorState GuestThread::stopped_vectors() {
    std::lock_guard lock(cpus_mutex_);
    return depth_ >= 0 ? cpus_[size_t(depth_)]->vector_state() : VectorState{};
}

void GuestThread::prepare_pthread(const ArmThreadState64& initial, bool suspended) {
    std::lock_guard lock(cpus_mutex_);
    saved_state_ = initial;
    user_stop_count_ = suspended ? 1 : 0;
}

std::string GuestThread::stopped_backtrace() const {
    return cpus_[0]->backtrace(cpus_[0]->pc());
}

}  // namespace ipa
