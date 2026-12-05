// Verify trust decisions against the original sealed-system executable.
#include "code_signature.h"
#include "macho.h"
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <vector>

static int probe(int argc, const char** argv) {
    if (argc != 5) return 1;
    std::string error;
    std::ifstream file(std::filesystem::u8path(argv[1]),std::ios::binary | std::ios::ate);
    if (!file || file.tellg() <= 0) return 2;
    std::vector<uint8_t> bytes(static_cast<size_t>(file.tellg()));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(bytes.data()),bytes.size())) return 3;
    auto parsed = ipa::macho::parse(bytes, true);
    if (!parsed.image) return 4;
    auto code = ipa::verify_image_signature(*parsed.image, error, ipa::SignaturePolicy::Development);
    if (!code || !code->mismatches.empty()) { std::fprintf(stderr,"%s\n",error.c_str()); return 5; }
    if (ipa::cryptex_trust_member(argv[2], *code, error) != std::optional<bool>(true)) {
        std::fprintf(stderr,"%s\n",error.c_str()); return 6;
    }
    if (ipa::static_trust_member(argv[3], *code, error) != std::optional<bool>(false)) return 7;
    auto changed = *code;
    changed.hash_type ^= 1;
    if (ipa::cryptex_trust_member(argv[2], changed, error) != std::optional<bool>(false)) return 8;
    changed = *code;
    changed.cdhash[0] ^= 1;
    if (ipa::cryptex_trust_member(argv[2], changed, error) != std::optional<bool>(false)) return 9;
    if (ipa::cryptex_trust_member(argv[4], *code, error).has_value() ||
        error.find("verified 21D61 trcs payload") == std::string::npos) return 10;
    if (ipa::signed_boolean_entitlement(*code,"com.apple.private.verified-jit") != std::optional<bool>(true)) return 11;
    puts("Cryptex trust: original signature listed; static domain, hash type, changed hash and tampering isolated");
    return 0;
}

int wmain(int argc, wchar_t** wide) {
    try {
        std::vector<std::string> paths;
        for (int i=0; i<argc; ++i) {
            auto utf8 = std::filesystem::path(wide[i]).u8string();
            paths.emplace_back(reinterpret_cast<const char*>(utf8.data()),utf8.size());
        }
        std::vector<const char*> args;
        for (const auto& path : paths) args.push_back(path.c_str());
        return probe(argc,args.data());
    } catch (const std::exception& error) {
        std::fprintf(stderr,"trust-cache-probe: %s\n",error.what());
        return 12;
    }
}
