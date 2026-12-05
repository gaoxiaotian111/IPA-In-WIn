#include "d3d12_surface.h"
#include <d3d12sdklayers.h>
#include <mutex>
#include <filesystem>
#include <cstring>
#include <stdexcept>
#include <string>
#include <cstdio>

namespace ipa {
namespace {
void checked(HRESULT hr, const char* operation) {
    if (FAILED(hr)) {
        char code[16];
        std::snprintf(code, sizeof(code), "0x%08lx", static_cast<unsigned long>(hr));
        throw std::runtime_error(std::string(operation) + " " + code);
    }
}
D3D12_TEXTURE_COPY_LOCATION texture(ID3D12Resource* resource) {
    D3D12_TEXTURE_COPY_LOCATION location{};
    location.pResource = resource;
    location.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    return location;
}
D3D12_TEXTURE_COPY_LOCATION buffer(ID3D12Resource* resource, D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint) {
    D3D12_TEXTURE_COPY_LOCATION location{};
    location.pResource = resource;
    location.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    location.PlacedFootprint = footprint;
    return location;
}
} // namespace

Microsoft::WRL::ComPtr<ID3D12Device> D3D12Surface::create_device() {
    static std::once_flag first_device;
    std::call_once(first_device, [] {
        if (GetEnvironmentVariableW(L"IPA_D3D12_WARP", nullptr, 0)) {
            // Microsoft's redistributable WARP is loaded by absolute path
            // before creating a DXGI adapter. Missing packages fall back to
            // the Windows adapter. Keep the driver loaded for every device.
            std::wstring exe(32768, L'\0');
            const DWORD length = GetModuleFileNameW(nullptr, exe.data(), DWORD(exe.size()));
            if (length && length < exe.size()) {
                exe.resize(length);
                const auto path = std::filesystem::path(exe).parent_path() / L"WARP" / L"d3d10warp.dll";
                if (!LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32))
                    std::fprintf(stderr, "[D3D12] using system WARP (packaged driver load error %lu)\n", GetLastError());
            }
        }
        if (!GetEnvironmentVariableW(L"IPA_D3D12_DEBUG", nullptr, 0)) return;
        Ptr<ID3D12Debug> debug;
        checked(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)), "D3D12 graphics diagnostics");
        debug->EnableDebugLayer();
    });
    Ptr<IDXGIAdapter> adapter;
    if (GetEnvironmentVariableW(L"IPA_D3D12_WARP", nullptr, 0)) {
        Ptr<IDXGIFactory4> factory;
        checked(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
        checked(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)), "EnumWarpAdapter");
    }
    Ptr<ID3D12Device> device;
    checked(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)), "D3D12CreateDevice");
    return device;
}

D3D12Surface::D3D12Surface(HWND window, UINT width, UINT height, ID3D12Device* device, DXGI_FORMAT format)
    : device_(device), width_(width), height_(height) {
    if (!width || !height || width > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION || height > D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION)
        throw std::invalid_argument("invalid D3D12 surface dimensions");
    Ptr<IDXGIFactory2> factory;
    checked(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)), "CreateDXGIFactory2");
    if (!device_) device_ = create_device();
    D3D12_COMMAND_QUEUE_DESC queue{};
    queue.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    checked(device_->CreateCommandQueue(&queue, IID_PPV_ARGS(&queue_)), "CreateCommandQueue");
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = width;
    desc.Height = height;
    desc.Format = format;
    desc.SampleDesc.Count = 1;
    desc.BufferCount = static_cast<UINT>(targets_.size());
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    Ptr<IDXGISwapChain1> chain;
    if (window)
        checked(factory->CreateSwapChainForHwnd(queue_.Get(), window, &desc, nullptr, nullptr, &chain), "CreateSwapChainForHwnd");
    else
        checked(factory->CreateSwapChainForComposition(queue_.Get(), &desc, nullptr, &chain), "CreateSwapChainForComposition");
    checked(chain.As(&swap_), "IDXGISwapChain3");
    D3D12_DESCRIPTOR_HEAP_DESC heap{};
    heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    heap.NumDescriptors = desc.BufferCount;
    checked(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&views_)), "CreateDescriptorHeap");
    descriptor_stride_ = device_->GetDescriptorHandleIncrementSize(heap.Type);
    auto handle = views_->GetCPUDescriptorHandleForHeapStart();
    for (UINT i = 0; i < desc.BufferCount; ++i) {
        checked(swap_->GetBuffer(i, IID_PPV_ARGS(&targets_[i])), "GetBuffer");
        device_->CreateRenderTargetView(targets_[i].Get(), nullptr, handle);
        handle.ptr += descriptor_stride_;
    }
    auto target = targets_[0]->GetDesc();
    device_->GetCopyableFootprints(&target, 0, 1, 0, &footprint_, nullptr, nullptr, &transfer_bytes_);
    D3D12_RESOURCE_DESC staging{};
    staging.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    staging.Width = transfer_bytes_;
    staging.Height = staging.DepthOrArraySize = staging.MipLevels = staging.SampleDesc.Count = 1;
    staging.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES properties{};
    properties.CreationNodeMask = properties.VisibleNodeMask = 1;
    properties.Type = D3D12_HEAP_TYPE_UPLOAD;
    checked(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_GENERIC_READ,
            nullptr, IID_PPV_ARGS(&upload_)), "Create upload buffer");
    properties.Type = D3D12_HEAP_TYPE_READBACK;
    checked(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &staging, D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr, IID_PPV_ARGS(&readback_)), "Create readback buffer");
    checked(device_->CreateCommandAllocator(queue.Type, IID_PPV_ARGS(&allocator_)), "CreateCommandAllocator");
    checked(device_->CreateCommandList(0, queue.Type, allocator_.Get(), nullptr, IID_PPV_ARGS(&list_)), "CreateCommandList");
    checked(list_->Close(), "Close initial command list");
    checked(device_->CreateCommandAllocator(queue.Type, IID_PPV_ARGS(&base_allocator_)), "CreateCommandAllocator");
    checked(device_->CreateCommandList(0, queue.Type, base_allocator_.Get(), nullptr, IID_PPV_ARGS(&base_list_)), "CreateCommandList");
    checked(base_list_->Close(), "Close initial command list");
    checked(device_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_)), "CreateFence");
    event_.Attach(CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!event_.IsValid()) checked(HRESULT_FROM_WIN32(GetLastError()), "Create fence event");
}

D3D12Surface::~D3D12Surface() {
    try { wait_for_gpu(); } catch (...) {} // a lost device does not run anything
}

void D3D12Surface::wait_for_gpu(UINT64 frame) {
    const UINT64 completed = fence_->GetCompletedValue();
    if (completed == UINT64_MAX) checked(device_->GetDeviceRemovedReason(), "D3D12 device removed");
    if (completed >= frame) return;
    checked(fence_->SetEventOnCompletion(frame, event_.Get()), "SetEventOnCompletion");
    if (WaitForSingleObject(event_.Get(), 10000) != WAIT_OBJECT_0) throw std::runtime_error("D3D12 fence wait failed or timed out");
}
void D3D12Surface::transition(D3D12_RESOURCE_STATES next) {
    if (state_ == next) return;
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition = {targets_[index_].Get(), 0, state_, next};
    list_->ResourceBarrier(1, &barrier);
    state_ = next;
}
void D3D12Surface::begin(D3D12_RESOURCE_STATES next) {
    wait_for_gpu();
    record(next);
}
void D3D12Surface::record(D3D12_RESOURCE_STATES next) {
    if (recording_) throw std::logic_error("surface frame already recording");
    index_ = swap_->GetCurrentBackBufferIndex();
    checked(allocator_->Reset(), "Reset command allocator");
    checked(list_->Reset(allocator_.Get(), nullptr), "Reset command list");
    recording_ = true;
    transition(next);
}
void D3D12Surface::clear(const std::array<float, 4>& rgba) {
    begin(D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto handle = views_->GetCPUDescriptorHandleForHeapStart();
    handle.ptr += index_ * descriptor_stride_;
    list_->ClearRenderTargetView(handle, rgba.data(), 0, nullptr);
}
void D3D12Surface::upload_rgba(std::span<const uint8_t> pixels, size_t row_bytes) {
    const size_t active = size_t(width_) * 4;
    if (row_bytes < active || pixels.size() < active || (height_ - 1) > (pixels.size() - active) / row_bytes)
        throw std::invalid_argument("short RGBA frame");
    begin(D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_RANGE no_reads{};
    void* mapped;
    checked(upload_->Map(0, &no_reads, &mapped), "Map upload");
    for (UINT y = 0; y < height_; ++y)
        std::memcpy(static_cast<uint8_t*>(mapped) + size_t(y) * footprint_.Footprint.RowPitch, pixels.data() + y * row_bytes, active);
    upload_->Unmap(0, nullptr);
    auto src = buffer(upload_.Get(), footprint_), dst = texture(targets_[index_].Get());
    list_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
}
void D3D12Surface::wait_for_submission(ID3D12Fence* fence, UINT64 value) {
    const UINT64 done = fence->GetCompletedValue();
    if (done == UINT64_MAX) throw std::runtime_error("device removed before drawable presentation");
    if (done < value) checked(queue_->Wait(fence, value), "Wait for submitted Metal work");
}
void D3D12Surface::copy_texture(ID3D12Resource* source) {
    // The preceding waits order the copy after the transitions back to COMMON.
    auto desc = source->GetDesc();
    if (desc.Width != width_ || desc.Height != height_)
        throw std::invalid_argument("drawable does not match the swap chain");
    wait_for_gpu();
    checked(base_allocator_->Reset(), "Reset command allocator");
    checked(base_list_->Reset(base_allocator_.Get(), nullptr), "Reset command list");
    D3D12_RESOURCE_BARRIER barrier{};
    if (!last_drawable_) {
        D3D12_HEAP_PROPERTIES properties{};
        properties.Type = D3D12_HEAP_TYPE_DEFAULT;
        properties.CreationNodeMask = properties.VisibleNodeMask = 1;
        desc.Flags = D3D12_RESOURCE_FLAG_NONE;
        checked(device_->CreateCommittedResource(&properties, D3D12_HEAP_FLAG_NONE, &desc,
                D3D12_RESOURCE_STATE_COPY_SOURCE, nullptr, IID_PPV_ARGS(&last_drawable_)), "Create compositing base");
    }
    D3D12_RESOURCE_BARRIER save{};
    save.Transition = {last_drawable_.Get(), 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COPY_DEST};
    base_list_->ResourceBarrier(1, &save);
    barrier.Transition = {source, 0, D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_COPY_SOURCE};
    base_list_->ResourceBarrier(1, &barrier);
    base_list_->CopyResource(last_drawable_.Get(), source);
    std::swap(save.Transition.StateBefore, save.Transition.StateAfter);
    base_list_->ResourceBarrier(1, &save);
    std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
    base_list_->ResourceBarrier(1, &barrier);
    checked(base_list_->Close(), "Close drawable copy");
    ID3D12CommandList* lists[] = {base_list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    checked(queue_->Signal(fence_.Get(), ++frame_), "Signal drawable copy");
    base_copied_ = frame_;
    record(D3D12_RESOURCE_STATE_COPY_DEST);
    list_->CopyResource(targets_[index_].Get(), last_drawable_.Get());
}
void D3D12Surface::restore_drawable() {
    if (!last_drawable_) throw std::logic_error("UIKit composition without a presented Metal drawable");
    begin(D3D12_RESOURCE_STATE_COPY_DEST);
    list_->CopyResource(targets_[index_].Get(), last_drawable_.Get());
}
void D3D12Surface::submit(const std::vector<uint8_t>* pixels, const double* changed) {
    if (!recording_) throw std::logic_error("surface present without a frame");
    const UINT left = width_ / 4, right = width_ * 3 / 4;
    const UINT top = height_ / 4, bottom = height_ * 3 / 4;
    const auto format = changed ? footprint_.Footprint.Format : DXGI_FORMAT_UNKNOWN;
    sampling_ = changed && left < right && top < bottom &&
        (format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM);
    if (pixels || sampling_) {
        transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
        auto src = texture(targets_[index_].Get()), dst = buffer(readback_.Get(), footprint_);
        const D3D12_BOX scene{left, top, 0, right, bottom, 1};
        list_->CopyTextureRegion(&dst, 0, 0, 0, &src, pixels ? nullptr : &scene);
    }
    transition(D3D12_RESOURCE_STATE_PRESENT);
    checked(list_->Close(), "Close frame");
    ID3D12CommandList* lists[] = {list_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    checked(queue_->Signal(fence_.Get(), ++frame_), "Signal frame fence");
    recording_ = false;
}
void D3D12Surface::finish(std::vector<uint8_t>* pixels, double* changed) {
    const bool sample = sampling_;
    const UINT left = width_ / 4, right = width_ * 3 / 4;
    const UINT top = height_ / 4, bottom = height_ * 3 / 4;
    if (changed) *changed = -1;
    // The caller reuses the drawable after this. Pixels are read from a finished frame.
    wait_for_gpu(pixels || sample ? frame_ : base_copied_);
    checked(swap_->Present(0, 0), "Present");
    // Same QPC time domain as the guest's CNTVCT (Cpu::GetCNTPCT). Timestamp
    // DXGI acceptance before CPU readback or writing the capture to disk.
    LARGE_INTEGER ticks{}, frequency{};
    QueryPerformanceCounter(&ticks);
    QueryPerformanceFrequency(&frequency);
    presented_time_ = double(ticks.QuadPart) / double(frequency.QuadPart);
    if (!pixels && !sample) return;
    const size_t row = size_t(width_) * 4;
    const size_t pitch = footprint_.Footprint.RowPitch;
    if (pixels) pixels->resize(row * height_);
    D3D12_RANGE range{0, pixels ? static_cast<SIZE_T>(transfer_bytes_)
                                : (bottom - top - 1) * pitch + size_t(right - left) * 4};
    void* mapped;
    checked(readback_->Map(0, &range, &mapped), "Map readback");
    const auto* data = static_cast<const uint8_t*>(mapped);
    if (pixels) {
        for (UINT y = 0; y < height_; ++y)
            std::memcpy(pixels->data() + y * row, data + size_t(y) * pitch, row);
    }
    if (sample) {
        // The edges contain controls and HUD animations. Compare RGB because
        // the swap chain ignores alpha.
        const size_t count = size_t((right - left + 3) / 4) * ((bottom - top + 3) / 4);
        const bool compare = previous_samples_.size() == count;
        previous_samples_.resize(count);
        const auto* scene = data + (pixels ? size_t(top) * pitch + size_t(left) * 4 : 0);
        size_t index = 0, different = 0;
        for (UINT y = 0; y < bottom - top; y += 4) {
            for (UINT x = 0; x < right - left; x += 4) {
                const auto* pixel = scene + size_t(y) * pitch + size_t(x) * 4;
                const std::array<uint8_t, 3> rgb{pixel[0], pixel[1], pixel[2]};
                different += compare && previous_samples_[index] != rgb;
                previous_samples_[index++] = rgb;
            }
        }
        if (compare) *changed = double(different) / double(count);
    }
    D3D12_RANGE no_writes{};
    readback_->Unmap(0, &no_writes);
}
} // namespace ipa
