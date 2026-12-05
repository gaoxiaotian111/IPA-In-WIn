#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "d3d12_metal.h"
#include "render_window.h"
#include "astc.h"
#include "etc.h"
#include "guest_memory.h"
#include "PVRTDecompress.h"
#include <algorithm>
#include <bit>
#include <set>
#include <cmath>
#include <dxgi1_4.h>
#include <pix.h>
#include <wrl/wrappers/corewrappers.h>
#include <cstring>
#include <cstdio>
#include <numeric>
#include <optional>
#include <sstream>
#include <stdexcept>

namespace ipa {
namespace {
using Microsoft::WRL::ComPtr;
void check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) {
        char code[12];
        std::snprintf(code, sizeof(code), "%#lx", static_cast<unsigned long>(hr));
        throw std::runtime_error(std::string(operation) + " failed " + code);
    }
}
ComPtr<ID3D12CommandQueue> create_queue(ID3D12Device* device) {
    D3D12_COMMAND_QUEUE_DESC desc{};
    desc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    check(device->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)), "CreateCommandQueue");
    return queue;
}
D3D12_HEAP_PROPERTIES heap(D3D12_HEAP_TYPE type) {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = type;
    props.CreationNodeMask = props.VisibleNodeMask = 1;
    return props;
}
struct Submission {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> list;
    ComPtr<ID3D12Fence> fence;
    Microsoft::WRL::Wrappers::Event event;
    UINT64 value = 0;
    explicit Submission(ID3D12Device* device) {
        check(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)), "CreateCommandAllocator");
        check(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(), nullptr, IID_PPV_ARGS(&list)), "CreateCommandList");
        check(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)), "CreateFence");
        event.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!event.IsValid()) check(HRESULT_FROM_WIN32(GetLastError()), "CreateEvent");
    }
    void restart() { // after wait()
        check(allocator->Reset(), "Reset command allocator");
        check(list->Reset(allocator.Get(), nullptr), "Reset command list");
    }
    void transition(ID3D12Resource* resource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after,
                    UINT subresource = 0) {
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Transition = {resource, subresource, before, after};
        list->ResourceBarrier(1, &barrier);
    }
    void schedule(ID3D12CommandQueue* queue) {
        check(list->Close(), "CloseCommandList");
        ID3D12CommandList* lists[] = {list.Get()};
        queue->ExecuteCommandLists(1, lists);
        check(queue->Signal(fence.Get(), ++value), "Signal");
    }
    void wait() {
        const auto completed = fence->GetCompletedValue();
        if (completed == UINT64_MAX) throw std::runtime_error("D3D12 device removed");
        if (completed >= value) return;
        check(fence->SetEventOnCompletion(value, event.Get()), "SetEventOnCompletion");
        if (WaitForSingleObject(event.Get(), 10000) != WAIT_OBJECT_0 || fence->GetCompletedValue() != value)
            throw std::runtime_error("D3D12 command submission did not complete");
    }
    void execute(ID3D12CommandQueue* queue) {
        schedule(queue);
        wait();
    }
};
}

static ComPtr<ID3D12Resource> transfer_buffer(ID3D12Device* device, UINT64 size, bool upload);

// Upload memory of one command list: the GPU reads small shared buffers here.
struct UploadArena {
    static constexpr UINT64 chunk_bytes = 2 * 1024 * 1024;
    struct Chunk { ComPtr<ID3D12Resource> resource; uint8_t* data; UINT64 size; };
    std::vector<Chunk> chunks;
    size_t current = 0;
    UINT64 used = 0;
    UINT64 total() const { UINT64 bytes = used; for (size_t i = 0; i < current; ++i) bytes += chunks[i].size; return bytes; }
    struct Slice { ID3D12Resource* resource; UINT64 offset; uint8_t* data; };
    Slice allocate(ID3D12Device* device, UINT64 size, UINT64 alignment) {
        for (;; ++current, used = 0) {
            if (current == chunks.size()) {
                const UINT64 bytes = std::max(chunk_bytes, (size + alignment + 0xffff) & ~UINT64(0xffff));
                Chunk chunk{transfer_buffer(device, bytes, true), nullptr, bytes};
                D3D12_RANGE none{};
                check(chunk.resource->Map(0, &none, reinterpret_cast<void**>(&chunk.data)), "Map upload memory");
                chunks.push_back(std::move(chunk));
            }
            auto& chunk = chunks[current];
            const UINT64 offset = (used + alignment - 1) / alignment * alignment;
            if (offset <= chunk.size && size <= chunk.size - offset) {
                used = offset + size;
                return {chunk.resource.Get(), offset, chunk.data + offset};
            }
        }
    }
    void restart() {
        std::erase_if(chunks, [](const Chunk& c) { return c.size > 16 * chunk_bytes; }); // one-off uploads
        current = 0;
        used = 0;
    }
};

struct MetalGraphics::PendingCommands {
    Submission commands;
    struct Download { Ptr<ID3D12Resource> staging; UINT64 address, length, offset = 0; };
    static constexpr UINT queries_per_heap = 256;
    std::vector<ComPtr<ID3D12QueryHeap>> queries; // kept for the next command list
    struct Visible { UINT index; uint64_t buffer, offset; bool counting; };
    std::vector<Visible> visible;
    ComPtr<ID3D12Resource> visible_values;
    std::vector<Download> downloads;
    UploadArena uploads;
    struct Uploaded { uint64_t handle; unsigned stride; ID3D12Resource* resource; UINT64 offset; };
    std::vector<Uploaded> uploaded;
    std::vector<uint64_t> written; // shared buffers this list writes: used through their own resource
    std::vector<Ptr<ID3D12Resource>> temporaries;
    DescriptorTables tables;
    GuestMemory* memory = nullptr;
    ID3D12CommandQueue* queue = nullptr; // set for a guest command buffer
    double started = 0; // of an earlier part of the same command buffer
    ComPtr<ID3D12QueryHeap> stamps; // first and last moment on the GPU
    ComPtr<ID3D12Resource> stamp_values;
    explicit PendingCommands(ID3D12Device* device) : commands(device) {}
    void begin_visibility(ID3D12Device* device, uint64_t buffer, uint64_t offset, bool counting) {
        const UINT index = UINT(visible.size());
        if (index / queries_per_heap == queries.size()) {
            D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_OCCLUSION, queries_per_heap, 0};
            ComPtr<ID3D12QueryHeap> heap;
            check(device->CreateQueryHeap(&desc, IID_PPV_ARGS(&heap)), "Create visibility queries");
            queries.push_back(std::move(heap));
        }
        visible.push_back({index, buffer, offset, counting});
        commands.list->BeginQuery(queries[index / queries_per_heap].Get(), counting ? D3D12_QUERY_TYPE_OCCLUSION : D3D12_QUERY_TYPE_BINARY_OCCLUSION, index % queries_per_heap);
    }
    void end_visibility() {
        const auto& v = visible.back();
        commands.list->EndQuery(queries[v.index / queries_per_heap].Get(), v.counting ? D3D12_QUERY_TYPE_OCCLUSION : D3D12_QUERY_TYPE_BINARY_OCCLUSION, v.index % queries_per_heap);
    }
    void stamp(unsigned which, ID3D12Device* device) {
        if (!stamps) {
            D3D12_QUERY_HEAP_DESC desc{D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 2, 0};
            check(device->CreateQueryHeap(&desc, IID_PPV_ARGS(&stamps)), "CreateQueryHeap");
            stamp_values = transfer_buffer(device, 2 * sizeof(UINT64), false);
        }
        commands.list->EndQuery(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, which);
        if (which) commands.list->ResolveQueryData(stamps.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, stamp_values.Get(), 0);
    }
    GpuTimes times() { // after the fence
        UINT64 frequency, gpu, cpu, *data;
        LARGE_INTEGER cpu_frequency;
        check(queue->GetTimestampFrequency(&frequency), "GetTimestampFrequency");
        check(queue->GetClockCalibration(&gpu, &cpu), "GetClockCalibration");
        QueryPerformanceFrequency(&cpu_frequency); // the counter behind Cpu::GetCNTPCT
        const D3D12_RANGE range{0, 2 * sizeof(UINT64)}, none{};
        check(stamp_values->Map(0, &range, reinterpret_cast<void**>(&data)), "Map timestamps");
        const auto seconds = [&](UINT64 at) {
            return double(cpu) / double(cpu_frequency.QuadPart) - double(INT64(gpu - at)) / double(frequency);
        };
        const GpuTimes result{started ? started : seconds(data[0]), seconds(data[1])};
        stamp_values->Unmap(0, &none);
        return result;
    }
    void restart() {
        downloads.clear();
        uploads.restart();
        uploaded.clear();
        written.clear();
        visible.clear();
        visible_values.Reset();
        queue = nullptr;
        started = 0;
        temporaries.clear();
        tables.restart();
        commands.restart();
    }
};

// Pagefile-backed memory that the guest and the GPU address at the same time
// (ID3D12Device3::OpenExistingHeapFromFileMapping).
struct MetalGraphics::Section {
    HANDLE handle = nullptr;
    GuestMemory* memory = nullptr;
    uint64_t address = 0, size = 0;
    ComPtr<ID3D12Heap> heap;
    ~Section() {
        heap.Reset();
        if (address) memory->unmap_section(address, size);
        if (handle) CloseHandle(handle);
    }
};

MetalGraphics::~MetalGraphics() {
    // Guest threads may exit between scheduling and completion. Retain
    // allocators and staging heaps until the queue has consumed their lists.
    for (auto& [ticket, pending] : pending_) {
        try { pending->commands.wait(); }
        catch (const std::exception& e) { std::fprintf(stderr, "[Metal] shutdown fence: %s\n", e.what()); }
    }
}

MetalGraphics::MetalGraphics() {
    device_ = D3D12Surface::create_device();
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 waves{};
    if (SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &waves, sizeof(waves))) && waves.WaveOps) {
        if (waves.WaveLaneCountMin == waves.WaveLaneCountMax) {
            compute_width_ = waves.WaveLaneCountMin;
        } else {
            // SM 6.6 WaveSize constrains every dispatch variant to the width
            // reported by MTLComputePipelineState, including on variable-width GPUs.
            D3D12_FEATURE_DATA_SHADER_MODEL model{D3D_SHADER_MODEL_6_6};
            if (SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &model, sizeof(model))) &&
                model.HighestShaderModel >= D3D_SHADER_MODEL_6_6) {
                required_wave_size_ = waves.WaveLaneCountMin;
                compute_width_ = required_wave_size_;
            }
        }
    }
    D3D12_FEATURE_DATA_GPU_VIRTUAL_ADDRESS_SUPPORT addresses{};
    check(device_->CheckFeatureSupport(D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT, &addresses, sizeof(addresses)),
          "D3D12_FEATURE_GPU_VIRTUAL_ADDRESS_SUPPORT");
    // Each buffer must fit in the adapter's per-resource VA and be usable
    // as one D3D12_VERTEX_BUFFER_VIEW (SizeInBytes is a UINT).
    max_buffer_length_ = addresses.MaxGPUVirtualAddressBitsPerResource >= 32
        ? UINT32_MAX : uint64_t(1) << addresses.MaxGPUVirtualAddressBitsPerResource;
    D3D12_FEATURE_DATA_D3D12_OPTIONS19 filter_options{};
    D3D12_FEATURE_DATA_D3D12_OPTIONS14 texture_options{};
    D3D12_FEATURE_DATA_SHADER_MODEL integer_model{D3D_SHADER_MODEL_6_7};
    advanced_texture_ops_ = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS14, &texture_options, sizeof(texture_options))) &&
        texture_options.AdvancedTextureOpsSupported &&
        SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &integer_model, sizeof(integer_model))) &&
        integer_model.HighestShaderModel >= D3D_SHADER_MODEL_6_7;
    anisotropic_point_mip_ = SUCCEEDED(device_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS19,
        &filter_options, sizeof(filter_options))) && filter_options.AnisoFilterWithPointMipSupported;
    Ptr<IDXGIFactory4> factory;
    Ptr<IDXGIAdapter1> adapter;
    DXGI_ADAPTER_DESC1 desc{};
    check(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
    check(factory->EnumAdapterByLuid(device_->GetAdapterLuid(), IID_PPV_ARGS(&adapter)), "EnumAdapterByLuid");
    check(adapter->GetDesc1(&desc), "GetDesc1");
    // DXGI_ADAPTER_DESC1::SharedSystemMemory is the adapter's shared CPU/GPU
    // memory capacity, not current free memory or dedicated video memory.
    shared_memory_size_ = desc.SharedSystemMemory;
    dedicated_memory_size_ = desc.DedicatedVideoMemory;
    char utf8[512];
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, desc.Description, -1, utf8, sizeof(utf8), nullptr, nullptr))
        throw std::runtime_error("invalid DXGI adapter name");
    name_ = utf8;
    read_queue_ = create_queue(device_.Get());
    descriptor_step_[0] = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    descriptor_step_[1] = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
}

uint32_t MetalGraphics::shader_model() const {
    // D3D12_FEATURE_SHADER_MODEL: an older Windows runtime returns E_INVALIDARG
    // for an enum value it does not recognize. The translator uses SM6.2+
    // native 16-bit types; the offline catalog is compiled as high as SM6.8.
    for (unsigned model = D3D_SHADER_MODEL_6_8; model >= D3D_SHADER_MODEL_6_2; --model) {
        D3D12_FEATURE_DATA_SHADER_MODEL query{D3D_SHADER_MODEL(model)};
        auto hr = device_->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &query, sizeof(query));
        if (hr == E_INVALIDARG) continue;
        check(hr, "CheckFeatureSupport shader model");
        if (query.HighestShaderModel >= D3D_SHADER_MODEL_6_2) return query.HighestShaderModel;
        break;
    }
    throw std::runtime_error("MTLDevice runtime compilation requires D3D12 shader model 6.2");
}

uint64_t MetalGraphics::new_queue() {
    const auto id = next_handle_++;
    queues_.emplace(id, create_queue(device_.Get()));
    return id;
}

uint64_t MetalGraphics::new_texture(IPAMetalTextureInfo info) {
    // Original bridge ABI used only single level RGBA/BGRA render targets.
    return create_texture({2, info.pixel_format, info.width, info.height, 1, 1, 1, 1, 4});
}

DXGI_FORMAT MetalGraphics::texture_format(uint32_t format) {
    // MTLPixelFormat.h (iPhoneOS SDK), matched by component layout and transfer function.
    switch (format) {
    case 1: return DXGI_FORMAT_A8_UNORM;
    case 10: return DXGI_FORMAT_R8_UNORM;
    case metal_r8_srgb: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case 12: return DXGI_FORMAT_R8_SNORM;
    case 13: return DXGI_FORMAT_R8_UINT;
    case 14: return DXGI_FORMAT_R8_SINT;
    case 20: return DXGI_FORMAT_R16_UNORM;
    case 22: return DXGI_FORMAT_R16_SNORM;
    case 23: return DXGI_FORMAT_R16_UINT;
    case 24: return DXGI_FORMAT_R16_SINT;
    case 25: return DXGI_FORMAT_R16_FLOAT;
    case 30: return DXGI_FORMAT_R8G8_UNORM;
    case 32: return DXGI_FORMAT_R8G8_SNORM;
    case 33: return DXGI_FORMAT_R8G8_UINT;
    case 34: return DXGI_FORMAT_R8G8_SINT;
    // MTLPixelFormat.h packed 16-bit formats. MoltenVK MVKPixelFormats.mm
    // also maps 40/41/42/43 to Vulkan R5G6B5/R5G5B5A1/R4G4B4A4/A1R5G5B5.
    // DXGI stores alpha in the high bits; re-pack 41 and 42 on CPU transfer.
    case 40: return DXGI_FORMAT_B5G6R5_UNORM;
    case 41: case 43: return DXGI_FORMAT_B5G5R5A1_UNORM;
    case 42: return DXGI_FORMAT_B4G4R4A4_UNORM;
    case 53: return DXGI_FORMAT_R32_UINT;
    case 54: return DXGI_FORMAT_R32_SINT;
    case 55: return DXGI_FORMAT_R32_FLOAT;
    case 60: return DXGI_FORMAT_R16G16_UNORM;
    case 62: return DXGI_FORMAT_R16G16_SNORM;
    case 63: return DXGI_FORMAT_R16G16_UINT;
    case 64: return DXGI_FORMAT_R16G16_SINT;
    case 65: return DXGI_FORMAT_R16G16_FLOAT;
    case 70: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 71: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case 72: return DXGI_FORMAT_R8G8B8A8_SNORM;
    case 73: return DXGI_FORMAT_R8G8B8A8_UINT;
    case 74: return DXGI_FORMAT_R8G8B8A8_SINT;
    case 80: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case 81: return DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    case 90: return DXGI_FORMAT_R10G10B10A2_UNORM;
    case 91: return DXGI_FORMAT_R10G10B10A2_UINT;
    case 92: return DXGI_FORMAT_R11G11B10_FLOAT;
    case 93: return DXGI_FORMAT_R9G9B9E5_SHAREDEXP;
    case 103: return DXGI_FORMAT_R32G32_UINT;
    case 104: return DXGI_FORMAT_R32G32_SINT;
    case 105: return DXGI_FORMAT_R32G32_FLOAT;
    case 110: return DXGI_FORMAT_R16G16B16A16_UNORM;
    case 112: return DXGI_FORMAT_R16G16B16A16_SNORM;
    case 113: return DXGI_FORMAT_R16G16B16A16_UINT;
    case 114: return DXGI_FORMAT_R16G16B16A16_SINT;
    case 115: return DXGI_FORMAT_R16G16B16A16_FLOAT;
    case 123: return DXGI_FORMAT_R32G32B32A32_UINT;
    case 124: return DXGI_FORMAT_R32G32B32A32_SINT;
    case 125: return DXGI_FORMAT_R32G32B32A32_FLOAT;
    case 170: return DXGI_FORMAT_R16_UNORM;
    case 172: return DXGI_FORMAT_R16_SNORM;
    case 174: return DXGI_FORMAT_R16G16_UNORM;
    case 176: return DXGI_FORMAT_R16G16_SNORM;
    case 178: case 180: case 182: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 179: case 181: case 183: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case 130: return DXGI_FORMAT_BC1_UNORM;
    case 131: return DXGI_FORMAT_BC1_UNORM_SRGB;
    case 132: return DXGI_FORMAT_BC2_UNORM;
    case 133: return DXGI_FORMAT_BC2_UNORM_SRGB;
    case 134: return DXGI_FORMAT_BC3_UNORM;
    case 135: return DXGI_FORMAT_BC3_UNORM_SRGB;
    case 140: return DXGI_FORMAT_BC4_UNORM;
    case 141: return DXGI_FORMAT_BC4_SNORM;
    case 142: return DXGI_FORMAT_BC5_UNORM;
    case 143: return DXGI_FORMAT_BC5_SNORM;
    case 150: return DXGI_FORMAT_BC6H_SF16;
    case 151: return DXGI_FORMAT_BC6H_UF16;
    case 152: return DXGI_FORMAT_BC7_UNORM;
    case 153: return DXGI_FORMAT_BC7_UNORM_SRGB;
    // PVRTC1 RGB/RGBA, 2/4 bpp (MTLPixelFormat.h), expand on CPU upload.
    case 160: case 162: case 164: case 166: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case 161: case 163: case 165: case 167: return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    case 250: return DXGI_FORMAT_D16_UNORM;
    case 252: return DXGI_FORMAT_D32_FLOAT;
    case 260: return DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
    default:
        if (const auto astc = astc_format(format))
            return astc->hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : astc->srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
        throw std::invalid_argument("unsupported Metal pixel format " + std::to_string(format));
    }
}

void MetalGraphics::release(uint64_t id) {
    if (auto p = pipelines_.find(id); p != pipelines_.end()) {
        if (p->second.use_count() == 1) pipeline_cache_.erase(p->second->key);
        retire(std::move(p->second));
        pipelines_.erase(p);
        return;
    }
    // A heap range is free for later allocations at once (MTLHeap.h). The
    // D3D12 objects stay until the submissions before this point have ended.
    const auto free_range = [&](std::shared_ptr<Placement>& placement) {
        if (!placement) return;
        auto owner = placement->owner;
        placement.reset();
        retire(std::move(owner));
    };
    if (auto t = textures_.find(id); t != textures_.end()) {
        auto texture = std::move(t->second);
        textures_.erase(t);
        free_range(texture.placement);
        retire(std::move(texture));
        return;
    }
    if (auto b = buffers_.find(id); b != buffers_.end()) {
        auto buffer = std::move(b->second);
        buffers_.erase(b);
        free_range(buffer.placement);
        if (buffer.resource || buffer.mapped) retire(std::move(buffer));
        return;
    }
    if (auto h = heaps_.find(id); h != heaps_.end()) {
        retire(std::move(h->second));
        heaps_.erase(h);
        return;
    }
    if (auto f = functions_.find(id); f != functions_.end()) {
        retire(std::move(f->second));
        functions_.erase(f);
        return;
    }
    if (!queues_.erase(id) && !layers_.erase(id) && !samplers_.erase(id) && !depth_states_.erase(id) &&
        !libraries_.erase(id))
        throw std::invalid_argument("unknown Metal resource handle");
}

uint64_t MetalGraphics::new_function(std::string name, std::string profile, std::string metadata,
                                     std::string digest, std::vector<uint8_t> dxil, std::vector<MetalShaderBinding> bindings,
                                     MetalVertexInterface linkage) {
    if (digest.size() != 64) throw std::invalid_argument("Metal compiler DXIL digest");
    auto id = next_handle_++;
    functions_.emplace(id, std::make_shared<Function>(Function{std::move(name), std::move(profile),
                       std::move(metadata), std::move(digest), std::move(dxil), std::move(bindings), std::move(linkage)}));
    return id;
}

uint64_t MetalGraphics::new_library(std::shared_ptr<const MetalLibrary> library) {
    const auto id = next_handle_++;
    libraries_.emplace(id, std::move(library));
    return id;
}

static D3D12_COMPARISON_FUNC compare(uint32_t value) {
    // MTLSampler.h / MTLDepthStencil.h enumerate Never..Always from zero.
    if (value > 7) throw std::invalid_argument("MTLCompareFunction " + std::to_string(value));
    return D3D12_COMPARISON_FUNC(D3D12_COMPARISON_FUNC_NEVER + value);
}

uint64_t MetalGraphics::new_sampler(const IPAMetalSamplerInfo& s) {
    if (s.min_filter > 1 || s.mag_filter > 1 || s.mip_filter > 2 || !s.anisotropy || s.anisotropy > 16 ||
        s.border > 2 || std::isnan(s.lod_min) || std::isnan(s.lod_max) || s.lod_min > s.lod_max)
        throw std::invalid_argument("MTLSamplerDescriptor filter, border, anisotropy or LOD range");
    for (auto address : s.address)
        if (address > 5) throw std::invalid_argument("MTLSamplerAddressMode " + std::to_string(address));
    // MTLSampler.h specifies minification, magnification, mip selection and
    // maximum anisotropy independently. This immutable state can be created
    // and labelled even when its particular combination needs shader lowering.
    auto id = next_handle_++;
    samplers_.emplace(id, Sampler{s, {}});
    return id;
}

MetalGraphics::Ptr<ID3D12DescriptorHeap> MetalGraphics::sampler_descriptors(uint64_t id, bool integer) {
    auto& sampler = samplers_.at(id);
    const auto& s = sampler.info;
    if (integer) {
        if (s.min_filter || s.mag_filter || s.mip_filter == 2 || s.anisotropy != 1)
            throw std::invalid_argument("Metal integer texture sampling requires point filtering");
        for (auto address : s.address)
            if (address >= 4) throw std::invalid_argument("Metal integer sampler border color is not implemented");
    }
    if (sampler.descriptors) return sampler.descriptors;
    if (s.anisotropy > 1 && (!s.min_filter || !s.mag_filter || (s.mip_filter == 1 && !anisotropic_point_mip_)))
        throw std::invalid_argument("Metal sampler requires shader filtering: min=" + std::to_string(s.min_filter) +
            " mag=" + std::to_string(s.mag_filter) + " mip=" + std::to_string(s.mip_filter) +
            " maxAnisotropy=" + std::to_string(s.anisotropy));
    static constexpr D3D12_TEXTURE_ADDRESS_MODE addresses[] = {D3D12_TEXTURE_ADDRESS_MODE_CLAMP,
        D3D12_TEXTURE_ADDRESS_MODE_MIRROR_ONCE, D3D12_TEXTURE_ADDRESS_MODE_WRAP, D3D12_TEXTURE_ADDRESS_MODE_MIRROR,
        D3D12_TEXTURE_ADDRESS_MODE_BORDER, D3D12_TEXTURE_ADDRESS_MODE_BORDER};
    bool zero = false, border = false;
    for (auto address : s.address) {
        zero |= address == 4;
        border |= address == 5;
    }
    if (border && zero) throw std::invalid_argument("MTLSampler mixed ClampToZero and ClampToBorderColor");
    D3D12_SAMPLER_DESC desc{};
    desc.AddressU = addresses[s.address[0]];
    desc.AddressV = addresses[s.address[1]];
    desc.AddressW = addresses[s.address[2]];
    desc.MaxAnisotropy = s.anisotropy;
    desc.ComparisonFunc = compare(s.compare);
    desc.MinLOD = s.mip_filter ? s.lod_min : 0;
    desc.MaxLOD = s.mip_filter ? s.lod_max : 0;
    if (border && s.border == 2) std::fill_n(desc.BorderColor, 4, 1.0f);
    if (border && s.border == 1) desc.BorderColor[3] = 1.0f;
    // Keep separate descriptors for sample/sample_compare and, for ClampToZero,
    // the texture's alpha presence (MTLSampler.h specifies opaque zero for
    // textures without an alpha channel). Select at shader binding time.
    D3D12_DESCRIPTOR_HEAP_DESC views{};
    views.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    views.NumDescriptors = 4;
    Ptr<ID3D12DescriptorHeap> samplers;
    check(device_->CreateDescriptorHeap(&views, IID_PPV_ARGS(&samplers)), "Create MTLSampler descriptor heap");
    auto handle = samplers->GetCPUDescriptorHandleForHeapStart();
    for (unsigned i = 0; i < 4; ++i) {
        auto reduction = (i & 1) ? D3D12_FILTER_REDUCTION_TYPE_COMPARISON : D3D12_FILTER_REDUCTION_TYPE_STANDARD;
        if (s.anisotropy == 1) desc.Filter = D3D12_ENCODE_BASIC_FILTER(s.min_filter, s.mag_filter, s.mip_filter == 2, reduction);
        else if (s.mip_filter == 1) desc.Filter = D3D12_ENCODE_MIN_MAG_ANISOTROPIC_MIP_POINT_FILTER(reduction);
        else desc.Filter = D3D12_ENCODE_ANISOTROPIC_FILTER(reduction);
        if (zero) desc.BorderColor[3] = i >= 2 ? 1.0f : 0.0f;
        device_->CreateSampler(&desc, handle);
        handle.ptr += device_->GetDescriptorHandleIncrementSize(views.Type);
    }
    sampler.descriptors = std::move(samplers);
    return sampler.descriptors;
}

static D3D12_DEPTH_STENCILOP_DESC1 stencil_face(const IPAMetalStencilFace& f) {
    auto op = [](uint32_t value) {
        if (value > 7) throw std::invalid_argument("MTLStencilOperation " + std::to_string(value));
        return D3D12_STENCIL_OP(D3D12_STENCIL_OP_KEEP + value);
    };
    return {op(f.stencil_fail), op(f.depth_fail), op(f.pass), compare(f.compare), UINT8(f.read_mask), UINT8(f.write_mask)};
}
uint64_t MetalGraphics::new_depth_stencil(const IPAMetalDepthInfo& s) {
    D3D12_DEPTH_STENCIL_DESC2 desc{};
    desc.DepthFunc = compare(s.compare);
    desc.DepthWriteMask = s.write ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    desc.DepthEnable = s.write || desc.DepthFunc != D3D12_COMPARISON_FUNC_ALWAYS;
    desc.FrontFace = stencil_face(s.front);
    desc.BackFace = stencil_face(s.back);
    auto active = [](const D3D12_DEPTH_STENCILOP_DESC1& f) {
        return f.StencilFunc != D3D12_COMPARISON_FUNC_ALWAYS || f.StencilFailOp != D3D12_STENCIL_OP_KEEP ||
               f.StencilDepthFailOp != D3D12_STENCIL_OP_KEEP || f.StencilPassOp != D3D12_STENCIL_OP_KEEP;
    };
    desc.StencilEnable = active(desc.FrontFace) || active(desc.BackFace);
    auto id = next_handle_++;
    depth_states_.emplace(id, desc);
    return id;
}

static D3D12_RESOURCE_DESC buffer_desc(uint64_t size) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    desc.Width = (size + 15) & ~UINT64(15); // raw views cover whole words
    desc.DepthOrArraySize = desc.Height = desc.MipLevels = desc.SampleDesc.Count = 1;
    return desc;
}

IPAMetalAllocation MetalGraphics::allocation_info(const D3D12_RESOURCE_DESC& desc) {
    auto layout = device_->GetResourceAllocationInfo(0, 1, &desc);
    if (layout.SizeInBytes == UINT64_MAX || !layout.SizeInBytes || !std::has_single_bit(layout.Alignment))
        throw std::invalid_argument("GetResourceAllocationInfo rejected Metal resource layout");
    return {layout.SizeInBytes, layout.Alignment};
}
IPAMetalAllocation MetalGraphics::texture_layout(const IPAMetalTextureDescriptor& info) {
    return allocation_info(texture_desc(info));
}
IPAMetalAllocation MetalGraphics::buffer_layout(uint64_t size) {
    auto desc = buffer_desc(size);
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return allocation_info(desc);
}

uint64_t MetalGraphics::new_heap(uint64_t size) {
    constexpr uint64_t alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    if (!size || size > UINT64_MAX - (alignment-1)) return 0;
    D3D12_HEAP_DESC desc{};
    desc.Properties = heap(D3D12_HEAP_TYPE_DEFAULT);
    desc.Alignment = alignment;
    desc.SizeInBytes = (size + alignment-1) & ~(alignment-1);
    auto object = std::make_shared<MetalHeap>();
    auto hr = device_->CreateHeap(&desc, IID_PPV_ARGS(&object->resource));
    if (hr == E_OUTOFMEMORY) return 0;
    check(hr, "Create MTLHeap");
    auto id = next_handle_++;
    heaps_.emplace(id, std::move(object));
    return id;
}

// For automatic heaps, return the first usable offset and the largest
// aligned free span. Both allocation and maxAvailableSize use the same gaps.
struct HeapSpace { uint64_t offset = UINT64_MAX, largest = 0; };
static HeapSpace heap_space(const std::map<uint64_t,uint64_t>& used, uint64_t size, uint64_t align, uint64_t needed) {
    if (!align) align = 1; // MTLHeap.h permits zero alignment.
    if (!std::has_single_bit(align)) throw std::invalid_argument("MTLHeap alignment must be a power of two");
    HeapSpace result;
    uint64_t cursor = 0;
    auto gap = [&](uint64_t end) {
        if (cursor > UINT64_MAX - (align-1)) return;
        uint64_t begin = (cursor + align-1) & ~(align-1);
        if (end < begin) return;
        result.largest = std::max(result.largest, end-begin);
        if (result.offset == UINT64_MAX && end-begin >= needed) result.offset = begin;
    };
    for (auto [start, length] : used) {
        gap(start);
        cursor = start+length;
    }
    gap(size);
    return result;
}

uint64_t MetalGraphics::heap_metric(uint64_t id, uint64_t kind, uint64_t alignment) {
    const auto& h = *heaps_.at(id);
    auto size = h.resource->GetDesc().SizeInBytes;
    if (kind == IPAMetalHeapSize) return size;
    if (kind == IPAMetalHeapLargest) return heap_space(h.ranges, size, alignment, 1).largest;
    if (kind != IPAMetalHeapUsed) throw std::invalid_argument("unknown MTLHeap query");
    uint64_t used = 0;
    for (auto [offset, length] : h.ranges) used += length;
    return used;
}

ComPtr<ID3D12Resource> MetalGraphics::allocate_resource(const D3D12_RESOURCE_DESC& desc, uint64_t heap_id,
                                                        std::shared_ptr<Placement>& lease) {
    ComPtr<ID3D12Resource> resource;
    if (!heap_id) {
        auto props = heap(D3D12_HEAP_TYPE_DEFAULT);
        auto hr = device_->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
                                                    nullptr, IID_PPV_ARGS(&resource));
        if (hr == E_OUTOFMEMORY) return {};
        check(hr, "Create Metal committed resource");
        return resource;
    }
    const auto& h = heaps_.at(heap_id);
    auto alloc = allocation_info(desc);
    auto gap = heap_space(h->ranges, h->resource->GetDesc().SizeInBytes, alloc.align, alloc.size);
    if (gap.offset == UINT64_MAX) return {};
    auto hr = device_->CreatePlacedResource(h->resource.Get(), gap.offset, &desc, D3D12_RESOURCE_STATE_COMMON,
                                            nullptr, IID_PPV_ARGS(&resource));
    if (hr == E_OUTOFMEMORY) return {};
    check(hr, "Create MTLHeap placed resource");
    lease = std::make_shared<Placement>();
    lease->owner = h;
    lease->offset = gap.offset;
    h->ranges.emplace(gap.offset, alloc.size);
    lease->reserved = true;
    return resource;
}

// D3D12 CreatePlacedResource, "Simple model": activate with an aliasing barrier.
// RT/DS storage also requires initialization. Recorded in the first command
// list that uses the resource, in front of that use.
void MetalGraphics::activate(ID3D12GraphicsCommandList* list, ID3D12Resource* resource, bool& pending) {
    if (!pending) return;
    pending = false;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
    barrier.Aliasing.pResourceAfter = resource;
    list->ResourceBarrier(1, &barrier);
    const auto flags = resource->GetDesc().Flags;
    if (!(flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL))) return;
    barrier = {};
    barrier.Transition = {resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_COMMON,
        (flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RENDER_TARGET};
    list->ResourceBarrier(1, &barrier);
    list->DiscardResource(resource, nullptr);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    list->ResourceBarrier(1, &barrier);
}

void MetalGraphics::make_aliasable(uint64_t id) {
    auto it = buffers_.find(id);
    auto p = it != buffers_.end() ? it->second.placement : textures_.at(id).placement;
    if (!p) throw std::invalid_argument("makeAliasable on a non-heap resource");
    if (p->reserved) {
        p->owner->ranges.erase(p->offset);
        p->reserved = false;
    }
}

void MetalGraphics::discard(uint64_t id, GuestMemory& mem) {
    // The guest no longer relies on the bytes. Recreate independent backing
    // so CPU data and GPU data are discarded together, without a fabricated
    // successful discard of an aliased range or sparse heap.
    if (auto it = textures_.find(id); it != textures_.end()) {
        if (it->second.placement) throw std::invalid_argument("MTLTexture purgeable Empty for a heap suballocation");
        if (it->second.shared.use_count() > 1) return; // views keep the storage; its contents are undefined now
        auto replacement = create_texture(it->second.descriptor);
        if (!replacement) throw std::runtime_error("MTLTexture discard reallocation");
        retire(std::move(it->second));
        it->second = std::move(textures_.at(replacement));
        textures_.erase(replacement);
        return;
    }
    if (auto it = buffers_.find(id); it != buffers_.end()) {
        auto& b = it->second;
        if (b.placement) throw std::invalid_argument("MTLBuffer purgeable Empty for a heap suballocation");
        if (b.shared_address) {
            static constexpr uint8_t zero[4096]{};
            for (uint64_t offset = 0; offset < b.length; offset += sizeof zero)
                if (!mem.write(b.shared_address+offset, zero, std::min<uint64_t>(sizeof zero, b.length-offset)))
                    throw std::invalid_argument("MTLBuffer discard inaccessible shared contents");
            return;
        }
        auto replacement = new_buffer(b.length, 0, 0, mem);
        if (!replacement) throw std::runtime_error("MTLBuffer discard reallocation");
        retire(std::move(b));
        b = std::move(buffers_.at(replacement));
        buffers_.erase(replacement);
        return;
    }
    throw std::invalid_argument("MTLHeap setPurgeableState Empty");
}

static ComPtr<ID3D12Resource> transfer_buffer(ID3D12Device* device, UINT64 size, bool upload) {
    auto desc = buffer_desc(size);
    auto props = heap(upload ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK);
    ComPtr<ID3D12Resource> resource;
    check(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc,
        upload ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&resource)), "Create buffer staging resource");
    return resource;
}

static void upload_buffer_bytes(ID3D12Resource* staging, GuestMemory& mem, UINT64 address, UINT64 length, uint8_t value = 0) {
    D3D12_RANGE none{};
    void* mapped;
    check(staging->Map(0, &none, &mapped), "Map upload buffer");
    bool ok = true;
    if (address) ok = mem.read(address, mapped, size_t(length));
    else std::memset(mapped, value, size_t(length));
    staging->Unmap(0, nullptr);
    if (!ok) throw std::invalid_argument("MTLBuffer unreadable upload bytes");
}

uint64_t MetalGraphics::new_buffer(uint64_t length, uint64_t shared_address, uint64_t initial, GuestMemory& mem, uint64_t heap_id) {
    if (length > max_buffer_length_) return 0;
    if (!length || (shared_address && !mem.check(shared_address, length, kProtWrite | kProtRead)))
        throw std::invalid_argument("MTLBuffer length or contents address");
    Buffer buffer{{}, length, shared_address};
    if (!shared_address || heap_id) {
        auto desc = buffer_desc(length);
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        buffer.resource = allocate_resource(desc, heap_id, buffer.placement);
        if (!buffer.resource) return 0;
        buffer.activate = heap_id != 0;
    }
    if (!shared_address && initial) {
        auto& pending = uploads();
        auto& commands = pending.commands;
        const auto staging = pending.uploads.allocate(device_.Get(), length, 16);
        if (!mem.read(initial, staging.data, size_t(length))) throw std::invalid_argument("MTLBuffer unreadable upload bytes");
        activate(commands.list.Get(), buffer.resource.Get(), buffer.activate);
        commands.transition(buffer.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        commands.list->CopyBufferRegion(buffer.resource.Get(), 0, staging.resource, staging.offset, length);
        commands.transition(buffer.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    }
    const auto id = next_handle_++;
    buffers_.emplace(id, std::move(buffer));
    return id;
}

uint64_t MetalGraphics::new_mapped_buffer(uint64_t length, uint64_t& contents, GuestMemory& mem) {
    Ptr<ID3D12Device3> device;
    if (!length || length > (1ull << 30) || FAILED(device_.As(&device))) return 0;
    auto section = std::make_shared<Section>();
    section->memory = &mem;
    const uint64_t size = (length + GuestMemory::kSectionGranularity - 1) & ~(GuestMemory::kSectionGranularity - 1);
    section->handle = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, DWORD(size >> 32), DWORD(size), nullptr);
    if (!section->handle || FAILED(device->OpenExistingHeapFromFileMapping(section->handle, IID_PPV_ARGS(&section->heap)))) return 0;
    auto desc = buffer_desc(size);
    desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER; // required in an existing heap
    Buffer buffer{{}, length, 0};
    if (FAILED(device_->CreatePlacedResource(section->heap.Get(), 0, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                             IID_PPV_ARGS(&buffer.mapped)))) return 0;
    const auto address = mem.map_section(section->handle, size, "metal-buffer");
    if (!address) return 0;
    section->address = *address;
    section->size = size;
    buffer.shared_address = contents = *address;
    buffer.section = std::move(section);
    const auto id = next_handle_++;
    buffers_.emplace(id, std::move(buffer));
    return id;
}

ID3D12Resource* MetalGraphics::writable(Buffer& buffer) {
    if (!buffer.resource) {
        auto desc = buffer_desc(buffer.length);
        desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        buffer.resource = allocate_resource(desc, 0, buffer.placement);
        if (!buffer.resource) throw std::runtime_error("MTLBuffer GPU storage");
    }
    return buffer.resource.Get();
}

MetalGraphics::BufferView MetalGraphics::readable(PendingCommands& pending, uint64_t handle, unsigned stride) {
    auto& b = buffers_.at(handle);
    if (!b.shared_address || std::find(pending.written.begin(), pending.written.end(), handle) != pending.written.end()) {
        activate(pending.commands.list.Get(), writable(b), b.activate);
        return {b.resource.Get(), 0, true};
    }
    if (b.mapped) return {b.mapped.Get(), 0, false}; // buffers are promoted from COMMON by each read
    for (const auto& u : pending.uploaded)
        if (u.handle == handle && (!stride || u.offset % stride == 0)) return {u.resource, u.offset, false};
    // Commit time snapshot. A structured view starts at a multiple of its stride.
    const auto slice = pending.uploads.allocate(device_.Get(), b.length, std::lcm<UINT64>(256, std::max(1u, stride)));
    if (!pending.memory->read(b.shared_address, slice.data, size_t(b.length)))
        throw std::invalid_argument("MTLBuffer unreadable upload bytes");
    if (measure_submissions) { ++timings.shared_buffers; timings.upload_bytes += b.length; }
    pending.uploaded.push_back({handle, stride, slice.resource, slice.offset});
    return {slice.resource, slice.offset, false};
}

bool MetalGraphics::read_shared(PendingCommands& pending, uint64_t handle, uint64_t offset, void* out, size_t size) {
    const auto& b = buffers_.at(handle);
    if (!b.shared_address || std::find(pending.written.begin(), pending.written.end(), handle) != pending.written.end()) return false;
    if (!pending.memory->read(b.shared_address + offset, out, size)) throw std::invalid_argument("MTLBuffer unreadable indirect arguments");
    return true;
}

MetalGraphics::BufferView MetalGraphics::shader_readable(PendingCommands& pending, uint64_t handle, uint64_t offset, unsigned stride) {
    auto view = readable(pending, handle, stride);
    view.offset += offset;
    if (stride || view.offset % D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT == 0) return view;
    // Metal accepts any multiple of four. A raw view starts at a multiple of 16.
    const auto& b = buffers_.at(handle);
    if (!b.shared_address || view.tracked) throw std::invalid_argument("Metal private buffer offset " + std::to_string(offset) + " in a raw view");
    const auto slice = pending.uploads.allocate(device_.Get(), b.length - offset, 256);
    if (!pending.memory->read(b.shared_address + offset, slice.data, size_t(b.length - offset)))
        throw std::invalid_argument("MTLBuffer unreadable upload bytes");
    if (measure_submissions) { ++timings.shared_buffers; timings.upload_bytes += b.length - offset; }
    return {slice.resource, slice.offset, false};
}

// Framebuffer fetch: D3D12 cannot read the bound render target. Copy the drawn
// area to a texture of its own, unless nothing was drawn since the last copy.
ID3D12DescriptorHeap* MetalGraphics::fetch_attachment(ID3D12GraphicsCommandList* list, PendingCommands& pending, Texture& t,
                                                      const D3D12_RECT& area, ResourceStates& active_states) {
    auto desc = t.resource->GetDesc();
    if (desc.SampleDesc.Count != 1) throw std::invalid_argument("Metal framebuffer fetch from a multisample attachment");
    const UINT subresource = t.first_level + t.first_slice * desc.MipLevels;
    if (!t.fetch) {
        desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        desc.Width = t.descriptor.width;
        desc.Height = t.descriptor.height;
        desc.DepthOrArraySize = desc.MipLevels = 1;
        desc.Alignment = 0;
        desc.Format = texture_format(t.descriptor.format);
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        std::shared_ptr<Placement> none;
        t.fetch = allocate_resource(desc, 0, none);
        D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (!t.fetch) throw std::runtime_error("Metal framebuffer fetch storage");
        check(device_->CreateDescriptorHeap(&views, IID_PPV_ARGS(&t.fetch_srv)), "Metal framebuffer fetch view");
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = desc.Format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Texture2D.MipLevels = 1;
        srv.Shader4ComponentMapping = t.descriptor.format == metal_r8_srgb
            ? D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
                D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1)
            : D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        device_->CreateShaderResourceView(t.fetch.Get(), &srv, t.fetch_srv->GetCPUDescriptorHandleForHeapStart());
    }
    const auto known = pending.tables.fetched.find({t.resource.Get(), subresource});
    if (known != pending.tables.fetched.end() && known->second.left <= area.left && known->second.top <= area.top &&
        known->second.right >= area.right && known->second.bottom >= area.bottom) return t.fetch_srv.Get();
    pending.tables.fetched[{t.resource.Get(), subresource}] = area;
    active_states.use(t.resource.Get(), t.target, D3D12_RESOURCE_STATE_COPY_SOURCE);
    active_states.use(t.fetch.Get(), {}, D3D12_RESOURCE_STATE_COPY_DEST);
    active_states.flush(list);
    if (area.right > area.left && area.bottom > area.top) {
        D3D12_TEXTURE_COPY_LOCATION from{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to{t.fetch.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        from.SubresourceIndex = subresource;
        D3D12_BOX box{UINT(area.left), UINT(area.top), t.plane, UINT(area.right), UINT(area.bottom), t.plane + 1};
        list->CopyTextureRegion(&to, UINT(area.left), UINT(area.top), 0, &from, &box);
    }
    return t.fetch_srv.Get();
}

void MetalGraphics::submit(uint64_t queue, std::span<const IPAMetalCommand> packets, GuestMemory& mem) {
    complete(schedule(queue, packets, mem) & ~IPAMetalTicketWritesShared, mem);
}

IPAMetalTransfer MetalGraphics::surface_region(const Texture& t) const {
    const auto d = t.resource->GetDesc();
    return {0, 0, 0, uint32_t(d.Width), d.Height, 1, 0, 0, t.shared->address, t.shared->row, 0};
}

void MetalGraphics::attach_surface(uint64_t id, uint64_t address, uint64_t row, GuestMemory& mem) {
    auto& t = textures_.at(id);
    const auto& d = t.descriptor;
    // Only linear, single-plane color surfaces are supported by create_surface.
    if (d.type != 2 || d.levels != 1 || d.array_length != 1 || d.samples != 1 ||
        !address || !row || d.format >= 130 || d.format == 41 || d.format == 42 ||
        row > UINT64_MAX / d.height || !mem.check(address, row * d.height, kProtRead | kProtWrite))
        throw std::invalid_argument("Metal IOSurface storage layout");
    for (const auto& [other, candidate] : textures_) {
        if (other == id || candidate.shared->address != address) continue;
        const auto desc = candidate.resource->GetDesc();
        if ((candidate.descriptor.format == metal_r8_srgb) != (d.format == metal_r8_srgb) ||
            desc.Width != d.width || desc.Height != d.height || candidate.shared->row != row ||
            desc.Format != t.resource->GetDesc().Format || desc.Flags != t.resource->GetDesc().Flags)
            continue; // different views synchronize through the common CPU storage
        t.resource = candidate.resource;
        t.shared = candidate.shared;
        return;
    }
    t.shared->address = address;
    t.shared->row = row;
    transfer_data(t, surface_region(t), mem, true);
}

uint64_t MetalGraphics::schedule(uint64_t queue, std::span<const IPAMetalCommand> packets, GuestMemory& mem) {
    size_t start = 0;
    double started = 0;
    std::vector<std::wstring> groups;
    std::set<uint64_t> written; // buffers whose bytes in guest memory are older than the GPU's
    for (size_t i=0; i<packets.size(); ++i) {
        const auto& cmd = packets[i];
        if (cmd.kind == IPAMetalCopyBuffer || cmd.kind == IPAMetalFillBuffer) written.insert(cmd.copy.destination);
        if (cmd.kind == IPAMetalDispatchCall) for (auto handle : written_by(cmd, mem)) written.insert(handle);
        if (cmd.kind != IPAMetalBufferToTexture && cmd.kind != IPAMetalTextureToBuffer) continue;
        if (copy_stays_on_gpu(cmd.texture_copy) ||
            (cmd.kind == IPAMetalBufferToTexture && buffers_.at(cmd.texture_copy.buffer).shared_address && !written.contains(cmd.texture_copy.buffer))) {
            if (cmd.kind == IPAMetalTextureToBuffer) written.insert(cmd.texture_copy.buffer);
            continue; // part of the command list
        }
        if (i != start) {
            const auto part = complete(schedule_buffers(queue, packets.subspan(start,i-start), mem, groups) & ~IPAMetalTicketWritesShared, mem);
            if (!started) started = part.start;
        }
        flush_uploads();
        for (const auto& group : groups) PIXBeginEvent(read_queue_.Get(), PIX_COLOR_DEFAULT, group.c_str());
        try {
            auto& texture = textures_.at(cmd.texture_copy.texture);
            // This CPU-mediated blit bypasses schedule_buffers. Apply the same
            // IOSurface coherency boundary, preserving texels outside the copy.
            if (texture.shared->address) transfer_data(texture, surface_region(texture), mem, true);
            buffer_texture_copy(cmd.texture_copy,cmd.kind == IPAMetalBufferToTexture,mem);
            if (texture.shared->address && cmd.kind == IPAMetalBufferToTexture)
                transfer_data(texture, surface_region(texture), mem, false);
        } catch (...) {
            for (size_t n = groups.size(); n; --n) PIXEndEvent(read_queue_.Get());
            throw;
        }
        for (size_t n = groups.size(); n; --n) PIXEndEvent(read_queue_.Get());
        start = i+1;
        written.clear();
    }
    // Even a blit-only/empty suffix gets a real queue fence. Prior CPU-mediated
    // texture transfers complete before this scheduling point.
    const auto ticket = schedule_buffers(queue, packets.subspan(start), mem, groups);
    pending_.at(ticket & ~IPAMetalTicketWritesShared)->started = started;
    return ticket;
}

// PowerVR SDK TwiddleUV: Y occupies the low bit of each Morton pair, then
// the wider dimension supplies the remaining high bits.
static unsigned pvrtc_word(unsigned x, unsigned y, unsigned cols, unsigned rows) {
    unsigned code = 0, bit = 0;
    while ((1u << bit) < std::min(cols, rows)) {
        code |= ((y>>bit)&1u) << (2*bit);
        code |= ((x>>bit)&1u) << (2*bit+1);
        ++bit;
    }
    return code | (((cols > rows ? x : y) >> bit) << (2*bit));
}

void MetalGraphics::buffer_texture_copy(const IPAMetalBufferTextureCopy& c, bool upload, GuestMemory& mem, PendingCommands* into) {
    auto& t = textures_.at(c.texture);
    auto& b = buffers_.at(c.buffer);
    auto r = c.region;
    r.level += t.first_level;
    r.slice += t.first_slice;
    clip_to_level(t, r.level, r.x, r.y, r.width, r.height);
    auto desc = t.resource->GetDesc();
    if (r.level >= desc.MipLevels || !r.width || !r.height || !r.depth ||
        r.width > desc.Width || r.height > desc.Height ||
        r.depth > (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? desc.DepthOrArraySize : 1))
        throw std::invalid_argument("Metal buffer/texture blit dimensions");
    uint32_t format = t.descriptor.format;
    bool pvrtc = format >= 160 && format <= 167;
    const auto astc = astc_format(format);
    if (c.options && (c.options != 4 || !pvrtc))
        throw std::invalid_argument("MTLBlitOption " + std::to_string(c.options));
    uint64_t bytes_per_row;
    unsigned rows, cols = 0;
    if (pvrtc) {
        bool two_bpp = format == 160 || format == 161 || format == 164 || format == 165;
        cols = std::max(2u,r.width/(two_bpp ? 8 : 4));
        rows = std::max(2u,r.height/4);
        bytes_per_row = size_t(cols)*8;
    } else if (format == metal_r8_srgb) {
        rows = r.height;
        bytes_per_row = r.width;
    } else if (const auto etc = etc_format(format)) {
        rows = (r.height + 3) / 4;
        bytes_per_row = uint64_t((r.width + 3) / 4) * etc->block_bytes;
    } else if (astc) {
        rows = (r.height + astc->height - 1) / astc->height;
        bytes_per_row = (r.width + astc->width - 1) / astc->width * 16ull;
    } else {
        auto region_desc = desc;
        region_desc.Width = r.width;
        region_desc.Height = r.height;
        region_desc.DepthOrArraySize = UINT16(r.depth);
        region_desc.MipLevels = 1;
        region_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        UINT64 total;
        device_->GetCopyableFootprints(&region_desc,0,1,0,nullptr,&rows,&bytes_per_row,&total);
        if (total == UINT64_MAX || !bytes_per_row || !rows) throw std::invalid_argument("Metal buffer/texture footprint");
    }
    const uint64_t pitch = r.row_stride ? r.row_stride : bytes_per_row;
    if (pitch < bytes_per_row || (rows > 1 && pitch > (UINT64_MAX-bytes_per_row)/(rows-1)))
        throw std::invalid_argument("Metal buffer/texture bytesPerRow");
    uint64_t length = (rows-1)*pitch + bytes_per_row;
    if (r.depth > 1) {
        if (r.image_stride < length || r.image_stride > (UINT64_MAX-length)/(r.depth-1))
            throw std::invalid_argument("Metal buffer/texture bytesPerImage");
        length += (r.depth-1)*r.image_stride;
    }
    if (c.offset > b.length || length > b.length-c.offset) throw std::invalid_argument("Metal buffer/texture copy exceeds buffer");
    if (into && b.shared_address && !pvrtc) {
        r.row_stride = pitch;
        r.bytes = b.shared_address + c.offset;
        return transfer_data(t, r, mem, true, {}, into);
    }
    std::vector<uint8_t> data(length);
    // Snapshot only the copied span. For readback blits preserve caller-owned
    // row/image padding and restore it with the pixel bytes after the fence.
    if (b.shared_address) {
        if (!mem.read(b.shared_address+c.offset,data.data(),data.size())) throw std::invalid_argument("Metal blit shared bytes");
    } else {
        auto stage = transfer_buffer(device_.Get(),length,false);
        Submission cmd(device_.Get());
        activate(cmd.list.Get(), b.resource.Get(), b.activate);
        cmd.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
        cmd.list->CopyBufferRegion(stage.Get(),0,b.resource.Get(),c.offset,length);
        cmd.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
        cmd.execute(read_queue_.Get());
        void* mapped;
        D3D12_RANGE range{0,size_t(length)}, none{};
        check(stage->Map(0,&range,&mapped),"Map Metal blit source");
        std::memcpy(data.data(),mapped,data.size());
        stage->Unmap(0,&none);
    }
    if (pvrtc) {
        if (r.width != std::max(1u,UINT(desc.Width) >> r.level) || r.height != std::max(1u,desc.Height >> r.level))
            throw std::invalid_argument("PVRTC blit requires a whole mip");
        std::vector<uint8_t> twiddled(size_t(cols)*rows*8);
        r.row_stride = 0;
        auto reorder = [&] {
            for (unsigned y=0; y<rows; ++y) for (unsigned x=0; x<cols; ++x) {
                auto* linear = data.data()+y*pitch+x*8;
                auto* word = twiddled.data()+size_t(c.options ? pvrtc_word(x,y,cols,rows) : y*cols+x)*8;
                if (upload) std::memcpy(word,linear,8); else std::memcpy(linear,word,8);
            }
        };
        if (upload) reorder();
        transfer_data(t,r,mem,upload,twiddled,into);
        if (!upload) reorder();
    } else {
        r.row_stride = pitch;
        transfer_data(t,r,mem,upload,data);
    }
    if (upload) return;
    if (b.shared_address) {
        if (!mem.write(b.shared_address+c.offset,data.data(),length)) throw std::invalid_argument("Metal blit destination bytes");
        return;
    }
    auto stage = transfer_buffer(device_.Get(), length, true);
    D3D12_RANGE none{};
    void* mapped;
    check(stage->Map(0,&none,&mapped),"Map Metal blit destination upload");
    std::memcpy(mapped,data.data(),length);
    stage->Unmap(0,nullptr);
    Submission cmd(device_.Get());
    activate(cmd.list.Get(), b.resource.Get(), b.activate);
    cmd.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
    cmd.list->CopyBufferRegion(b.resource.Get(),c.offset,stage.Get(),0,length);
    cmd.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
    cmd.execute(read_queue_.Get());
}

std::unique_ptr<MetalGraphics::PendingCommands> MetalGraphics::new_commands() {
    if (spare_commands_.empty()) return std::make_unique<PendingCommands>(device_.Get());
    auto pending = std::move(spare_commands_.back());
    spare_commands_.pop_back();
    return pending;
}

MetalGraphics::PendingCommands& MetalGraphics::uploads() {
    if (open_uploads_ && pending_.at(open_uploads_)->uploads.total() > 64ull << 20) flush_uploads();
    if (!open_uploads_) {
        // Memory of finished lists first. A loading screen must not collect more than a few.
        while (!upload_tickets_.empty()) {
            auto& oldest = pending_.at(upload_tickets_.front())->commands;
            if (upload_tickets_.size() >= 4) oldest.wait();
            if (oldest.fence->GetCompletedValue() < oldest.value) break;
            recycle(upload_tickets_.front());
            upload_tickets_.erase(upload_tickets_.begin());
        }
        auto pending = new_commands();
        open_uploads_ = next_handle_++;
        pending_.emplace(open_uploads_, std::move(pending));
    }
    return *pending_.at(open_uploads_);
}

void MetalGraphics::flush_uploads(ID3D12CommandQueue* queue) {
    if (!open_uploads_) return;
    const auto ticket = std::exchange(open_uploads_, 0);
    upload_tickets_.push_back(ticket);
    pending_.at(ticket)->commands.schedule(queue ? queue : read_queue_.Get());
}

// A copy that a D3D12 list can do by itself: same texel layout, aligned rows, no bytes for the guest's memory.
bool MetalGraphics::copy_stays_on_gpu(const IPAMetalBufferTextureCopy& c) {
    const auto& t = textures_.at(c.texture);
    const auto& b = buffers_.at(c.buffer);
    const uint32_t format = t.descriptor.format;
    return !b.shared_address && !c.options && format != metal_r8_srgb && !etc_format(format) && !astc_format(format) && (format < 160 || format > 167) && format != 41 && format != 42 &&
        !(t.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) && t.descriptor.samples == 1 && c.offset % D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT == 0 &&
        c.region.row_stride && c.region.row_stride % D3D12_TEXTURE_DATA_PITCH_ALIGNMENT == 0 &&
        (c.region.depth <= 1 || c.region.image_stride % c.region.row_stride == 0);
}

void MetalGraphics::copy_buffer_texture(PendingCommands& pending, const IPAMetalBufferTextureCopy& c, bool upload) {
    auto& t = textures_.at(c.texture);
    auto& b = buffers_.at(c.buffer);
    auto r = c.region;
    r.level += t.first_level;
    r.slice += t.first_slice;
    clip_to_level(t, r.level, r.x, r.y, r.width, r.height);
    auto& commands = pending.commands;
    const auto desc = t.resource->GetDesc();
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    const UINT w = std::max(1u, UINT(desc.Width) >> r.level), h = std::max(1u, desc.Height >> r.level), d = volume ? std::max(1u, UINT(desc.DepthOrArraySize) >> r.level) : 1u;
    if (r.level >= desc.MipLevels || r.slice >= (volume ? 1 : desc.DepthOrArraySize) || !r.width || !r.height || !r.depth ||
        r.x > w || r.width > w - r.x || r.y > h || r.height > h - r.y || r.z > d || r.depth > d - r.z)
        throw std::invalid_argument("Metal buffer/texture blit dimensions");
    auto region = desc;
    region.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    region.Width = r.width;
    region.Height = r.height;
    region.DepthOrArraySize = UINT16(r.depth);
    region.MipLevels = 1;
    region.Alignment = 0;
    region.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_TEXTURE_COPY_LOCATION texture{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, buffer{b.resource.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    UINT rows;
    UINT64 row_bytes, total;
    device_->GetCopyableFootprints(&region, 0, 1, 0, &buffer.PlacedFootprint, &rows, &row_bytes, &total);
    if (total == UINT64_MAX || r.row_stride < row_bytes || r.row_stride > UINT32_MAX || (r.depth > 1 && r.image_stride != r.row_stride * rows))
        throw std::invalid_argument("Metal buffer/texture row or image stride");
    const uint64_t length = (uint64_t(r.depth) * rows - 1) * r.row_stride + row_bytes;
    if (c.offset > b.length || length > b.length - c.offset) throw std::invalid_argument("Metal buffer/texture copy exceeds buffer");
    buffer.PlacedFootprint.Offset = c.offset;
    buffer.PlacedFootprint.Footprint.RowPitch = UINT(r.row_stride);
    texture.SubresourceIndex = r.level + r.slice * desc.MipLevels;
    activate(commands.list.Get(), b.resource.Get(), b.activate);
    activate(commands.list.Get(), t.resource.Get(), t.shared->activate);
    const auto from = D3D12_RESOURCE_STATE_COPY_SOURCE, to = D3D12_RESOURCE_STATE_COPY_DEST;
    commands.transition(t.resource.Get(), D3D12_RESOURCE_STATE_COMMON, upload ? to : from, texture.SubresourceIndex);
    commands.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COMMON, upload ? from : to);
    const D3D12_BOX in_buffer{0, 0, 0, r.width, r.height, r.depth}, in_texture{r.x, r.y, r.z, r.x + r.width, r.y + r.height, r.z + r.depth};
    if (upload) commands.list->CopyTextureRegion(&texture, r.x, r.y, r.z, &buffer, &in_buffer);
    else commands.list->CopyTextureRegion(&buffer, 0, 0, 0, &texture, &in_texture);
    commands.transition(b.resource.Get(), upload ? from : to, D3D12_RESOURCE_STATE_COMMON);
    commands.transition(t.resource.Get(), upload ? to : from, D3D12_RESOURCE_STATE_COMMON, texture.SubresourceIndex);
}

std::vector<uint64_t> MetalGraphics::written_by(const IPAMetalCommand& dispatch, GuestMemory& mem) {
    const auto snapshot = mem.load<IPAMetalDispatch>(dispatch.draw_address);
    if (!snapshot) throw std::invalid_argument("unreadable Metal compute dispatch");
    std::vector<uint64_t> handles;
    for (const auto& arg : functions_.at(snapshot->function)->bindings)
        if (arg.kind == MetalShaderBinding::Buffer && arg.writable && arg.slot < std::size(snapshot->bindings.buffers) &&
            snapshot->bindings.buffers[arg.slot].handle) handles.push_back(snapshot->bindings.buffers[arg.slot].handle);
    return handles;
}

uint64_t MetalGraphics::schedule_buffers(uint64_t queue, std::span<const IPAMetalCommand> packets, GuestMemory& mem,
                                         std::vector<std::wstring>& debug_groups) {
    auto* direct = queues_.at(queue).Get();
    flush_uploads(direct); // behind the lists that may still use these textures
    for (const auto ticket : upload_tickets_) {
        auto& commands = pending_.at(ticket)->commands;
        check(direct->Wait(commands.fence.Get(), commands.value), "Wait for uploads");
    }
    auto pending = new_commands();
    pending->memory = &mem;
    pending->queue = direct;
    pending->stamp(0, device_.Get());
    auto& commands = pending->commands;
    auto& temporaries = pending->temporaries;
    auto& downloads = pending->downloads;
    // Shared buffers keep their bytes in guest memory between command buffers.
    // One that this list writes is copied to GPU storage first and back after
    // completion, so that every command in between sees the GPU's version.
    auto writes = [&](uint64_t handle) {
        if (buffers_.at(handle).shared_address &&
            std::find(pending->written.begin(), pending->written.end(), handle) == pending->written.end())
            pending->written.push_back(handle);
    };
    std::vector<IPAMetalDraw> draws;
    std::vector<IPAMetalDispatch> dispatches;
    // Deduplicate aliases by their shared backing. Copy only surfaces used by
    // this list, and only copy GPU results back for surfaces the list writes.
    std::map<Texture::Shared*, std::pair<Texture*, bool>> surfaces;
    auto surface = [&](uint64_t handle, bool write) {
        if (!handle) return;
        auto& t = textures_.at(handle);
        if (!t.shared->address) return;
        auto& entry = surfaces[t.shared.get()];
        entry.first = &t;
        entry.second |= write;
    };
    auto bindings = [&](const IPAMetalStageBindings& b, const Function& fn) {
        for (const auto& arg : fn.bindings)
            if (arg.kind == MetalShaderBinding::Texture && arg.slot < std::size(b.textures))
                surface(b.textures[arg.slot], arg.writable);
    };
    for (const auto& cmd : packets) {
        if ((cmd.kind == IPAMetalCopyBuffer || cmd.kind == IPAMetalFillBuffer) && cmd.copy.length) writes(cmd.copy.destination);
        if (cmd.kind == IPAMetalDispatchCall) {
            for (auto handle : written_by(cmd, mem)) writes(handle);
            dispatches.push_back(*mem.load<IPAMetalDispatch>(cmd.draw_address));
            const auto& d = dispatches.back();
            bindings(d.bindings, *functions_.at(d.function));
        }
        if (cmd.kind == IPAMetalDrawCall || cmd.kind == IPAMetalRasterDraw) {
            auto& snapshot = draws.emplace_back();
            const size_t bytes = cmd.kind == IPAMetalDrawCall ? offsetof(IPAMetalDraw, depth_bias) : sizeof(snapshot);
            if (!mem.read(cmd.draw_address, &snapshot, bytes)) throw std::invalid_argument("unreadable Metal draw bindings");
            for (auto color : snapshot.color) surface(color, true);
            surface(snapshot.depth_texture, true);
            const auto& pipeline = *pipelines_.at(snapshot.pipeline);
            bindings(snapshot.stages[0], *pipeline.vertex);
            if (pipeline.fragment) bindings(snapshot.stages[1], *pipeline.fragment);
        }
        if (cmd.kind == IPAMetalClearColor || cmd.kind == IPAMetalGenerateMipmaps) surface(cmd.clear.texture, true);
        if (cmd.kind == IPAMetalClearDepthStencil) surface(cmd.depth_clear.texture, true);
        if (cmd.kind == IPAMetalCopyTexture) { surface(cmd.image_copy.source, false); surface(cmd.image_copy.destination, true); }
        if (cmd.kind == IPAMetalResolveColor) { surface(cmd.resolve.source, false); surface(cmd.resolve.destination, true); }
        if (cmd.kind == IPAMetalBufferToTexture || cmd.kind == IPAMetalTextureToBuffer)
            surface(cmd.texture_copy.texture, cmd.kind == IPAMetalBufferToTexture);
    }
    // Views with different dimensions/formats cannot share a D3D12 resource.
    // Preserve command order by completing each operation when the list uses
    // overlapping CPU storage through more than one such resource. Ordinary
    // textures and same-layout views retain the batched GPU path.
    bool overlaps = false;
    for (auto a = surfaces.begin(); a != surfaces.end(); ++a)
        for (auto b = std::next(a); b != surfaces.end(); ++b)
            if (a->first->address == b->first->address && (a->second.second || b->second.second)) overlaps = true;
    if (overlaps) {
        if (packets.size() <= 1) throw std::invalid_argument("Metal simultaneous read/write through incompatible IOSurface views");
        double started = 0;
        for (size_t i = 0; i + 1 < packets.size(); ++i) {
            const auto times = complete(schedule_buffers(queue, packets.subspan(i,1), mem, debug_groups) & ~IPAMetalTicketWritesShared, mem);
            if (!started) started = times.start;
        }
        const auto ticket = schedule_buffers(queue, packets.last(1), mem, debug_groups);
        pending_.at(ticket & ~IPAMetalTicketWritesShared)->started = started;
        return ticket;
    }
    for (auto& [shared, entry] : surfaces)
        transfer_data(*entry.first, surface_region(*entry.first), mem, true, {}, pending.get());
    size_t next_draw = 0, next_dispatch = 0;
    for (auto id : pending->written) {
        auto& b = buffers_.at(id);
        const auto slice = pending->uploads.allocate(device_.Get(), b.length, 256);
        if (!mem.read(b.shared_address, slice.data, size_t(b.length))) throw std::invalid_argument("MTLBuffer unreadable upload bytes");
        auto* resource = writable(b);
        activate(commands.list.Get(), resource, b.activate);
        commands.transition(resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
        commands.list->CopyBufferRegion(resource, 0, slice.resource, slice.offset, b.length);
        commands.transition(resource, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        if (measure_submissions) { ++timings.shared_buffers; timings.upload_bytes += b.length; }
    }
    auto* list = commands.list.Get();
    // Keep render targets and shader inputs in their last explicitly recorded
    // state across consecutive draws, clears and dispatches. Transfers start in COMMON.
    ResourceStates draw_states;
    for (const auto& group : debug_groups) PIXBeginEvent(list, PIX_COLOR_DEFAULT, group.c_str());
    for (const auto& cmd : packets) {
        if (cmd.kind == IPAMetalBeginGroup || cmd.kind == IPAMetalSignpost) {
            // Windows SDK pix.h accepts a literal UTF-16 string on a D3D12 list.
            auto bytes = cmd.label.length;
            if (bytes % sizeof(wchar_t) || bytes > UINT32_MAX - sizeof(wchar_t) ||
                (bytes && !mem.check(cmd.label.address, bytes, kProtRead)))
                throw std::invalid_argument("Metal debug label range");
            std::wstring label(bytes / sizeof(wchar_t), L'\0');
            if (bytes && !mem.read(cmd.label.address, label.data(), bytes))
                throw std::invalid_argument("unreadable Metal debug label");
            if (cmd.kind == IPAMetalSignpost) PIXSetMarker(list, PIX_COLOR_DEFAULT, label.c_str());
            else {
                debug_groups.push_back(std::move(label));
                PIXBeginEvent(list, PIX_COLOR_DEFAULT, debug_groups.back().c_str());
            }
            continue;
        }
        if (cmd.kind == IPAMetalEndGroup) {
            if (debug_groups.empty()) throw std::invalid_argument("Metal debug group stack underflow");
            PIXEndEvent(list);
            debug_groups.pop_back();
            continue;
        }
        if (cmd.kind == IPAMetalDrawCall || cmd.kind == IPAMetalRasterDraw) {
            encode_draw(list, *pending, pending->tables, draws[next_draw++], draw_states);
            continue;
        }
        if (cmd.kind == IPAMetalBeginVisibility) { pending->begin_visibility(device_.Get(), cmd.visibility.buffer, cmd.visibility.offset, cmd.visibility.counting); continue; }
        if (cmd.kind == IPAMetalEndVisibility) { pending->end_visibility(); continue; }
        pending->tables.fetched.clear();
        if (cmd.kind == IPAMetalClearDepthStencil) {
            const auto& c = cmd.depth_clear;
            auto& t = textures_.at(c.texture);
            const auto view = depth_view(t);
            activate(list, t.resource.Get(), t.shared->activate);
            draw_states.use(t.resource.Get(), t.target, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            draw_states.flush(list);
            list->ClearDepthStencilView(view,D3D12_CLEAR_FLAGS(c.flags),c.depth,UINT8(c.stencil),0,nullptr);
            continue;
        }
        if (cmd.kind == IPAMetalClearColor) {
            auto& t = textures_.at(cmd.clear.texture);
            const auto view = render_view(t);
            activate(list, t.resource.Get(), t.shared->activate);
            draw_states.use(t.resource.Get(), t.target, D3D12_RESOURCE_STATE_RENDER_TARGET);
            draw_states.flush(list);
            list->ClearRenderTargetView(view, cmd.clear.color, 0, nullptr);
            continue;
        }
        if (cmd.kind == IPAMetalDispatchCall) {
            const auto& d = dispatches[next_dispatch++];
            encode_dispatch(list,*pending,pending->tables,d,draw_states);
            std::set<uint64_t> copied;
            for (const auto& arg : functions_.at(d.function)->bindings) {
                if (!arg.writable || arg.kind != MetalShaderBinding::Buffer) continue;
                auto id = d.bindings.buffers[arg.slot].handle;
                auto& b = buffers_.at(id);
                if (!b.shared_address || !copied.insert(id).second) continue;
                draw_states.finish(list);
                auto staging = transfer_buffer(device_.Get(),b.length,false);
                commands.transition(b.resource.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
                list->CopyBufferRegion(staging.Get(),0,b.resource.Get(),0,b.length);
                commands.transition(b.resource.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
                downloads.push_back({std::move(staging),b.shared_address,b.length});
            }
            continue;
        }
        draw_states.finish(list);
        if (cmd.kind == IPAMetalCopyTexture) { copy_texture(list, cmd.image_copy); continue; }
        if (cmd.kind == IPAMetalGenerateMipmaps) { generate_mipmaps(list, pending->tables, temporaries, cmd.clear.texture); continue; }
        if (cmd.kind == IPAMetalBufferToTexture || cmd.kind == IPAMetalTextureToBuffer) {
            const bool upload = cmd.kind == IPAMetalBufferToTexture;
            if (copy_stays_on_gpu(cmd.texture_copy)) copy_buffer_texture(*pending, cmd.texture_copy, upload);
            else buffer_texture_copy(cmd.texture_copy, upload, mem, pending.get());
            continue;
        }
        if (cmd.kind == IPAMetalResolveColor) {
            const auto& r = cmd.resolve;
            auto& source = textures_.at(r.source);
            auto& destination = textures_.at(r.destination);
            activate(list, source.resource.Get(), source.shared->activate);
            activate(list, destination.resource.Get(), destination.shared->activate);
            auto src = source.resource->GetDesc(), dst = destination.resource->GetDesc();
            const UINT destination_level = destination.first_level + r.destination_level, destination_slice = destination.first_slice + r.destination_slice;
            const auto format = texture_format(source.descriptor.format);
            if (src.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || dst.Dimension != src.Dimension ||
                !(src.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) || src.SampleDesc.Count < 2 || dst.SampleDesc.Count != 1 ||
                src.Format != dst.Format || (source.descriptor.format == metal_r8_srgb) != (destination.descriptor.format == metal_r8_srgb) ||
                destination_level >= dst.MipLevels || destination_slice >= dst.DepthOrArraySize ||
                src.Width != std::max<UINT64>(1, dst.Width >> destination_level) ||
                src.Height != std::max<UINT>(1, dst.Height >> destination_level))
                throw std::invalid_argument("Metal color resolve source/destination dimensions, format or sample count");
            D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
            check(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)), "color resolve format support");
            if (!(support.Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE))
                throw std::invalid_argument("D3D12 color resolve unsupported for Metal format " + std::to_string(source.descriptor.format));
            UINT subresource = destination_level + dst.MipLevels * destination_slice;
            commands.transition(source.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RESOLVE_SOURCE, source.first_slice);
            commands.transition(destination.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RESOLVE_DEST, subresource);
            list->ResolveSubresource(destination.resource.Get(), subresource, source.resource.Get(), source.first_slice, format);
            commands.transition(destination.resource.Get(), D3D12_RESOURCE_STATE_RESOLVE_DEST, D3D12_RESOURCE_STATE_COMMON, subresource);
            commands.transition(source.resource.Get(), D3D12_RESOURCE_STATE_RESOLVE_SOURCE, D3D12_RESOURCE_STATE_COMMON, source.first_slice);
            continue;
        }
        if (cmd.kind != IPAMetalCopyBuffer && cmd.kind != IPAMetalFillBuffer)
            throw std::invalid_argument("unsupported Metal command " + std::to_string(cmd.kind));
        const auto& c = cmd.copy;
        auto& dst = buffers_.at(c.destination);
        if (c.destination_offset > dst.length || c.length > dst.length-c.destination_offset)
            throw std::invalid_argument("MTLBlitCommandEncoder destination range");
        if (!c.length) continue;
        activate(list, writable(dst), dst.activate);
        if (cmd.kind == IPAMetalFillBuffer) {
            auto fill = transfer_buffer(device_.Get(), c.length, true);
            upload_buffer_bytes(fill.Get(), mem, 0, c.length, c.fill_value);
            commands.transition(dst.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            commands.list->CopyBufferRegion(dst.resource.Get(), c.destination_offset, fill.Get(), 0, c.length);
            temporaries.push_back(std::move(fill));
        } else {
            auto& src = buffers_.at(c.source);
            if (c.source_offset > src.length || c.length > src.length-c.source_offset)
                throw std::invalid_argument("MTLBlitCommandEncoder source range");
            if (c.source == c.destination)
                throw std::invalid_argument("MTLBlitCommandEncoder same-buffer copy");
            const auto view = readable(*pending, c.source, 0);
            if (view.tracked) commands.transition(view.resource, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
            commands.transition(dst.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            commands.list->CopyBufferRegion(dst.resource.Get(), c.destination_offset, view.resource, view.offset + c.source_offset, c.length);
            if (view.tracked) commands.transition(view.resource, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        }
        if (dst.shared_address) {
            auto readback = transfer_buffer(device_.Get(), c.length, false);
            commands.transition(dst.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COPY_SOURCE);
            commands.list->CopyBufferRegion(readback.Get(), 0, dst.resource.Get(), c.destination_offset, c.length);
            commands.transition(dst.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
            downloads.push_back({std::move(readback), dst.shared_address+c.destination_offset, c.length});
        } else commands.transition(dst.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
    }
    draw_states.finish(list);
    for (auto& [shared, entry] : surfaces) if (entry.second) {
        auto& t = *entry.first;
        const auto desc = t.resource->GetDesc();
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
        UINT rows;
        UINT64 row_bytes, size;
        device_->GetCopyableFootprints(&desc, 0, 1, 0, &layout, &rows, &row_bytes, &size);
        auto staging = transfer_buffer(device_.Get(), size, false);
        D3D12_TEXTURE_COPY_LOCATION src{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION dst{staging.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
        dst.PlacedFootprint = layout;
        commands.transition(t.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
        list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        commands.transition(t.resource.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        for (UINT y = 0; y < rows; ++y)
            downloads.push_back({staging, shared->address + y * shared->row, row_bytes, layout.Offset + UINT64(y) * layout.Footprint.RowPitch});
    }
    const bool writes_shared = !downloads.empty();
    // Only the CPU reads visibility results, after completion. They do not make
    // the next command buffer wait.
    for (const auto& v : pending->visible) {
        auto& b = buffers_.at(v.buffer);
        if (v.offset % 8 || v.offset > b.length || b.length - v.offset < 8) throw std::invalid_argument("Metal visibility result offset");
        const auto type = v.counting ? D3D12_QUERY_TYPE_OCCLUSION : D3D12_QUERY_TYPE_BINARY_OCCLUSION;
        if (b.shared_address) {
            if (!pending->visible_values) pending->visible_values = transfer_buffer(device_.Get(), pending->visible.size() * 8, false);
            const UINT64 at = UINT64(&v - pending->visible.data()) * 8;
            list->ResolveQueryData(pending->queries[v.index / PendingCommands::queries_per_heap].Get(), type, v.index % PendingCommands::queries_per_heap, 1,
                                   pending->visible_values.Get(), at);
            downloads.push_back({pending->visible_values, b.shared_address + v.offset, 8, at});
        } else {
            activate(list, writable(b), b.activate);
            commands.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_DEST);
            list->ResolveQueryData(pending->queries[v.index / PendingCommands::queries_per_heap].Get(), type, v.index % PendingCommands::queries_per_heap, 1,
                                   b.resource.Get(), v.offset);
            commands.transition(b.resource.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_COMMON);
        }
    }
    for (size_t n = debug_groups.size(); n; --n) PIXEndEvent(list);
    pending->stamp(1, device_.Get());
    auto ticket = next_handle_++;
    pending_.emplace(ticket, std::move(pending));
    try { commands.schedule(direct); }
    catch (...) { pending_.erase(ticket); throw; }
    return ticket | (writes_shared ? IPAMetalTicketWritesShared : 0);
}

MetalGraphics::GpuTimes MetalGraphics::complete(uint64_t ticket, GuestMemory& mem, std::unique_lock<std::mutex>* metal_lock) {
    // Only this call retires the ticket; map nodes are stable while unlocked.
    auto& pending = *pending_.at(ticket);
    if (metal_lock) metal_lock->unlock();
    try { pending.commands.wait(); }
    catch (...) { if (metal_lock) metal_lock->lock(); throw; }
    if (metal_lock) metal_lock->lock();
    for (auto& d : pending.downloads) {
        void* data;
        D3D12_RANGE range{size_t(d.offset), size_t(d.offset + d.length)}, none{};
        check(d.staging->Map(0, &range, &data), "Map MTLBuffer readback");
        bool ok = mem.write(d.address, static_cast<uint8_t*>(data) + d.offset, size_t(d.length));
        d.staging->Unmap(0, &none);
        if (!ok) throw std::invalid_argument("MTLBuffer inaccessible download destination");
    }
    const auto times = pending.times();
    recycle(ticket);
    return times;
}

void MetalGraphics::recycle(uint64_t ticket) { // after its fence
    auto finished = std::move(pending_.at(ticket));
    pending_.erase(ticket);
    const uint64_t oldest = pending_.empty() ? UINT64_MAX : pending_.begin()->first;
    std::erase_if(retired_, [&](const Retired& r) { return r.before_ticket <= oldest; });
    if (spare_commands_.size() < 4) {
        finished->restart();
        spare_commands_.push_back(std::move(finished));
    }
}

// Copies of compressed textures move complete blocks. Their size may be that of
// the blocks, where the last one covers more than is left of the level.
void MetalGraphics::clip_to_level(const Texture& t, UINT level, uint32_t x, uint32_t y, uint32_t& width, uint32_t& height) {
    const uint32_t format = t.descriptor.format;
    UINT block_width = 4, block_height = 4;
    if (const auto astc = astc_format(format)) block_width = astc->width, block_height = astc->height;
    else if (format >= 160 && format <= 167) { if (!(format & 2)) block_width = 8; } // PVRTC: 160, 161, 164 and 165 have 2 bits
    else if (!etc_format(format) && (format < 130 || format > 153)) return; // ETC2/EAC and BC use 4x4 blocks
    const auto desc = t.resource->GetDesc();
    const auto clip = [](uint32_t origin, uint32_t& size, UINT left, UINT block) {
        if (origin < left && size > left - origin && size <= (left - origin + block - 1) / block * block) size = left - origin;
    };
    clip(x, width, std::max(1u, UINT(desc.Width) >> level), block_width);
    clip(y, height, std::max(1u, desc.Height >> level), block_height);
}

void MetalGraphics::transfer(uint64_t id, const IPAMetalTransfer& region, GuestMemory& mem, bool upload) {
    auto& t = textures_.at(id);
    auto r = region;
    r.level += t.first_level;
    r.slice += t.first_slice;
    clip_to_level(t, r.level, r.x, r.y, r.width, r.height);
    if (t.shared->address) transfer_data(t, surface_region(t), mem, true);
    transfer_data(t, r, mem, upload);
    if (upload && t.shared->address) transfer_data(t, surface_region(t), mem, false);
}

void MetalGraphics::transfer_compressed_blocks(Texture& t, const IPAMetalTransfer& r, GuestMemory& mem, bool upload, std::span<uint8_t> host,
                                  PendingCommands* into) {
    const auto astc = astc_format(t.descriptor.format);
    const auto etc = etc_format(t.descriptor.format);
    const unsigned block_width = astc ? astc->width : 4;
    const unsigned block_height = astc ? astc->height : 4;
    const unsigned block_bytes = astc ? 16 : etc->block_bytes;
    const unsigned texel_bytes = astc ? astc->texel() : etc->texel_bytes;
    const std::string codec = astc ? "ASTC" : "ETC2/EAC";
    const auto desc = t.resource->GetDesc();
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if (r.level >= desc.MipLevels || r.slice >= (volume ? 1 : desc.DepthOrArraySize)) throw std::invalid_argument(codec + " mip level or slice");
    const UINT w = std::max(1u, UINT(desc.Width) >> r.level), h = std::max(1u, desc.Height >> r.level);
    const UINT d = volume ? std::max(1u, UINT(desc.DepthOrArraySize) >> r.level) : 1u;
    // Metal uses complete blocks. The last ones can cover less than their size.
    if (!r.width || !r.height || !r.depth || r.x % block_width || r.y % block_height || r.x > w || r.width > w - r.x || r.y > h || r.height > h - r.y ||
        r.z > d || r.depth > d - r.z || (r.width % block_width && r.x + r.width != w) || (r.height % block_height && r.y + r.height != h))
        throw std::invalid_argument(codec + " block-aligned region");
    const size_t row = (r.width + block_width - 1) / block_width * block_bytes, rows = (r.height + block_height - 1) / block_height;
    const uint64_t pitch = r.row_stride ? r.row_stride : row, last = (rows - 1) * pitch + row;
    if (pitch < row || pitch > UINT32_MAX || (!r.row_stride && rows > 1 && host.empty()) || (r.depth > 1 && (r.image_stride < last || r.image_stride > UINT32_MAX)) ||
        (host.empty() ? !r.bytes : last + (r.depth - 1) * r.image_stride > host.size()))
        throw std::invalid_argument(codec + " transfer bytes or row stride");
    // The original blocks are kept for getBytes after a CPU upload.
    const size_t mip_row = (w + block_width - 1) / block_width * block_bytes, mip_rows = (h + block_height - 1) / block_height;
    const size_t first = mip_row * (r.y / block_height) + block_bytes * (r.x / block_width);
    auto& mip = t.shared->compressed_mips[r.level + r.slice * desc.MipLevels];
    if (!upload && mip.empty()) throw std::invalid_argument(codec + " readback of blocks written by the GPU");
    const bool keep = etc.has_value() || (!into && host.empty());
    if (keep && mip.empty()) mip.resize(mip_row * mip_rows * d);
    std::vector<uint8_t> blocks(row * rows), texels(upload ? size_t(r.width) * r.height * texel_bytes : 0);
    for (UINT z = 0; z < r.depth; ++z) {
        const uint64_t from = z * r.image_stride;
        for (size_t y = 0; y < rows; ++y) {
            uint8_t* kept = mip.empty() ? nullptr : mip.data() + (r.z + z) * mip_row * mip_rows + first + y * mip_row;
            uint8_t* packed = blocks.data() + y * row;
            const bool ok = upload
                ? (host.empty() ? mem.read(r.bytes + from + y * pitch, packed, row) : (std::memcpy(packed, host.data() + from + y * pitch, row), true))
                : (host.empty() ? mem.write(r.bytes + from + y * pitch, kept, row) : (std::memcpy(host.data() + from + y * pitch, kept, row), true));
            if (!ok) throw std::invalid_argument(codec + " transfer guest bytes");
            if (upload && kept) std::memcpy(kept, packed, row);
        }
        if (!upload) continue;
        if (astc) decode_astc(*astc, r.width, r.height, blocks.data(), blocks.size(), texels.data());
        else decode_etc(t.descriptor.format, r.width, r.height, blocks.data(), texels.data());
        auto plain = r;
        plain.z = r.z + z;
        plain.depth = 1;
        plain.row_stride = uint64_t(r.width) * texel_bytes;
        plain.image_stride = 0;
        transfer_pixels(t, plain, mem, true, texels, into);
    }
}

void MetalGraphics::transfer_data(Texture& t, const IPAMetalTransfer& r, GuestMemory& mem, bool upload, std::span<uint8_t> host,
                                  PendingCommands* into) {
    uint32_t format = t.descriptor.format;
    if (astc_format(format) || etc_format(format)) return transfer_compressed_blocks(t, r, mem, upload, host, into);
    if (format < 160 || format > 167) return transfer_pixels(t, r, mem, upload, host, into);
    // PVRTC's modulation interpolates adjacent twiddled words. Metal uploads
    // whole levels with bytesPerRow=0. Each stream is at least 2x2 words.
    auto desc = t.resource->GetDesc();
    if (r.level >= desc.MipLevels || r.slice >= desc.DepthOrArraySize)
        throw std::invalid_argument("PVRTC mip level or slice");
    UINT w = std::max(1u, UINT(desc.Width) >> r.level), h = std::max(1u, desc.Height >> r.level);
    if (r.x || r.y || r.z || r.width != w || r.height != h || r.depth != 1 || r.row_stride)
        throw std::invalid_argument("MTLTexture PVRTC transfer requires a whole mip with zero row stride");
    bool two_bpp = format == 160 || format == 161 || format == 164 || format == 165;
    size_t compressed_size = size_t(std::max(w,two_bpp ? 16u : 8u))*std::max(h,8u)/(two_bpp ? 4u : 2u);
    if (!host.empty() && host.size() < compressed_size) throw std::invalid_argument("PVRTC host transfer range");
    UINT sub = r.level + r.slice*desc.MipLevels;
    auto& compressed = t.shared->compressed_mips[sub];
    if (!upload) {
        if (compressed.empty()) compressed.resize(compressed_size);
        if (!host.empty()) std::memcpy(host.data(), compressed.data(), compressed.size());
        else if (!mem.write(r.bytes, compressed.data(), compressed.size())) throw std::invalid_argument("PVRTC getBytes destination");
        return;
    }
    std::vector<uint8_t> stream(compressed_size), rgba(size_t(w)*h*4);
    if (!host.empty()) std::memcpy(stream.data(), host.data(), stream.size());
    else if (!mem.read(r.bytes, stream.data(), stream.size())) throw std::invalid_argument("PVRTC replaceRegion input");
    if (pvr::PVRTDecompressPVRTC(stream.data(), two_bpp, w, h, rgba.data()) != compressed_size)
        throw std::runtime_error("PVRTC decoder byte count");
    if (format < 164) for (size_t i = 3; i < rgba.size(); i += 4) rgba[i] = 255;
    auto region = r;
    region.row_stride = uint64_t(w)*4;
    transfer_pixels(t, region, mem, true, rgba, into);
    compressed = std::move(stream);
}

void MetalGraphics::transfer_pixels(Texture& t, const IPAMetalTransfer& r, GuestMemory& mem, bool upload,
                                    std::span<uint8_t> host_bytes, PendingCommands* into) {
    auto* texture = t.resource.Get();
    auto desc = texture->GetDesc();
    bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    if (r.level >= desc.MipLevels || r.slice >= (volume ? 1 : desc.DepthOrArraySize))
        throw std::invalid_argument("MTLTexture transfer mipmap or slice");
    const UINT width = std::max(1u, UINT(desc.Width) >> r.level);
    const UINT height = std::max(1u, desc.Height >> r.level);
    const UINT depth = volume ? std::max(1u, UINT(desc.DepthOrArraySize) >> r.level) : 1u;
    const bool depth_stencil = (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) != 0;
    // MTLPixelFormat.h: Depth16Unorm and Depth32Float have one component.
    // Metal Feature Set Tables: nonprivate depth/stencil textures (Apple2+).
    // ID3D12GraphicsCommandList::CopyTextureRegion permits only a whole
    // subresource with zero destination offsets and a null source box for depth.
    const bool whole_depth = (desc.Format == DXGI_FORMAT_R16_TYPELESS || desc.Format == DXGI_FORMAT_R32_TYPELESS) &&
        !r.x && !r.y && !r.z && r.width == width && r.height == height && r.depth == depth;
    if (desc.SampleDesc.Count != 1 || (depth_stencil && (!whole_depth || !host_bytes.empty()))) {
        const char* operation = host_bytes.empty() ? (upload ? "MTLTexture replaceRegion" : "MTLTexture getBytes") :
            (upload ? "MTLBlitCommandEncoder buffer to texture" : "MTLBlitCommandEncoder texture to buffer");
        std::ostringstream detail;
        detail << operation << " unsupported transfer: pixelFormat=" << t.descriptor.format
               << " type=" << t.descriptor.type << " samples=" << t.descriptor.samples
               << " usage=" << t.descriptor.usage << " texture=" << t.descriptor.width << 'x'
               << t.descriptor.height << 'x' << t.descriptor.depth
               << " mip=" << r.level << " slice=" << r.slice << " origin=" << r.x << ',' << r.y << ',' << r.z
               << " size=" << r.width << 'x' << r.height << 'x' << r.depth
               << " bytesPerRow=" << r.row_stride << " bytesPerImage=" << r.image_stride;
        throw std::invalid_argument(detail.str());
    }
    if (!r.width || !r.height || !r.depth || r.x > width || r.width > width-r.x ||
        r.y > height || r.height > height-r.y || r.z > depth || r.depth > depth-r.z)
        throw std::invalid_argument("MTLTexture CPU transfer region exceeds mip dimensions");
    const bool bc = (desc.Format >= DXGI_FORMAT_BC1_TYPELESS && desc.Format <= DXGI_FORMAT_BC5_SNORM) ||
                    (desc.Format >= DXGI_FORMAT_BC6H_TYPELESS && desc.Format <= DXGI_FORMAT_BC7_UNORM_SRGB);
    if (bc && ((r.x % 4) || (r.y % 4) || (r.width % 4 && r.x+r.width != width) ||
               (r.height % 4 && r.y+r.height != height)))
        throw std::invalid_argument("MTLTexture BC transfer is not block aligned");
    const UINT subresource = r.level + r.slice * desc.MipLevels;
    // Ask D3D12 for its copy layout for just the requested box. Copy only
    // logical bytes in each row; both Metal row padding and image padding
    // belong to the caller.
    auto box_desc = desc;
    box_desc.Width = r.width;
    box_desc.Height = r.height;
    box_desc.DepthOrArraySize = UINT16(r.depth);
    box_desc.MipLevels = 1;
    box_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT rows;
    UINT64 row_bytes, size;
    device_->GetCopyableFootprints(depth_stencil ? &desc : &box_desc, depth_stencil ? subresource : 0,
                                  1, 0, &layout, &rows, &row_bytes, &size);
    if (size == UINT64_MAX || !size || !row_bytes || !rows)
        throw std::invalid_argument("MTLTexture transfer footprint");
    // The copy footprint describes native RGBA storage. Metal strides and
    // address checks below count only the caller's red byte per pixel.
    const bool single_red = t.descriptor.format == metal_r8_srgb;
    if (single_red) row_bytes = r.width;
    const UINT64 row = rows == 1 && !r.row_stride ? row_bytes : r.row_stride;
    if (row < row_bytes || (rows > 1 && row > (UINT64_MAX-row_bytes)/(rows-1)))
        throw std::invalid_argument("MTLTexture transfer bytesPerRow");
    const UINT64 last_row_end = (rows-1)*row + row_bytes;
    if ((!r.bytes && host_bytes.empty()) || last_row_end > UINT64_MAX-r.bytes ||
        (r.depth > 1 && (r.image_stride < last_row_end ||
         r.image_stride > (UINT64_MAX-r.bytes-last_row_end)/(r.depth-1))))
        throw std::invalid_argument("MTLTexture transfer bytesPerImage or address");
    if (!host_bytes.empty() && last_row_end + (r.depth-1)*r.image_stride > host_bytes.size())
        throw std::invalid_argument("MTLTexture host transfer exceeds source/destination");
    for (UINT z = 0; z < r.depth; ++z)
        for (UINT y = 0; y < rows; ++y)
            if (host_bytes.empty() && !mem.check(r.bytes + z*r.image_stride + y*row, row_bytes, upload ? kProtRead : kProtWrite))
                throw std::invalid_argument("MTLTexture transfer inaccessible guest bytes");

    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buffer.Width = size;
    buffer.DepthOrArraySize = buffer.Height = buffer.MipLevels = buffer.SampleDesc.Count = 1;
    auto memory = heap(D3D12_HEAP_TYPE_READBACK);
    Ptr<ID3D12Resource> staging;
    UploadArena::Slice slice{};
    if (upload) {
        if (!into) into = &uploads();
        slice = into->uploads.allocate(device_.Get(), size, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    } else {
        flush_uploads();
        check(device_->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &buffer, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&staging)), "MTLTexture staging buffer");
    }
    const int alpha_bits = t.descriptor.format == 41 ? 1 : t.descriptor.format == 42 ? 4 : 0;
    std::vector<uint8_t> packed(alpha_bits || single_red ? size_t(row_bytes) : 0);
    auto copy_rows = [&] {
        void* mapped = slice.data;
        D3D12_RANGE range{0, SIZE_T(size)};
        if (!upload) check(staging->Map(0, &range, &mapped), "Map MTLTexture staging");
        for (UINT z = 0; z < r.depth; ++z)
            for (UINT y = 0; y < rows; ++y) {
                auto guest = r.bytes + z*r.image_stride + y*row;
                auto* host = static_cast<uint8_t*>(mapped) + (size_t(z)*rows+y)*layout.Footprint.RowPitch;
                auto* cpu = packed.empty() ? host : packed.data();
                auto convert = [&](const uint8_t* from, uint8_t* to) {
                    for (size_t i = 0; i < row_bytes; i += 2) {
                        uint16_t word;
                        std::memcpy(&word,from+i,2);
                        word = std::rotr(word,upload ? alpha_bits : -alpha_bits);
                        std::memcpy(to+i,&word,2);
                    }
                };
                if (alpha_bits && !upload) convert(host,cpu);
                if (single_red && !upload)
                    for (size_t x = 0; x < r.width; ++x) cpu[x] = host[4*x];
                bool ok = true;
                if (!host_bytes.empty()) {
                    auto* external = host_bytes.data() + z*r.image_stride + y*row;
                    if (upload) std::memcpy(cpu, external, size_t(row_bytes));
                    else std::memcpy(external, cpu, size_t(row_bytes));
                } else ok = upload ? mem.read(guest,cpu,row_bytes) : mem.write(guest,cpu,row_bytes);
                if (!ok) {
                    if (!upload) staging->Unmap(0, nullptr);
                    throw std::invalid_argument("MTLTexture guest bytes became inaccessible");
                }
                if (alpha_bits && upload) convert(cpu,host);
                if (single_red && upload) {
                    for (size_t x = 0; x < r.width; ++x) {
                        host[4*x] = cpu[x];
                        host[4*x+1] = host[4*x+2] = 0;
                        host[4*x+3] = 255;
                    }
                }
            }
        D3D12_RANGE written{0, 0};
        if (!upload) staging->Unmap(0, &written);
    };
    if (upload) copy_rows();
    D3D12_TEXTURE_COPY_LOCATION tex{}, cpu{};
    tex.pResource = texture;
    tex.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    tex.SubresourceIndex = subresource;
    cpu.pResource = upload ? slice.resource : staging.Get();
    cpu.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    cpu.PlacedFootprint = layout;
    cpu.PlacedFootprint.Offset += slice.offset;
    std::optional<Submission> own;
    auto& commands = upload ? into->commands : own.emplace(device_.Get());
    activate(commands.list.Get(), texture, t.shared->activate);
    auto state = upload ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COPY_SOURCE;
    commands.transition(texture, D3D12_RESOURCE_STATE_COMMON, state, subresource);
    if (upload) {
        D3D12_BOX box{0, 0, 0, r.width, r.height, r.depth};
        commands.list->CopyTextureRegion(&tex, r.x, r.y, r.z, &cpu, depth_stencil ? nullptr : &box);
    } else {
        D3D12_BOX box{r.x,r.y,r.z,r.x+r.width,r.y+r.height,r.z+r.depth};
        commands.list->CopyTextureRegion(&cpu, 0, 0, 0, &tex, depth_stencil ? nullptr : &box);
    }
    commands.transition(texture, state, D3D12_RESOURCE_STATE_COMMON, subresource);
    if (upload) return;
    commands.execute(read_queue_.Get());
    copy_rows();
}

uint64_t MetalGraphics::new_layer() {
    const auto id = next_handle_++;
    layers_.try_emplace(id);
    return id;
}

void MetalGraphics::detach_surface(uint64_t id) {
    if (auto it = layers_.find(id); it != layers_.end()) {
        it->second.surface.reset();
    }
}

void MetalGraphics::snapshot_overlay(uint64_t id, WindowOverlay& overlay, std::unique_lock<std::mutex>& lock) {
    const auto& source = textures_.at(id);
    const auto desc = source.resource->GetDesc();
    const auto format = texture_format(source.descriptor.format);
    // Only the plain, non-sRGB 2D formats selected by the guest fast path.
    if ((format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_B8G8R8A8_UNORM) ||
        desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.MipLevels != 1 ||
        desc.DepthOrArraySize != 1 || desc.SampleDesc.Count != 1)
        throw std::invalid_argument("GPU overlay texture layout");
    auto copy_desc = desc;
    copy_desc.Format = format;
    copy_desc.Flags = D3D12_RESOURCE_FLAG_NONE;
    if (!overlay.texture || overlay.texture->GetDesc().Width != desc.Width ||
        overlay.texture->GetDesc().Height != desc.Height || overlay.texture->GetDesc().Format != format) {
        auto properties = heap(D3D12_HEAP_TYPE_DEFAULT);
        check(device_->CreateCommittedResource(&properties,D3D12_HEAP_FLAG_NONE,&copy_desc,D3D12_RESOURCE_STATE_COMMON,
              nullptr,IID_PPV_ARGS(overlay.texture.ReleaseAndGetAddressOf())),"Create GPU overlay snapshot");
    }
    // Snapshot rather than retain the drawable: CAMetalLayer can reuse its
    // texture as soon as the guest command buffer releases the drawable.
    // accept_overlay() and present() return after the drawing of a drawable is
    // complete, and the layer does not give out the one that it displays.
    const auto drawn = source.resource;
    const auto queue = read_queue_;
    Submission commands(device_.Get());
    commands.transition(drawn.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands.transition(overlay.texture.Get(),D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COPY_DEST);
    commands.list->CopyResource(overlay.texture.Get(),drawn.Get());
    commands.transition(drawn.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE,D3D12_RESOURCE_STATE_COMMON);
    commands.transition(overlay.texture.Get(),D3D12_RESOURCE_STATE_COPY_DEST,D3D12_RESOURCE_STATE_COMMON);
    commands.schedule(queue.Get());
    lock.unlock();
    try { commands.wait(); }
    catch (...) { lock.lock(); throw; }
    lock.lock();
    ++overlay.revision;
}

double MetalGraphics::accept_overlay(uint64_t texture, std::unique_lock<std::mutex>& lock) {
    // An upper CAMetalLayer is consumed by the window compositor. It has no
    // independent display to swap: wait for the submitted drawing, retaining
    // its storage, then let the compositor snapshot it in layer order.
    const auto retained = textures_.at(texture).resource;
    const auto queue = read_queue_;
    flush_uploads(queue.Get());
    for (const auto& [ticket, pending] : pending_)
        check(queue->Wait(pending->commands.fence.Get(),pending->commands.value),"Wait for overlay drawable");
    Submission accepted(device_.Get());
    accepted.schedule(queue.Get());
    lock.unlock();
    try { accepted.wait(); }
    catch (...) { lock.lock(); throw; }
    LARGE_INTEGER ticks{}, frequency{};
    QueryPerformanceCounter(&ticks); QueryPerformanceFrequency(&frequency);
    lock.lock();
    return double(ticks.QuadPart)/double(frequency.QuadPart);
}

void MetalGraphics::finish_frame(uint64_t id, std::unique_lock<std::mutex>& lock) {
    const auto it = layers_.find(id);
    if (it == layers_.end() || !it->second.surface) return;
    const auto surface = it->second.surface;
    lock.unlock();
    try { surface->wait_for_gpu(); }
    catch (...) { lock.lock(); throw; }
    lock.lock();
}

D3D12_RESOURCE_DESC MetalGraphics::present(uint64_t id, uint64_t texture, RenderWindow* window, std::vector<uint8_t>* pixels,
                                          double& time, std::unique_lock<std::mutex>& lock,
                                          const WindowOverlay* overlay, double* changed) {
    auto& layer = layers_.at(id);
    const auto drawable = texture ? textures_.at(texture).resource : nullptr;
    auto* resource = drawable.Get();
    if (!resource && !layer.surface) throw std::runtime_error("UIKit composition without a presented Metal drawable");
    auto desc = resource ? resource->GetDesc() : layer.desc;
    if (resource) desc.Format = texture_format(textures_.at(texture).descriptor.format);
    if (!layer.surface || desc.Width != layer.desc.Width || desc.Height != layer.desc.Height || desc.Format != layer.desc.Format) {
        layer.surface.reset();
        layer.surface = std::make_shared<D3D12Surface>(window ? window->fit_drawable(UINT(desc.Width), desc.Height) : nullptr,
                                                      UINT(desc.Width), desc.Height, device_.Get(), desc.Format);
        layer.desc = desc;
    }
    if (resource) {
        // A guest can present directly from its scheduled handler. The Metal
        // queue has submitted its draws, but the separate DXGI copy queue may
        // otherwise copy a partly drawn texture. GPU waits do not retire the
        // guest's tickets or interfere with its completion handlers.
        for (const auto& [ticket, pending] : pending_)
            layer.surface->wait_for_submission(pending->commands.fence.Get(), pending->commands.value);
        layer.surface->copy_texture(resource);
    } else layer.surface->restore_drawable();
    if (overlay && (overlay->texture || !overlay->rgba.empty() || !overlay->layers.empty())) layer.surface->blend_overlay(*overlay);
    layer.surface->submit(pixels, changed);
    save_pipeline_library();
    const auto surface = layer.surface;
    lock.unlock();
    try { surface->finish(pixels, changed); }
    catch (...) { lock.lock(); throw; }
    lock.lock();
    time = surface->presented_time();
    return desc;
}

void MetalGraphics::commit(uint64_t queue, std::span<const IPAMetalClear> clears) {
    Submission commands(device_.Get());
    for (const auto& clear : clears) {
        auto& t = textures_.at(clear.texture);
        const auto view = render_view(t);
        activate(commands.list.Get(), t.resource.Get(), t.shared->activate);
        commands.transition(t.resource.Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_RENDER_TARGET);
        commands.list->ClearRenderTargetView(view, clear.color, 0, nullptr);
        commands.transition(t.resource.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COMMON);
    }
    commands.execute(queues_.at(queue).Get());
}

std::vector<uint8_t> MetalGraphics::read(uint64_t id, const IPAMetalReadRegion& r) {
    flush_uploads();
    auto* texture = textures_.at(id).resource.Get();
    auto desc = texture->GetDesc();
    if (!r.width || !r.height || r.x > desc.Width || r.width > desc.Width-r.x ||
        r.y > desc.Height || r.height > desc.Height-r.y || r.row_bytes < size_t(r.width)*4)
        throw std::invalid_argument("invalid MTLTexture getBytes region or row stride");
    desc.Width = r.width;
    desc.Height = r.height;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layout{};
    UINT64 byte_count;
    device_->GetCopyableFootprints(&desc, 0, 1, 0, &layout, nullptr, nullptr, &byte_count);
    D3D12_RESOURCE_DESC buf{};
    buf.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buf.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    buf.Width = byte_count;
    buf.DepthOrArraySize = buf.Height = buf.MipLevels = buf.SampleDesc.Count = 1;
    Ptr<ID3D12Resource> staging;
    auto memory = heap(D3D12_HEAP_TYPE_READBACK);
    check(device_->CreateCommittedResource(&memory, D3D12_HEAP_FLAG_NONE, &buf, D3D12_RESOURCE_STATE_COPY_DEST,
                                           nullptr, IID_PPV_ARGS(&staging)), "Create readback buffer");
    D3D12_TEXTURE_COPY_LOCATION dst{}, src{};
    dst.pResource = staging.Get();
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = layout;
    src.pResource = texture;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    D3D12_BOX box{r.x,r.y,0,r.x+r.width,r.y+r.height,1};
    Submission commands(device_.Get());
    activate(commands.list.Get(), texture, textures_.at(id).shared->activate);
    commands.transition(texture, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE);
    commands.list->CopyTextureRegion(&dst, 0, 0, 0, &src, &box);
    commands.transition(texture, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
    commands.execute(read_queue_.Get());
    const size_t row = size_t(r.width)*4;
    std::vector<uint8_t> pixels(row*r.height);
    void* data = nullptr;
    D3D12_RANGE range{0, SIZE_T(byte_count)};
    check(staging->Map(0, &range, &data), "Map readback");
    for (UINT y = 0; y < r.height; ++y)
        std::memcpy(pixels.data()+row*y, static_cast<uint8_t*>(data)+size_t(layout.Footprint.RowPitch)*y, row);
    D3D12_RANGE none{};
    staging->Unmap(0, &none);
    return pixels;
}
} // namespace ipa
