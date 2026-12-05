#include "d3d12_surface.h"
#include <d3dcompiler.h>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <stdexcept>

namespace ipa {
namespace {
void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(what);
}
// The bitmap is top-down premultiplied RGBA from CGBitmapContext. The
// output merger applies source-over to the existing Metal back buffer.
constexpr char shader[] = R"(
    struct Vertex { float4 pos : SV_Position; float2 uv : TEXCOORD; };
    Vertex vertex(uint id : SV_VertexID) {
        Vertex v;
        v.uv = float2((id << 1) & 2, id & 2);
        v.pos = float4(v.uv * float2(2,-2) + float2(-1,1), 0, 1);
        return v;
    }
    Texture2D<float4> overlay : register(t0);
    Texture2D<float4> coverage : register(t1);
    Texture2D<float4> unfiltered : register(t2);
    cbuffer Backdrop : register(b0) {
        float2 texel;     // of the texture that is read
        float2 size;      // of its part in use, in texels
        float2 axis;      // one step of the Gaussian, in texels
        float saturation;
        float reduction;  // source pixels along one side of a reduced pixel
        float4 taps[4];   // two each: offset in texels and weight
    };
    SamplerState filtering : register(s0);
    float4 pixel(Vertex v) : SV_Target { return overlay.SampleLevel(filtering, v.uv, 0); }
    // The mean of a square of source pixels, four of them in one linear sample.
    float4 reduce(Vertex v) : SV_Target {
        float2 corner = floor(v.pos.xy)*reduction;
        float4 sum = 0;
        for (float y=1; y<reduction; y+=2)
            for (float x=1; x<reduction; x+=2)
                sum += overlay.SampleLevel(filtering,min(corner+float2(x,y),size-0.5)*texel,0);
        return sum*4/(reduction*reduction);
    }
    // Every tap covers two neighboring Gaussian weights in one linear sample.
    float4 blur(Vertex v) : SV_Target {
        float4 sum = 0;
        for (int i=0; i<4; ++i) {
            float2 near = axis*taps[i].x, far = axis*taps[i].z;
            sum += taps[i].y*(overlay.SampleLevel(filtering,clamp(v.pos.xy-near,0.5,size-0.5)*texel,0)+
                              overlay.SampleLevel(filtering,clamp(v.pos.xy+near,0.5,size-0.5)*texel,0));
            sum += taps[i].w*(overlay.SampleLevel(filtering,clamp(v.pos.xy-far,0.5,size-0.5)*texel,0)+
                              overlay.SampleLevel(filtering,clamp(v.pos.xy+far,0.5,size-0.5)*texel,0));
        }
        return sum;
    }
    float4 backdrop(Vertex v) : SV_Target {
        float4 color = overlay.SampleLevel(filtering,clamp(v.pos.xy/reduction,0.5,size-0.5)*texel,0);
        color.rgb = lerp(dot(color.rgb,float3(0.2126,0.7152,0.0722)),color.rgb,saturation);
        return lerp(unfiltered.Load(int3(int2(v.pos.xy),0)),color,coverage.SampleLevel(filtering,v.uv,0).a);
    }
)";
Microsoft::WRL::ComPtr<ID3DBlob> compile(const char* entry, const char* profile) {
    Microsoft::WRL::ComPtr<ID3DBlob> code, error;
    if (FAILED(D3DCompile(shader, sizeof(shader)-1, nullptr, nullptr, nullptr, entry, profile,
                          D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error)))
        throw std::runtime_error(error ? static_cast<const char*>(error->GetBufferPointer()) : "UIKit overlay shader");
    return code;
}
}

void D3D12Surface::create_overlay_pipeline() {
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV,3,0,0,0};
    D3D12_ROOT_PARAMETER parameters[2]{};
    auto& table = parameters[0];
    table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    table.DescriptorTable = {1,&range};
    table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    parameters[1].Constants = {0,0,24};
    parameters[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_STATIC_SAMPLER_DESC sampler{};
    sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
    sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.MaxAnisotropy = 1;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC root{2,parameters,1,&sampler,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    Ptr<ID3DBlob> blob;
    check(D3D12SerializeRootSignature(&root,D3D_ROOT_SIGNATURE_VERSION_1,&blob,nullptr), "Serialize UIKit overlay root");
    check(device_->CreateRootSignature(0,blob->GetBufferPointer(),blob->GetBufferSize(),IID_PPV_ARGS(&overlay_root_)),
          "Create UIKit overlay root");
    auto vs = compile("vertex","vs_5_0"), ps = compile("pixel","ps_5_0");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc{};
    desc.pRootSignature = overlay_root_.Get();
    desc.VS = {vs->GetBufferPointer(),vs->GetBufferSize()};
    desc.PS = {ps->GetBufferPointer(),ps->GetBufferSize()};
    auto& blend = desc.BlendState.RenderTarget[0];
    blend.BlendEnable = TRUE;
    blend.SrcBlend = blend.SrcBlendAlpha = D3D12_BLEND_ONE;
    blend.DestBlend = blend.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.SampleMask = UINT_MAX;
    desc.SampleDesc.Count = desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = targets_[0]->GetDesc().Format;
    check(device_->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&overlay_pipeline_)), "Create UIKit overlay pipeline");
    // A backdrop replaces the pixels within its mask, including their alpha.
    // Source-over would count the underlying color twice on transparent bases.
    blend.BlendEnable = FALSE;
    ps = compile("backdrop","ps_5_0");
    desc.PS = {ps->GetBufferPointer(),ps->GetBufferSize()};
    check(device_->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&backdrop_pipeline_)), "Create backdrop pipeline");
    desc.RTVFormats[0] = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ps = compile("reduce","ps_5_0");
    desc.PS = {ps->GetBufferPointer(),ps->GetBufferSize()};
    check(device_->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&backdrop_reduce_)), "Create backdrop reduction");
    ps = compile("blur","ps_5_0");
    desc.PS = {ps->GetBufferPointer(),ps->GetBufferSize()};
    check(device_->CreateGraphicsPipelineState(&desc,IID_PPV_ARGS(&backdrop_blur_)), "Create backdrop filter");
}

// A Gaussian of a large radius has no detail that a smaller picture could not
// hold: reduce the source first, so that the cost does not grow with the radius.
void D3D12Surface::blend_backdrop(const WindowOverlay& layer, size_t slot, D3D12_CPU_DESCRIPTOR_HANDLE output) {
    const float sigma_x = layer.sigma_x*width_, sigma_y = layer.sigma_y*height_;
    const D3D12_RECT panel{LONG(std::fmax(0.f,std::floor(layer.x*width_))),LONG(std::fmax(0.f,std::floor(layer.y*height_))),
                           LONG(std::fmin(float(width_),std::ceil((layer.x+layer.span_x)*width_))),
                           LONG(std::fmin(float(height_),std::ceil((layer.y+layer.span_y)*height_)))};
    if (panel.left >= panel.right || panel.top >= panel.bottom) return;
    UINT factor = 1;
    while (factor < 64 && std::fmax(sigma_x,sigma_y) >= 4.f*factor) factor *= 2;
    const UINT small_w = (width_+factor-1)/factor, small_h = (height_+factor-1)/factor;
    auto create = [&](UINT w, UINT h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags, Ptr<ID3D12Resource>& out) {
        auto desc = targets_[index_]->GetDesc();
        desc.Width = w; desc.Height = h; desc.Format = format; desc.Flags = flags;
        D3D12_HEAP_PROPERTIES heap{};
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        check(device_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&desc,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
              nullptr,IID_PPV_ARGS(out.ReleaseAndGetAddressOf())), "Create backdrop texture");
    };
    if (!backdrop_source_) create(width_,height_,targets_[index_]->GetDesc().Format,D3D12_RESOURCE_FLAG_NONE,backdrop_source_);
    const UINT rtv_stride = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (!backdrop_small_[0] || backdrop_small_[0]->GetDesc().Width < small_w) {
        if (!backdrop_rtv_) {
            D3D12_DESCRIPTOR_HEAP_DESC rtv{D3D12_DESCRIPTOR_HEAP_TYPE_RTV,2};
            check(device_->CreateDescriptorHeap(&rtv,IID_PPV_ARGS(&backdrop_rtv_)), "Create backdrop RTV");
        }
        auto view = backdrop_rtv_->GetCPUDescriptorHandleForHeapStart();
        for (auto& texture : backdrop_small_) {
            // A plane recorded earlier in this frame can still refer to the smaller one.
            if (texture) backdrop_retired_.push_back(texture);
            create(small_w,small_h,DXGI_FORMAT_R16G16B16A16_FLOAT,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,texture);
            device_->CreateRenderTargetView(texture.Get(),nullptr,view);
            view.ptr += rtv_stride;
        }
    }
    auto barrier = [&](ID3D12Resource* resource,D3D12_RESOURCE_STATES from,D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Transition = {resource,0,from,to}; list_->ResourceBarrier(1,&b);
    };
    const auto read = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    const LONG halo_x = LONG(std::ceil(3*sigma_x))+2*LONG(factor), halo_y = LONG(std::ceil(3*sigma_y))+2*LONG(factor);
    // Whole reduced pixels around everything that the filter reads.
    const LONG f = LONG(factor);
    D3D12_RECT around{(std::max)(0L,panel.left-halo_x)/f*f,(std::max)(0L,panel.top-halo_y)/f*f,
                      (std::min)(LONG(width_),(panel.right+halo_x+f-1)/f*f),(std::min)(LONG(height_),(panel.bottom+halo_y+f-1)/f*f)};
    transition(D3D12_RESOURCE_STATE_COPY_SOURCE);
    barrier(backdrop_source_.Get(),read,D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION to{backdrop_source_.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX},
                                from{targets_[index_].Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    const D3D12_BOX box{UINT(around.left),UINT(around.top),0,UINT(around.right),UINT(around.bottom),1};
    list_->CopyTextureRegion(&to,box.left,box.top,0,&from,&box);
    barrier(backdrop_source_.Get(),D3D12_RESOURCE_STATE_COPY_DEST,read);
    transition(D3D12_RESOURCE_STATE_RENDER_TARGET);

    struct Constants { float texel[2], size[2], axis[2], saturation, reduction, taps[4][4]; } constants{};
    static_assert(sizeof constants == 24*4);
    constants.saturation = layer.saturation;
    constants.reduction = float(factor);
    UINT table = UINT(slot)*kOverlayViews;
    const UINT stride = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    auto bind = [&](std::initializer_list<ID3D12Resource*> textures, float w, float h) {
        auto cpu = overlay_view_->GetCPUDescriptorHandleForHeapStart();
        auto gpu = overlay_view_->GetGPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T(table)*stride; gpu.ptr += UINT64(table)*stride;
        for (auto* texture : textures) { device_->CreateShaderResourceView(texture,nullptr,cpu); cpu.ptr += stride; }
        list_->SetGraphicsRootDescriptorTable(0,gpu);
        table += 3;
        const auto desc = (*textures.begin())->GetDesc();
        constants.texel[0] = 1.f/float(desc.Width); constants.texel[1] = 1.f/float(desc.Height);
        constants.size[0] = w; constants.size[1] = h;
        list_->SetGraphicsRoot32BitConstants(1,24,&constants,0);
    };
    const D3D12_VIEWPORT whole{0,0,float(small_w),float(small_h),0,1};
    list_->RSSetViewports(1,&whole);
    auto pass = [&](int target, ID3D12PipelineState* pipeline, D3D12_RECT area) {
        barrier(backdrop_small_[target].Get(),read,D3D12_RESOURCE_STATE_RENDER_TARGET);
        auto view = backdrop_rtv_->GetCPUDescriptorHandleForHeapStart();
        view.ptr += SIZE_T(target)*rtv_stride;
        list_->OMSetRenderTargets(1,&view,FALSE,nullptr);
        list_->RSSetScissorRects(1,&area);
        list_->SetPipelineState(pipeline);
        list_->DrawInstanced(3,1,0,0);
        barrier(backdrop_small_[target].Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,read);
    };
    const D3D12_RECT area{around.left/f,around.top/f,(around.right+f-1)/f,(around.bottom+f-1)/f};
    // The variances of the steps add up. The square mean and the linear
    // enlargement have already spread each pixel a little.
    auto gaussian = [&](float sigma, float x, float y) {
        constants.axis[0] = x; constants.axis[1] = y;
        const float k = float(factor);
        const float variance = std::fmax(0.f,sigma*sigma-(factor > 1 ? (k*k-1)/12+k*k/6 : 0.f))/(k*k);
        float weights[13] = {1}, total = 1;
        for (int i = 1; i < 13; ++i) {
            weights[i] = variance > 0 ? std::exp(-0.5f*float(i*i)/variance) : 0.f;
            total += 2*weights[i];
        }
        std::memset(constants.taps,0,sizeof constants.taps);
        // The middle pixel is read by both sides of the first tap.
        for (int i = 0; i < 8; ++i) {
            float offset = 0, weight = weights[0]/2;
            if (i) {
                const int first = 2*i-1;
                const float next = first+1 < 13 ? weights[first+1] : 0.f;
                weight = first < 13 ? weights[first]+next : 0.f;
                offset = weight > 0 ? float(first)+next/weight : 0.f;
            }
            constants.taps[i/2][i%2*2] = offset;
            constants.taps[i/2][i%2*2+1] = weight/total;
        }
    };
    ID3D12Resource* picture = backdrop_source_.Get();
    float picture_w = float(width_), picture_h = float(height_);
    if (factor > 1) {
        bind({picture,picture,picture},picture_w,picture_h);
        pass(1,backdrop_reduce_.Get(),area);
        picture = backdrop_small_[1].Get(); picture_w = float(small_w); picture_h = float(small_h);
    }
    gaussian(sigma_x,1,0);
    bind({picture,picture,picture},picture_w,picture_h);
    pass(0,backdrop_blur_.Get(),area);
    gaussian(sigma_y,0,1);
    picture = backdrop_small_[0].Get();
    bind({picture,picture,picture},float(small_w),float(small_h));
    pass(1,backdrop_blur_.Get(),area);
    picture = backdrop_small_[1].Get();
    bind({picture,overlay_slots_[slot].texture.Get(),backdrop_source_.Get()},float(small_w),float(small_h));
    const D3D12_VIEWPORT view{layer.x*width_,layer.y*height_,layer.span_x*width_,layer.span_y*height_,0,1};
    list_->RSSetViewports(1,&view);
    const D3D12_RECT window{0,0,LONG(width_),LONG(height_)};
    list_->RSSetScissorRects(1,&window);
    list_->OMSetRenderTargets(1,&output,FALSE,nullptr);
    list_->SetPipelineState(backdrop_pipeline_.Get());
    list_->DrawInstanced(3,1,0,0);
    list_->SetPipelineState(overlay_pipeline_.Get());
}

void D3D12Surface::upload_overlay(const WindowOverlay& overlay, size_t slot) {
    auto& cache = overlay_slots_.at(slot);
    D3D12_RESOURCE_DESC tex{};
    tex.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    tex.Width = overlay.width;
    tex.Height = overlay.height;
    tex.MipLevels = tex.DepthOrArraySize = tex.SampleDesc.Count = 1;
    tex.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    UINT64 bytes;
    device_->GetCopyableFootprints(&tex,0,1,0,&footprint,nullptr,nullptr,&bytes);
    if (!cache.texture || cache.texture->GetDesc().Width != tex.Width || cache.texture->GetDesc().Height != tex.Height) {
        D3D12_HEAP_PROPERTIES heap{};
        heap.CreationNodeMask = heap.VisibleNodeMask = 1;
        heap.Type = D3D12_HEAP_TYPE_DEFAULT;
        check(device_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&tex,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
              nullptr,IID_PPV_ARGS(cache.texture.ReleaseAndGetAddressOf())), "Allocate UIKit overlay texture");
        auto buffer = tex;
        buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        buffer.Width = bytes;
        buffer.Height = 1;
        buffer.Format = DXGI_FORMAT_UNKNOWN;
        buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        heap.Type = D3D12_HEAP_TYPE_UPLOAD;
        check(device_->CreateCommittedResource(&heap,D3D12_HEAP_FLAG_NONE,&buffer,D3D12_RESOURCE_STATE_GENERIC_READ,
              nullptr,IID_PPV_ARGS(cache.upload.ReleaseAndGetAddressOf())), "Allocate UIKit overlay upload");
    }
    void* mapping;
    D3D12_RANGE no_read{};
    check(cache.upload->Map(0,&no_read,&mapping), "Map UIKit overlay");
    size_t row = size_t(overlay.width)*4;
    for (UINT y = 0; y < overlay.height; ++y)
        std::memcpy(static_cast<uint8_t*>(mapping)+size_t(y)*footprint.Footprint.RowPitch,overlay.rgba.data()+y*row,row);
    cache.upload->Unmap(0,nullptr);
    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Transition = {cache.texture.Get(),0,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,D3D12_RESOURCE_STATE_COPY_DEST};
    list_->ResourceBarrier(1,&barrier);
    D3D12_TEXTURE_COPY_LOCATION dst{cache.texture.Get(),D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src{cache.upload.Get(),D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint = footprint;
    list_->CopyTextureRegion(&dst,0,0,0,&src,nullptr);
    std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
    list_->ResourceBarrier(1,&barrier);
    cache.revision = overlay.bitmap_revision;
}

void D3D12Surface::blend_overlay(const WindowOverlay& overlay) {
    if (!recording_ || !overlay.revision) throw std::invalid_argument("invalid UIKit overlay");
    if (!overlay_pipeline_) create_overlay_pipeline();
    const size_t count = overlay.layers.empty() ? 1 : overlay.layers.size();
    if (count > 128) throw std::invalid_argument("too many UIKit overlay planes");
    overlay_slots_.resize(count);
    backdrop_retired_.clear(); // the previous frame is complete
    const UINT stride = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    if (overlay_view_count_ < count * kOverlayViews) {
        D3D12_DESCRIPTOR_HEAP_DESC srv{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,UINT(count*kOverlayViews),D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        check(device_->CreateDescriptorHeap(&srv,IID_PPV_ARGS(overlay_view_.ReleaseAndGetAddressOf())), "Create UIKit overlay SRV heap");
        overlay_view_count_ = count * kOverlayViews;
    }
    transition(D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto rtv = views_->GetCPUDescriptorHandleForHeapStart();
    rtv.ptr += index_*descriptor_stride_;
    list_->OMSetRenderTargets(1,&rtv,FALSE,nullptr);
    D3D12_RECT rect{0,0,LONG(width_),LONG(height_)};
    list_->RSSetScissorRects(1,&rect);
    list_->SetGraphicsRootSignature(overlay_root_.Get());
    list_->SetPipelineState(overlay_pipeline_.Get());
    ID3D12DescriptorHeap* heaps[] = {overlay_view_.Get()};
    list_->SetDescriptorHeaps(1,heaps);
    list_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    for (size_t slot = 0; slot < count; ++slot) {
        const auto& layer = overlay.layers.empty() ? overlay : overlay.layers[slot];
        auto& cache = overlay_slots_[slot];
        if (!layer.rgba.empty()) {
            if (layer.rgba.size() != size_t(layer.width)*layer.height*4) throw std::invalid_argument("UIKit overlay bitmap size");
            if (cache.revision != layer.bitmap_revision) upload_overlay(layer,slot);
        }
        cache.gpu_texture = layer.texture;
        if (layer.backdrop) {
            blend_backdrop(layer,slot,rtv);
            continue;
        }
        D3D12_VIEWPORT viewport{layer.x*width_,layer.y*height_,layer.span_x*width_,layer.span_y*height_,0,1};
        list_->RSSetViewports(1,&viewport);
        for (unsigned kind = 0; kind < 2; ++kind) {
            ID3D12Resource* texture = kind ? cache.gpu_texture.Get() : (!layer.rgba.empty() ? cache.texture.Get() : nullptr);
            if (!texture) continue;
            auto cpu = overlay_view_->GetCPUDescriptorHandleForHeapStart(); cpu.ptr += (slot*kOverlayViews+kind*3)*stride;
            auto gpu = overlay_view_->GetGPUDescriptorHandleForHeapStart(); gpu.ptr += (slot*kOverlayViews+kind*3)*stride;
            device_->CreateShaderResourceView(texture,nullptr,cpu);
            D3D12_RESOURCE_BARRIER barrier{};
            barrier.Transition = {texture,0,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE};
            if (kind) list_->ResourceBarrier(1,&barrier);
            list_->SetGraphicsRootDescriptorTable(0,gpu);
            list_->DrawInstanced(3,1,0,0);
            if (kind) {
                std::swap(barrier.Transition.StateBefore,barrier.Transition.StateAfter);
                list_->ResourceBarrier(1,&barrier);
            }
        }
    }
}
}
