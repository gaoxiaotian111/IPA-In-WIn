#include "d3d12_metal.h"
#include <algorithm>
#include <cmath>
#include <sstream>
#include <stdexcept>

namespace ipa {
namespace {
D3D12_SAMPLER_DESC constant_sampler(const std::string& config) {
    // Metal Shading Language specification, sampler state. Only spellings
    // mapped here reach D3D12. Unrecognized sampler attributes stop compilation/use.
    D3D12_SAMPLER_DESC s{};
    s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    s.MaxAnisotropy = 1;
    s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    D3D12_FILTER_TYPE min = D3D12_FILTER_TYPE_POINT, mag = min, mip = min;
    auto reduction = D3D12_FILTER_REDUCTION_TYPE_STANDARD;
    std::istringstream terms(config);
    std::string term;
    while (std::getline(terms,term,',')) {
        auto left = term.find_first_not_of(" \t\r\n"), right = term.find_last_not_of(" \t\r\n");
        if (left == std::string::npos) throw std::invalid_argument("empty Metal constexpr sampler term");
        term = term.substr(left,right-left+1);
        if (term == "filter::linear") min = mag = D3D12_FILTER_TYPE_LINEAR;
        else if (term == "filter::nearest") min = mag = D3D12_FILTER_TYPE_POINT;
        else if (term == "min_filter::linear") min = D3D12_FILTER_TYPE_LINEAR;
        else if (term == "min_filter::nearest") min = D3D12_FILTER_TYPE_POINT;
        else if (term == "mag_filter::linear") mag = D3D12_FILTER_TYPE_LINEAR;
        else if (term == "mag_filter::nearest") mag = D3D12_FILTER_TYPE_POINT;
        else if (term == "address::clamp_to_edge" || term == "coord::normalized") continue;
        else if (term == "address::repeat") s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_WRAP;
        else if (term == "address::mirrored_repeat") s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        else if (term == "mip_filter::linear" || term == "mip_filter::nearest") {
            mip = term == "mip_filter::linear" ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
            s.MaxLOD = D3D12_FLOAT32_MAX;
        } else if (term == "compare_func::greater_equal") {
            s.ComparisonFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
            reduction = D3D12_FILTER_REDUCTION_TYPE_COMPARISON;
        } else throw std::invalid_argument("Metal constexpr sampler " + term);
    }
    s.Filter = D3D12_ENCODE_BASIC_FILTER(min,mag,mip,reduction);
    return s;
}
}

ID3D12DescriptorHeap* MetalGraphics::constant_samplers(Function& fn) {
    if (!fn.constant_samplers) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, UINT(fn.bindings.size()), D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(device_->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&fn.constant_samplers)))) throw std::runtime_error("Metal constexpr sampler heap");
        auto handle = fn.constant_samplers->GetCPUDescriptorHandleForHeapStart();
        for (const auto& arg : fn.bindings) {
            if (arg.kind == MetalShaderBinding::ConstantSampler) {
                auto sampler = constant_sampler(arg.configuration);
                device_->CreateSampler(&sampler,handle);
            }
            handle.ptr += descriptor_step_[1];
        }
    }
    return fn.constant_samplers.Get();
}

// Metal returns zero for a resource that is not bound. D3D12 does so for a
// null descriptor of the declared dimension.
static void null_view(ID3D12Device* device, const MetalShaderBinding& arg, D3D12_CPU_DESCRIPTOR_HANDLE dst) {
    if (arg.writable) throw std::invalid_argument("unbound writable Metal resource " + std::to_string(arg.slot));
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (arg.kind == MetalShaderBinding::Buffer) {
        v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        v.Format = arg.stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
        v.Buffer = {0, 1, arg.stride, arg.stride ? D3D12_BUFFER_SRV_FLAG_NONE : D3D12_BUFFER_SRV_FLAG_RAW};
    } else {
        if (!arg.dimension) throw std::invalid_argument("unbound Metal texture " + std::to_string(arg.slot));
        v.ViewDimension = D3D12_SRV_DIMENSION(arg.dimension);
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        switch (v.ViewDimension) { // the mip count has the same place in every other view
        case D3D12_SRV_DIMENSION_TEXTURE2DMS: break;
        case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: v.Texture2DMSArray.ArraySize = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: v.Texture1DArray.MipLevels = v.Texture1DArray.ArraySize = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: v.Texture2DArray.MipLevels = v.Texture2DArray.ArraySize = 1; break;
        case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: v.TextureCubeArray.MipLevels = v.TextureCubeArray.NumCubes = 1; break;
        default: v.Texture2D.MipLevels = 1;
        }
    }
    device->CreateShaderResourceView(nullptr, &v, dst);
}

ID3D12DescriptorHeap* MetalGraphics::default_sampler() {
    if (!default_sampler_) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
        if (FAILED(device_->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&default_sampler_)))) throw std::runtime_error("Metal default sampler heap");
        auto handle = default_sampler_->GetCPUDescriptorHandleForHeapStart();
        D3D12_SAMPLER_DESC s{};
        s.AddressU = s.AddressV = s.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        s.MaxAnisotropy = 1;
        s.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        s.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        device_->CreateSampler(&s, handle);
        handle.ptr += descriptor_step_[1];
        s.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        device_->CreateSampler(&s, handle);
    }
    return default_sampler_.Get();
}

ID3D12CommandSignature* MetalGraphics::indirect_signature(D3D12_INDIRECT_ARGUMENT_TYPE type) {
    const bool draw = type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW, indexed = type == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;
    auto& signature = indirect_[draw ? 0 : indexed ? 1 : 2];
    if (!signature) {
        D3D12_INDIRECT_ARGUMENT_DESC argument{type};
        D3D12_COMMAND_SIGNATURE_DESC desc{UINT(draw ? sizeof(D3D12_DRAW_ARGUMENTS) : indexed ? sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) : sizeof(D3D12_DISPATCH_ARGUMENTS)), 1, &argument, 0};
        if (FAILED(device_->CreateCommandSignature(&desc,nullptr,IID_PPV_ARGS(&signature)))) throw std::runtime_error("CreateCommandSignature");
    }
    return signature.Get();
}

// Arguments of an indirect command that the CPU wrote before the commit.
// Otherwise false: the GPU reads them.
bool MetalGraphics::read_indirect(PendingCommands& pending, uint64_t buffer, uint64_t offset, std::span<uint32_t> values) {
    const auto& b = buffers_.at(buffer);
    if (offset % 4 || offset > b.length || values.size_bytes() > b.length - offset) throw std::invalid_argument("Metal indirect arguments range");
    return read_shared(pending, buffer, offset, values.data(), values.size_bytes());
}

void MetalGraphics::encode_draw(ID3D12GraphicsCommandList* list, PendingCommands& pending, DescriptorTables& pages,
                                const IPAMetalDraw& d, ResourceStates& active_states) {
    auto& pipeline = *pipelines_.at(d.pipeline);
    constexpr D3D_PRIMITIVE_TOPOLOGY primitives[] = {D3D_PRIMITIVE_TOPOLOGY_POINTLIST, D3D_PRIMITIVE_TOPOLOGY_LINELIST,
        D3D_PRIMITIVE_TOPOLOGY_LINESTRIP,D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST,D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP};
    if (d.primitive >= std::size(primitives)) throw std::invalid_argument("MTLPrimitiveType");
    auto topology = d.primitive == 0 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT :
                    d.primitive <= 2 ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    list->SetPipelineState(draw_state(pipeline,d,topology));
    list->SetGraphicsRootSignature(graphics_root_.Get());
    list->IASetPrimitiveTopology(primitives[d.primitive]);

    // Required states of the few resources of one draw.
    struct Use { ID3D12Resource* resource; SubresourceRange range; D3D12_RESOURCE_STATES state; };
    Use uses[8 + 8 + 1 + 31 + 1 + 2 * (31 + 128)];
    size_t use_count = 0;
    const auto write_to = [&](Texture& t, D3D12_RESOURCE_STATES state) {
        for (size_t i = 0; i < use_count; ++i) if (uses[i].resource == t.resource.Get() && uses[i].range.overlaps(t.target))
            throw std::invalid_argument("Metal render pass with the same attachment twice");
        activate(list,t.resource.Get(),t.shared->activate);
        uses[use_count++] = {t.resource.Get(), t.target, state};
    };
    if (!std::all_of(std::begin(d.viewport),std::end(d.viewport),[](double v){return std::isfinite(v);}))
        throw std::invalid_argument("Metal viewport bounds");
    const D3D12_RECT scissor = pipeline.info.rasterization
        ? D3D12_RECT{LONG(d.scissor[0]),LONG(d.scissor[1]),LONG(d.scissor[0]+d.scissor[2]),LONG(d.scissor[1]+d.scissor[3])}
        : D3D12_RECT{};
    // Pixels that this draw can touch.
    const D3D12_RECT area{(std::max)(scissor.left, LONG(std::clamp(std::floor(d.viewport[0]),0.0,16384.0))),
        (std::max)(scissor.top, LONG(std::clamp(std::floor(d.viewport[1]),0.0,16384.0))),
        (std::min)(scissor.right, LONG(std::clamp(std::ceil(d.viewport[0]+d.viewport[2]),0.0,16384.0))),
        (std::min)(scissor.bottom, LONG(std::clamp(std::ceil(d.viewport[1]+d.viewport[3]),0.0,16384.0)))};
    D3D12_CPU_DESCRIPTOR_HANDLE colors[8]{}, depth{};
    bool depth_written = false;
    const auto read_from = [&](ID3D12Resource* resource, const SubresourceRange& range, D3D12_RESOURCE_STATES state) {
        bool known = false;
        for (size_t i = 0; i < use_count; ++i) {
            auto& use = uses[i];
            if (use.resource != resource || !use.range.overlaps(range)) continue;
            if (use.state == D3D12_RESOURCE_STATE_DEPTH_WRITE && !depth_written) {
                // Depth tests and shader reads of the same texture, without writes.
                use.state = D3D12_RESOURCE_STATE_DEPTH_READ;
                depth.ptr += device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
            }
            if (use.state & (D3D12_RESOURCE_STATE_RENDER_TARGET | D3D12_RESOURCE_STATE_DEPTH_WRITE))
                throw std::invalid_argument("Metal simultaneous shader read and render-target write");
            state = use.state |= state;
            known |= use.range == range;
        }
        if (!known) uses[use_count++] = {resource, range, state};
    };
    for (unsigned i = 0; i < std::size(d.color); ++i) {
        if (!d.color[i] && i >= pipeline.base.NumRenderTargets) continue;
        if (!d.color[i]) throw std::invalid_argument("missing Metal color attachment " + std::to_string(i));
        auto& target = textures_.at(d.color[i]);
        if (i < pipeline.base.NumRenderTargets && pipeline.base.RTVFormats[i] != DXGI_FORMAT_UNKNOWN &&
            (target.descriptor.format != pipeline.info.colors[i].format || target.descriptor.samples != pipeline.info.samples))
            throw std::invalid_argument("Metal render pipeline color attachment " + std::to_string(i) + ": texture format " +
                std::to_string(target.descriptor.format) + " samples " + std::to_string(target.descriptor.samples) + ", pipeline format " +
                std::to_string(pipeline.info.colors[i].format) + " samples " + std::to_string(pipeline.info.samples));
        colors[i] = render_view(target);
        write_to(target, D3D12_RESOURCE_STATE_RENDER_TARGET);
    }
    const bool depth_attached = d.depth_texture && pipeline.base.DSVFormat != DXGI_FORMAT_UNKNOWN; // a pipeline can ignore it
    if (depth_attached) {
        auto& t = textures_.at(d.depth_texture);
        if (texture_format(t.descriptor.format) != pipeline.base.DSVFormat || t.descriptor.samples != pipeline.info.samples)
            throw std::invalid_argument("Metal render pipeline depth attachment layout: texture format " + std::to_string(t.descriptor.format) +
                " samples " + std::to_string(t.descriptor.samples) + ", pipeline depth " + std::to_string(pipeline.info.depth_format) +
                " stencil " + std::to_string(pipeline.info.stencil_format) + " samples " + std::to_string(pipeline.info.samples));
        depth = depth_view(t);
        if (d.depth_state) {
            const auto& s = depth_states_.at(d.depth_state);
            depth_written = (s.DepthEnable && s.DepthWriteMask) || (s.StencilEnable && (s.FrontFace.StencilWriteMask || s.BackFace.StencilWriteMask));
        }
        write_to(t, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    } else if (pipeline.base.DSVFormat != DXGI_FORMAT_UNKNOWN) throw std::invalid_argument("missing Metal depth/stencil attachment");

    uint32_t count = d.count, instances = d.instances, first = d.first, base_instance = d.base_instance, first_index = 0;
    int32_t base_vertex = d.base_vertex;
    BufferView indirect{};
    if (d.indirect_buffer) {
        uint32_t values[5]{};
        if (read_indirect(pending, d.indirect_buffer, d.indirect_offset, std::span(values, d.index_buffer ? 5 : 4))) {
            count = values[0];
            instances = values[1];
            base_instance = values[d.index_buffer ? 4 : 3];
            if (d.index_buffer) { first_index = values[2]; base_vertex = int32_t(values[3]); }
            else first = values[2];
        } else {
            if (pipeline.vertex->linkage.base_ids) throw std::invalid_argument("Metal base vertex or instance from indirect arguments written by the GPU");
            indirect = readable(pending, d.indirect_buffer, 0);
            if (indirect.tracked) read_from(indirect.resource, {}, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT);
        }
    }
    if (!indirect.resource && (!count || !instances)) return;

    // Bind only slots referenced by the vertex descriptor. Constant/instance
    // step functions are encoded by the pipeline input layout.
    for (const auto& a : pipeline.attributes) {
        auto slot = a.InputSlot;
        const auto& binding = d.stages[0].buffers[slot];
        auto& b = buffers_.at(binding.handle);
        if (binding.offset > b.length || b.length-binding.offset > UINT_MAX) throw std::invalid_argument("Metal vertex buffer view range");
        const auto source = readable(pending,binding.handle,0);
        D3D12_VERTEX_BUFFER_VIEW view{source.resource->GetGPUVirtualAddress()+source.offset+binding.offset,
            UINT(b.length-binding.offset),pipeline.info.layouts[slot].stride};
        if (source.tracked) read_from(source.resource, {}, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER);
        list->IASetVertexBuffers(slot,1,&view);
    }
    if (d.index_buffer) {
        auto& b = buffers_.at(d.index_buffer);
        unsigned width = d.index_type == 0 ? 2 : 4;
        if (d.index_type > 1 || d.index_offset % width || d.index_offset > b.length ||
            (!d.indirect_buffer && uint64_t(count)*width > b.length-d.index_offset) || b.length-d.index_offset > UINT_MAX)
            throw std::invalid_argument("Metal index buffer view range");
        const auto source = readable(pending,d.index_buffer,0);
        D3D12_INDEX_BUFFER_VIEW view{source.resource->GetGPUVirtualAddress()+source.offset+d.index_offset,
            d.indirect_buffer ? UINT(b.length-d.index_offset) : count*width,width == 2 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
        if (source.tracked) read_from(source.resource, {}, D3D12_RESOURCE_STATE_INDEX_BUFFER);
        list->IASetIndexBuffer(&view);
    }

    ID3D12DescriptorHeap* tables[2]{};
    UINT table_offset[2]{};
    constexpr UINT per_stage[] = {326,32};
    const D3D12_DESCRIPTOR_HEAP_TYPE kinds[] = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER};
    bool used[2][2]{};
    for (unsigned stage = 0; stage < 2; ++stage) {
        const auto& function = stage == 0 ? pipeline.vertex : pipeline.fragment;
        if (!function) continue;
        for (size_t index = 0; index < function->bindings.size(); ++index) {
            const auto& arg = function->bindings[index];
            const unsigned table = arg.kind == MetalShaderBinding::Sampler || arg.kind == MetalShaderBinding::ConstantSampler;
            if (arg.writable) throw std::invalid_argument("Metal render-stage writable shader resource " + std::to_string(arg.slot));
            if (!tables[table]) {
                const UINT slots = 2*per_stage[table];
                if (!pages.current[table] || pages.used[table] == pages.draws_per_page) {
                    auto& kept = pages.pages[table];
                    if (pages.next_page[table] == kept.size()) {
                        D3D12_DESCRIPTOR_HEAP_DESC desc{kinds[table],slots*pages.draws_per_page,D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
                        Ptr<ID3D12DescriptorHeap> heap;
                        if (FAILED(device_->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)))) throw std::runtime_error("Metal draw descriptor heap");
                        kept.push_back(std::move(heap));
                    }
                    pages.current[table] = kept[pages.next_page[table]++].Get();
                    pages.used[table] = 0;
                }
                tables[table] = pages.current[table];
                table_offset[table] = slots * pages.used[table]++;
            }
            used[stage][table] = true;
            unsigned offset = arg.slot;
            if (arg.kind == MetalShaderBinding::Buffer) offset += 128;
            if (arg.kind == MetalShaderBinding::ConstantSampler) offset += 16;
            if (arg.kind == MetalShaderBinding::Attachment) offset += 318;
            if ((table && arg.slot >= 16) || (arg.kind == MetalShaderBinding::Buffer && arg.slot >= 31) ||
                (arg.kind == MetalShaderBinding::Texture && arg.slot >= 128))
                throw std::invalid_argument("Metal shader binding index " + std::to_string(arg.slot));
            auto dst = tables[table]->GetCPUDescriptorHandleForHeapStart();
            const UINT step = descriptor_step_[table];
            dst.ptr += size_t(table_offset[table]+stage*per_stage[table]+offset)*step;
            if (arg.kind == MetalShaderBinding::ConstantSampler) {
                auto src = constant_samplers(*function)->GetCPUDescriptorHandleForHeapStart();
                src.ptr += index*step;
                device_->CopyDescriptorsSimple(1,dst,src,kinds[table]);
            } else if (arg.kind == MetalShaderBinding::Sampler) {
                auto id = d.stages[stage].samplers[arg.slot];
                auto src = (id ? sampler_descriptors(id, arg.integer_sampler).Get() : default_sampler())->GetCPUDescriptorHandleForHeapStart();
                src.ptr += arg.comparison ? step : 0;
                device_->CopyDescriptorsSimple(1,dst,src,kinds[table]);
                continue;
            } else {
                ID3D12Resource* resource;
                SubresourceRange range;
                bool tracked = true;
                if (arg.kind == MetalShaderBinding::Buffer) {
                    const auto& binding = d.stages[stage].buffers[arg.slot];
                    if (!binding.handle) { null_view(device_.Get(),arg,dst); continue; }
                    auto& b = buffers_.at(binding.handle);
                    auto stride = arg.stride ? arg.stride : 4;
                    const auto count = arg.stride ? (b.length-binding.offset)/stride : (b.length-binding.offset+3)/4;
                    if (binding.offset >= b.length || binding.offset % stride || count > UINT_MAX || !count)
                        throw std::invalid_argument("Metal shader buffer view offset " + std::to_string(binding.offset) +
                            " length " + std::to_string(b.length) + " stride " + std::to_string(stride));
                    const auto source = shader_readable(pending,binding.handle,binding.offset,arg.stride);
                    resource = source.resource;
                    tracked = source.tracked;
                    D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
                    srv.Format = arg.stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
                    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
                    srv.Buffer = {source.offset/stride,UINT(count),arg.stride,
                        arg.stride ? D3D12_BUFFER_SRV_FLAG_NONE : D3D12_BUFFER_SRV_FLAG_RAW};
                    device_->CreateShaderResourceView(resource,&srv,dst);
                } else if (arg.kind == MetalShaderBinding::Attachment) {
                    auto& t = textures_.at(arg.slot < 8 ? d.color[arg.slot] : 0);
                    const auto view = fetch_attachment(list,pending,t,area,active_states);
                    resource = t.fetch.Get();
                    device_->CopyDescriptorsSimple(1,dst,view->GetCPUDescriptorHandleForHeapStart(),kinds[table]);
                } else {
                    auto id = d.stages[stage].textures[arg.slot];
                    if (!id) { null_view(device_.Get(),arg,dst); continue; }
                    auto& t = textures_.at(id);
                    resource = t.resource.Get();
                    range = t.all;
                    activate(list,resource,t.shared->activate);
                    device_->CopyDescriptorsSimple(1,dst,texture_srv(t)->GetCPUDescriptorHandleForHeapStart(),kinds[table]);
                }
                if (!tracked) continue;
                read_from(resource, range, stage ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            }
        }
    }
    ID3D12DescriptorHeap* active[2]{};
    UINT active_count = 0;
    for (auto* heap : tables) if (heap) active[active_count++] = heap;
    // Heaps of both kinds stay bound until a draw moves to another page.
    if (active_count && ((tables[0] && tables[0] != pages.bound[0]) || (tables[1] && tables[1] != pages.bound[1]))) {
        for (int i = 0; i < 2; ++i) if (tables[i]) pages.bound[i] = tables[i];
        active_count = 0;
        for (auto* heap : pages.bound) if (heap) active[active_count++] = heap;
        list->SetDescriptorHeaps(active_count, active);
    }
    for (unsigned stage = 0; stage < 2; ++stage) for (unsigned table = 0; table < 2; ++table) {
        if (!used[stage][table]) continue;
        auto base = tables[table]->GetGPUDescriptorHandleForHeapStart();
        base.ptr += uint64_t(table_offset[table]+stage*per_stage[table])*descriptor_step_[table];
        list->SetGraphicsRootDescriptorTable(stage*2+table,base);
    }
    for (size_t i = 0; i < use_count; ++i) active_states.use(uses[i].resource, uses[i].range, uses[i].state);
    active_states.flush(list);
    list->OMSetRenderTargets(pipeline.base.NumRenderTargets,colors,FALSE,depth_attached ? &depth : nullptr);
    list->OMSetStencilRef(d.stencil_ref);
    list->OMSetBlendFactor(d.blend_color);
    D3D12_VIEWPORT viewport{float(d.viewport[0]),float(d.viewport[1]),float(d.viewport[2]),float(d.viewport[3]),
        float(d.viewport[4]),float(d.viewport[5])};
    if (viewport.Width < 0 || viewport.Height < 0 || viewport.MinDepth < 0 || viewport.MaxDepth > 1 ||
        viewport.MinDepth > viewport.MaxDepth) throw std::invalid_argument("Metal viewport bounds/depth");
    list->RSSetViewports(1,&viewport);
    if (topology == D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT && !pipeline.vertex->linkage.point_geometry.empty()) {
        const float scale[] = {viewport.Width ? 1.0f/viewport.Width : 0, viewport.Height ? 1.0f/viewport.Height : 0};
        list->SetGraphicsRoot32BitConstants(5,2,scale,0);
    }
    list->RSSetScissorRects(1,&scissor);
    if (pipeline.vertex->linkage.base_ids) {
        const UINT base[] = {d.index_buffer ? UINT(base_vertex) : first, base_instance};
        list->SetGraphicsRoot32BitConstants(4,2,base,0);
    }
    if (!pages.fetched.empty())
        for (auto id : d.color) if (id) {
            const auto& t = textures_.at(id);
            pages.fetched.erase({t.resource.Get(), t.first_level + t.first_slice * t.resource->GetDesc().MipLevels});
        }
    if (indirect.resource) list->ExecuteIndirect(indirect_signature(d.index_buffer ? D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED : D3D12_INDIRECT_ARGUMENT_TYPE_DRAW),
                                                 1, indirect.resource, indirect.offset + d.indirect_offset, nullptr, 0);
    else if (d.index_buffer) list->DrawIndexedInstanced(count,instances,first_index,base_vertex,base_instance);
    else list->DrawInstanced(count,instances,first,base_instance);
}

namespace {
bool is_sampler(const MetalShaderBinding& arg) {
    return arg.kind == MetalShaderBinding::Sampler || arg.kind == MetalShaderBinding::ConstantSampler;
}
}

uint32_t MetalGraphics::compute_width() const {
    if (!compute_width_)
        throw std::invalid_argument("MTLComputePipelineState threadExecutionWidth requires a fixed or selectable D3D12 wave width");
    return compute_width_;
}

void MetalGraphics::prepare_compute(uint64_t id) {
    auto& fn = *functions_.at(id);
    if (!fn.profile.starts_with("cs_")) throw std::invalid_argument("Metal compute pipeline needs a kernel function");
    if (fn.compute_state) return;
    std::vector<D3D12_DESCRIPTOR_RANGE> ranges[2];
    for (const auto& arg : fn.bindings) {
        bool sampler = is_sampler(arg);
        if (arg.slot >= (sampler ? 16u : arg.kind == MetalShaderBinding::Buffer ? 31u : 128u))
            throw std::invalid_argument("Metal compute binding index " + std::to_string(arg.slot));
        auto type = sampler ? D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER :
                    arg.writable ? D3D12_DESCRIPTOR_RANGE_TYPE_UAV : D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        UINT space = arg.kind == MetalShaderBinding::Buffer ? 1 : arg.kind == MetalShaderBinding::ConstantSampler ? 2 : 0;
        ranges[sampler].push_back({type,1,arg.slot,space,UINT(ranges[sampler].size())});
    }
    D3D12_ROOT_PARAMETER params[3]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants = {0,3,8}; // b0, space3: uint3 grid, padding, four sRGB texture-slot masks.
    UINT count = 1;
    for (const auto& table : ranges) if (!table.empty()) {
        params[count].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[count++].DescriptorTable = {UINT(table.size()),table.data()};
    }
    D3D12_ROOT_SIGNATURE_DESC desc{count,params,0,nullptr,D3D12_ROOT_SIGNATURE_FLAG_NONE};
    Ptr<ID3DBlob> bytes, error;
    if (FAILED(D3D12SerializeRootSignature(&desc,D3D_ROOT_SIGNATURE_VERSION_1,&bytes,&error)))
        throw std::runtime_error(error ? static_cast<const char*>(error->GetBufferPointer()) : "Metal compute root signature");
    Ptr<ID3D12RootSignature> root;
    if (FAILED(device_->CreateRootSignature(0,bytes->GetBufferPointer(),bytes->GetBufferSize(),IID_PPV_ARGS(&root))))
        throw std::runtime_error("CreateRootSignature for Metal compute");
    D3D12_COMPUTE_PIPELINE_STATE_DESC pipeline{};
    pipeline.pRootSignature = root.Get();
    pipeline.CS = {fn.dxil.data(),fn.dxil.size()};
    if (FAILED(device_->CreateComputePipelineState(&pipeline,IID_PPV_ARGS(&fn.compute_state))))
        throw std::runtime_error("CreateComputePipelineState for " + fn.name);
    fn.compute_root = std::move(root);
}

void MetalGraphics::encode_dispatch(ID3D12GraphicsCommandList* list, PendingCommands& pending, DescriptorTables& pages,
                                    const IPAMetalDispatch& d, ResourceStates& active_states) {
    uint32_t groups[3]{d.groups[0], d.groups[1], d.groups[2]}, grid[3]{d.grid[0], d.grid[1], d.grid[2]};
    BufferView indirect{};
    if (d.indirect_buffer) { // `grid` holds the threadgroup size
        if (read_indirect(pending, d.indirect_buffer, d.indirect_offset, groups)) {
            if (!groups[0] || !groups[1] || !groups[2]) return;
            for (int i = 0; i < 3; ++i) grid[i] *= groups[i];
        } else indirect = readable(pending, d.indirect_buffer, 0);
    }
    auto& heaps = pages.compute;
    pages.bound[0] = pages.bound[1] = nullptr; // this call binds heaps of its own
    auto& fn = *functions_.at(d.function);
    prepare_compute(d.function);
    list->SetPipelineState(fn.compute_state.Get());
    list->SetComputeRootSignature(fn.compute_root.Get());
    list->SetComputeRoot32BitConstants(0,3,grid,0);
    uint32_t srgb_slots[4]{};
    constexpr D3D12_DESCRIPTOR_HEAP_TYPE kinds[]{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER};
    UINT sizes[2]{}, offsets[2]{}, active_count = 0;
    ID3D12DescriptorHeap* tables[2]{}, *active[2]{};
    for (const auto& arg : fn.bindings) ++sizes[is_sampler(arg)];
    for (unsigned i = 0; i < 2; ++i) if (sizes[i]) {
        D3D12_DESCRIPTOR_HEAP_DESC desc{kinds[i],sizes[i],D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE,0};
        Ptr<ID3D12DescriptorHeap> heap;
        if (FAILED(device_->CreateDescriptorHeap(&desc,IID_PPV_ARGS(&heap)))) throw std::runtime_error("Metal compute descriptor heap");
        tables[i] = active[active_count++] = heap.Get();
        heaps.push_back(std::move(heap));
    }
    if (active_count) list->SetDescriptorHeaps(active_count,active);
    for (UINT i = 0; i < active_count; ++i)
        list->SetComputeRootDescriptorTable(i+1,active[i]->GetGPUDescriptorHandleForHeapStart());
    struct Use { ID3D12Resource* resource; SubresourceRange range; D3D12_RESOURCE_STATES state; };
    std::vector<Use> uses;
    if (indirect.tracked) uses.push_back({indirect.resource, {}, D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT});
    for (const auto& arg : fn.bindings) {
        unsigned table = is_sampler(arg);
        auto dst = tables[table]->GetCPUDescriptorHandleForHeapStart();
        UINT step = device_->GetDescriptorHandleIncrementSize(kinds[table]);
        dst.ptr += size_t(offsets[table]++)*step;
        if (arg.kind == MetalShaderBinding::ConstantSampler) {
            auto sampler = constant_sampler(arg.configuration);
            device_->CreateSampler(&sampler,dst);
            continue;
        }
        if (arg.kind == MetalShaderBinding::Sampler) {
            auto id = d.bindings.samplers[arg.slot];
            auto src = (id ? sampler_descriptors(id, arg.integer_sampler).Get() : default_sampler())->GetCPUDescriptorHandleForHeapStart();
            if (arg.comparison) src.ptr += step;
            device_->CopyDescriptorsSimple(1,dst,src,kinds[table]);
            continue;
        }
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav{};
        ID3D12Resource* resource;
        SubresourceRange range;
        bool tracked = true;
        if (arg.kind == MetalShaderBinding::Buffer) {
            auto binding = d.bindings.buffers[arg.slot];
            if (!binding.handle) { null_view(device_.Get(),arg,dst); continue; }
            auto& buf = buffers_.at(binding.handle);
            auto stride = arg.stride ? arg.stride : 4;
            if (binding.offset >= buf.length || binding.offset % stride || (buf.length-binding.offset+3)/stride > UINT_MAX ||
                (arg.stride && buf.length-binding.offset < stride)) throw std::invalid_argument("Metal compute buffer range or stride");
            const auto source = shader_readable(pending,binding.handle,binding.offset,arg.stride);
            auto first = source.offset/stride;
            auto count = UINT(arg.stride ? (buf.length-binding.offset)/stride : (buf.length-binding.offset+3)/4);
            resource = source.resource;
            tracked = source.tracked;
            srv.Format = uav.Format = arg.stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
            srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
            srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            srv.Buffer = {first,count,arg.stride,arg.stride ? D3D12_BUFFER_SRV_FLAG_NONE : D3D12_BUFFER_SRV_FLAG_RAW};
            uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            uav.Buffer = {first,count,arg.stride,0,arg.stride ? D3D12_BUFFER_UAV_FLAG_NONE : D3D12_BUFFER_UAV_FLAG_RAW};
        } else {
            auto id = d.bindings.textures[arg.slot];
            if (!id) { null_view(device_.Get(),arg,dst); continue; }
            auto& t = textures_.at(id);
            resource = t.resource.Get();
            range = t.all;
            activate(list,resource,t.shared->activate);
            if (!arg.writable) device_->CopyDescriptorsSimple(1,dst,texture_srv(t)->GetCPUDescriptorHandleForHeapStart(),kinds[table]);
            else {
                uav = writable_view(t);
                if (uav.Format != texture_format(t.descriptor.format)) {
                    if (!arg.srgb_uav) throw std::invalid_argument("Metal shader lacks sRGB UAV conversion");
                    srgb_slots[arg.slot / 32] |= 1u << (arg.slot % 32);
                }
            }
        }
        auto state = arg.writable ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        if (tracked) {
            bool known = false;
            for (auto& use : uses) {
                if (use.resource != resource || !use.range.overlaps(range)) continue;
                if (use.state != state && (use.state | state) & D3D12_RESOURCE_STATE_UNORDERED_ACCESS)
                    throw std::invalid_argument("Metal compute simultaneous SRV and UAV on one resource");
                state = use.state |= state;
                known |= use.range == range;
            }
            if (!known) uses.push_back({resource, range, state});
        }
        if (arg.writable) device_->CreateUnorderedAccessView(resource,nullptr,&uav,dst);
        else if (arg.kind == MetalShaderBinding::Buffer) device_->CreateShaderResourceView(resource,&srv,dst);
    }
    list->SetComputeRoot32BitConstants(0,4,srgb_slots,4);
    for (const auto& use : uses) active_states.use(use.resource, use.range, use.state);
    active_states.flush(list);
    if (indirect.resource) {
        list->ExecuteIndirect(indirect_signature(D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH), 1, indirect.resource, indirect.offset + d.indirect_offset, nullptr, 0);
        return;
    }
    for (auto n : groups) if (n > D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION)
        throw std::invalid_argument("D3D12 dispatch group count exceeds 65535");
    list->Dispatch(groups[0],groups[1],groups[2]);
}
} // namespace ipa
