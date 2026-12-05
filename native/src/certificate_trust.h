#pragma once
#include <cstdint>
#include <vector>
#include "../guest/shim/trust_bridge.h"

// X.509 chain building and verification for the certificate trust service.
namespace ipa {
class Cpu;
struct TrustInput {
    std::vector<uint8_t> certificates, anchors, system; // formats of IPATrustRequest
    int64_t time = 0;
    bool server = false;
    bool fetch = false; // missing issuers may be downloaded, as iOS does
};
// The chain as it is returned to the guest. Throws for malformed input.
std::vector<uint8_t> verify_certificate_chain(const TrustInput& input);
void certificate_trust_call(Cpu& c);
}
