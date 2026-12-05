// dyld-cache-tool: inspect an iOS dyld shared cache and measure how much of
// its code the dynarmic A64 frontend can translate.
//
//   dyld-cache-tool info <dyld_shared_cache_arm64e>
//   dyld-cache-tool scan <dyld_shared_cache_arm64e> [--all | --image SUFFIX ...] [--report FILE]
//
// scan runs every 32-bit word of each image's __TEXT,__text through the same
// decoder + translator the JIT uses (hint hooks off, unpredictable behaviour
// defined, like ipa-runner) and classifies it:
//   ok           translated to IR
//   undecoded    no decoder entry (e.g. LSE atomics, PAC in this dynarmic)
//   interpret    decoder entry exists but the translator falls back to the interpreter
//   unallocated  translator raises UnallocatedEncoding/ReservedValue/Unpredictable
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "dyld_cache.h"
#include "macho.h"
#include "dynarmic/common/fp/fpcr.h"
#include "dynarmic/frontend/A64/a64_location_descriptor.h"
#include "dynarmic/frontend/A64/decoder/a64.h"
#include "dynarmic/frontend/A64/translate/a64_translate.h"
#include "dynarmic/frontend/A64/translate/impl/impl.h"
#include "dynarmic/interface/A64/config.h"
#include "dynarmic/ir/basic_block.h"
#include "dynarmic/ir/opcodes.h"
#include "dynarmic/ir/terminal.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

using namespace ipa;
namespace A64 = Dynarmic::A64;
namespace IR = Dynarmic::IR;

namespace {

enum class Kind : uint8_t { Ok, Undecoded, Interpret, Unallocated };

struct Classified {
    Kind kind;
    const char* name;  // matcher name for decoded instructions
};

Classified classify(uint32_t w) {
    const A64::LocationDescriptor loc{0x100000, Dynarmic::FP::FPCR{}, false};
    IR::Block block{loc};
    A64::TranslationOptions opt;
    opt.define_unpredictable_behaviour = true;
    opt.wall_clock_cntpct = true;
    opt.hook_hint_instructions = false;
    A64::TranslatorVisitor v{block, loc, opt};
    auto dec = A64::Decode<A64::TranslatorVisitor>(w);
    if (!dec) return {Kind::Undecoded, nullptr};
    const char* name = dec->get().GetName();
    dec->get().call(v, w);
    if (block.HasTerminal()) {
        const IR::Terminal term = block.GetTerminal();  // returned by value
        if (boost::get<IR::Term::Interpret>(&term) != nullptr) return {Kind::Interpret, name};
    }
    for (const auto& inst : block) {
        if (inst.GetOpcode() != IR::Opcode::A64ExceptionRaised) continue;
        const auto e = static_cast<A64::Exception>(inst.GetArg(1).GetU64());
        if (e == A64::Exception::UnallocatedEncoding || e == A64::Exception::ReservedValue ||
            e == A64::Exception::UnpredictableInstruction)
            return {Kind::Unallocated, name};
    }
    return {Kind::Ok, name};
}

// Names for encodings this dynarmic has no decoder entry for.
std::string undecoded_group(uint32_t w) {
    if ((w & 0x3FFFFC00) == 0x38BFC000) return "LDAPR (RCpc)";
    if ((w & 0x3F200C00) == 0x38200000) return (w & 0x8000) ? "LSE SWP" : "LSE LD<op> (LDADD/LDCLR/LDEOR/LDSET/LDSMAX...)";
    if ((w & 0x3FA07C00) == 0x08A07C00) return "LSE CAS";
    if ((w & 0xBFA07C00) == 0x08207C00) return "LSE CASP";
    if ((w & 0x3FFFFC00) == 0x38BFC000) return "LDAPR (RCpc)";
    if ((w & 0xFFFFC000) == 0xDAC10000) return "PAC data-processing (PACIA/AUTIA/XPAC...)";
    if ((w & 0xFE9FF000) == 0xD61F0800) return "PAC branch (BRAA/BLRAA...)";
    if (w == 0xD65F0BFF || w == 0xD65F0FFF) return "PAC RETAA/RETAB";
    if ((w & 0xFF200400) == 0xF8200400) return "PAC LDRAA/LDRAB";
    if ((w & 0xFFE0FC00) == 0x9AC03000) return "PACGA";
    if ((w & 0x3F000000) == 0x19000000 && (w & 0x00200000) == 0) return "LDAPUR/STLUR (RCpc unscaled)";
    if ((w & 0xFFFFF01F) == 0xD503201F) return "HINT (unknown)";
    char b[64];
    std::snprintf(b, sizeof b, "other op0=%x [31:21]=%03x", (w >> 25) & 0xF, w >> 21);
    return b;
}

std::string q(const std::string& s) {
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\';
        o += c;
    }
    return o + "\"";
}

bool default_image(const std::string& p) {
    static const char* const prefixes[] = {
        "/usr/lib/system/", "/usr/lib/libobjc.A.dylib", "/usr/lib/libc++.1.dylib", "/usr/lib/libc++abi.dylib",
        "/usr/lib/libSystem.B.dylib", "/usr/lib/swift/libswiftCore.dylib",
        "/System/Library/Frameworks/CoreFoundation.framework/", "/System/Library/Frameworks/Foundation.framework/",
    };
    for (auto* pre : prefixes)
        if (p.rfind(pre, 0) == 0) return true;
    return false;
}

int cmd_info(DyldCache& c) {
    std::printf("magic=%s platform=%u os_version=0x%x shared_region=0x%llx+0x%llx files=%zu mappings=%zu images=%zu\n",
                c.magic.c_str(), c.platform, c.os_version, (unsigned long long)c.shared_region_start,
                (unsigned long long)c.shared_region_size, c.files().size(), c.mappings().size(), c.images().size());
    uint64_t lo = ~0ull, hi = 0;
    for (auto& m : c.mappings()) {
        lo = std::min(lo, m.address);
        hi = std::max(hi, m.address + m.size);
        std::printf("  map 0x%011llx +0x%09llx prot %u/%u slideinfo %llu file %s\n", (unsigned long long)m.address,
                    (unsigned long long)m.size, m.init_prot, m.max_prot, (unsigned long long)m.slide_info_size,
                    c.files()[size_t(m.file)].path.filename().string().c_str());
    }
    std::printf("address range 0x%llx - 0x%llx\n", (unsigned long long)lo, (unsigned long long)hi);
    for (size_t i = 0; i < c.images().size() && i < 12; ++i)
        std::printf("  image 0x%llx %s\n", (unsigned long long)c.images()[i].address, c.images()[i].path.c_str());
    return 0;
}

int cmd_scan(DyldCache& c, bool all, const std::vector<std::string>& wanted, const std::string& report) {
    std::unordered_map<uint32_t, Classified> memo;
    memo.reserve(1 << 22);
    struct Group {
        uint64_t count = 0;
        std::map<std::string, uint64_t> images;
        std::vector<uint32_t> examples;
    };
    std::map<std::string, Group> groups;  // "<kind>: <name>"
    struct ImageStat {
        std::string path;
        uint64_t total = 0, bad = 0;
    };
    std::vector<ImageStat> per_image;
    uint64_t total = 0, bad = 0;
    for (const auto& img : c.images()) {
        bool pick = all ? true : wanted.empty() ? default_image(img.path) : false;
        for (auto& w : wanted)
            if (img.path.size() >= w.size() && img.path.compare(img.path.size() - w.size(), w.size(), w) == 0) pick = true;
        if (!pick) continue;
        auto segs = c.segments(img);
        if (!segs) {
            std::fprintf(stderr, "cannot read header of %s\n", img.path.c_str());
            continue;
        }
        ImageStat st{img.path};
        for (auto& s : *segs) {
            for (auto& sec : s.sections) {
                if (sec.segname != "__TEXT" || (sec.sectname != "__text" && sec.sectname != "__auth_stubs" &&
                                                sec.sectname != "__stubs"))
                    continue;
                const uint8_t* p = c.at(sec.addr, sec.size);
                if (!p) continue;
                for (uint64_t off = 0; off + 4 <= sec.size; off += 4) {
                    uint32_t w;
                    std::memcpy(&w, p + off, 4);
                    auto it = memo.find(w);
                    if (it == memo.end()) it = memo.emplace(w, classify(w)).first;
                    ++st.total;
                    const Classified& r = it->second;
                    if (r.kind == Kind::Ok) continue;
                    ++st.bad;
                    std::string key = r.kind == Kind::Undecoded   ? "undecoded: " + undecoded_group(w)
                                      : r.kind == Kind::Interpret ? std::string("interpret: ") + r.name
                                                                  : std::string("unallocated: ") + r.name;
                    Group& g = groups[key];
                    ++g.count;
                    ++g.images[img.path];
                    if (g.examples.size() < 6 && std::find(g.examples.begin(), g.examples.end(), w) == g.examples.end())
                        g.examples.push_back(w);
                }
            }
        }
        total += st.total;
        bad += st.bad;
        per_image.push_back(std::move(st));
    }
    std::vector<std::pair<std::string, const Group*>> sorted;
    for (auto& [k, g] : groups) sorted.push_back({k, &g});
    std::sort(sorted.begin(), sorted.end(), [](auto& a, auto& b) { return a.second->count > b.second->count; });
    std::printf("images=%zu instructions=%llu unsupported=%llu (%.4f%%) distinct-words=%zu\n", per_image.size(),
                (unsigned long long)total, (unsigned long long)bad, total ? 100.0 * double(bad) / double(total) : 0.0,
                memo.size());
    for (size_t i = 0; i < sorted.size() && i < 40; ++i) {
        std::printf("  %9llu  %-60s images=%zu ex=", (unsigned long long)sorted[i].second->count, sorted[i].first.c_str(),
                    sorted[i].second->images.size());
        for (uint32_t w : sorted[i].second->examples) std::printf("%08x ", w);
        std::printf("\n");
    }
    if (!report.empty()) {
        std::ofstream f(std::filesystem::u8path(report), std::ios::binary);
        f << "{\n  \"cache_magic\": " << q(c.magic) << ",\n  \"images_scanned\": " << per_image.size()
          << ",\n  \"instructions\": " << total << ",\n  \"unsupported\": " << bad << ",\n  \"groups\": [\n";
        for (size_t i = 0; i < sorted.size(); ++i) {
            const Group& g = *sorted[i].second;
            f << "    {\"group\": " << q(sorted[i].first) << ", \"count\": " << g.count << ", \"images\": " << g.images.size()
              << ", \"examples\": [";
            for (size_t k = 0; k < g.examples.size(); ++k) {
                char b[16];
                std::snprintf(b, sizeof b, "\"%08x\"", g.examples[k]);
                f << (k ? ", " : "") << b;
            }
            f << "]}" << (i + 1 < sorted.size() ? "," : "") << "\n";
        }
        f << "  ],\n  \"per_image\": [\n";
        for (size_t i = 0; i < per_image.size(); ++i)
            f << "    {\"path\": " << q(per_image[i].path) << ", \"instructions\": " << per_image[i].total
              << ", \"unsupported\": " << per_image[i].bad << "}" << (i + 1 < per_image.size() ? "," : "") << "\n";
        f << "  ]\n}\n";
    }
    return 0;
}

int run(const std::vector<std::string>& a) {
    if (a.size() < 3) {
        std::fprintf(stderr, "usage: dyld-cache-tool info|scan <dyld_shared_cache_arm64e> [--all] [--image SUFFIX]... [--report FILE]\n");
        return 2;
    }
    DyldCache cache;
    std::string error;
    if (!cache.open(std::filesystem::u8path(a[2]), error)) {
        std::fprintf(stderr, "open failed: %s\n", error.c_str());
        return 3;
    }
    if (a[1] == "info") return cmd_info(cache);
    if (a[1] == "symbolize") {  // symbolize <cache> ADDR...: nearest export at or below each address
        for (size_t i = 3; i < a.size(); ++i) {
            const uint64_t addr = std::stoull(a[i], nullptr, 0);
            auto hit = cache.image_containing(addr);
            if (!hit) {
                std::printf("%s ?\n", a[i].c_str());
                continue;
            }
            const CacheImage& img = cache.images()[size_t(hit->first)];
            auto d = cache.details(img);
            std::string best;
            uint64_t best_addr = 0;
            if (d && d->exports_size)
                macho::walk_exports(cache.at(d->exports_addr, d->exports_size), size_t(d->exports_size),
                                    [&](const std::string& name, const macho::ExportInfo& e) {
                                        if (e.flags & (macho::EXPORT_SYMBOL_FLAGS_REEXPORT | 0x3)) return;
                                        const uint64_t at = img.address + e.address;
                                        if (at <= addr && at >= best_addr) {
                                            best_addr = at;
                                            best = name;
                                        }
                                    });
            std::printf("%s %s %s+0x%llx\n", a[i].c_str(), img.path.c_str(), best.empty() ? "?" : best.c_str(),
                        (unsigned long long)(addr - best_addr));
        }
        return 0;
    }
    if (a[1] == "dump" && a.size() >= 5) {  // dump <cache> ADDR BYTES -> hex words (file bytes, before slide)
        const uint64_t addr = std::stoull(a[3], nullptr, 0), n = std::stoull(a[4], nullptr, 0);
        const uint8_t* p = cache.at(addr, n);
        if (!p) return 5;
        for (uint64_t i = 0; i + 4 <= n; i += 4) {
            uint32_t w;
            std::memcpy(&w, p + i, 4);
            std::printf("%llx %08x\n", (unsigned long long)(addr + i), w);
        }
        return 0;
    }
    if (a[1] == "scan") {
        bool all = false;
        std::vector<std::string> wanted;
        std::string report;
        for (size_t i = 3; i < a.size(); ++i) {
            if (a[i] == "--all") all = true;
            else if (a[i] == "--image" && i + 1 < a.size()) wanted.push_back(a[++i]);
            else if (a[i] == "--report" && i + 1 < a.size()) report = a[++i];
        }
        return cmd_scan(cache, all, wanted, report);
    }
    std::fprintf(stderr, "unknown command %s\n", a[1].c_str());
    return 2;
}

}  // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t** wargv) {
    SetConsoleOutputCP(CP_UTF8);
    std::vector<std::string> argv;
    for (int i = 0; i < argc; ++i) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        std::string s(size_t(std::max(n, 1)) - 1, '\0');
        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), n, nullptr, nullptr);
        argv.push_back(std::move(s));
    }
    return run(argv);
}
#else
int main(int argc, char** argv) { return run(std::vector<std::string>(argv, argv + argc)); }
#endif
