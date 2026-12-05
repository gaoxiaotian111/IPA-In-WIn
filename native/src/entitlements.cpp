#include "code_signature.h"
#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>

namespace ipa {
namespace {
using Bytes = std::span<const uint8_t>;

// DER TLV with a definite, minimally encoded length. Both the IMG4 wrapper
// and the signed entitlement dictionaries use single-byte tags here.
bool take(Bytes& input, uint8_t tag, Bytes& value) {
    if (input.size() < 2 || input[0] != tag) return false;
    size_t offset = 2, size = input[1];
    if (size & 128) {
        size_t count = size & 127;
        if (!count || count > sizeof(size_t) || count > input.size() - offset || !input[offset]) return false;
        size = 0;
        while (count--) size = (size << 8) | input[offset++];
        if (size < 128) return false;
    }
    if (size > input.size() - offset) return false;
    value = input.subspan(offset, size);
    input = input.subspan(offset + size);
    return true;
}

std::string_view text(Bytes value) {
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

bool label(Bytes& input, std::string_view expected) {
    Bytes value;
    return take(input, 0x16, value) && text(value) == expected;
}
}

std::optional<bool> static_trust_member(const std::string& path, const VerifiedCode& code, std::string& error) {
    // This virtual device uses the static payload read from 21D61's FUD/
    // StaticTrustCache.img4. Pin the payload, independent of personalization.
    // No entry table from the guest bundle is used to establish this trust.
    constexpr std::array<uint8_t, 32> digest{
        0x3f,0x93,0x85,0xc6,0x33,0x8a,0x38,0x30,0xde,0xb4,0x70,0xa6,0x12,0xb0,0x57,0x01,
        0x53,0x72,0xf7,0xa6,0xa6,0xa3,0xa7,0x37,0xb9,0xb7,0x2b,0x9c,0x30,0xdf,0x39,0xd8};
    std::ifstream file(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    if (!file) { error = "cannot open static trust cache: " + path; return {}; }
    const auto size = file.tellg();
    if (size <= 0 || size > 16 * 1024 * 1024) { error = "unsupported static trust cache size"; return {}; }
    file.seekg(0);
    std::vector<uint8_t> storage(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(storage.data()), size)) { error = "cannot read static trust cache"; return {}; }
    Bytes input(storage), wrapper, im4p, version, payload;
    if (!take(input, 0x30, wrapper) || !input.empty() || !label(wrapper, "IMG4") ||
        !take(wrapper, 0x30, im4p) || !label(im4p, "IM4P") || !label(im4p, "trst") ||
        !take(im4p, 0x16, version) || !take(im4p, 4, payload) || !matches_sha256(payload, digest)) {
        error = "static trust cache does not contain the verified 21D61 trst payload";
        return {};
    }
    // xnu-10002.81.5 osfmk/arm/pmap/pmap.c pmap_lookup_in_static_trust_cache
    // queries by truncated CDHash and obtains the entry's hash type. 21D61
    // trst v2: 24-byte header, then 24-byte entries verified with ipsw fw tc.
    constexpr size_t header = 24, stride = 24;
    if (payload.size() < header) { error = "truncated static trust cache header"; return {}; }
    uint32_t format, count;
    std::memcpy(&format, payload.data(), 4);
    std::memcpy(&count, payload.data() + 20, 4);
    if (format != 2 || uint64_t(count) * stride != payload.size() - header) {
        error = "invalid static trust cache table"; return {};
    }
    for (size_t at = header; at < payload.size(); at += stride) {
        if (payload[at + 20] == code.hash_type &&
            std::equal(code.cdhash.begin(), code.cdhash.end(), payload.begin() + at)) return true;
    }
    return false;
}

std::optional<bool> cryptex_trust_member(const std::string& path, const VerifiedCode& code, std::string& error) {
    // 21D61 OS Cryptex trust cache from the restore image. Its IM4P trcs
    // payload is pinned independently of the FUD static trust cache above.
    // A guest App cannot supply a new entry table to establish platform trust.
    constexpr std::array<uint8_t, 32> digest{
        0x4d,0xfd,0xbe,0x51,0x31,0xe5,0x88,0xc2,0x0e,0x89,0x67,0x1c,0xd1,0x03,0xab,0xf5,
        0xe6,0xd4,0x2e,0xd3,0x6b,0x57,0x5a,0xcd,0x7f,0x1e,0xdb,0xc1,0x42,0xe7,0x95,0xbc};
    std::ifstream file(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    if (!file) { error = "cannot open Cryptex trust cache: " + path; return {}; }
    const auto size = file.tellg();
    if (size <= 0 || size > 16 * 1024 * 1024) { error = "unsupported Cryptex trust cache size"; return {}; }
    file.seekg(0);
    std::vector<uint8_t> storage(static_cast<size_t>(size));
    if (!file.read(reinterpret_cast<char*>(storage.data()), size)) { error = "cannot read Cryptex trust cache"; return {}; }
    Bytes input(storage), im4p, version, payload;
    if (!take(input, 0x30, im4p) || !input.empty() || !label(im4p, "IM4P") ||
        !label(im4p, "trcs") || !take(im4p, 0x16, version) || !take(im4p, 4, payload) ||
        !im4p.empty() || !matches_sha256(payload, digest)) {
        error = "Cryptex trust cache does not contain the verified 21D61 trcs payload";
        return {};
    }
    // TrustCache format v2: UUID/count header and CDHash/hash-type/flags
    // records. Compare the selected CodeDirectory's complete truncated hash.
    constexpr size_t header = 24, stride = 24;
    if (payload.size() < header) { error = "truncated Cryptex trust cache header"; return {}; }
    uint32_t format, count;
    std::memcpy(&format, payload.data(), 4);
    std::memcpy(&count, payload.data() + 20, 4);
    if (format != 2 || uint64_t(count) * stride != payload.size() - header) {
        error = "invalid Cryptex trust cache table"; return {};
    }
    for (size_t at = header; at < payload.size(); at += stride) {
        if (payload[at + 20] == code.hash_type &&
            std::equal(code.cdhash.begin(), code.cdhash.end(), payload.begin() + at)) return true;
    }
    return false;
}

std::optional<bool> signed_boolean_entitlement(const VerifiedCode& code, std::string_view key) {
    // IOKitBSDInit.cpp IOTaskHasEntitlement -> queryEntitlementBooleanWithProc.
    // Parse only the verified top-level slot 7 dictionary: 21D61 APPLICATION
    // 16/version 1/context 16 and the legacy DER SET emitted by ldid.
    if (code.der_entitlements.empty()) {
        if (code.has_xml_entitlements) return {}; // AMFI conversion would be required
        return false;
    }
    if (code.der_entitlements.size() <= 8) return {};
    Bytes input = Bytes(code.der_entitlements).subspan(8), dict;
    const bool legacy = input.front() == 0x31;
    if (legacy) {
        if (!take(input, 0x31, dict) || !input.empty()) return {};
    } else {
        Bytes doc, ver;
        if (!take(input, 0x70, doc) || !input.empty() || !take(doc, 2, ver) || ver.size() != 1 ||
            ver[0] != 1 || !take(doc, 0xb0, dict) || !doc.empty()) return {};
    }
    bool enabled = false;
    std::set<std::string_view> keys;
    while (!dict.empty()) {
        Bytes item, name, value;
        if (!take(dict, 0x30, item) || !take(item, 0x0c, name) || !keys.insert(text(name)).second ||
            item.empty()) return {};
        const auto tag = item.front();
        if (!take(item, tag, value) || !item.empty()) return {};
        if (text(name) != key || tag != 1) continue;
        if (value.size() != 1 || (value[0] != 0 && value[0] != 0xff && !(legacy && value[0] == 1))) return {};
        enabled = value[0] != 0;
    }
    return enabled;
}
}
