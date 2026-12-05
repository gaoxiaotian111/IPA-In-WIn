#include "code_signature.h"
#include "cms_agility.h"
#include "macho.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <cstdio>
#include <map>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <bcrypt.h>
#include <wincrypt.h>
#else
#include <openssl/evp.h>
#include <openssl/cms.h>
#include <openssl/x509.h>
#endif

namespace ipa {
namespace {
using Bytes = std::span<const uint8_t>;

// xnu-10002.81.5 osfmk/kern/cs_blobs.h: all blob fields are big endian.
uint32_t be32(Bytes b, size_t at) {
    return uint32_t(b[at]) << 24 | uint32_t(b[at+1]) << 16 | uint32_t(b[at+2]) << 8 | b[at+3];
}
constexpr uint32_t directory_magic = 0xfade0c02, signature_magic = 0xfade0cc0;

#ifdef _WIN32
bool signed_attributes(Bytes cms, CmsAgility& attrs) {
    const auto msg = CryptMsgOpenToDecode(X509_ASN_ENCODING | PKCS_7_ASN_ENCODING, 0, 0, 0, nullptr, nullptr);
    if (!msg) return false;
    DWORD count = 0, size = sizeof count;
    bool ok = CryptMsgUpdate(msg, cms.data(), DWORD(cms.size()), TRUE) &&
        CryptMsgGetParam(msg, CMSG_SIGNER_COUNT_PARAM, 0, &count, &size) && count == 1 &&
        CryptMsgGetParam(msg, CMSG_SIGNER_INFO_PARAM, 0, nullptr, &size);
    std::vector<uint8_t> storage(size);
    if (ok) ok = CryptMsgGetParam(msg, CMSG_SIGNER_INFO_PARAM, 0, storage.data(), &size) != FALSE;
    if (ok && size >= sizeof(CMSG_SIGNER_INFO)) {
        const auto& list = reinterpret_cast<const CMSG_SIGNER_INFO*>(storage.data())->AuthAttrs;
        for (DWORD i = 0; ok && i < list.cAttr; ++i) {
            const auto& a = list.rgAttr[i];
            if (!CmsAgility::recognizes(a.pszObjId)) continue;
            std::vector<std::vector<uint8_t>> values;
            for (DWORD j = 0; j < a.cValue; ++j) {
                const auto& v = a.rgValue[j];
                if (!v.cbData) { ok = false; break; }
                values.emplace_back(v.pbData, v.pbData + v.cbData);
            }
            ok = ok && attrs.collect(a.pszObjId, values);
        }
    } else ok = false;
    CryptMsgClose(msg);
    return ok;
}
#else
bool signed_attributes(CMS_ContentInfo* message, CmsAgility& attrs) {
    auto* signers = CMS_get0_SignerInfos(message);
    if (!signers || sk_CMS_SignerInfo_num(signers) != 1) return false;
    auto* signer = sk_CMS_SignerInfo_value(signers, 0);
    for (int i = 0; i < CMS_signed_get_attr_count(signer); ++i) {
        auto* a = CMS_signed_get_attr(signer, i);
        char oid[80];
        const int len = OBJ_obj2txt(oid, sizeof oid, X509_ATTRIBUTE_get0_object(a), 1);
        if (len <= 0 || len >= int(sizeof oid) || !CmsAgility::recognizes(oid)) continue;
        std::vector<std::vector<uint8_t>> values;
        for (int j = 0; j < X509_ATTRIBUTE_count(a); ++j) {
            const auto* type = X509_ATTRIBUTE_get0_type(a, j);
            const auto size = i2d_ASN1_TYPE(type, nullptr);
            if (size <= 0) return false;
            auto& der = values.emplace_back(size_t(size));
            unsigned char* cursor = der.data();
            if (i2d_ASN1_TYPE(type, &cursor) != size) return false;
        }
        if (!attrs.collect(oid, values)) return false;
    }
    return true;
}
#endif

// Verify the CMS signer over the primary CodeDirectory. Trust-chain
// evaluation is outside the selected verification mode; neither entitlements
// nor platform-binary status are derived from this certificate.
bool verify_signer(Bytes cms, Bytes directory, const DirectoryDigests& hashes, const std::string& team, std::string& error) {
    // xnu-10002.81.5 libkern/libkern/coretrust/coretrust.h distinguishes
    // CTVerifyAmfiCMS from certificate-policy evaluation. ubc_subr.c
    // csblob_parse_teamid reads the team from the authenticated CodeDirectory.
    // The signer profile implemented here is the team certificate with that OU.
    error = "CMS signature verification failed for the primary CodeDirectory";
    CmsAgility agility;
#ifdef _WIN32
    CRYPT_VERIFY_MESSAGE_PARA params{};
    params.cbSize = sizeof params;
    params.dwMsgAndCertEncodingType = X509_ASN_ENCODING | PKCS_7_ASN_ENCODING;
    const BYTE* input = directory.data();
    DWORD size = DWORD(directory.size());
    PCCERT_CONTEXT certificate = nullptr;
    if (!CryptVerifyDetachedMessageSignature(&params, 0, cms.data(), DWORD(cms.size()), 1,
                                              &input, &size, &certificate)) return false;
    char oid[] = szOID_ORGANIZATIONAL_UNIT_NAME;
    const auto n = CertGetNameStringA(certificate, CERT_NAME_ATTR_TYPE, 0, oid, nullptr, 0);
    std::vector<char> unit(std::max<DWORD>(n, 1));
    const auto copied = CertGetNameStringA(certificate, CERT_NAME_ATTR_TYPE, 0, oid, unit.data(), DWORD(unit.size()));
    CertFreeCertificateContext(certificate);
    if (!signed_attributes(cms, agility)) { error = "invalid CMS signer or authenticated attributes"; return false; }
    if (!agility.check(hashes, error)) return false;
    if (!team.empty() && (!n || copied != n || team != unit.data())) {
        error = "CMS signature verified; signer OU does not match CodeDirectory Team ID (signer profile unsupported)";
        return false;
    }
#else
    const unsigned char* cursor = cms.data();
    auto* message = d2i_CMS_ContentInfo(nullptr, &cursor, long(cms.size()));
    if (!message) return false;
    BIO* input = BIO_new_mem_buf(directory.data(), int(directory.size()));
    bool valid = input && CMS_verify(message, nullptr, nullptr, input, nullptr,
                                     CMS_BINARY | CMS_NO_SIGNER_CERT_VERIFY) == 1;
    if (valid && !signed_attributes(message, agility)) { valid = false; error = "invalid CMS signer or authenticated attributes"; }
    if (valid) valid = agility.check(hashes, error);
    if (valid && !team.empty()) {
        auto* signers = CMS_get0_signers(message);
        char unit[256]{};
        if (!signers || sk_X509_num(signers) != 1) {
            valid = false;
            error = "CMS signature verified; expected one signer certificate for the CodeDirectory Team ID";
        } else if (X509_NAME_get_text_by_NID(X509_get_subject_name(sk_X509_value(signers, 0)),
                       NID_organizationalUnitName, unit, sizeof unit) != int(team.size()) || team != unit) {
            valid = false;
            error = "CMS signature verified; signer OU does not match CodeDirectory Team ID (signer profile unsupported)";
        }
        sk_X509_free(signers);
    }
    BIO_free(input);
    CMS_ContentInfo_free(message);
    if (!valid) return false;
#endif
    error.clear();
    return true;
}
class PageHash {
public:
    explicit PageHash(uint8_t type) {
        // bsd/kern/ubc_subr.c cs_find_md: SHA256_TRUNCATED uses the first
        // 20 bytes of a full SHA256 digest. The slot size is checked below.
#ifdef _WIN32
        auto name = type == 1 ? BCRYPT_SHA1_ALGORITHM : type == 4 ? BCRYPT_SHA384_ALGORITHM : BCRYPT_SHA256_ALGORITHM;
        if (BCryptOpenAlgorithmProvider(&algorithm_, name, nullptr, 0) >= 0)
            BCryptCreateHash(algorithm_, &hash_, nullptr, 0, nullptr, 0, BCRYPT_HASH_REUSABLE_FLAG);
#else
        algorithm_ = type == 1 ? EVP_sha1() : type == 4 ? EVP_sha384() : EVP_sha256();
        hash_ = EVP_MD_CTX_new();
#endif
        length_ = type == 1 ? 20 : type == 4 ? 48 : 32;
    }
    ~PageHash() {
#ifdef _WIN32
        if (hash_) BCryptDestroyHash(hash_);
        if (algorithm_) BCryptCloseAlgorithmProvider(algorithm_, 0);
#else
        EVP_MD_CTX_free(hash_);
#endif
    }
    bool digest(Bytes bytes, std::array<uint8_t, 48>& out) {
        if (!hash_) return false;
#ifdef _WIN32
        return BCryptHashData(hash_, const_cast<PUCHAR>(bytes.data()), ULONG(bytes.size()), 0) >= 0 &&
               BCryptFinishHash(hash_, out.data(), length_, 0) >= 0;
#else
        unsigned int n = 0;
        return EVP_DigestInit_ex(hash_, algorithm_, nullptr) && EVP_DigestUpdate(hash_, bytes.data(), bytes.size()) &&
               EVP_DigestFinal_ex(hash_, out.data(), &n) && n == length_;
#endif
    }
private:
    uint32_t length_ = 0;
#ifdef _WIN32
    BCRYPT_ALG_HANDLE algorithm_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
#else
    const EVP_MD* algorithm_ = nullptr;
    EVP_MD_CTX* hash_ = nullptr;
#endif
};

std::optional<VerifiedCode> validate_directory(Bytes cd, Bytes code, const std::map<uint32_t, Bytes>& blobs,
                                               uint32_t directory, SignaturePolicy policy, std::string& error) {
    auto reject = [&](std::string why) -> std::optional<VerifiedCode> { error = std::move(why); return {}; };
    // bsd/kern/ubc_subr.c cs_validate_codedirectory, cs_validate_hash.
    if (cd.size() < 44 || be32(cd, 0) != directory_magic) return reject("invalid CodeDirectory header");
    const auto version = be32(cd, 8), flags = be32(cd, 12), hashes = be32(cd, 16);
    const auto special = be32(cd, 24), pages = be32(cd, 28);
    const auto slot_size = cd[36], type = cd[37], shift = cd[39];
    size_t header = 44;
    if (version >= 0x20100) header = 48;
    if (version >= 0x20200) header = 52;
    if (version >= 0x20300) header = 64;
    if (version >= 0x20400) header = 88;
    if (version >= 0x20500) header = 96;
    if (version >= 0x20600) header = 108;
    if (version > 0x20600 || cd.size() < header) return reject("unsupported or truncated CodeDirectory version");
    if (version >= 0x20100 && be32(cd, 44)) return reject("scatter CodeDirectory is not implemented");
    if (shift != 12 && shift != 14) return reject("unsupported CodeDirectory page size");
    if (type < 1 || type > 4 || slot_size != (type == 2 ? 32 : type == 4 ? 48 : 20))
        return reject("unsupported CodeDirectory hash type or size");
    uint64_t limit = be32(cd, 32);
    if (version >= 0x20300 && !limit) limit = uint64_t(be32(cd, 56)) << 32 | be32(cd, 60);
    const uint64_t page_size = uint64_t(1) << shift;
    if (!limit || limit != code.size() || pages != (limit + page_size - 1) / page_size)
        return reject("CodeDirectory does not cover the bytes before the signature");
    const uint64_t special_bytes = uint64_t(special) * slot_size;
    if (hashes < header + special_bytes || hashes > cd.size() || uint64_t(pages) * slot_size > cd.size() - hashes)
        return reject("CodeDirectory hash slots out of bounds");
    auto valid_string = [&](uint32_t offset) {
        const auto end = hashes - special_bytes;
        return offset >= header && offset < end && std::memchr(cd.data() + offset, 0, size_t(end - offset));
    };
    if (!valid_string(be32(cd, 20)) || (version >= 0x20200 && be32(cd, 48) && !valid_string(be32(cd, 48))))
        return reject("invalid CodeDirectory identifier");

    PageHash hash(type);
    std::vector<PageMismatch> mismatches;
    std::array<uint8_t, 48> digest{};
    for (uint32_t i = 0; i < pages; ++i) {
        const size_t start = size_t(i) * page_size;
        const size_t size = std::min<size_t>(page_size, code.size() - start);
        if (!hash.digest(code.subspan(start, size), digest)) return reject("page digest calculation failed");
        if (std::memcmp(digest.data(), cd.data() + hashes + size_t(i) * slot_size, slot_size) != 0) {
            if (policy == SignaturePolicy::Strict)
                return reject("CodeDirectory page hash mismatch at slot " + std::to_string(i));
            if (!mismatches.empty() && mismatches.back().first_page + mismatches.back().count == i)
                ++mismatches.back().count;
            else mismatches.push_back({directory, i, 1, uint32_t(page_size)});
        }
    }
    // Embedded special slots (e.g. requirements) hash the whole indexed
    // blob, including the header. External bundle resources are not inputs
    // to the kernel code-page validator or used to confer signing rights.
    for (const auto& [slot, blob] : blobs) {
        if (!slot || slot >= 0x1000) continue;
        if (slot > special || !hash.digest(blob, digest) ||
            std::memcmp(digest.data(), cd.data() + hashes - size_t(slot) * slot_size, slot_size) != 0)
            return reject("CodeDirectory special slot mismatch at slot " + std::to_string(slot));
    }
    // xnu-10002.81.5 ubc_subr.c csblob_get_{der_,}entitlements:
    // an absent payload may only have an absent or all-zero special slot.
    // osfmk/kern/cs_blobs.h defines the two embedded entitlement types.
    for (uint32_t slot : {5u, 7u}) {
        if (auto it = blobs.find(slot); it != blobs.end()) {
            if (be32(it->second, 0) != (slot == 5 ? 0xfade7171u : 0xfade7172u))
                return reject("invalid embedded entitlement blob type");
        } else if (special >= slot) {
            auto hash_slot = cd.subspan(hashes - size_t(slot) * slot_size, slot_size);
            if (std::any_of(hash_slot.begin(), hash_slot.end(), [](uint8_t b) { return b != 0; }))
                return reject("missing signed entitlement payload at slot " + std::to_string(slot));
        }
    }
    std::string team;
    if (version >= 0x20200 && be32(cd, 48))
        team = reinterpret_cast<const char*>(cd.data() + be32(cd, 48));
    VerifiedCode result{limit, (limit + page_size - 1) & ~(page_size - 1), flags, pages, team};
    result.identifier = reinterpret_cast<const char*>(cd.data() + be32(cd, 20));
    result.mismatches = std::move(mismatches);
    return result;
}
}

std::optional<VerifiedCode> verify_code_signature(Bytes file, uint64_t offset, uint64_t size, std::string& error,
                                                   SignaturePolicy policy) {
    auto reject = [&](std::string why) -> std::optional<VerifiedCode> { error = std::move(why); return {}; };
    if (!size) return reject("missing CodeDirectory");
    if (offset > file.size() || size > file.size() - offset || size < 8) return reject("signature outside file");
    Bytes blob = file.subspan(offset, size);
    const auto length = be32(blob, 4);
    if (length < 8 || length > blob.size()) return reject("invalid signature blob length");
    blob = blob.first(length);
    // bsd/kern/ubc_subr.c cs_validate_csblob accepts a raw CodeDirectory
    // or CS_SuperBlob. Verify every primary/alternate directory before use.
    std::map<uint32_t, Bytes> blobs;
    if (be32(blob, 0) == directory_magic) blobs.emplace(0, blob);
    else {
        if (be32(blob, 0) != signature_magic || length < 12) return reject("invalid embedded signature");
        const auto count = be32(blob, 8);
        if (count > (length - 12) / 8) return reject("invalid signature index");
        std::vector<std::pair<uint32_t, uint32_t>> ranges;
        for (uint32_t i = 0; i < count; ++i) {
            const auto type = be32(blob, 12 + 8*i), at = be32(blob, 16 + 8*i);
            if (at < 12 + 8*count || at > length - 8) return reject("invalid indexed blob offset");
            const auto n = be32(blob, at + 4);
            if (n < 8 || n > length - at) return reject("invalid indexed blob length");
            if (!blobs.emplace(type, blob.subspan(at, n)).second) return reject("duplicate signature slot");
            ranges.emplace_back(at, at + n);
        }
        std::sort(ranges.begin(), ranges.end());
        for (size_t i = 1; i < ranges.size(); ++i)
            if (ranges[i].first < ranges[i-1].second) return reject("overlapping signature slots");
    }
    if (!blobs.contains(0)) return reject("missing primary CodeDirectory");
    std::optional<VerifiedCode> result;
    DirectoryDigests hashes;
    std::vector<PageMismatch> mismatches;
    // xnu-10002.81.5 ubc_subr.c hash_rank / cs_validate_csblob: prefer
    // SHA384, full SHA256, truncated SHA256, then SHA1. Verify every CD.
    constexpr int rank[] = {0, 1, 3, 2, 4};
    bool duplicate_hash_type = false;
    for (const auto& [slot, cd] : blobs) {
        if (slot != 0 && (slot < 0x1000 || slot >= 0x1005)) continue;
        auto verified = validate_directory(cd, file.first(offset), blobs, slot, policy, error);
        if (!verified) return {};
        mismatches.insert(mismatches.end(), verified->mismatches.begin(), verified->mismatches.end());
        if (result && (result->flags != verified->flags || result->end_offset != verified->end_offset ||
                       result->team != verified->team))
            return reject("inconsistent alternate CodeDirectory");
        const auto type = cd[37], hash_size = cd[36];
        std::array<uint8_t, 48> digest;
        if (!PageHash(type).digest(cd, digest)) return reject("CodeDirectory digest calculation failed");
        if (!hashes.emplace(type, std::vector<uint8_t>(digest.begin(), digest.begin() + hash_size)).second)
            duplicate_hash_type = true;
        if (!result || rank[type] > rank[result->hash_type]) {
            result = std::move(verified);
            result->hash_type = type;
            std::copy_n(digest.begin(), result->cdhash.size(), result->cdhash.begin());
        }
    }
    const auto cms = blobs.find(0x10000);
    if (cms != blobs.end() && be32(cms->second, 0) != 0xfade0b01)
        return reject("invalid CMS blob wrapper");
    if (policy == SignaturePolicy::Strict && cms != blobs.end() && cms->second.size() > 8) {
        if (duplicate_hash_type) return reject("duplicate CodeDirectory digest algorithm");
        if (!verify_signer(cms->second.subspan(8), blobs.at(0), hashes, result->team, error)) return {};
        result->cms_signed = true;
    } else if (policy == SignaturePolicy::Strict && (!(result->flags & 2) || !result->team.empty())) {
        return reject("code signature requires a CMS signer");
    }
    if (auto it = blobs.find(7); it != blobs.end())
        result->der_entitlements.assign(it->second.begin(), it->second.end());
    result->has_xml_entitlements = blobs.contains(5);
    result->mismatches = std::move(mismatches);
    return result;
}

std::optional<VerifiedCode> verify_image_signature(const macho::Image& image, std::string& error, SignaturePolicy policy) {
    auto slice = Bytes(*image.file).subspan(image.slice_off, image.slice_size);
    auto result = verify_code_signature(slice, image.code_signature.off, image.code_signature.size, error, policy);
    if (!result) return {};
    for (const auto& segment : image.segments) {
        if (segment.name == "__LINKEDIT" && !(segment.initprot & 4) && !(segment.maxprot & 4)) continue;
        if (segment.filesize && (segment.fileoff > result->code_limit ||
                                segment.filesize > result->code_limit - segment.fileoff)) {
            error = "segment outside verified code range: " + segment.name;
            return {};
        }
    }
    return result;
}

void report_signature_pages(const std::string& path, const VerifiedCode& sig) {
    for (const auto& range : sig.mismatches)
        std::fprintf(stderr, "[codesign] %s: directory=%#x page hash mismatch first=%u count=%u (development)\n",
                     path.c_str(), range.directory, range.first_page, range.count);
}

bool matches_sha256(Bytes bytes, const std::array<uint8_t, 32>& expected) {
    std::array<uint8_t, 48> actual;
    return PageHash(2).digest(bytes, actual) && std::equal(expected.begin(), expected.end(), actual.begin());
}
std::array<uint8_t, 32> sha256(Bytes bytes) {
    std::array<uint8_t, 48> actual;
    if (!PageHash(2).digest(bytes, actual)) throw std::runtime_error("SHA-256 digest failed");
    std::array<uint8_t, 32> result;
    std::copy_n(actual.begin(), result.size(), result.begin());
    return result;
}
}
