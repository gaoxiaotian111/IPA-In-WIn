#include "cms_agility.h"
#include <algorithm>
#include <cstring>
#include <optional>
#include <set>
#include <sstream>
#include <boost/beast/core/detail/base64.hpp>
#include <boost/property_tree/xml_parser.hpp>

namespace ipa {
namespace {
// Apple Security SecCmsSignerInfo / SecStaticCode::verifySignature.
// 21D61 AMFI reports separate V1/V2 validation errors before accepting a CD.
constexpr char v1_oid[] = "1.2.840.113635.100.9.1", v2_oid[] = "1.2.840.113635.100.9.2";

std::optional<std::span<const uint8_t>> octets(std::span<const uint8_t> der) {
    if (der.size() < 2 || der[0] != 4) return {};
    size_t offset = 2, length = der[1];
    if (length >= 128) {
        const auto bytes = length & 127;
        if (!bytes || bytes > sizeof(size_t) || bytes > der.size() - offset || !der[offset]) return {};
        length = 0;
        for (size_t i = 0; i < bytes; ++i) length = (length << 8) | der[offset++];
        if (length < 128) return {};
    }
    if (length != der.size() - offset) return {};
    return der.subspan(offset);
}

bool check_v1(std::span<const uint8_t> plist, const DirectoryDigests& hashes) {
    // V1 cdhashes is an ordered plist array of 20-byte data values.
    if (std::find(plist.begin(), plist.end(), 0) != plist.end()) return false;
    using namespace boost::property_tree;
    ptree tree;
    std::istringstream stream(std::string(plist.begin(), plist.end()));
    try {
        read_xml(stream, tree, xml_parser::no_comments);
    } catch (const xml_parser_error&) { return false; }
    if (tree.size() != 1 || tree.begin()->first != "plist") return false;
    const auto& root = tree.begin()->second;
    const auto dict = root.get_child_optional("dict");
    if (!dict || root.count("dict") != 1) return false;
    const ptree* array = nullptr;
    for (auto it = dict->begin(); it != dict->end();) {
        if (it->first != "key" || !it->second.empty()) return false;
        const bool wanted = it->second.data() == "cdhashes";
        if (++it == dict->end()) return false;
        if (wanted) {
            if (array || it->first != "array") return false;
            array = &it->second;
        }
        ++it;
    }
    if (!array || array->size() != hashes.size()) return false;
    auto hash = hashes.begin();
    for (const auto& [tag, node] : *array) {
        if (tag != "data" || !node.empty()) return false;
        std::string value = node.data();
        std::erase_if(value, [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; });
        char encoded[28];
        boost::beast::detail::base64::encode(encoded, hash->second.data(), 20);
        if (value != std::string_view(encoded, sizeof encoded)) return false;
        ++hash;
    }
    return true;
}

// V2 values are DER SEQUENCE { digestAlgorithm OBJECT IDENTIFIER, digest
// OCTET STRING }. All supported combinations have short-form lengths.
std::vector<uint8_t> v2_value(uint8_t type, const std::vector<uint8_t>& digest) {
    const std::vector<uint8_t> oid = type == 1 ? std::vector<uint8_t>{0x2b, 0x0e, 3, 2, 0x1a}
        : std::vector<uint8_t>{0x60, 0x86, 0x48, 1, 0x65, 3, 4, 2, uint8_t(type == 4 ? 2 : 1)};
    std::vector<uint8_t> value{0x30, uint8_t(oid.size() + digest.size() + 4), 6, uint8_t(oid.size())};
    value.insert(value.end(), oid.begin(), oid.end());
    value.push_back(4);
    value.push_back(uint8_t(digest.size()));
    value.insert(value.end(), digest.begin(), digest.end());
    return value;
}
}

bool CmsAgility::recognizes(const char* oid) {
    return !std::strcmp(oid, v1_oid) || !std::strcmp(oid, v2_oid);
}

bool CmsAgility::collect(const char* oid, const std::vector<std::vector<uint8_t>>& values) {
    if (values.empty() || std::any_of(values.begin(), values.end(), [](const auto& v) { return v.empty(); })) return false;
    if (!std::strcmp(oid, v1_oid)) {
        if (!v1_.empty() || values.size() != 1) return false;
        v1_ = values.front();
    } else {
        if (std::strcmp(oid, v2_oid) || !v2_.empty()) return false;
        v2_ = values;
    }
    return true;
}

bool CmsAgility::check(const DirectoryDigests& hashes, std::string& error) const {
    if (v1_.empty() && v2_.empty() && hashes.size() > 1) {
        error = "CMS has no signed hash agility attribute for alternate CodeDirectory";
        return false;
    }
    if (!v2_.empty()) {
        std::multiset<std::vector<uint8_t>> expected;
        for (const auto& [type, digest] : hashes) expected.insert(v2_value(type, digest));
        if (expected != std::multiset<std::vector<uint8_t>>(v2_.begin(), v2_.end())) {
            error = "CMS hash agility V2 CodeDirectory digest mismatch";
            return false;
        }
    }
    if (!v1_.empty()) {
        auto plist = octets(v1_);
        if (plist && plist->size() >= 8 && !std::memcmp(plist->data(), "bplist00", 8)) {
            error = "binary plist in CMS hash agility V1 is not implemented";
            return false;
        }
        if (!plist || !check_v1(*plist, hashes)) {
            error = "CMS hash agility V1 CodeDirectory digest mismatch or malformed plist";
            return false;
        }
    }
    return true;
}
}
