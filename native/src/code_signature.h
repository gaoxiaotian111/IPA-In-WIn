#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ipa {
namespace macho { struct Image; }
enum class SignaturePolicy { Development, Strict };
struct PageMismatch {
    uint32_t directory, first_page, count, page_size;
};
struct VerifiedCode {
    uint64_t code_limit;
    uint64_t end_offset; // UBC rounds up to the CodeDirectory hash page.
    uint32_t flags;
    uint32_t pages;
    std::string team;
    std::vector<uint8_t> der_entitlements;
    bool has_xml_entitlements = false;
    std::array<uint8_t, 20> cdhash{};
    uint8_t hash_type = 0;
    bool cms_signed = false;
    std::vector<PageMismatch> mismatches;
    std::string identifier; // CodeDirectory.identOffset, from the selected directory
};

// Offsets refer to the selected slice, or to one cache backing file.
std::optional<VerifiedCode> verify_code_signature(std::span<const uint8_t> file,
    uint64_t signature_offset, uint64_t signature_size, std::string& error,
    SignaturePolicy policy = SignaturePolicy::Strict);
std::optional<VerifiedCode> verify_image_signature(const macho::Image& image, std::string& error,
    SignaturePolicy policy = SignaturePolicy::Strict);
void report_signature_pages(const std::string& path, const VerifiedCode&);
bool matches_sha256(std::span<const uint8_t> bytes, const std::array<uint8_t, 32>& expected);
std::array<uint8_t, 32> sha256(std::span<const uint8_t> bytes);
std::optional<bool> static_trust_member(const std::string& path, const VerifiedCode&, std::string& error);
std::optional<bool> cryptex_trust_member(const std::string& path, const VerifiedCode&, std::string& error);
std::optional<bool> signed_boolean_entitlement(const VerifiedCode&, std::string_view key);
}
