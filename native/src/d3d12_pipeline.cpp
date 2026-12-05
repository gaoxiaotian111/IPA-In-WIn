#include "d3d12_metal.h"
#include <array>
#include <cstdio>
#include <d3d12sdklayers.h>
#include <cstring>
#include <cmath>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <bcrypt.h>

namespace ipa {
namespace {
DXGI_FORMAT vertex_format(uint32_t f) {
    // MTLVertexDescriptor.h. Native IA fetch requires an exact component layout.
    // Three packed 8/16-bit lanes require shader-side unpacking.
    switch (f) {
    case 1: return DXGI_FORMAT_R8G8_UINT;
    case 3: return DXGI_FORMAT_R8G8B8A8_UINT;
    case 4: return DXGI_FORMAT_R8G8_SINT;
    case 6: return DXGI_FORMAT_R8G8B8A8_SINT;
    case 7: return DXGI_FORMAT_R8G8_UNORM;
    case 9: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 10: return DXGI_FORMAT_R8G8_SNORM;
    case 12: return DXGI_FORMAT_R8G8B8A8_SNORM;
    case 13: return DXGI_FORMAT_R16G16_UINT;
    case 15: return DXGI_FORMAT_R16G16B16A16_UINT;
    case 16: return DXGI_FORMAT_R16G16_SINT;
    case 18: return DXGI_FORMAT_R16G16B16A16_SINT;
    case 19: return DXGI_FORMAT_R16G16_UNORM;
    case 21: return DXGI_FORMAT_R16G16B16A16_UNORM;
    case 22: return DXGI_FORMAT_R16G16_SNORM;
    case 24: return DXGI_FORMAT_R16G16B16A16_SNORM;
    case 25: return DXGI_FORMAT_R16G16_FLOAT;
    case 27: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case 28: return DXGI_FORMAT_R32_FLOAT;
    case 29: return DXGI_FORMAT_R32G32_FLOAT;
    case 30: return DXGI_FORMAT_R32G32B32_FLOAT;
    case 31: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case 32: return DXGI_FORMAT_R32_SINT;
    case 33: return DXGI_FORMAT_R32G32_SINT;
    case 34: return DXGI_FORMAT_R32G32B32_SINT;
    case 35: return DXGI_FORMAT_R32G32B32A32_SINT;
    case 36: return DXGI_FORMAT_R32_UINT;
    case 37: return DXGI_FORMAT_R32G32_UINT;
    case 38: return DXGI_FORMAT_R32G32B32_UINT;
    case 39: return DXGI_FORMAT_R32G32B32A32_UINT;
    case 41: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case 42: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case 45: return DXGI_FORMAT_R8_UINT;
    case 46: return DXGI_FORMAT_R8_SINT;
    case 47: return DXGI_FORMAT_R8_UNORM;
    case 48: return DXGI_FORMAT_R8_SNORM;
    case 49: return DXGI_FORMAT_R16_UINT;
    case 50: return DXGI_FORMAT_R16_SINT;
    case 51: return DXGI_FORMAT_R16_UNORM;
    case 52: return DXGI_FORMAT_R16_SNORM;
    case 53: return DXGI_FORMAT_R16_FLOAT;
    default: throw std::invalid_argument("MTLVertexFormat " + std::to_string(f));
    }
}

D3D12_BLEND blend_factor(uint32_t f, bool alpha) {
    // MTLRenderPipeline.h: RGB constant alpha is a distinct blend operation;
    // D3D12_BLEND_BLEND_FACTOR uses the corresponding channel. The encoder
    // needs a replicated blend constant for the RGB BlendAlpha case.
    if (!alpha && (f == 13 || f == 14))
        throw std::invalid_argument("MTLBlendFactorBlendAlpha for RGB");
    constexpr D3D12_BLEND factors[] = {D3D12_BLEND_ZERO, D3D12_BLEND_ONE,
        D3D12_BLEND_SRC_COLOR, D3D12_BLEND_INV_SRC_COLOR, D3D12_BLEND_SRC_ALPHA, D3D12_BLEND_INV_SRC_ALPHA,
        D3D12_BLEND_DEST_COLOR, D3D12_BLEND_INV_DEST_COLOR, D3D12_BLEND_DEST_ALPHA, D3D12_BLEND_INV_DEST_ALPHA,
        D3D12_BLEND_SRC_ALPHA_SAT, D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR,
        D3D12_BLEND_BLEND_FACTOR, D3D12_BLEND_INV_BLEND_FACTOR, D3D12_BLEND_SRC1_COLOR,
        D3D12_BLEND_INV_SRC1_COLOR, D3D12_BLEND_SRC1_ALPHA, D3D12_BLEND_INV_SRC1_ALPHA};
    if (f >= std::size(factors)) throw std::invalid_argument("MTLBlendFactor " + std::to_string(f));
    if (alpha && (f == 2 || f == 3 || f == 6 || f == 7 || f == 15 || f == 16)) f += 2;
    return factors[f];
}

D3D12_BLEND_OP blend_operation(uint32_t op) {
    if (op > 4) throw std::invalid_argument("MTLBlendOperation " + std::to_string(op));
    return D3D12_BLEND_OP(D3D12_BLEND_OP_ADD + op);
}
}

void MetalGraphics::open_pipeline_library(const std::filesystem::path& directory) {
    Ptr<ID3D12Device1> device;
    if (FAILED(device_.As(&device))) return;
    auto cache = std::make_shared<PipelineLibrary>();
    cache->path = directory / L"graphics-pipelines.bin";
    if (std::ifstream in(cache->path, std::ios::binary); in) cache->loaded.assign(std::istreambuf_iterator<char>(in), {});
    auto hr = cache->loaded.empty() ? E_FAIL : device->CreatePipelineLibrary(cache->loaded.data(), cache->loaded.size(), IID_PPV_ARGS(&cache->library));
    if (FAILED(hr)) {
        // D3D12_ERROR_ADAPTER_NOT_FOUND, D3D12_ERROR_DRIVER_VERSION_MISMATCH or damaged bytes: start again.
        cache->loaded.clear();
        if (FAILED(device->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&cache->library)))) return;
    }
    library_ = std::move(cache);
}

HRESULT MetalGraphics::create_graphics_state(const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, std::span<const uint8_t> key,
                                             std::span<const uint8_t> variant, Ptr<ID3D12PipelineState>& state) {
    if (!library_) return device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&state));
    static constexpr char layout[] = "graphics-root-2"; // bump together with initialize_graphics_root
    unsigned char digest[32];
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool named = BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    auto add = [&](const void* data, size_t size) {
        uint64_t length = size;
        named = named && BCryptHashData(hash, reinterpret_cast<PUCHAR>(&length), sizeof length, 0) >= 0 &&
                (!size || BCryptHashData(hash, static_cast<PUCHAR>(const_cast<void*>(data)), ULONG(size), 0) >= 0);
    };
    add(layout, sizeof layout);
    add(key.data(), key.size());
    add(variant.data(), variant.size());
    named = named && BCryptFinishHash(hash, digest, sizeof digest, 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    if (!named) return device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&state));
    std::wstring name;
    for (auto b : digest) { name += L"0123456789abcdef"[b >> 4]; name += L"0123456789abcdef"[b & 15]; }
    {
        std::lock_guard lock(library_->mutex);
        // E_INVALIDARG: no such name, or an entry with a different description.
        if (SUCCEEDED(library_->library->LoadGraphicsPipeline(name.c_str(), &desc, IID_PPV_ARGS(&state)))) return S_OK;
    }
    auto hr = device_->CreateGraphicsPipelineState(&desc, IID_PPV_ARGS(&state));
    if (FAILED(hr)) return hr;
    std::lock_guard lock(library_->mutex);
    if (SUCCEEDED(library_->library->StorePipeline(name.c_str(), state.Get()))) {
        library_->dirty = true;
        library_->changed = std::chrono::steady_clock::now();
    }
    return hr;
}

void MetalGraphics::save_pipeline_library() {
    if (!library_) return;
    {
        std::unique_lock lock(library_->mutex, std::try_to_lock);
        if (!lock || !library_->dirty || library_->saving ||
            std::chrono::steady_clock::now() - library_->changed < std::chrono::seconds(2)) return;
        library_->dirty = false;
        library_->saving = true;
    }
    std::thread([cache = library_] {
        std::vector<uint8_t> bytes;
        {
            std::lock_guard lock(cache->mutex);
            bytes.resize(cache->library->GetSerializedSize());
            if (FAILED(cache->library->Serialize(bytes.data(), bytes.size()))) bytes.clear();
        }
        if (!bytes.empty()) {
            std::error_code ec;
            std::filesystem::create_directories(cache->path.parent_path(), ec);
            auto partial = cache->path;
            partial += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
            std::ofstream out(partial, std::ios::binary);
            out.write(reinterpret_cast<const char*>(bytes.data()), std::streamsize(bytes.size()));
            const bool written = bool(out.flush());
            out.close();
            if (!written || !MoveFileExW(partial.c_str(), cache->path.c_str(), MOVEFILE_REPLACE_EXISTING))
                std::filesystem::remove(partial, ec);
        }
        std::lock_guard lock(cache->mutex);
        cache->saving = false;
    }).detach();
}

void MetalGraphics::initialize_graphics_root() {
    if (graphics_root_) return;
    // msl_to_hlsl emits t/u in space0 for textures, space1 for buffers.
    // Dynamic samplers occupy space0, constexpr samplers space2. Vertex and
    // fragment bindings have independent namespaces in Metal.
    // Translated AIR adds the colour attachments that a fragment function
    // reads (space4) and the base vertex and base instance (b0, space3).
    constexpr D3D12_DESCRIPTOR_RANGE views[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,128,0,0,0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,31,0,1,128},
        {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,128,0,0,159}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV,31,0,1,287},
        {D3D12_DESCRIPTOR_RANGE_TYPE_SRV,8,0,4,318}};
    constexpr D3D12_DESCRIPTOR_RANGE samplers[] = {
        {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,16,0,0,0}, {D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER,16,0,2,16}};
    D3D12_ROOT_PARAMETER tables[6]{};
    for (unsigned i = 0; i < 4; ++i) {
        tables[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        tables[i].DescriptorTable = i % 2 ? D3D12_ROOT_DESCRIPTOR_TABLE{2,samplers} :
                                             D3D12_ROOT_DESCRIPTOR_TABLE{5,views};
        tables[i].ShaderVisibility = i < 2 ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
    }
    tables[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    tables[4].Constants = {0,3,2};
    tables[4].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    tables[5].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    tables[5].Constants = {0,3,2}; // inverse viewport dimensions for point sprites
    tables[5].ShaderVisibility = D3D12_SHADER_VISIBILITY_GEOMETRY;
    D3D12_ROOT_SIGNATURE_DESC desc{6,tables,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    Ptr<ID3DBlob> bytes, error;
    if (FAILED(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&bytes,&error)))
        throw std::runtime_error(error ? static_cast<const char*>(error->GetBufferPointer()) : "Metal graphics root signature");
    if (FAILED(device_->CreateRootSignature(0,bytes->GetBufferPointer(),bytes->GetBufferSize(),IID_PPV_ARGS(&graphics_root_))))
        throw std::runtime_error("CreateRootSignature for Metal graphics stages");
}

uint64_t MetalGraphics::new_pipeline(const IPAMetalPipelineInfo& info) {
    auto vertex = functions_.at(info.vertex);
    auto fragment = info.fragment ? functions_.at(info.fragment) : nullptr;
    if (!vertex->profile.starts_with("vs_") || (fragment && !fragment->profile.starts_with("ps_"))) return 0;
    // Use executable digests instead of temporary MTLLibrary/MTLFunction IDs.
    // The bridge structure is zero initialized before filling descriptor fields.
    auto normalized = info;
    normalized.vertex = normalized.fragment = 0;
    std::vector<uint8_t> key(sizeof(normalized));
    std::memcpy(key.data(), &normalized, sizeof(normalized));
    key.insert(key.end(), vertex->digest.begin(), vertex->digest.end());
    if (fragment) key.insert(key.end(), fragment->digest.begin(), fragment->digest.end());
    // DXIL uses register slots for constexpr samplers. Their filtering and
    // address modes live in Metal metadata and participate in cache identity.
    key.push_back(0);
    key.insert(key.end(), vertex->metadata.begin(), vertex->metadata.end());
    key.push_back(0);
    if (fragment) key.insert(key.end(), fragment->metadata.begin(), fragment->metadata.end());
    if (auto it = pipeline_cache_.find(key); it != pipeline_cache_.end()) {
        if (auto cached = it->second.lock()) {
            auto id = next_handle_++;
            pipelines_.emplace(id, std::move(cached));
            return id;
        }
    }
    initialize_graphics_root();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = graphics_root_.Get();
    desc.VS = {vertex->dxil.data(), vertex->dxil.size()};
    // Disabled rasterization executes the vertex stage. The draw installs
    // an empty scissor so depth and stencil also receive no fragments.
    if (!info.rasterization) fragment.reset();
    else if (fragment) desc.PS = {fragment->dxil.data(), fragment->dxil.size()};
    if (info.topology > 3 || !info.samples) return 0;
    desc.PrimitiveTopologyType = info.topology ? D3D12_PRIMITIVE_TOPOLOGY_TYPE(info.topology) : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    if (fragment && fragment->linkage.point_coordinates) {
        if (vertex->linkage.point_geometry.empty()) throw std::invalid_argument("Metal point coordinates require a vertex point size");
        if (info.topology && desc.PrimitiveTopologyType != D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT) return 0;
        desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
    }
    if (info.rasterization && desc.PrimitiveTopologyType == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT && !vertex->linkage.point_geometry.empty())
        desc.GS = {vertex->linkage.point_geometry.data(), vertex->linkage.point_geometry.size()};
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.RasterizerState.MultisampleEnable = info.samples > 1;
    desc.SampleMask = UINT_MAX;
    desc.SampleDesc = {info.samples,0};
    desc.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    desc.DepthStencilState.FrontFace = desc.DepthStencilState.BackFace = {
        D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_STENCIL_OP_KEEP,D3D12_COMPARISON_FUNC_ALWAYS};
    if (info.depth_format && info.stencil_format && info.stencil_format != info.depth_format)
        throw std::invalid_argument("separate Metal depth/stencil pipeline formats");
    if (info.depth_format || info.stencil_format)
        desc.DSVFormat = texture_format(info.depth_format ? info.depth_format : info.stencil_format);
    desc.BlendState.AlphaToCoverageEnable = info.alpha_to_coverage;
    desc.BlendState.IndependentBlendEnable = TRUE;
    for (unsigned i = 0; i < std::size(info.colors); ++i) {
        const auto& c = info.colors[i];
        if (!c.format) continue;
        desc.NumRenderTargets = i + 1;
        desc.RTVFormats[i] = texture_format(c.format);
        auto& b = desc.BlendState.RenderTarget[i];
        b.BlendEnable = c.blend;
        b.SrcBlend = blend_factor(c.src_rgb,false); b.DestBlend = blend_factor(c.dst_rgb,false);
        b.BlendOp = blend_operation(c.rgb_op);
        b.SrcBlendAlpha = blend_factor(c.src_alpha,true); b.DestBlendAlpha = blend_factor(c.dst_alpha,true);
        b.BlendOpAlpha = blend_operation(c.alpha_op);
        b.LogicOp = D3D12_LOGIC_OP_NOOP;
        b.RenderTargetWriteMask = UINT8(((c.mask & 8)>>3) | ((c.mask & 4)>>1) | ((c.mask & 2)<<1) | ((c.mask & 1)<<3));
        if (c.format == metal_r8_srgb) {
            b.RenderTargetWriteMask &= D3D12_COLOR_WRITE_ENABLE_RED;
            // Metal's R-only destination supplies alpha 1 to the RGB blend.
            const auto red_factor = [](D3D12_BLEND f) {
                if (f == D3D12_BLEND_DEST_ALPHA) return D3D12_BLEND_ONE;
                if (f == D3D12_BLEND_INV_DEST_ALPHA || f == D3D12_BLEND_SRC_ALPHA_SAT) return D3D12_BLEND_ZERO;
                return f;
            };
            b.SrcBlend = red_factor(b.SrcBlend);
            b.DestBlend = red_factor(b.DestBlend);
        }
    }
    std::vector<D3D12_INPUT_ELEMENT_DESC> attributes;
    for (unsigned i = 0; i < std::size(info.attributes); ++i) {
        const auto& a = info.attributes[i];
        if (!a.format) continue;
        if (a.slot >= std::size(info.layouts)) return 0;
        const auto& layout = info.layouts[a.slot];
        if (layout.step > 2) throw std::invalid_argument("MTLVertexStepFunction " + std::to_string(layout.step));
        auto classification = layout.step == 1 ? D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA :
                                                 D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA;
        attributes.push_back({"ATTR",i,vertex_format(a.format),a.slot,a.offset,classification,layout.step == 2 ? layout.rate : 0});
    }
    desc.InputLayout = {attributes.data(), UINT(attributes.size())};
    auto pipeline = std::make_shared<Pipeline>();
    auto hr = create_graphics_state(desc, key, {}, pipeline->state);
    if (FAILED(hr)) {
        Ptr<ID3D12InfoQueue> messages;
        if (SUCCEEDED(device_.As(&messages))) {
            for (UINT64 i = 0; i < messages->GetNumStoredMessagesAllowedByRetrievalFilter(); ++i) {
                SIZE_T size = 0;
                if (FAILED(messages->GetMessage(i, nullptr, &size)) || !size) continue;
                std::vector<uint8_t> bytes(size);
                auto* m = reinterpret_cast<D3D12_MESSAGE*>(bytes.data());
                if (SUCCEEDED(messages->GetMessage(i, m, &size)))
                    std::fprintf(stderr, "[D3D12] %s\n", m->pDescription);
            }
            messages->ClearStoredMessages();
        }
        if (hr == E_INVALIDARG) return 0;
    }
    if (FAILED(hr)) throw std::runtime_error("CreateGraphicsPipelineState HRESULT " + std::to_string(uint32_t(hr)));
    pipeline->info = info;
    pipeline->vertex = std::move(vertex);
    pipeline->fragment = std::move(fragment);
    pipeline->attributes = std::move(attributes);
    pipeline->base = desc;
    pipeline->base.InputLayout.pInputElementDescs = pipeline->attributes.data();
    pipeline->key = std::move(key);
    pipeline_cache_[pipeline->key] = pipeline;
    auto id = next_handle_++;
    pipelines_.emplace(id, std::move(pipeline));
    return id;
}
ID3D12PipelineState* MetalGraphics::draw_state(Pipeline& p, const IPAMetalDraw& d, D3D12_PRIMITIVE_TOPOLOGY_TYPE topology) {
    if (p.info.topology && p.base.PrimitiveTopologyType != topology)
        throw std::invalid_argument("Metal primitive topology does not match the render pipeline");
    if (d.cull > 2 || d.winding > 1) throw std::invalid_argument("Metal cull mode or front-facing winding");
    if (d.clip_mode > 1 || d.fill_mode > 1) throw std::invalid_argument("Metal depth clip or triangle fill mode");
    if (!std::isfinite(d.depth_bias) || !std::isfinite(d.slope_scale) || !std::isfinite(d.bias_clamp) ||
        double(d.depth_bias) < INT32_MIN || double(d.depth_bias) > INT32_MAX)
        throw std::invalid_argument("Metal depth bias requires finite parameters and a representable D3D12 constant bias");
    if (topology == p.base.PrimitiveTopologyType && !d.cull && !d.winding && !d.depth_state && !d.fill_mode &&
        !d.clip_mode && !d.depth_bias && !d.slope_scale && !d.bias_clamp) return p.state.Get();
    auto desc = p.base;
    desc.PrimitiveTopologyType = topology;
    const auto& geometry = p.vertex->linkage.point_geometry;
    const bool sprite = p.info.rasterization && topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT && !geometry.empty();
    if (p.fragment && p.fragment->linkage.point_coordinates && !sprite)
        throw std::invalid_argument("Metal point coordinates on non-point primitive");
    desc.GS = sprite ? D3D12_SHADER_BYTECODE{geometry.data(),geometry.size()} : D3D12_SHADER_BYTECODE{};
    desc.RasterizerState.CullMode = sprite ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE(D3D12_CULL_MODE_NONE + d.cull);
    desc.RasterizerState.FrontCounterClockwise = d.winding;
    desc.RasterizerState.FillMode = d.fill_mode && !sprite ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.DepthClipEnable = !d.clip_mode;
    desc.RasterizerState.DepthBias = INT(std::lround(d.depth_bias)); // in units of the smallest depth step
    desc.RasterizerState.SlopeScaledDepthBias = d.slope_scale;
    desc.RasterizerState.DepthBiasClamp = d.bias_clamp;
    if (d.depth_state) {
        const auto& s = depth_states_.at(d.depth_state);
        if (s.StencilEnable && (s.FrontFace.StencilReadMask != s.BackFace.StencilReadMask ||
                               s.FrontFace.StencilWriteMask != s.BackFace.StencilWriteMask))
            throw std::invalid_argument("Metal per-face stencil read/write masks");
        auto copy_face = [](const D3D12_DEPTH_STENCILOP_DESC1& f) {
            return D3D12_DEPTH_STENCILOP_DESC{f.StencilFailOp, f.StencilDepthFailOp, f.StencilPassOp, f.StencilFunc};
        };
        desc.DepthStencilState = {s.DepthEnable,s.DepthWriteMask,s.DepthFunc,s.StencilEnable,
            s.FrontFace.StencilReadMask,s.FrontFace.StencilWriteMask,copy_face(s.FrontFace),copy_face(s.BackFace)};
    }
    std::vector<uint8_t> key{uint8_t(topology)};
    const auto* raster = reinterpret_cast<const uint8_t*>(&desc.RasterizerState);
    key.insert(key.end(), raster, raster + sizeof(desc.RasterizerState));
    const auto* state = reinterpret_cast<const uint8_t*>(&desc.DepthStencilState);
    key.insert(key.end(),state,state+sizeof(desc.DepthStencilState));
    if (auto it = p.variants.find(key); it != p.variants.end()) return it->second.Get();
    Ptr<ID3D12PipelineState> variant;
    if (FAILED(create_graphics_state(desc, p.key, key, variant)))
        throw std::runtime_error("CreateGraphicsPipelineState for Metal depth, winding and primitive topology");
    return p.variants.emplace(std::move(key),std::move(variant)).first->second.Get();
}
} // namespace ipa
