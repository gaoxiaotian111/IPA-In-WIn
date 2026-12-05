#pragma once
#include <stdint.h>

// The host builds and verifies a certificate chain. Policy checks of the leaf
// and the trust result are in Trust.m.
enum { IPATrustVerify = 126 }; // request address. Returns the size of the chain; it is written when it fits.

// Errors of one certificate in the chain.
enum {
    IPATrustNoAnchor = 1,       // the last certificate is self-signed and not trusted
    IPATrustNoIssuer = 2,       // the issuer of the last certificate was not found
    IPATrustExpired = 4,        // not valid at the verification time
    IPATrustNotCA = 8,
    IPATrustPathLength = 16,
    IPATrustNames = 32,         // outside the name constraints of an issuer
    IPATrustExtension = 64,     // unknown critical extension
    IPATrustInvalid = 128,      // signature or structure
    IPATrustServerUsage = 256,  // the issuer may not sign server certificates
    IPATrustWeakSignature = 512,
    IPATrustWeakKey = 1024,
    IPATrustOldSignature = 2048, // too weak below an anchor of the system
    IPATrustOldKey = 4096,
};
typedef struct {
    // Repeated uint32_t size and DER bytes, the leaf first.
    uint64_t certificates, certificates_size;
    uint64_t anchors, anchors_size;
    uint64_t system, system_size; // certsTable.data of the system volume, or 0
    uint64_t chain, capacity;     // IPATrustCertificate and DER bytes, repeated
    int64_t time;                 // Unix time of the verification
    uint64_t server;              // the issuers must allow server authentication
} IPATrustRequest;
typedef struct { uint32_t size, errors, system_anchor; } IPATrustCertificate;
