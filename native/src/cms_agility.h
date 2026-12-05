#pragma once
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <vector>

namespace ipa {
using DirectoryDigests = std::map<uint8_t, std::vector<uint8_t>>;

// DER values of authenticated signer attributes, copied by the CMS decoder.
struct CmsAgility {
    bool collect(const char* oid, const std::vector<std::vector<uint8_t>>& values);
    bool check(const DirectoryDigests&, std::string& error) const;
    static bool recognizes(const char* oid);
private:
    std::vector<uint8_t> v1_;
    std::vector<std::vector<uint8_t>> v2_;
};
}
