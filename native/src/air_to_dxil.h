#pragma once
#include "air_module.h"
#include <array>
#include <stdexcept>
#include <string>
#include <vector>

namespace ipa::air {
// One user varying. Rows follow the vertex shader's declaration order, after
// the position, so that both stages agree on the hardware registers.
struct Varying {
    std::string name;  // the Metal attribute, such as user(TEXCOORD0)
    char type = 'f';   // f, i or u
    unsigned components = 4;
    bool operator==(const Varying&) const = default;
};
struct Resource {
    // Attachment: the fragment reads the current colour attachment (framebuffer fetch).
    enum Kind { Buffer, Texture, Sampler, Attachment } kind;
    unsigned slot;
    bool writable = false, comparison = false;
    unsigned dimension = 0; // texture: D3D_SRV_DIMENSION of the declaration
    bool srgb_uav = false;
    bool integer_sampler = false;
    bool operator==(const Resource&) const = default;
};
struct TranslateOptions {
    std::array<unsigned, 3> threadgroup{1, 1, 1};
    bool partial_groups = false;           // dispatchThreads with a partial last threadgroup
    unsigned wave_size = 0;                // SM 6.6 on adapters with selectable wave size
    const std::vector<Varying>* vertex_outputs = nullptr; // required for a fragment function
    bool advanced_texture_ops = false;
};
struct Translation {
    std::string text;    // DXIL as LLVM 3.7 assembly, entry point "main"
    std::string point_geometry; // point-list expansion for a vertex function with [[point_size]]
    bool point_coordinates = false;
    char stage = 0;      // v, p or c
    std::vector<Resource> resources;
    std::vector<Varying> outputs;          // vertex
    bool base_ids = false;                 // vertex: reads base vertex and base instance from b0, space3
    unsigned max_total_threads = 0;        // compute, 0 when the function does not state it
    unsigned shader_minor = 2;
};
// The pipeline cannot be made by Metal either, such as a missing varying.
struct LinkError : std::runtime_error { using std::runtime_error::runtime_error; };

// Registers: textures t/u space0, buffers t/u space1, samplers s space0,
// colour attachments t space4, constants b0 space3 (compute: grid size in
// threads; vertex: base vertex and base instance).
// Throws std::runtime_error naming the construct that is not supported.
Translation translate(Module& module, const TranslateOptions& options);
char stage_of(const Module& module); // v, p or c
std::vector<Varying> vertex_outputs(Module& module);
std::vector<Varying> fragment_inputs(Module& module);
} // namespace ipa::air
