#pragma once
#include <cstdint>
#include <cstring>
#include <vector>

// Request and reply bodies of MIG routines that the kernel serves.
namespace ipa {
constexpr int32_t KERN_SUCCESS = 0, KERN_FAILURE = 5, KERN_INVALID_ARGUMENT = 4;
constexpr int32_t MIG_BAD_ARGUMENTS = -304;

template <typename T>
T get(const std::vector<uint8_t>& b, size_t at) {
    T v{};
    if (at + sizeof(T) <= b.size()) std::memcpy(&v, b.data() + at, sizeof(T));
    return v;
}

// Builds a MIG reply body after the 24-byte header.
struct MigCall {
    const std::vector<uint8_t>& req;
    std::vector<uint8_t>& reply;

    void begin(int32_t ret) {
        reply.assign(36, 0);
        // xnu-10002.81.5 osfmk/kern/ipc_kobject.c and mach/arm/ndr_def.h:
        // the server writes its own NDR_record (little endian integer format).
        reply[28] = 1;
        std::memcpy(reply.data() + 32, &ret, 4);
    }
    // Successful reply carrying one port right: complex message, body count 1,
    // mach_msg_port_descriptor_t {name, pad, pad2:16, disposition:8, type:8}.
    void port_reply(uint32_t name, uint8_t disposition = 17) {
        reply.assign(40, 0);
        const uint32_t complex = 0x80000000u, one = 1, word = uint32_t(disposition) << 16;
        std::memcpy(reply.data(), &complex, 4);
        std::memcpy(reply.data() + 24, &one, 4);
        std::memcpy(reply.data() + 28, &name, 4);
        std::memcpy(reply.data() + 36, &word, 4);
    }
    // Start of a complex reply with `count` descriptors.
    void begin_complex(uint32_t count) {
        reply.assign(24, 0);
        reply[3] = 0x80;
        push(count);
    }
    void ndr() { push<uint64_t>(uint64_t(1) << 32); }
    template <typename T>
    void push(T v) {
        const size_t at = reply.size();
        reply.resize(at + sizeof(T));
        std::memcpy(reply.data() + at, &v, sizeof(T));
    }
};
}
