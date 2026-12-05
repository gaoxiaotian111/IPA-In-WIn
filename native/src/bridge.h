// Host side of the IPAShim bridge (`svc #0x1338`, operation in x16).
// The bridge carries only display configuration, frame data, GPU commands and
// input events between the guest replacement layer and the host; it never
// carries Objective-C objects. Unknown operations stop the guest.
#pragma once

#include <cstdint>

namespace ipa {

class Cpu;

constexpr uint32_t kBridgeSvc = 0x1338;
constexpr uint64_t kBridgeAbiVersion = 3;

void bridge_call(Cpu& cpu);

}  // namespace ipa
