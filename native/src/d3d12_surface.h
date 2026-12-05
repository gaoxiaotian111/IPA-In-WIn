// D3D12 output for a host window or an unattached DXGI composition swap chain.
#pragma once
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <wrl/wrappers/corewrappers.h>
#include <array>
#include <span>
#include <vector>

namespace ipa {
struct WindowOverlay {
    std::vector<uint8_t> rgba;
    Microsoft::WRL::ComPtr<ID3D12Resource> texture;
    UINT width = 0, height = 0;
    uint64_t revision = 0;
    uint64_t bitmap_revision = 0;
    float x = 0, y = 0, span_x = 1, span_y = 1;
    bool backdrop = false;
    float sigma_x = 0, sigma_y = 0, saturation = 1;
    std::vector<WindowOverlay> layers; // ordered planes, empty for the legacy single-plane form
};

class D3D12Surface {
public:
    static Microsoft::WRL::ComPtr<ID3D12Device> create_device();
    D3D12Surface(HWND window, UINT width, UINT height, ID3D12Device* device = nullptr,
                 DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM);
    ~D3D12Surface();
    D3D12Surface(const D3D12Surface&) = delete;
    D3D12Surface& operator=(const D3D12Surface&) = delete;
    void clear(const std::array<float, 4>& rgba);
    void upload_rgba(std::span<const uint8_t> pixels, size_t row_bytes);
    void wait_for_submission(ID3D12Fence* fence, UINT64 value);
    void copy_texture(ID3D12Resource* texture);
    void restore_drawable();
    void blend_overlay(const WindowOverlay& overlay);
    void present(std::vector<uint8_t>* readback = nullptr, double* changed = nullptr) {
        submit(readback, changed);
        finish(readback, changed);
        wait_for_gpu();
    }
    // The two halves of present(): submit() hands the frame to the GPU, and finish()
    // shows it once the source drawable can be used again. The rest of the
    // composition can still run; wait_for_gpu() comes before the next frame.
    void submit(const std::vector<uint8_t>* readback, const double* changed);
    void finish(std::vector<uint8_t>* readback, double* changed);
    void wait_for_gpu() { wait_for_gpu(frame_); }
    double presented_time() const { return presented_time_; }
private:
    template <typename T> using Ptr = Microsoft::WRL::ComPtr<T>;
    void begin(D3D12_RESOURCE_STATES state);
    void record(D3D12_RESOURCE_STATES state); // without a wait for the preceding commands
    void transition(D3D12_RESOURCE_STATES state);
    void wait_for_gpu(UINT64 frame);
    void create_overlay_pipeline();
    void upload_overlay(const WindowOverlay&, size_t slot);
    Ptr<ID3D12RootSignature> overlay_root_;
    Ptr<ID3D12PipelineState> overlay_pipeline_;
    static constexpr UINT kOverlayViews = 12; // descriptors of one plane
    Ptr<ID3D12PipelineState> backdrop_reduce_, backdrop_blur_, backdrop_pipeline_;
    Ptr<ID3D12Resource> backdrop_source_;
    std::array<Ptr<ID3D12Resource>, 2> backdrop_small_;
    std::vector<Ptr<ID3D12Resource>> backdrop_retired_;
    Ptr<ID3D12DescriptorHeap> backdrop_rtv_;
    void blend_backdrop(const WindowOverlay& layer, size_t slot, D3D12_CPU_DESCRIPTOR_HANDLE output);
    Ptr<ID3D12DescriptorHeap> overlay_view_;
    struct OverlaySlot {
        Ptr<ID3D12Resource> texture, upload, gpu_texture;
        uint64_t revision = 0;
    };
    std::vector<OverlaySlot> overlay_slots_;
    size_t overlay_view_count_ = 0;
    Ptr<ID3D12Device> device_;
    Ptr<ID3D12CommandQueue> queue_;
    Ptr<IDXGISwapChain3> swap_;
    Ptr<ID3D12CommandAllocator> allocator_;
    Ptr<ID3D12GraphicsCommandList> list_;
    Ptr<ID3D12CommandAllocator> base_allocator_;
    Ptr<ID3D12GraphicsCommandList> base_list_; // copies the drawable
    Ptr<ID3D12DescriptorHeap> views_;
    Ptr<ID3D12Fence> fence_;
    Microsoft::WRL::Wrappers::Event event_;
    std::array<Ptr<ID3D12Resource>, 2> targets_;
    Ptr<ID3D12Resource> upload_, readback_;
    Ptr<ID3D12Resource> last_drawable_;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint_{};
    std::vector<std::array<uint8_t, 3>> previous_samples_;
    UINT width_, height_, index_ = 0, descriptor_stride_ = 0;
    UINT64 frame_ = 0, base_copied_ = 0, transfer_bytes_ = 0;
    double presented_time_ = 0;
    D3D12_RESOURCE_STATES state_ = D3D12_RESOURCE_STATE_PRESENT;
    bool recording_ = false;
    bool sampling_ = false;
};
} // namespace ipa
