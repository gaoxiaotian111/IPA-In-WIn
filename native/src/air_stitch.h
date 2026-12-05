#pragma once
#include "air_module.h"

namespace ipa::air {
// The serialized graph contains no guest pointers. Function bodies and type
// information come from the original library's AIR, not from function names.
struct StitchInput {
    enum Kind { Node, GridPosition, Buffer, Texture, Sampler } kind = Node;
    uint32_t index = 0;
    uint64_t offset = 0;
    bool dereference = false;
};
struct StitchNode {
    uint32_t module = 0;
    std::string function;
    std::vector<StitchInput> arguments;
    std::vector<uint32_t> dependencies;
    bool early_return = false;
};
// Constructs an ordinary AIR kernel, preserving data and control dependencies.
// Invalid graphs are rejected before translation or GPU submission.
Module stitch_kernel(const std::string& name, const std::vector<Module>& modules,
                     const std::vector<StitchNode>& nodes);
}
