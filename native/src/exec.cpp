#include "exec.h"
#include "guest_process.h"
#include "macho.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>

#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#pragma comment(lib, "bcrypt.lib")
#endif

namespace ipa {
namespace {
std::optional<std::array<uint8_t, 16>> cache_dyld_uuid(const DyldCache& cache) {
    // uuid_command is defined by xnu EXTERNAL_HEADERS/mach-o/loader.h.
    // Only read mapped load commands: in-cache LINKEDIT file offsets differ
    // from an on-disk Mach-O, so the disk parser must not be used here.
    const auto* mh = cache.at(cache.dyld_mh, 32);
    if (!mh) return {};
    uint32_t ncmds, size;
    std::memcpy(&ncmds, mh + 16, 4);
    std::memcpy(&size, mh + 20, 4);
    const auto* commands = cache.at(cache.dyld_mh + 32, size);
    if (!commands) return {};
    uint64_t offset = 0;
    for (uint32_t i = 0; i < ncmds; ++i) {
        if (offset + 8 > size) return {};
        uint32_t cmd, bytes;
        std::memcpy(&cmd, commands + offset, 4);
        std::memcpy(&bytes, commands + offset + 4, 4);
        if (bytes < 8 || bytes > size - offset) return {};
        if (cmd == macho::LC_UUID && bytes == 24) {
            std::array<uint8_t, 16> uuid;
            std::memcpy(uuid.data(), commands + offset + 8, uuid.size());
            return uuid;
        }
        offset += bytes;
    }
    return {};
}

bool map_image(Process& p, const macho::Image& image, uint64_t slide, const std::string& name, const std::string& path, std::string& error) {
    // xnu-10002.81.5 bsd/kern/mach_loader.c load_segment(): map only the
    // executable's file segments and zero-fill. dyld owns all fixups/imports.
    std::map<uint64_t, int> pages, max_pages;
    for (const auto& s : image.segments) {
        if (!s.vmsize || (!s.filesize && !s.initprot)) continue; // __PAGEZERO
        if (s.filesize > s.vmsize || s.fileoff > image.slice_size || s.filesize > image.slice_size - s.fileoff ||
            s.vmaddr >= GuestMemory::kAddressLimit || slide > GuestMemory::kAddressLimit - s.vmaddr ||
            s.vmsize > GuestMemory::kAddressLimit - s.vmaddr - slide) {
            error = "exec segment outside file/address space"; return false;
        }
        for (uint64_t a = GuestMemory::page_floor(s.vmaddr + slide); a < GuestMemory::page_ceil(s.vmaddr + slide + s.vmsize);
             a += GuestMemory::kPage) {
            pages[a] |= int(s.initprot & 7);
            max_pages[a] |= int(s.maxprot & 7);
        }
    }
    struct Run { uint64_t start, size; int prot, maximum; };
    std::vector<Run> runs; // one mapping for every segment, not for every page
    for (const auto& [a, prot] : pages) {
        if (!runs.empty() && runs.back().start + runs.back().size == a && runs.back().prot == prot && runs.back().maximum == max_pages[a])
            runs.back().size += GuestMemory::kPage;
        else runs.push_back({a, GuestMemory::kPage, prot, max_pages[a]});
    }
    for (const auto& run : runs) {
        if (!p.mem.map(run.start, run.size, kProtRead | kProtWrite, "exec:" + path, false, run.maximum)) {
            error = "exec segment overlaps an existing mapping"; return false;
        }
    }
    for (const auto& s : image.segments) {
        if (s.filesize && !p.mem.write(s.vmaddr + slide, image.file->data() + image.slice_off + s.fileoff, size_t(s.filesize))) {
            error = "cannot copy exec segment"; return false;
        }
    }
    for (const auto& run : runs) {
        if (!p.mem.protect(run.start, run.size, run.prot)) { error = "cannot protect exec segment"; return false; }
    }
    for (const auto& s : image.segments) {
        if (s.vmsize && (s.filesize || s.initprot))
            p.exec_mappings.push_back({s.vmaddr + slide, s.vmsize, image.preferred_base() + slide, name});
    }
    return true;
}
}

bool prepare_exec(Process& p, GuestThread& t, const std::string& path, const std::string& bootstrap,
                  const ExecInput& input, const std::vector<std::string>& args, ExecImage& out, std::string& error) {
    if (!p.cache || !p.cache->dyld_mh || !p.mem.check(p.cache->dyld_entry, 4, kProtExec)) {
        error = "shared cache has no executable dyldInCacheEntry";
        return false;
    }
    // xnu-10002.81.5 osfmk/arm64/pcb.c machine_thread_create(): a new
    // thread has no cthread_self; dyld installs its own TSD via platform #2.
    t.tpidrro_el0 = 0;
    std::string name;
    std::vector<std::string> system_services; // a host of system daemons names them in its Info.plist
    std::optional<std::vector<uint8_t>> bytes;
    std::string system_vnode;
    if (input.guest_path.empty()) {
        p.bundle = Bundle::open(path, error, p.opts.host_cache.empty() ? p.opts.host_cache : p.opts.host_cache / "bundles");
        if (!p.bundle) return false;
        auto info = p.bundle->read("Info.plist");
        if (!info) { error = "bundle has no Info.plist"; return false; }
        PlistStringArrays arrays;
        const auto plist = read_info_plist(*info, &arrays);
        if (const auto it = arrays.find("IPAMachServices"); it != arrays.end()) system_services = it->second;
        if (auto id = plist.find("CFBundleIdentifier"); id != plist.end()) p.bundle_identifier = id->second;
        const auto exe = plist.find("CFBundleExecutable");
        if (exe == plist.end()) { error = "bundle has no CFBundleExecutable"; return false; }
        name = exe->second;
        p.display_name = name;
        for (const char* key : {"CFBundleDisplayName", "CFBundleName"}) {
            const auto it = plist.find(key);
            if (it != plist.end() && !it->second.empty()) { p.display_name = it->second; break; }
        }
        bytes = p.bundle->read(name);
        if (!bytes) { error = "cannot read bundle executable"; return false; }
        p.files.bundle_root = "/private/var/containers/Bundle/Application/00000000-0000-0000-0000-000000000000/" +
                              p.bundle->app_name;
        out.executable = p.files.bundle_root + "/" + name;
    } else {
        out.executable = input.guest_path;
        name = out.executable.substr(out.executable.rfind('/') + 1);
        p.display_name = name;
        if (path.empty()) {
            bytes = p.files.read_system_executable(p,input.guest_path,system_vnode);
            if (!bytes) {
                error = "cannot execute system vnode at " + input.guest_path;
                return false;
            }
        } else {
            std::ifstream file(std::filesystem::u8path(path), std::ios::binary);
            if (!file) { error = "cannot open standalone executable: " + path; return false; }
            bytes.emplace(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
            if (file.bad()) { error = "cannot read standalone executable: " + path; return false; }
        }
    }
    auto environment = input.environment;
    if (!input.insert_libraries.empty()) {
        if (!p.bundle) { error = "--insert-dylib requires an application bundle"; return false; }
        // dyld-1122.1.2: PathOverrides::addEnvVar parses DYLD_INSERT_LIBRARIES;
        // dyldMain.cpp loads inserted dylibs before the executable's initializers.
        // Only supply the launch environment. The real dyld maps, binds and
        // validates each dylib; application and signature bytes stay unchanged.
        std::string inserted;
        constexpr std::string_view prefix = "DYLD_INSERT_LIBRARIES=";
        for (auto it = environment.begin(); it != environment.end();) {
            if (it->starts_with(prefix)) {
                if (it->size() > prefix.size()) {
                    if (!inserted.empty()) inserted += ':';
                    inserted += it->substr(prefix.size());
                }
                it = environment.erase(it);
            } else ++it;
        }
        std::vector<std::string> seen;
        for (const auto& library : input.insert_libraries) {
            if (library.empty() || library.front() == '/' || library.back() == '/' ||
                library.find_first_of(":\\\\") != library.npos || library.find('\0') != library.npos ||
                library == "." || library == ".." || library.starts_with("./") || library.starts_with("../") ||
                library.ends_with("/.") || library.ends_with("/..") || library.find("/../") != library.npos ||
                library.find("/./") != library.npos || library.find("//") != library.npos) {
                error = "invalid bundle-relative inserted library: " + library; return false;
            }
            if (std::find(seen.begin(), seen.end(), library) != seen.end()) continue;
            seen.push_back(library);
            auto data = p.bundle->read(library);
            if (!data) { error = "cannot read inserted library: " + library; return false; }
            auto dylib = macho::parse(*data, true);
            if (!dylib.image || dylib.image->filetype != macho::MH_DYLIB || dylib.image->platform != 2 || dylib.image->encrypted) {
                error = "inserted library requires an unencrypted iOS ARM64 MH_DYLIB: " + library; return false;
            }
            if (!inserted.empty()) inserted += ':';
            inserted += p.files.bundle_root + "/" + library;
        }
        environment.emplace_back(std::string(prefix) + inserted);
    }
    auto parsed = macho::parse(*bytes, true);
    if (!parsed.image) { error = parsed.error; return false; }
    const auto& image = *parsed.image;
    if (image.filetype != macho::MH_EXECUTE || image.encrypted) {
        error = "exec requires an unencrypted MH_EXECUTE"; return false;
    }
    out.header = image.preferred_base();
    p.native_exec = true;
    p.executable_platform = image.platform;
    p.executable_sdk = image.sdk;
    p.executable_has_code_signature = image.code_signature.present();
    // xnu-10002.81.5 bsd/kern/mach_loader.c load_code_signature, and
    // bsd/kern/ubc_subr.c cs_validate_page. Use the exact bytes mapped below.
    if (image.code_signature.present() || p.opts.signature_policy == SignaturePolicy::Strict) {
        p.executable_signature = verify_image_signature(image, error, p.opts.signature_policy);
        if (!p.executable_signature) { error = name + ": " + error; return false; }
        report_signature_pages(name, *p.executable_signature);
        // mach_loader.c validates the initial pages; kern_cs.c cs_invalid_page
        // clears CS_VALID when an invalid page is admitted. This runner eagerly
        // copies the image segments at exec, instead of demand-paging them.
        p.invalid_code_pages = !p.executable_signature->mismatches.empty();
        // mach_loader.c parse_machfile validates the Mach header and load
        // commands. kern_exec.c exec_mach_imgact inherits csflags only when
        // that check leaves CS_VALID set. Later faults clear CS_VALID alone.
        uint32_t command_bytes;
        std::memcpy(&command_bytes, image.data(20), sizeof(command_bytes));
        const auto& mismatches = p.executable_signature->mismatches;
        p.exec_signature_flags_inherited = std::none_of(mismatches.begin(), mismatches.end(), [&](const auto& range) {
            return uint64_t(range.first_page) * range.page_size < 32ull + command_bytes;
        });
    }
    if (!input.static_trust_cache.empty() && p.executable_signature) {
        p.static_trust = static_trust_member(input.static_trust_cache, *p.executable_signature, error);
        if (!p.static_trust.has_value()) return false;
        if (p.invalid_code_pages) p.static_trust = false;
    }
    if (!input.cryptex_trust_cache.empty() && p.executable_signature) {
        p.cryptex_trust = cryptex_trust_member(input.cryptex_trust_cache, *p.executable_signature, error);
        if (!p.cryptex_trust) return false;
        if (p.invalid_code_pages) p.cryptex_trust = false;
    }
    // xnu-10002.81.5 kern_exec.c::proc_apply_jit_and_vm_policies,
    // tests/jumbo_va_spaces_28530648.entitlements and vm_map.c::vm_map_set_jumbo.
    // 21D61 MAP_JIT policy requires dynamic-codesigning (also in XNU tests).
    // Only use grants from a verified platform trust cache. A self-signed
    // entitlement dictionary alone carries no platform authorization.
    if (p.executable_signature && (p.static_trust == true || p.cryptex_trust == true)) {
        const auto dynamic = signed_boolean_entitlement(*p.executable_signature, "dynamic-codesigning");
        const auto extended = signed_boolean_entitlement(*p.executable_signature,
                                                         "com.apple.developer.kernel.extended-virtual-addressing");
        if (!dynamic || !extended) { error = name + ": cannot decode signed VM entitlements"; return false; }
        p.jit_entitled = *dynamic;
        p.jumbo_map = *dynamic || *extended;
    }
    p.files.executable_path = out.executable;
    // xnu-10002.81.5 mach_loader.c load_code_signature: the verified blob
    // belongs to this executable vnode and slice for later pager range checks.
    if (system_vnode.empty()) {
        p.files.add_file(out.executable, *bytes, p.executable_signature ? &*p.executable_signature : nullptr, image.slice_off);
    } else if (p.executable_signature) {
        p.files.record_system_signature(system_vnode,*p.executable_signature,image.slice_off);
    }
    if (!map_image(p, image, 0, name, out.executable, error)) return false;
    // xnu-10002.81.5 bsd/kern/kern_exec.c: proc_setexecutableuuid(load_result.uuid).
    p.executable_uuid = image.uuid.value_or(std::array<uint8_t, 16>{});

    // xnu mach_loader.c load_dylinker(): map the genuine on-disk MH_DYLINKER,
    // take its LC_UNIXTHREAD PC and __all_image_info. dyldMain.cpp then chooses
    // the matching in-cache dyld and passes its prior header in x1 itself.
    // Empty bootstrap is only the explicit --dyld-entry-only diagnostic.
    out.entry = p.cache->dyld_entry;
    out.dyld_header = p.cache->dyld_mh;
    if (!bootstrap.empty()) {
        std::ifstream dyld_file(std::filesystem::u8path(bootstrap), std::ios::binary);
        if (!dyld_file) { error = "missing on-disk /usr/lib/dyld: " + bootstrap; return false; }
        std::vector<uint8_t> dyld_bytes((std::istreambuf_iterator<char>(dyld_file)), {});
        auto dyld = macho::parse(dyld_bytes, true);
        if (!dyld.image) { error = "dyld bootstrap: " + dyld.error; return false; }
        const auto& d = *dyld.image;
        if (d.filetype != macho::MH_DYLINKER || !d.thread_entry || d.encrypted || (d.flags & 0x80000000u)) {
            error = "dyld bootstrap requires an unencrypted on-disk MH_DYLINKER with LC_UNIXTHREAD"; return false;
        }
        // dyld-1122.1.2 dyldMain.cpp handleDyldInCache() switches only when
        // these UUIDs match. Require the matching original bootstrap for
        // this launch mode; patched/other-build dyld is a configuration error.
        const auto expected_uuid = cache_dyld_uuid(*p.cache);
        if (!d.uuid || !expected_uuid || d.uuid != expected_uuid) {
            error = "dyld bootstrap UUID does not match /usr/lib/dyld in the shared cache";
            return false;
        }
        const auto signature = verify_image_signature(d, error, p.opts.signature_policy);
        if (!signature) { error = "on-disk dyld: " + error; return false; }
        report_signature_pages("/usr/lib/dyld", *signature);
        if (!signature->mismatches.empty()) p.invalid_code_pages = true;
        p.files.add_file("/usr/lib/dyld", dyld_bytes, &*signature, d.slice_off);
        const uint64_t base = d.preferred_base();
        uint64_t end = base;
        for (const auto& s : d.segments) {
            if (s.vmaddr > GuestMemory::kAddressLimit || s.vmsize > GuestMemory::kAddressLimit - s.vmaddr) {
                error = "dyld bootstrap segment overflows address space"; return false;
            }
            end = std::max(end, s.vmaddr + s.vmsize);
        }
        const auto start = p.mem.find_free(GuestMemory::page_ceil(end - base), std::max(base, uint64_t(0x300000000)));
        if (!start) { error = "cannot allocate dyld bootstrap mapping"; return false; }
        const uint64_t slide = *start - base;
        if (!map_image(p, d, slide, "/usr/lib/dyld (disk)", "/usr/lib/dyld", error)) return false;
        out.entry = *d.thread_entry + slide;
        out.dyld_header = base + slide;
        for (const auto& s : d.segments)
            for (const auto& sec : s.sections)
                if ((s.name == "__DATA" || s.name == "__DATA_DIRTY") && sec.sectname == "__all_image_info") {
                    p.kernel.dyld_info_address = sec.addr + slide;
                    p.kernel.dyld_info_size = sec.size;
                }
        if (!p.kernel.dyld_info_address || !p.mem.check(out.entry, 4, kProtExec)) {
            error = "dyld bootstrap is missing a mapped entry or __all_image_info"; return false;
        }
    } else if (auto idx = p.cache->image_index("/usr/lib/dyld")) {
        if (auto segments = p.cache->segments(p.cache->images()[*idx]))
            for (const auto& s : *segments)
                for (const auto& sec : s.sections)
                    if (sec.sectname == "__all_image_info") {
                        p.kernel.dyld_info_address = sec.addr;
                        p.kernel.dyld_info_size = sec.size;
                    }
    }
    // xnu-10002.81.5 bsd/kern/kern_exec.c exec_add_apple_strings() and
    // exec_copyout_strings(): strings, argv/NULL, envp/NULL, apple/NULL;
    // exec_activate_image() pushes the main executable's mach_header last.
    char stack[160];
    std::snprintf(stack, sizeof stack, "main_stack=0x%llx,0x%llx,0x%llx,0x%llx",
                  (unsigned long long)(t.stack_low + t.stack_size), (unsigned long long)t.stack_size,
                  (unsigned long long)t.stack_low, (unsigned long long)t.stack_size);
    char port[40];
    std::snprintf(port, sizeof port, "th_port=0x%x", p.kernel.thread_port(t.pthread_self()));
    // kern_exec.c exec_add_entropy_key(): host OS entropy, never fixed seeds.
    uint64_t entropy[4];
#ifdef _WIN32
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(entropy), sizeof entropy, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
        error = "cannot obtain exec entropy"; return false;
    }
#else
    std::random_device random;
    for (auto& value : entropy) value = (uint64_t(random()) << 32) | random();
#endif
    entropy[1] &= ~(uint64_t(0xff) << 8); // kern_exec.c exec_add_entropy_key(embedNUL=TRUE)
    char munging[64], guard[64], malloc_entropy[96];
    std::snprintf(munging, sizeof munging, "ptr_munge=0x%llx", (unsigned long long)entropy[0]);
    std::snprintf(guard, sizeof guard, "stack_guard=0x%llx", (unsigned long long)entropy[1]);
    std::snprintf(malloc_entropy, sizeof malloc_entropy, "malloc_entropy=0x%llx,0x%llx",
                  (unsigned long long)entropy[2], (unsigned long long)entropy[3]);
    std::vector<std::string> env;
    if (p.opts.persist_data_volume && p.bundle) {
        std::string home;
        if (!p.files.open_data_volume(p, p.opts.device_state / "volumes", home, error)) return false;
        for (const auto& entry : std::array<std::string,3>{"HOME=" + home, "CFFIXED_USER_HOME=" + home, "TMPDIR=" + home + "/tmp/"}) {
            auto prefix = entry.substr(0, entry.find('=') + 1);
            if (std::none_of(environment.begin(), environment.end(), [&](const auto& supplied) {
                    return supplied.starts_with(prefix);
                })) env.push_back(entry);
        }
    }
    env.insert(env.end(), environment.begin(), environment.end());

    // kern_exec.c exec_save_path, exec_extract_strings and exec_add_apple_strings:
    // path first, then argv, envv and remaining apple strings, with pointer-size
    // padding after the path, envv and apple sections. dyld receives pointers
    // into this very same writable storage.
    constexpr std::string_view path_key = "executable_path=";
    std::vector<char> strings;
    auto append = [&](const std::string& s) {
        const uint64_t offset = strings.size();
        strings.insert(strings.end(), s.begin(), s.end());
        strings.push_back(0);
        return offset;
    };
    auto align_strings = [&] { strings.resize((strings.size() + 7) & ~size_t(7)); };
    const auto path_offset = append(std::string(path_key) + out.executable);
    align_strings();
    std::vector<uint64_t> argv{append(out.executable)}, envv;
    for (const auto& arg : args) argv.push_back(append(arg));
    for (const auto& variable : env) envv.push_back(append(variable));
    align_strings();
    const std::vector<uint64_t> apple{path_offset, append(stack), append(port), append(munging),
        append(guard), append(malloc_entropy), append("arm64e_abi=os")};
    align_strings();

    const uint64_t stack_top = t.stack_low + t.stack_size - 16;
    const size_t pointer_bytes = (5 + argv.size() + envv.size() + apple.size()) * sizeof(uint64_t);
    if (strings.size() + pointer_bytes > stack_top - t.stack_low) { error = "exec arguments exceed stack"; return false; }
    const uint64_t base = stack_top - strings.size();
    if (!p.mem.write(base, strings.data(), strings.size())) { error = "cannot write exec strings"; return false; }
    std::vector<uint64_t> words{out.header, argv.size()};
    for (const auto* list : std::initializer_list<const std::vector<uint64_t>*>{&argv, &envv, &apple}) {
        for (const auto offset : *list) words.push_back(base + offset);
        words.push_back(0);
    }
    p.exec_args_start = base + path_key.size();
    p.exec_args_length = strings.size() - path_key.size();
    p.exec_argc = int32_t(argv.size());
    out.stack = base - pointer_bytes;
    if (!p.mem.write(out.stack, words.data(), words.size() * 8)) {
        error = "cannot write exec initial stack";
        return false;
    }
    p.kernel.install_bootstrap_endpoint(input.mach_services, system_services);
    p.kernel.register_job(out.executable);
    return true;
}
}
