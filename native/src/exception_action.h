#pragma once
#include <array>
#include <cstdint>
#include <memory>

namespace ipa {
struct Port;

// xnu-10002.81.5 kern/exception.h exception_action, mach/exception_types.h.
// Each selected exception retains its own send right, independent of the
// task's IPC-name urefs. A dead port is distinct from MACH_PORT_NULL.
struct ExceptionAction {
    std::shared_ptr<Port> port;
    uint32_t behavior = 0, flavor = 0;
    bool dead = false;
    bool operator==(const ExceptionAction&) const = default;
};
using ExceptionActions = std::array<ExceptionAction, 14>; // EXC_TYPES_COUNT
} // namespace ipa
