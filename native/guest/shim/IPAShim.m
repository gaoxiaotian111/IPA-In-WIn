// IPAShim: guest-side replacement layer for the hardware / system-service
// client boundary (see native/README.md "图形与显示路线" and the 替换清单).
//
// Loaded by the real dyld through DYLD_INSERT_LIBRARIES; it never patches
// Apple or App bytes. It talks to the host only through the bridge:
//     x16 = operation, x0.. = arguments, `svc #0x1338`, result in x0.
// Every replaced entry point must be listed in the README's 替换清单.
#include <stdint.h>
#include <time.h>

enum {
    kBridgeAttach = 0,  // (abi_version) -> host abi version, 0 if incompatible
    kBridgeProcessClock = 4,
};

static const uint64_t kShimAbiVersion = 3;

uint64_t ipa_bridge(uint64_t op, uint64_t a0, uint64_t a1, uint64_t a2) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x16 __asm__("x16") = op;
    __asm__ volatile("svc #0x1338" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x16) : "memory");
    return x0;
}

uint64_t IPAShimAbiVersion = 0;
// 21D61 libsystem_c clock (0x18fe223dc..0x18fe22448): the sum of
// RUSAGE_SELF user and system CPU time, in microseconds.
_Static_assert(CLOCKS_PER_SEC == 1000000, "Darwin clock units");
static clock_t ipa_process_clock(void) {
    return (clock_t)ipa_bridge(kBridgeProcessClock, 0, 0, 0);
}
__attribute__((used, section("__DATA,__interpose")))
static const struct { const void* replacement; const void* original; } clock_binding = {
    (const void*)ipa_process_clock, (const void*)clock
};
extern void ipa_install_display(void);
extern void ipa_install_display_link(void);
extern void ipa_install_metal_layer(void);
extern void ipa_install_vendor_identifier(void);
extern void ipa_install_context(void);
extern void ipa_install_audio_session(void);
extern void ipa_install_keychain(void);
extern void ipa_install_trust(void);
extern void ipa_install_name_service(void);
extern void ipa_install_device_class(void);

__attribute__((constructor)) static void ipa_shim_attach(void) {
    IPAShimAbiVersion = ipa_bridge(kBridgeAttach, kShimAbiVersion, 0, 0);
    if (IPAShimAbiVersion == kShimAbiVersion) {
        ipa_install_device_class();
        ipa_install_display();
        ipa_install_display_link();
        ipa_install_metal_layer();
        ipa_install_vendor_identifier();
        ipa_install_context();
        ipa_install_audio_session();
        ipa_install_keychain();
        ipa_install_trust();
        ipa_install_name_service();
    }
}
