"""Edits that make dynarmic's x64 A64 backend emit thread independent code.

Called by scripts/patch_dynarmic.py after its instruction-set patches. Each
edit is applied once; a missing anchor stops with the file name.
"""
import re
import shutil
import sys

DONE = "ipa-runner shared code"


def edit(path, pairs):
    text = path.read_text(encoding="utf-8")
    if DONE in text:
        return False
    for old, new in pairs:
        count = text.count(old)
        if count != 1:
            sys.exit(f"{path.name}: expected one match, found {count}: {old.strip()[:90]!r}")
        text = text.replace(old, new)
    path.write_text(f"// {DONE}\n" + text, encoding="utf-8")
    return True


def between(path, start, end, new):
    """(old, new) pair for the text from `start` up to, not including, `end`."""
    text = path.read_text(encoding="utf-8")
    if DONE in text:
        return "", ""
    a = text.index(start)
    return text[a:text.index(end, a)], new


def apply(src, ext):
    x64 = src / "backend/x64"
    changed = 0
    for source, target in ((ext / "a64_interface.cpp", x64 / "a64_interface.cpp"),
                           (ext / "ipa_shared_code.h", src / "interface/A64/ipa_shared_code.h")):
        if not target.exists() or target.read_bytes() != source.read_bytes():
            shutil.copyfile(source, target)
            changed += 1

    changed += edit(src / "interface/A64/config.h", [
        ("struct UserConfig {\n    UserCallbacks* callbacks;\n",
         "class SharedCode;\n\nstruct UserConfig {\n    UserCallbacks* callbacks;\n\n"
         "    /// Translations used together by several Jits (ipa_shared_code.h). Null: private to this Jit.\n"
         "    std::shared_ptr<SharedCode> shared_code;\n"),
        ("#include <optional>\n", "#include <memory>\n#include <optional>\n"),
    ])
    changed += edit(src / "interface/A64/a64.h", [
        ("    std::vector<std::string> Disassemble() const;\n",
         "    std::vector<std::string> Disassemble() const;\n\n"
         "    // Entry points of emitted code, for CreateSharedCode.\n"
         "    static const void* GetCurrentBlockEntry(void* impl);\n"
         "    static const void* LinkEntry(void* impl, std::uint32_t site);\n"),
    ])
    # A process can have thousands of threads. Store-exclusive only looks at the
    # entries that were ever in use.
    changed += edit(src / "interface/exclusive_monitor.h", [
        ("    /// Unmark everything.\n",
         "    /// The processor is going to be used. Entries after the last one are not searched.\n"
         "    void Activate(size_t processor_id);\n\n    /// Unmark everything.\n"),
        ("    friend VAddr* GetExclusiveMonitorAddressPointer(",
         "    friend const std::uint64_t* GetExclusiveMonitorActivePointer(ExclusiveMonitor*);\n"
         "    friend VAddr* GetExclusiveMonitorAddressPointer("),
        ("    SpinLock lock;\n", "    SpinLock lock;\n    std::uint64_t active = 4;\n"),
    ])
    changed += edit(x64 / "exclusive_monitor_friend.h", [
        ("inline VAddr* GetExclusiveMonitorAddressPointer(",
         "inline const std::uint64_t* GetExclusiveMonitorActivePointer(ExclusiveMonitor* monitor) {\n    return &monitor->active;\n}\n\n"
         "inline VAddr* GetExclusiveMonitorAddressPointer("),
    ])
    changed += edit(x64 / "exclusive_monitor.cpp", [
        ("    for (VAddr& other_address : exclusive_addresses) {\n        if (other_address == masked_address) {\n"
         "            other_address = INVALID_EXCLUSIVE_ADDRESS;\n        }\n    }\n",
         "    for (size_t i = 0; i < active; ++i) {\n        if (exclusive_addresses[i] == masked_address) {\n"
         "            exclusive_addresses[i] = INVALID_EXCLUSIVE_ADDRESS;\n        }\n    }\n"),
        (": exclusive_addresses(processor_count, INVALID_EXCLUSIVE_ADDRESS), exclusive_values(processor_count) {}\n",
         ": exclusive_addresses((processor_count + 3) & ~size_t{3}, INVALID_EXCLUSIVE_ADDRESS), exclusive_values(processor_count) {}\n\n"
         "void ExclusiveMonitor::Activate(size_t processor_id) {\n    Lock();\n"
         "    active = std::max<std::uint64_t>(active, (processor_id + 4) & ~size_t{3});\n    Unlock();\n}\n"),
    ])
    changed += edit(x64 / "a64_jitstate.h", [
        ("    u64 GetUniqueHash() const noexcept {\n",
         "    // The thread executing this state, for code that belongs to no particular Jit.\n"
         "    void* jit = nullptr;\n    void* callbacks = nullptr;\n    u64* tpidr = nullptr;\n    const u64* tpidrro = nullptr;\n"
         "    u64 fastmem_base = 0;\n    void* dispatch_table = nullptr;\n    int* monitor_lock = nullptr;\n"
         "    u64* monitor_addresses = nullptr;\n    u64* monitor_address = nullptr;\n    void* monitor_value = nullptr;\n    const u64* monitor_active = nullptr;\n"
         "    const void* user_config = nullptr;\n\n"
         "    u64 GetUniqueHash() const noexcept {\n"),
    ])
    changed += edit(x64 / "callback.h", [
        ("    ArgCallback(Function fn, u64 arg)\n            : fn(reinterpret_cast<void (*)()>(fn)), arg(arg) {}\n",
         "    ArgCallback(Function fn, u64 arg, int state_offset = -1)\n"
         "            : fn(reinterpret_cast<void (*)()>(fn)), arg(arg), state_offset(state_offset) {}\n"),
        ("    u64 arg;\n", "    u64 arg;\n    int state_offset;  // >= 0: the argument is this field of the JitState in r15\n"
                           "    void LoadArgument(BlockOfCode& code, Xbyak::Reg64 reg) const;\n"),
    ])
    callback = x64 / "callback.cpp"
    text = callback.read_text(encoding="utf-8")
    if DONE not in text:
        text = text.replace("code.mov(code.ABI_PARAM1, arg);", "LoadArgument(code, code.ABI_PARAM1);")
        text = text.replace("code.mov(code.ABI_PARAM2, arg);", "LoadArgument(code, code.ABI_PARAM2);")
        text = text.replace("void ArgCallback::EmitCall(",
            "void ArgCallback::LoadArgument(BlockOfCode& code, Xbyak::Reg64 reg) const {\n"
            "    if (state_offset >= 0) code.mov(reg, code.qword[code.r15 + state_offset]);\n    else code.mov(reg, arg);\n}\n\n"
            "void ArgCallback::EmitCall(", 1)
        callback.write_text(f"// {DONE}\n" + text, encoding="utf-8")
        changed += 1
    changed += edit(x64 / "devirtualize.h", [
        ("    return ArgCallback{mcl::bit_cast<u64>(mfp), reinterpret_cast<u64>(this_)};\n",
         "    (void)this_;  // each thread passes the callbacks of its own JitState\n"
         "    return ArgCallback{mcl::bit_cast<u64>(mfp), 0, int(offsetof(A64JitState, callbacks))};\n"),
        ('#include "dynarmic/backend/x64/callback.h"\n',
         '#include "dynarmic/backend/x64/a64_jitstate.h"\n#include "dynarmic/backend/x64/callback.h"\n'),
    ])
    changed += edit(x64 / "constant_pool.h", [
        ("    Xbyak::Address GetConstant(", "    size_t Count() const { return insertion_point; }\n"
         "    void Copy(void* out, size_t first, size_t count) const;\n    void Append(const void* constants, size_t count);\n\n"
         "    Xbyak::Address GetConstant("),
    ])
    changed += edit(x64 / "constant_pool.cpp", [
        ("Xbyak::Address ConstantPool::GetConstant(",
         "void ConstantPool::Copy(void* out, size_t first, size_t count) const {\n"
         "    std::memcpy(out, pool.data() + first, count * sizeof(ConstantT));\n}\n\n"
         "void ConstantPool::Append(const void* constants, size_t count) {\n"
         "    static_assert(sizeof(ConstantT) == 16);\n    ASSERT(insertion_point + count <= pool.size());\n"
         "    std::memcpy(pool.data() + insertion_point, constants, count * sizeof(ConstantT));\n"
         "    for (size_t i = 0; i < count; ++i, ++insertion_point)\n"
         "        constant_info.insert({pool[insertion_point], &pool[insertion_point]});\n}\n\n"
         "Xbyak::Address ConstantPool::GetConstant("),
        ("#include <mcl/assert.hpp>\n", "#include <cstring>\n\n#include <mcl/assert.hpp>\n"),
    ])
    header = x64 / "block_of_code.h"
    changed += edit(header, [
        between(header, "        const u64 address = reinterpret_cast<u64>(fn);\n", "    }\n\n    /// Code emitter: Calls the lambda.",
                "        // Through a table beside the code, so that stored code can be loaded again.\n"
                "        call(qword[rip + static_cast<const void*>(call_table + HostCallIndex(reinterpret_cast<u64>(fn)))]);\n"),
        ("    void int3() { db(0xCC); }\n",
         "    void int3() { db(0xCC); }\n\n"
         "    /// Host functions called by the code, in table order.\n"
         "    const std::vector<u64>& HostCalls() const { return host_calls; }\n"
         "    void AddHostCall(u64 address);\n    ConstantPool& Constants() { return constant_pool; }\n"
         "    const ConstantPool& Constants() const { return constant_pool; }\n"
         "    HostFeature HostFeatures() const { return host_features; }\n"),
        ("    ConstantPool constant_pool;\n",
         "    ConstantPool constant_pool;\n\n    size_t HostCallIndex(u64 address);\n"
         "    std::vector<u64> host_calls;\n    std::unordered_map<u64, size_t> host_call_index;\n    u64* call_table = nullptr;\n"),
        ("#include <type_traits>\n", "#include <type_traits>\n#include <unordered_map>\n#include <vector>\n"),
    ])
    source = x64 / "block_of_code.cpp"
    changed += edit(source, [
        ("    EnsureMemoryCommitted(PRELUDE_COMMIT_SIZE);\n    GenRunCode(rcp);\n",
         "    EnsureMemoryCommitted(PRELUDE_COMMIT_SIZE);\n    align(16);\n"
         "    call_table = static_cast<u64*>(AllocateFromCodeSpace(HOST_CALL_LIMIT * sizeof(u64)));\n    GenRunCode(rcp);\n"),
        ("constexpr size_t PRELUDE_COMMIT_SIZE = 16 * 1024 * 1024;\n",
         "constexpr size_t PRELUDE_COMMIT_SIZE = 16 * 1024 * 1024;\nconstexpr size_t HOST_CALL_LIMIT = 4096;\n"),
        ("void BlockOfCode::PreludeComplete() {\n",
         "void BlockOfCode::AddHostCall(u64 address) {\n    ASSERT(host_calls.size() < HOST_CALL_LIMIT);\n"
         "    call_table[host_calls.size()] = address;\n    host_call_index.emplace(address, host_calls.size());\n"
         "    host_calls.push_back(address);\n}\n\n"
         "size_t BlockOfCode::HostCallIndex(u64 address) {\n"
         "    if (const auto it = host_call_index.find(address); it != host_call_index.end()) return it->second;\n"
         "    AddHostCall(address);\n    return host_calls.size() - 1;\n}\n\n"
         "void BlockOfCode::PreludeComplete() {\n"),
        between(source, "    if (committed_size < size_ + codesize) {\n", "#endif\n}\n\nHaltReason BlockOfCode::RunCode",
                "    if (committed_size < size_ + codesize) {\n"
                "        // Only the new part: the committed range keeps growing for the life of the process.\n"
                "        constexpr size_t step = 4 * 1024 * 1024;\n"
                "        const size_t wanted = std::min<size_t>(maxSize_, (size_ + codesize + step - 1) & ~(step - 1));\n"
                "        if (!VirtualAlloc(top_ + committed_size, wanted - committed_size, MEM_COMMIT, PAGE_EXECUTE_READWRITE))\n"
                "            throw Xbyak::Error(Xbyak::ERR_CANT_ALLOC);\n"
                "        committed_size = wanted;\n    }\n"),
    ])
    spin = src / "common/spin_lock_x64.cpp"
    changed += edit(spin, [
        ("    code.xor_(tmp, tmp);\n    code.xchg(code.dword[ptr], tmp);\n    code.mfence();\n",
         "    (void)tmp;\n    code.mov(code.dword[ptr], 0);  // a store is a release on x64\n"),
    ])
    memory_h = x64 / "emit_x64_memory.h"
    text = memory_h.read_text(encoding="utf-8")
    if DONE not in text:
        text = text.replace("code.mov(pointer, mcl::bit_cast<u64>(GetExclusiveMonitorLockPointer(conf.global_monitor)));",
                            "code.mov(pointer, qword[r15 + offsetof(A64JitState, monitor_lock)]);")
        mirrored = """        if (unused_top_bits < 32) {
            code.mov(*tmp, vaddr);
            code.shl(*tmp, int(unused_top_bits));"""
        if text.count(mirrored) != 1:
            sys.exit("emit_x64_memory.h: mirrored fastmem address")
        text = text.replace(mirrored, """        if (code.HasHostFeature(HostFeature::BMI2)) {
            code.bzhi(*tmp, vaddr, r14);  // r14: number of address bits, set on entry
        } else if (unused_top_bits < 32) {
            code.mov(*tmp, vaddr);
            code.shl(*tmp, int(unused_top_bits));""")
        a = text.index("template<typename UserConfig>\nvoid EmitExclusiveTestAndClear(")
        b = text.index("inline bool IsOrdered(", a)
        text = text[:a] + """template<typename UserConfig, typename EmitContext>
void EmitExclusiveTestAndClear(BlockOfCode& code, EmitContext& ctx, const UserConfig& conf, Xbyak::Reg64 vaddr, Xbyak::Reg64 pointer, Xbyak::Reg64 tmp) {
    if (conf.HasOptimization(OptimizationFlag::Unsafe_IgnoreGlobalMonitor)) {
        return;
    }

    // Drop every reservation of this address, our own included (the caller has
    // already checked it). Another reservation is rare: look for one first.
    // monitor_active points to the number of entries in use, a multiple of four.
    Xbyak::Label vectors, loop, skip, done;
    code.mov(pointer, qword[r15 + offsetof(A64JitState, monitor_addresses)]);
    if (code.HasHostFeature(HostFeature::AVX2)) {
        const Xbyak::Xmm wanted = ctx.reg_alloc.ScratchXmm(), found = ctx.reg_alloc.ScratchXmm(), equal = ctx.reg_alloc.ScratchXmm();
        const Xbyak::Ymm wanted4{wanted.getIdx()}, found4{found.getIdx()}, equal4{equal.getIdx()};
        // Our own entry would always match.
        code.mov(tmp, qword[r15 + offsetof(A64JitState, monitor_address)]);
        code.mov(qword[tmp], -1);
        code.vmovq(wanted, vaddr);
        code.vpbroadcastq(wanted4, wanted);
        code.vpxor(found, found, found);
        code.mov(tmp, qword[r15 + offsetof(A64JitState, monitor_active)]);
        code.mov(tmp, qword[tmp]);
        code.L(vectors);
        code.vpcmpeqq(equal4, wanted4, yword[pointer + tmp * 8 - 32]);
        code.vpor(found4, found4, equal4);
        code.sub(tmp, 4);
        code.jnz(vectors);
        code.vptest(found4, found4);
        code.vzeroupper();
        code.jz(done, code.T_NEAR);
    }
    code.mov(tmp, qword[r15 + offsetof(A64JitState, monitor_active)]);
    code.mov(tmp, qword[tmp]);
    code.L(loop);
    code.cmp(qword[pointer + tmp * 8 - 8], vaddr);
    code.jne(skip);
    code.mov(qword[pointer + tmp * 8 - 8], -1);
    code.L(skip);
    code.sub(tmp, 1);
    code.jnz(loop);
    code.L(done);
}

""" + text[b:]
        text = text.replace('#include "dynarmic/backend/x64/a64_emit_x64.h"\n', '#include "dynarmic/backend/x64/a64_emit_x64.h"\n#include "dynarmic/backend/x64/a64_jitstate.h"\n', 1)
        memory_h.write_text(f"// {DONE}\n" + text, encoding="utf-8")
        changed += 1
    inc = x64 / "emit_x64_memory.cpp.inc"
    text = inc.read_text(encoding="utf-8")
    if DONE not in text:
        for old, new, n in (
            ("code.mov(code.ABI_PARAM1, reinterpret_cast<u64>(&conf));", "code.mov(code.ABI_PARAM1, qword[r15 + offsetof(AxxJitState, user_config)]);", None),
            ("code.mov(tmp, mcl::bit_cast<u64>(GetExclusiveMonitorAddressPointer(conf.global_monitor, conf.processor_id)));",
             "code.mov(tmp, qword[r15 + offsetof(AxxJitState, monitor_address)]);", 2),
            ("code.mov(tmp, mcl::bit_cast<u64>(GetExclusiveMonitorValuePointer(conf.global_monitor, conf.processor_id)));",
             "code.mov(tmp, qword[r15 + offsetof(AxxJitState, monitor_value)]);", 2),
            ("EmitExclusiveTestAndClear(code, conf, vaddr, tmp, rax);", "EmitExclusiveTestAndClear(code, ctx, conf, vaddr, tmp, rax);", 1),
        ):
            found = text.count(old)
            if not found or (n and found != n):
                sys.exit(f"emit_x64_memory.cpp.inc: {found} matches of {old[:60]}")
            text = text.replace(old, new)
        a = text.index("FakeCall AxxEmitX64::FastmemCallback(u64 rip_) {")
        b = text.index("template<std::size_t bitsize, auto callback>", a)
        text = text[:a] + """FakeCall AxxEmitX64::FastmemCallback(u64 rip_) {
    std::lock_guard lock{*mutex};
    const u64 base = mcl::bit_cast<u64>(code.getCode());
    const u32 rip = u32(rip_ - base);
    // Blocks are recorded in the order of their code.
    auto block = std::upper_bound(blocks.begin(), blocks.end(), rip, [](u32 value, const BlockRecord& b) { return value < b.code; });
    if (block != blocks.begin()) {
        --block;
        for (u32 i = 0; i < block->accesses; ++i) {
            const AccessRecord access = accesses[block->first_access + i];
            if (access.rip != rip) continue;
            if (access.recompile) {
                do_not_fastmem.insert(std::make_tuple(IR::LocationDescriptor{block->location}, unsigned(access.name)));
                invalidate(IR::LocationDescriptor{block->location});
            }
            return FakeCall{.call_rip = base + access.callback, .ret_rip = base + access.resume};
        }
    }
    fmt::print("dynarmic: Segfault within JITted code at rip = {:016x}, not a fastmem access\\n", rip_);
    Common::DumpDisassembledX64((void*)(rip_ & ~u64(0xFFF)), 0x1000);
    ASSERT_FALSE("not a fastmem access");
}

""" + text[b:]
        inc.write_text(f"// {DONE}\n" + text, encoding="utf-8")
        changed += 1

    header = x64 / "a64_emit_x64.h"
    changed += edit(header, [
        ("    A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface);\n", """    struct BlockRecord {
        u64 location, guest_hash;
        u32 code, code_bytes, guest_bytes;
        u32 first_access, accesses;
        u32 retired;
    };
    struct AccessRecord {  // a host instruction that may fault, as offsets from the start of the buffer
        u32 rip, resume, callback;
        u32 name : 31, recompile : 1;
    };
    struct LinkSite {  // a 32-bit displacement that leads to `stub` until `target` is compiled
        u32 displacement, stub;
        u64 target;
    };
    struct FastDispatchEntry {
        u64 location_descriptor;  // plus one; 0 is empty
        const void* code_ptr;
    };
    static_assert(sizeof(FastDispatchEntry) == 0x10);
    static constexpr size_t fast_dispatch_table_size = 0x100000;
    static size_t DispatchIndex(u64 location) { return size_t(_mm_crc32_u64(0, location)) & (fast_dispatch_table_size - 1); }

    using LinkFunction = CodePtr (*)(void* jit, u32 site);
    A64EmitX64(BlockOfCode& code, A64::UserConfig conf, LinkFunction link, std::mutex* mutex);

    // Guarded by the owner's mutex, which Emit's caller holds.
    std::vector<BlockRecord> blocks;
    std::vector<AccessRecord> accesses;
    std::vector<LinkSite> link_sites;
    std::function<CodePtr(IR::LocationDescriptor)> find_block;
    std::function<void(IR::LocationDescriptor)> invalidate;
    void RedirectRetiredBlock(const BlockRecord& block);
"""),
        ("    void InvalidateCacheRanges(const boost::icl::interval_set<u64>& ranges);\n", ""),
        ("    A64::Jit* jit_interface;\n    BlockRangeInformation<u64> block_ranges;\n", "    LinkFunction link;\n    std::mutex* mutex;\n"),
        between(header, "    struct FastDispatchEntry {\n        u64 location_descriptor = ", "    void (*memory_read_128)();",
                "    struct PendingLink {\n        u32 displacement;\n        u64 target;\n    };\n    std::vector<PendingLink> pending_links;\n"
                "    void EmitLink(std::initializer_list<u8> opcode, IR::LocationDescriptor target);\n    void EmitLinkStubs();\n\n"),
        ("    FastDispatchEntry& (*fast_dispatch_table_lookup)(u64) = nullptr;\n", "    const void* terminal_handler_link = nullptr;\n"),
        ("    tsl::robin_map<u64, FastmemPatchInfo> fastmem_patch_info;\n", """    struct AccessRecorder {
        A64EmitX64& emitter;
        void emplace(u64 location, FastmemPatchInfo info);
    } fastmem_patch_info{*this};
"""),
        ("    void Unpatch(const IR::LocationDescriptor& target_desc) override;\n", ""),
        ("#include <map>\n", "#include <functional>\n#include <initializer_list>\n#include <intrin.h>\n#include <map>\n#include <mutex>\n"),
    ])
    source = x64 / "a64_emit_x64.cpp"
    changed += edit(source, [
        ("A64EmitX64::A64EmitX64(BlockOfCode& code, A64::UserConfig conf, A64::Jit* jit_interface)\n        : EmitX64(code), conf(conf), jit_interface{jit_interface} {\n",
         "A64EmitX64::A64EmitX64(BlockOfCode& code, A64::UserConfig conf, LinkFunction link, std::mutex* mutex)\n"
         "        : EmitX64(code), conf(conf), link(link), mutex(mutex) {\n"
         "    ASSERT_MSG(code.HasHostFeature(HostFeature::SSE42), \"SSE4.2 is required\");\n"
         "    blocks.reserve(1 << 19);\n    accesses.reserve(1 << 21);\n    link_sites.reserve(1 << 20);\n"),
        ("    code.PreludeComplete();\n    ClearFastDispatchTable();\n", "    code.PreludeComplete();\n"),
        ("    const u8* const entrypoint = code.getCurr();\n\n    ASSERT(block.GetCondition()",
         "    const u8* const entrypoint = code.getCurr();\n"
         "    // One five-byte no-op: the jump that RedirectRetiredBlock puts here.\n"
         "    for (u8 byte : {0x0F, 0x1F, 0x44, 0x00, 0x00}) code.db(byte);\n"
         "    const u32 first_access = u32(accesses.size());\n    pending_links.clear();\n\n    ASSERT(block.GetCondition()"),
        ("        if (conf.page_table) {\n            gprs.erase(std::find(gprs.begin(), gprs.end(), HostLoc::R14));",
         "        if (conf.page_table || (conf.fastmem_pointer && conf.silently_mirror_fastmem)) {\n            gprs.erase(std::find(gprs.begin(), gprs.end(), HostLoc::R14));"),
        ("    for (auto& deferred_emit : ctx.deferred_emits) {\n        deferred_emit();\n    }\n    code.int3();\n",
         "    for (auto& deferred_emit : ctx.deferred_emits) {\n        deferred_emit();\n    }\n    EmitLinkStubs();\n    code.int3();\n"),
        between(source, "    const A64::LocationDescriptor descriptor{block.Location()};\n    const A64::LocationDescriptor end_location", "void A64EmitX64::GenTerminalHandlers() {",
"""    const u32 offset = u32(entrypoint - code.getCode());
    blocks.push_back({block.Location().Value(), 0, offset, u32(size), 0, first_access, u32(accesses.size()) - first_access, 0});
    if (const auto hook = ipa_block_hook.load(std::memory_order_relaxed)) hook(entrypoint, code.getCurr(), block.Location().Value());
    return BlockDescriptor{entrypoint, size};
}

void A64EmitX64::AccessRecorder::emplace(u64 location, FastmemPatchInfo info) {
    const u64 base = mcl::bit_cast<u64>(emitter.code.getCode());
    emitter.accesses.push_back({u32(location - base), u32(info.resume_rip - base), u32(info.callback - base),
                                std::get<1>(info.marker), info.recompile});
}

/// `opcode` and an aligned 32-bit displacement, so that it can be changed with a
/// single store while other threads execute it.
void A64EmitX64::EmitLink(std::initializer_list<u8> opcode, IR::LocationDescriptor target) {
    const size_t misaligned = (mcl::bit_cast<u64>(code.getCurr()) + opcode.size()) & 3;
    if (misaligned) code.nop(4 - misaligned);
    for (u8 byte : opcode) code.db(byte);
    pending_links.push_back({u32(code.getCurr() - code.getCode()), target.Value()});
    code.dd(0);
}

void A64EmitX64::EmitLinkStubs() {
    for (const auto& pending : pending_links) {
        const u32 stub = u32(code.getCurr() - code.getCode());
        code.mov(eax, u32(link_sites.size()));
        code.jmp(terminal_handler_link, code.T_NEAR);
        link_sites.push_back({pending.displacement, stub, pending.target});
        const CodePtr known = find_block ? find_block(IR::LocationDescriptor{pending.target}) : nullptr;
        const u8* const target = known ? static_cast<const u8*>(known) : code.getCode() + stub;
        const s32 displacement = static_cast<s32>(target - (code.getCode() + pending.displacement + 4));
        std::memcpy(const_cast<u8*>(code.getCode()) + pending.displacement, &displacement, 4);
    }
}

void A64EmitX64::RedirectRetiredBlock(const BlockRecord& block) {
    code.EnsureMemoryCommitted(64);
    const u8* const stub = code.getCurr();
    code.mov(rax, A64::LocationDescriptor{IR::LocationDescriptor{block.location}}.PC());
    code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);
    code.jmp(code.GetReturnFromRunCodeAddress());
    // Entry points are 16-byte aligned: replace the no-op with one store.
    auto* const entry = reinterpret_cast<std::atomic<u64>*>(const_cast<u8*>(code.getCode()) + block.code);
    const u32 displacement = static_cast<u32>(stub - (reinterpret_cast<const u8*>(entry) + 5));
    const u64 rest = entry->load() & 0xFFFFFF0000000000ULL;
    entry->store(rest | (u64(displacement) << 8) | 0xE9);
}

void A64EmitX64::ClearCache() {
    ASSERT_FALSE("shared code is invalidated by address range");
}

"""),
        between(source, "        code.mov(r12, reinterpret_cast<u64>(fast_dispatch_table.data()));\n        code.mov(rbp, rbx);", "void A64EmitX64::EmitPushRSB(",
"""        code.mov(r12, qword[r15 + offsetof(A64JitState, dispatch_table)]);
        code.xor_(ebp, ebp);
        code.crc32(rbp, rbx);
        code.and_(ebp, u32(fast_dispatch_table_size - 1));
        code.shl(ebp, 4);
        code.add(rbp, r12);
        code.add(rbx, 1);
        // Entries are replaced as a whole by other threads: the location read
        // again after the pointer proves that both belong together.
        code.cmp(rbx, qword[rbp + offsetof(FastDispatchEntry, location_descriptor)]);
        code.jne(fast_dispatch_cache_miss);
        code.mov(rax, qword[rbp + offsetof(FastDispatchEntry, code_ptr)]);
        code.cmp(rbx, qword[rbp + offsetof(FastDispatchEntry, location_descriptor)]);
        code.jne(fast_dispatch_cache_miss);
        code.jmp(rax);
        code.L(fast_dispatch_cache_miss);
        code.LookupBlock();
        code.jmp(rax);
    }

    // eax: index into link_sites. The link function stores the PC, and returns
    // the dispatcher's exit when a halt was requested.
    code.align();
    terminal_handler_link = code.getCurr<const void*>();
    code.mov(code.ABI_PARAM2.cvt32(), eax);
    code.mov(code.ABI_PARAM1, qword[r15 + offsetof(A64JitState, jit)]);
    code.CallFunction(link);
    code.jmp(rax);
}

"""),
        ("    EmitX64::EmitPushRSB(ctx, inst);\n", """    auto args = ctx.reg_alloc.GetArgumentInfo(inst);
    const IR::LocationDescriptor target{args[0].GetImmediateU64()};
    ctx.reg_alloc.ScratchGpr(HostLoc::RCX);
    const Xbyak::Reg64 descriptor = ctx.reg_alloc.ScratchGpr();
    const Xbyak::Reg64 index = ctx.reg_alloc.ScratchGpr();
    code.mov(index.cvt32(), dword[r15 + offsetof(A64JitState, rsb_ptr)]);
    code.mov(descriptor, target.Value());
    EmitLink({0x48, 0x8D, 0x0D}, target);  // lea rcx, [rip + displacement]
    code.mov(qword[r15 + index * 8 + offsetof(A64JitState, rsb_location_descriptors)], descriptor);
    code.mov(qword[r15 + index * 8 + offsetof(A64JitState, rsb_codeptrs)], rcx);
    code.add(index.cvt32(), 1);
    code.and_(index.cvt32(), u32(A64JitState::RSBPtrMask));
    code.mov(dword[r15 + offsetof(A64JitState, rsb_ptr)], index.cvt32());
"""),
        ("        code.mov(result, u64(conf.tpidr_el0));\n", "        code.mov(result, qword[r15 + offsetof(A64JitState, tpidr)]);\n"),
        ("        code.mov(result, u64(conf.tpidrro_el0));\n", "        code.mov(result, qword[r15 + offsetof(A64JitState, tpidrro)]);\n"),
        ("        code.mov(addr, u64(conf.tpidr_el0));\n", "        code.mov(addr, qword[r15 + offsetof(A64JitState, tpidr)]);\n"),
        between(source, "    if (conf.enable_cycle_counting) {\n        code.cmp(qword[rsp + ABI_SHADOW_SPACE + offsetof(StackLayout, cycles_remaining)], 0);\n\n        patch_information",
                "    code.mov(rax, A64::LocationDescriptor{terminal.next}.PC());\n    code.mov(qword[r15 + offsetof(A64JitState, pc)], rax);\n    code.ForceReturnFromRunCode();",
                "    ASSERT(!conf.enable_cycle_counting);\n    code.cmp(dword[r15 + offsetof(A64JitState, halt_reason)], 0);\n    EmitLink({0x0F, 0x84}, terminal.next);  // jz\n\n"),
        between(source, "    patch_information[terminal.next].jmp.push_back(code.getCurr());", "}\n\nvoid A64EmitX64::EmitTerminalImpl(IR::Term::PopRSBHint",
                "    EmitLink({0xE9}, terminal.next);  // jmp\n"),
        between(source, "void A64EmitX64::EmitPatchJg(", "}  // namespace Dynarmic::Backend::X64",
                "void A64EmitX64::EmitPatchJg(const IR::LocationDescriptor&, CodePtr) { ASSERT_FALSE(\"see EmitLink\"); }\n"
                "void A64EmitX64::EmitPatchJz(const IR::LocationDescriptor&, CodePtr) { ASSERT_FALSE(\"see EmitLink\"); }\n"
                "void A64EmitX64::EmitPatchJmp(const IR::LocationDescriptor&, CodePtr) { ASSERT_FALSE(\"see EmitLink\"); }\n"
                "void A64EmitX64::EmitPatchMovRcx(CodePtr) { ASSERT_FALSE(\"see EmitLink\"); }\n\n"),
        ("namespace Dynarmic::Backend::X64 {\n", "#include <atomic>\n#include <cstring>\n"
         "extern \"C\" std::atomic<void (*)(const void*, const void*, std::uint64_t)> ipa_block_hook;\n\nnamespace Dynarmic::Backend::X64 {\n"),
    ])
    return changed
