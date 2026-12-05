#include "certificate_trust.h"
#include "cpu.h"
#include "guest_process.h"
#define CRYPT_OID_INFO_HAS_EXTRA_FIELDS
#include <windows.h>
#include <wincrypt.h>
#include <algorithm>
#include <cstring>
#include <memory>
#include <mutex>
#include <stdexcept>

// CryptoAPI builds and verifies the chain with an engine whose only roots are
// the anchors of the guest. The stores of Windows do not make anything trusted.
namespace ipa {
namespace {
struct Release {
    void operator()(const CERT_CONTEXT* p) const { CertFreeCertificateContext(p); }
    void operator()(const CERT_CHAIN_CONTEXT* p) const { CertFreeCertificateChain(p); }
};
using Certificate = std::unique_ptr<const CERT_CONTEXT, Release>;
using Chain = std::unique_ptr<const CERT_CHAIN_CONTEXT, Release>;
struct Store {
    HCERTSTORE handle = CertOpenStore(CERT_STORE_PROV_MEMORY, 0, 0, CERT_STORE_CREATE_NEW_FLAG, nullptr);
    Store() { if (!handle) throw std::runtime_error("certificate store"); }
    ~Store() { CertCloseStore(handle, 0); }
    Store(const Store&) = delete;
    Store& operator=(const Store&) = delete;
};
// Calls `each` with the DER bytes. `table`: certsTable.data, where a record
// length (a multiple of eight, with the header) is in front of the size.
template<class F> void for_each(const std::vector<uint8_t>& bytes, bool table, F each) {
    for (size_t at = 0; at < bytes.size();) {
        uint32_t record = 0, size = 0;
        const size_t header = table ? 8 : 4;
        if (bytes.size() - at < header) throw std::invalid_argument("certificate list");
        if (table) std::memcpy(&record, &bytes[at], 4);
        std::memcpy(&size, &bytes[at + header - 4], 4);
        if (size > bytes.size() - at - header || (table && (record < size + header || record > bytes.size() - at)))
            throw std::invalid_argument("certificate list");
        each(&bytes[at + header], size);
        at += table ? record : size + header;
    }
}
// Security has parsed the bytes already. What only Windows refuses is left out.
void add(const Store& store, const std::vector<uint8_t>& bytes, bool table) {
    for_each(bytes, table, [&](const uint8_t* der, uint32_t size) {
        CertAddEncodedCertificateToStore(store.handle, X509_ASN_ENCODING, der, size, CERT_STORE_ADD_ALWAYS, nullptr);
    });
}
struct Engine {
    Store roots;
    HCERTCHAINENGINE handle = nullptr;
    Engine(const std::vector<uint8_t>& anchors, const std::vector<uint8_t>& system) {
        add(roots, anchors, false);
        add(roots, system, true);
        CERT_CHAIN_ENGINE_CONFIG config{sizeof config};
        config.dwFlags = CERT_CHAIN_DISABLE_AUTH_ROOT_AUTO_UPDATE;
        config.dwUrlRetrievalTimeout = 5000;
        config.hExclusiveRoot = roots.handle;
        config.dwExclusiveFlags = CERT_CHAIN_EXCLUSIVE_ENABLE_CA_FLAG; // an anchor does not have to be self-signed
        if (!CertCreateCertificateChainEngine(&config, &handle)) throw std::runtime_error("certificate chain engine");
    }
    ~Engine() { CertFreeCertificateChainEngine(handle); }
    Engine(const Engine&) = delete;
    Engine& operator=(const Engine&) = delete;
};
std::shared_ptr<Engine> engine_for(const TrustInput& input) {
    if (!input.anchors.empty() || input.system.empty()) return std::make_shared<Engine>(input.anchors, input.system);
    static std::mutex lock;
    static std::vector<uint8_t> table;
    static std::shared_ptr<Engine> engine;
    std::lock_guard guard(lock);
    if (!engine || table != input.system) engine = std::make_shared<Engine>(input.anchors, input.system), table = input.system;
    return engine;
}

// Weak keys and signatures. `system`: the chain ends at an anchor of the system.
uint32_t strength(const CERT_INFO& certificate, bool system) {
    uint32_t errors = 0;
    const auto* algorithm = CryptFindOIDInfo(CRYPT_OID_INFO_OID_KEY, certificate.SignatureAlgorithm.pszObjId, CRYPT_SIGN_ALG_OID_GROUP_ID);
    const std::wstring_view hash = algorithm && algorithm->pwszCNGAlgid ? algorithm->pwszCNGAlgid : L"";
    if (hash == BCRYPT_MD2_ALGORITHM || hash == BCRYPT_MD4_ALGORITHM || hash == BCRYPT_MD5_ALGORITHM) errors |= IPATrustWeakSignature;
    else if (system && hash == BCRYPT_SHA1_ALGORITHM) errors |= IPATrustOldSignature;
    auto key = certificate.SubjectPublicKeyInfo;
    if (!std::strcmp(key.Algorithm.pszObjId, szOID_RSA_RSA)) {
        const auto bits = CertGetPublicKeyLength(X509_ASN_ENCODING, &key);
        if (bits < 1024) errors |= IPATrustWeakKey;
        else if (system && bits < 2048) errors |= IPATrustOldKey;
    }
    return errors;
}
uint32_t errors_of(DWORD status, size_t depth) {
    uint32_t errors = 0;
    const auto map = [&](DWORD bits, uint32_t error) { if (status & bits) errors |= error; };
    map(CERT_TRUST_IS_NOT_TIME_VALID, IPATrustExpired);
    map(CERT_TRUST_IS_REVOKED | CERT_TRUST_IS_NOT_SIGNATURE_VALID | CERT_TRUST_IS_CYCLIC | CERT_TRUST_INVALID_POLICY_CONSTRAINTS |
        CERT_TRUST_IS_EXPLICIT_DISTRUST, IPATrustInvalid);
    map(CERT_TRUST_INVALID_EXTENSION | CERT_TRUST_HAS_NOT_SUPPORTED_CRITICAL_EXT, IPATrustExtension);
    map(CERT_TRUST_INVALID_BASIC_CONSTRAINTS, IPATrustNotCA);
    map(CERT_TRUST_INVALID_NAME_CONSTRAINTS | CERT_TRUST_HAS_NOT_SUPPORTED_NAME_CONSTRAINT | CERT_TRUST_HAS_NOT_PERMITTED_NAME_CONSTRAINT |
        CERT_TRUST_HAS_EXCLUDED_NAME_CONSTRAINT, IPATrustNames);
    if (depth) map(CERT_TRUST_IS_NOT_VALID_FOR_USAGE, IPATrustServerUsage); // Security checks the usage of the leaf
    return errors;
}
} // namespace

std::vector<uint8_t> verify_certificate_chain(const TrustInput& input) {
    Store given;
    add(given, input.certificates, false);
    Certificate leaf;
    for_each(input.certificates, false, [&, first = true](const uint8_t* der, uint32_t size) mutable {
        if (first) leaf.reset(CertCreateCertificateContext(X509_ASN_ENCODING, der, size));
        first = false;
    });
    if (!leaf) return {};
    const auto engine = engine_for(input);
    char server[] = szOID_PKIX_KP_SERVER_AUTH;
    LPSTR usages[] = {server};
    CERT_CHAIN_PARA parameters{sizeof parameters};
    if (input.server) parameters.RequestedUsage = {USAGE_MATCH_TYPE_AND, {1, usages}};
    const uint64_t ticks = uint64_t(std::clamp<int64_t>(input.time, -11644473600, 200000000000) + 11644473600) * 10000000;
    FILETIME time{DWORD(ticks), DWORD(ticks >> 32)};
    const CERT_CHAIN_CONTEXT* raw = nullptr;
    if (!CertGetCertificateChain(engine->handle, leaf.get(), &time, given.handle, &parameters, input.fetch ? 0 : CERT_CHAIN_DISABLE_AIA, nullptr, &raw))
        throw std::runtime_error("certificate chain verification " + std::to_string(GetLastError()));
    Chain chain(raw);
    if (!chain->cChain || !chain->rgpChain[0]->cElement) throw std::runtime_error("no certificate chain");

    const auto same = [](const CERT_CONTEXT* a, const uint8_t* der, uint32_t size) {
        return a->cbCertEncoded == size && !std::memcmp(a->pbCertEncoded, der, size);
    };
    const auto& elements = *chain->rgpChain[0];
    std::vector<uint32_t> errors;
    bool anchored = false, system = false;
    for (DWORD i = 0; i < elements.cElement && !anchored; ++i) { // the chain ends at the first anchor
        const auto* certificate = elements.rgpElement[i]->pCertContext;
        errors.push_back(errors_of(elements.rgpElement[i]->TrustStatus.dwErrorStatus, i));
        for_each(input.anchors, false, [&](const uint8_t* der, uint32_t size) { anchored |= same(certificate, der, size); });
        if (!anchored) for_each(input.system, true, [&](const uint8_t* der, uint32_t size) { system |= same(certificate, der, size); });
        anchored |= system;
    }
    if (!anchored) {
        auto* last = elements.rgpElement[elements.cElement - 1]->pCertContext;
        errors.back() |= CertCompareCertificateName(X509_ASN_ENCODING, &last->pCertInfo->Subject, &last->pCertInfo->Issuer)
                             ? IPATrustNoAnchor : IPATrustNoIssuer;
    }
    std::vector<uint8_t> out;
    for (size_t i = 0; i < errors.size(); ++i) {
        const auto* certificate = elements.rgpElement[i]->pCertContext;
        const bool last = i + 1 == errors.size();
        if (!last || !anchored) errors[i] |= strength(*certificate->pCertInfo, system); // an anchor is trusted as it is
        const IPATrustCertificate head{certificate->cbCertEncoded, errors[i], last && system};
        const auto* p = reinterpret_cast<const uint8_t*>(&head);
        out.insert(out.end(), p, p + sizeof head);
        out.insert(out.end(), certificate->pbCertEncoded, certificate->pbCertEncoded + certificate->cbCertEncoded);
    }
    return out;
}

void certificate_trust_call(Cpu& c) {
    auto& mem = c.proc.mem;
    if (!c.proc.shim_attached) throw std::runtime_error("shim not attached");
    const auto request = mem.load<IPATrustRequest>(c.x(0));
    if (!request) throw std::invalid_argument("request");
    const auto bytes = [&](uint64_t address, uint64_t size) {
        if (size > 16 << 20) throw std::invalid_argument("certificate list size");
        std::vector<uint8_t> v(static_cast<size_t>(size));
        if (!mem.read(address, v.data(), v.size())) throw std::invalid_argument("certificate list address");
        return v;
    };
    TrustInput input{bytes(request->certificates, request->certificates_size), bytes(request->anchors, request->anchors_size),
                     bytes(request->system, request->system_size), request->time, request->server != 0, c.proc.opts.network};
    const auto chain = verify_certificate_chain(input);
    if (chain.size() <= request->capacity && !mem.write(request->chain, chain.data(), chain.size()))
        throw std::invalid_argument("chain buffer");
    c.set_x(0, chain.size());
}
} // namespace ipa
