#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "d3d12_metal.h"
#include "astc.h"
#include "etc.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <bit>
#include <sstream>
#include <stdexcept>

// Textures, views of their mips and slices, copies between them and mipmap generation.
namespace ipa {
namespace {
template<class T> using ComPtr = Microsoft::WRL::ComPtr<T>;
void check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) throw std::runtime_error(std::string(operation) + " failed " + std::to_string(uint32_t(hr)));
}
// The typeless format that can be viewed as `f`.
DXGI_FORMAT format_family(DXGI_FORMAT f) {
    static constexpr struct { DXGI_FORMAT typeless, last; } families[] = { // dxgiformat.h: consecutive members
        {DXGI_FORMAT_R32G32B32A32_TYPELESS, DXGI_FORMAT_R32G32B32A32_SINT}, {DXGI_FORMAT_R16G16B16A16_TYPELESS, DXGI_FORMAT_R16G16B16A16_SINT},
        {DXGI_FORMAT_R32G32_TYPELESS, DXGI_FORMAT_R32G32_SINT}, {DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_X32_TYPELESS_G8X24_UINT},
        {DXGI_FORMAT_R10G10B10A2_TYPELESS, DXGI_FORMAT_R10G10B10A2_UINT}, {DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_SINT},
        {DXGI_FORMAT_R16G16_TYPELESS, DXGI_FORMAT_R16G16_SINT}, {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_SINT},
        {DXGI_FORMAT_R8G8_TYPELESS, DXGI_FORMAT_R8G8_SINT}, {DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R16_SINT},
        {DXGI_FORMAT_R8_TYPELESS, DXGI_FORMAT_R8_SINT}, {DXGI_FORMAT_BC1_TYPELESS, DXGI_FORMAT_BC1_UNORM_SRGB},
        {DXGI_FORMAT_BC2_TYPELESS, DXGI_FORMAT_BC2_UNORM_SRGB}, {DXGI_FORMAT_BC3_TYPELESS, DXGI_FORMAT_BC3_UNORM_SRGB},
        {DXGI_FORMAT_BC4_TYPELESS, DXGI_FORMAT_BC4_SNORM}, {DXGI_FORMAT_BC5_TYPELESS, DXGI_FORMAT_BC5_SNORM},
        {DXGI_FORMAT_BC6H_TYPELESS, DXGI_FORMAT_BC6H_SF16}, {DXGI_FORMAT_BC7_TYPELESS, DXGI_FORMAT_BC7_UNORM_SRGB}};
    for (const auto& family : families) if (f >= family.typeless && f <= family.last) return family.typeless;
    if (f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8A8_TYPELESS;
    return f;
}
DXGI_FORMAT uav_format(DXGI_FORMAT format) {
    if (format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) return DXGI_FORMAT_R8G8B8A8_UNORM;
    if (format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) return DXGI_FORMAT_B8G8R8A8_UNORM;
    return format;
}
bool srgb_pair(DXGI_FORMAT family) {
    return family == DXGI_FORMAT_R8G8B8A8_TYPELESS || family == DXGI_FORMAT_B8G8R8A8_TYPELESS || family == DXGI_FORMAT_BC1_TYPELESS ||
        family == DXGI_FORMAT_BC2_TYPELESS || family == DXGI_FORMAT_BC3_TYPELESS || family == DXGI_FORMAT_BC7_TYPELESS;
}
UINT slices_of(const D3D12_RESOURCE_DESC& desc) { return desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize; }
UINT slices_of(const IPAMetalTextureDescriptor& info) { return info.array_length * (info.type == 5 || info.type == 6 ? 6 : 1); }
bool compatible_storage_formats(uint32_t a, uint32_t b) {
    if (a == metal_r8_srgb || b == metal_r8_srgb) return a == b;
    if (!etc_format(a) && !etc_format(b)) return true;
    // A decoded DXGI RGBA resource can represent several incompatible
    // compressed formats. Only the original format and its sRGB twin share blocks.
    return a == b || (a >= 178 && a <= 183 && (a & ~1u) == (b & ~1u));
}
}

D3D12_RESOURCE_DESC MetalGraphics::texture_desc(const IPAMetalTextureDescriptor& info) {
    // MTLTexture.h: cube arrayLength counts cubes; for other arrays it counts slices.
    bool cube = info.type == 5 || info.type == 6;
    bool volume = info.type == 7;
    bool one_dimensional = info.type == 0 || info.type == 1;
    bool array = info.type == 1 || info.type == 3 || info.type == 6 || info.type == 8;
    bool multisample = info.type == 4 || info.type == 8;
    bool pvrtc = info.format >= 160 && info.format <= 167;
    const bool blocks = astc_format(info.format).has_value() || etc_format(info.format).has_value();
    if (blocks && (one_dimensional || multisample || (info.usage & 6)))
        throw std::invalid_argument("MTLTexture compressed type " + std::to_string(info.type) + " or usage " + std::to_string(info.usage));
    if (pvrtc && (volume || one_dimensional || multisample || !std::has_single_bit(info.width) ||
                  !std::has_single_bit(info.height) || (info.usage & ~1u)))
        throw std::invalid_argument("MTLTexture PVRTC dimensions, type or usage");
    if (info.type > 8) throw std::invalid_argument("unsupported MTLTextureType " + std::to_string(info.type));
    if (!info.width || !info.height || !info.depth || !info.levels || !info.array_length ||
        (!array && info.array_length != 1) || (!volume && info.depth != 1) ||
        (one_dimensional && info.height != 1) || (cube && info.width != info.height) ||
        (multisample ? (info.samples != 2 && info.samples != 4) || info.levels != 1 : info.samples != 1) ||
        info.levels > std::bit_width(std::max({info.width,info.height,info.depth})))
        throw std::invalid_argument("MTLTextureDescriptor invalid dimensions, levels or sample count");
    uint64_t slices = volume ? info.depth : uint64_t(info.array_length) * (cube ? 6 : 1);
    if (slices > UINT16_MAX) throw std::invalid_argument("MTLTextureDescriptor array/depth overflow");
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = volume ? D3D12_RESOURCE_DIMENSION_TEXTURE3D :
                     one_dimensional ? D3D12_RESOURCE_DIMENSION_TEXTURE1D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    desc.Width = info.width;
    desc.Height = info.height;
    desc.DepthOrArraySize = UINT16(slices);
    desc.MipLevels = UINT16(info.levels);
    desc.SampleDesc.Count = info.samples;
    desc.Format = texture_format(info.format);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{desc.Format};
    check(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)), "D3D12 format support");
    const bool depth = info.format == 250 || info.format == 252 || info.format == 260;
    // Typeless storage: a depth view writes it and a shader view reads it. Any
    // texture has sRGB views (MTLTexture.h); MTLTextureUsagePixelFormatView allows others.
    const auto family = format_family(desc.Format);
    if (depth || (info.usage & 16) || srgb_pair(family)) desc.Format = family;
    if (depth) desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    else if (!pvrtc && !blocks && ((info.usage & 4) || (!info.usage && (support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET))))
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    const auto linear = uav_format(texture_format(info.format));
    if (linear != support.Format) {
        support = {linear};
        check(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)), "D3D12 linear UAV format support");
        if ((info.usage & 2) && !(support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))
            throw std::invalid_argument("D3D12 adapter lacks typed stores for Metal sRGB texture format " + std::to_string(info.format));
    }
    if (!pvrtc && !blocks && ((info.usage & 2) || (!info.usage && !multisample && !depth && (support.Support2 & D3D12_FORMAT_SUPPORT2_UAV_TYPED_STORE))))
        desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    return desc;
}

// Which part of the resource this texture or view stands for.
void MetalGraphics::set_ranges(Texture& t) {
    const auto desc = t.resource->GetDesc();
    const UINT slices = t.descriptor.type == 7 ? 1 : slices_of(t.descriptor);
    t.all = {t.first_level, t.descriptor.levels, t.first_slice, slices};
    if (t.descriptor.levels == desc.MipLevels && slices == slices_of(desc)) t.all = {};
    t.target = {t.first_level, 1, t.first_slice, 1};
    if (desc.MipLevels == 1 && slices_of(desc) == 1) t.target = {};
}

uint64_t MetalGraphics::create_texture(const IPAMetalTextureDescriptor& info, uint64_t heap_id) {
    Texture t;
    t.descriptor = info;
    t.resource = allocate_resource(texture_desc(info), heap_id, t.placement);
    if (!t.resource) return 0;
    t.shared = std::make_shared<Texture::Shared>();
    t.shared->activate = heap_id != 0;
    set_ranges(t);
    const auto id = next_handle_++;
    textures_.emplace(id, std::move(t));
    return id;
}

uint64_t MetalGraphics::new_texture_view(uint64_t parent, const IPAMetalTextureView& v) {
    const auto& base = textures_.at(parent);
    const auto desc = base.resource->GetDesc();
    Texture t;
    t.resource = base.resource;
    t.placement = base.placement;
    t.shared = base.shared;
    t.descriptor = v.info;
    t.first_level = base.first_level + v.level;
    t.first_slice = base.first_slice + v.slice;
    t.plane = base.plane + v.plane;
    const auto format = texture_format(v.info.format);
    if (!compatible_storage_formats(base.descriptor.format, v.info.format) ||
        (format != desc.Format && format_family(format) != desc.Format))
        throw std::invalid_argument("MTLTexture view of pixel format " + std::to_string(base.descriptor.format) + " as " + std::to_string(v.info.format));
    if (!v.info.levels || v.level >= base.descriptor.levels || v.info.levels > base.descriptor.levels - v.level || !v.info.array_length ||
        v.slice >= slices_of(base.descriptor) || slices_of(v.info) > slices_of(base.descriptor) - v.slice || v.info.samples != desc.SampleDesc.Count)
        throw std::invalid_argument("MTLTexture view levels or slices");
    set_ranges(t);
    const auto id = next_handle_++;
    textures_.emplace(id, std::move(t));
    return id;
}

// Attachments are one mip of one slice. The encoder makes a view for any other.
D3D12_CPU_DESCRIPTOR_HANDLE MetalGraphics::render_view(Texture& t) {
    if (t.rtv) return t.rtv->GetCPUDescriptorHandleForHeapStart();
    const auto desc = t.resource->GetDesc();
    const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D, array = !volume && desc.DepthOrArraySize > 1;
    if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET) || slices_of(t.descriptor) != 1 || t.descriptor.depth != 1)
        throw std::invalid_argument("Metal color attachment format " + std::to_string(t.descriptor.format) + " type " + std::to_string(t.descriptor.type) +
            " usage " + std::to_string(t.descriptor.usage));
    D3D12_RENDER_TARGET_VIEW_DESC view{};
    view.Format = texture_format(t.descriptor.format);
    if (volume) {
        view.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
        view.Texture3D = {t.first_level, t.plane, 1};
    } else if (desc.SampleDesc.Count > 1) {
        view.ViewDimension = array ? D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D12_RTV_DIMENSION_TEXTURE2DMS;
        if (array) view.Texture2DMSArray = {t.first_slice, 1};
    } else if (desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE1D) {
        view.ViewDimension = array ? D3D12_RTV_DIMENSION_TEXTURE1DARRAY : D3D12_RTV_DIMENSION_TEXTURE1D;
        if (array) view.Texture1DArray = {t.first_level, t.first_slice, 1};
        else view.Texture1D = {t.first_level};
    } else {
        view.ViewDimension = array ? D3D12_RTV_DIMENSION_TEXTURE2DARRAY : D3D12_RTV_DIMENSION_TEXTURE2D;
        if (array) view.Texture2DArray = {t.first_level, t.first_slice, 1, 0};
        else view.Texture2D = {t.first_level, 0};
    }
    D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    check(device_->CreateDescriptorHeap(&views, IID_PPV_ARGS(&t.rtv)), "CreateDescriptorHeap RTV");
    device_->CreateRenderTargetView(t.resource.Get(), &view, t.rtv->GetCPUDescriptorHandleForHeapStart());
    return t.rtv->GetCPUDescriptorHandleForHeapStart();
}

D3D12_CPU_DESCRIPTOR_HANDLE MetalGraphics::depth_view(Texture& t) {
    if (t.dsv) return t.dsv->GetCPUDescriptorHandleForHeapStart();
    const auto desc = t.resource->GetDesc();
    if (!(desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || slices_of(t.descriptor) != 1)
        throw std::invalid_argument("Metal depth/stencil attachment format " + std::to_string(t.descriptor.format) + " type " + std::to_string(t.descriptor.type));
    const bool array = desc.DepthOrArraySize > 1;
    D3D12_DEPTH_STENCIL_VIEW_DESC view{};
    view.Format = texture_format(t.descriptor.format);
    if (desc.SampleDesc.Count > 1) {
        view.ViewDimension = array ? D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D12_DSV_DIMENSION_TEXTURE2DMS;
        if (array) view.Texture2DMSArray = {t.first_slice, 1};
    } else {
        view.ViewDimension = array ? D3D12_DSV_DIMENSION_TEXTURE2DARRAY : D3D12_DSV_DIMENSION_TEXTURE2D;
        if (array) view.Texture2DArray = {t.first_level, t.first_slice, 1};
        else view.Texture2D = {t.first_level};
    }
    // The second view is read-only: the same pass can sample the texture.
    D3D12_DESCRIPTOR_HEAP_DESC views{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    check(device_->CreateDescriptorHeap(&views, IID_PPV_ARGS(&t.dsv)), "CreateDescriptorHeap DSV");
    auto handle = t.dsv->GetCPUDescriptorHandleForHeapStart();
    device_->CreateDepthStencilView(t.resource.Get(), &view, handle);
    view.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
    if (t.descriptor.format == 260) view.Flags |= D3D12_DSV_FLAG_READ_ONLY_STENCIL;
    handle.ptr += device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    device_->CreateDepthStencilView(t.resource.Get(), &view, handle);
    return t.dsv->GetCPUDescriptorHandleForHeapStart();
}

ID3D12DescriptorHeap* MetalGraphics::texture_srv(Texture& t) {
    if (t.srv) return t.srv.Get();
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&t.srv)), "Metal texture view heap");
    const auto& info = t.descriptor;
    const UINT levels = info.levels, first = t.first_level, slice = t.first_slice;
    D3D12_SHADER_RESOURCE_VIEW_DESC v{};
    UINT plane = 0;
    switch (info.format) {
    case 250: v.Format = DXGI_FORMAT_R16_UNORM; break;
    case 252: v.Format = DXGI_FORMAT_R32_FLOAT; break;
    case 260: v.Format = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS; break;
    case 261: v.Format = DXGI_FORMAT_X32_TYPELESS_G8X24_UINT; plane = 1; break;
    default: v.Format = texture_format(info.format);
    }
    v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    if (info.swizzle || info.format == 261 || info.format == metal_r8_srgb) {
        // MTLTexture.h: zero, one, red, green, blue, alpha. D3D12 finds stencil in green.
        UINT mapped[4];
        for (UINT i = 0; i < 4; ++i) {
            UINT channel = (info.swizzle >> (8 * i) & 0xff) ^ (i + 2);
            if (channel > 5) throw std::invalid_argument("MTLTextureSwizzle " + std::to_string(channel));
            if (info.format == metal_r8_srgb && channel > 2) channel = channel == 5 ? 1 : 0;
            mapped[i] = channel == 0 ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0 : channel == 1 ? D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1 :
                info.format == 261 && channel == 2 ? 1 : channel - 2;
        }
        v.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(mapped[0], mapped[1], mapped[2], mapped[3]);
    }
    const bool array = t.resource->GetDesc().DepthOrArraySize > 1 && slice; // one slice in the middle
    if (t.plane) throw std::invalid_argument("Metal shader view of one depth plane");
    switch (info.type) {
    case 0: v.ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE1DARRAY : D3D12_SRV_DIMENSION_TEXTURE1D;
            if (array) v.Texture1DArray = {first, levels, slice, 1, 0}; else v.Texture1D = {first, levels, 0}; break;
    case 1: v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE1DARRAY; v.Texture1DArray = {first, levels, slice, info.array_length, 0}; break;
    case 2: v.ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE2DARRAY : D3D12_SRV_DIMENSION_TEXTURE2D;
            if (array) v.Texture2DArray = {first, levels, slice, 1, plane, 0}; else v.Texture2D = {first, levels, plane, 0}; break;
    case 3: v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY; v.Texture2DArray = {first, levels, slice, info.array_length, plane, 0}; break;
    case 4: v.ViewDimension = array ? D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY : D3D12_SRV_DIMENSION_TEXTURE2DMS;
            if (array) v.Texture2DMSArray = {slice, 1}; break;
    case 5: if (array) { v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY; v.TextureCubeArray = {first, levels, slice, 1, 0}; }
            else { v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE; v.TextureCube = {first, levels, 0}; } break;
    case 6: v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY; v.TextureCubeArray = {first, levels, slice, info.array_length, 0}; break;
    case 7: v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D; v.Texture3D = {first, levels, 0}; break;
    case 8: v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY; v.Texture2DMSArray = {slice, info.array_length}; break;
    default: throw std::invalid_argument("Metal shader texture dimension " + std::to_string(info.type));
    }
    device_->CreateShaderResourceView(t.resource.Get(), &v, t.srv->GetCPUDescriptorHandleForHeapStart());
    return t.srv.Get();
}

D3D12_UNORDERED_ACCESS_VIEW_DESC MetalGraphics::writable_view(const Texture& t) {
    const auto& info = t.descriptor;
    D3D12_UNORDERED_ACCESS_VIEW_DESC view{};
    view.Format = uav_format(texture_format(info.format));
    if (!(t.resource->GetDesc().Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS))
        throw std::invalid_argument("Metal compute texture lacks shader-write usage or format support");
    const bool array = t.resource->GetDesc().DepthOrArraySize > 1;
    switch (info.type) {
    case 2:
        view.ViewDimension = array && t.first_slice ? D3D12_UAV_DIMENSION_TEXTURE2DARRAY : D3D12_UAV_DIMENSION_TEXTURE2D;
        if (array && t.first_slice) view.Texture2DArray = {t.first_level, t.first_slice, 1, 0};
        else view.Texture2D = {t.first_level, 0};
        break;
    case 3: case 5: case 6: // a cube is written as an array of faces
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
        view.Texture2DArray = {t.first_level, t.first_slice, slices_of(info), 0};
        break;
    case 7:
        view.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        view.Texture3D = {t.first_level, 0, UINT(-1)};
        break;
    default: throw std::invalid_argument("Metal compute writable texture dimension " + std::to_string(info.type));
    }
    return view;
}

void MetalGraphics::copy_texture(ID3D12GraphicsCommandList* list, const IPAMetalTextureCopy& given) {
    auto c = given;
    auto& source = textures_.at(c.source);
    auto& destination = textures_.at(c.destination);
    const auto from = source.resource->GetDesc(), to = destination.resource->GetDesc();
    const auto inside = [&](const Texture& t, const D3D12_RESOURCE_DESC& desc, UINT level, UINT slice, const uint32_t* origin) {
        const bool volume = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D;
        const uint64_t size[]{std::max<UINT64>(1, desc.Width >> level), std::max(1u, desc.Height >> level),
                              volume ? std::max(1u, UINT(desc.DepthOrArraySize) >> level) : 1u};
        bool ok = level < desc.MipLevels && slice < slices_of(desc) && !t.plane;
        for (int i = 0; i < 3; ++i) ok = ok && c.size[i] && origin[i] <= size[i] && c.size[i] <= size[i] - origin[i];
        return ok;
    };
    const UINT source_level = c.source_level + source.first_level, source_slice = c.source_slice + source.first_slice;
    const UINT destination_level = c.destination_level + destination.first_level, destination_slice = c.destination_slice + destination.first_slice;
    uint32_t wanted[]{c.size[0], c.size[1]};
    clip_to_level(source, source_level, c.from[0], c.from[1], c.size[0], c.size[1]);
    clip_to_level(destination, destination_level, c.to[0], c.to[1], wanted[0], wanted[1]);
    // Texels beyond the edge of the source level are part of its blocks, but are not stored.
    const bool hidden = wanted[0] > c.size[0] || wanted[1] > c.size[1];
    for (int i = 0; i < 2; ++i) c.size[i] = std::min(c.size[i], wanted[i]);
    if (!compatible_storage_formats(source.descriptor.format, destination.descriptor.format) ||
        hidden || !inside(source, from, source_level, source_slice, c.from) || !inside(destination, to, destination_level, destination_slice, c.to) ||
        format_family(from.Format) != format_family(to.Format) || from.SampleDesc.Count != to.SampleDesc.Count)
    {
        std::ostringstream detail;
        const auto side = [&](const Texture& t, const D3D12_RESOURCE_DESC& desc, UINT level, UINT slice, const uint32_t* origin) {
            detail << " pixelFormat=" << t.descriptor.format << " type=" << t.descriptor.type << " samples=" << desc.SampleDesc.Count << " texture=" << desc.Width
                   << 'x' << desc.Height << 'x' << desc.DepthOrArraySize << " levels=" << desc.MipLevels << " level=" << level << " slice=" << slice
                   << " origin=" << origin[0] << ',' << origin[1] << ',' << origin[2];
        };
        detail << "MTLBlitCommandEncoder texture copy size=" << given.size[0] << 'x' << given.size[1] << 'x' << given.size[2] << " from";
        side(source, from, source_level, source_slice, c.from);
        detail << " to";
        side(destination, to, destination_level, destination_slice, c.to);
        throw std::invalid_argument(detail.str());
    }
    const UINT from_index = source_level + source_slice * from.MipLevels, to_index = destination_level + destination_slice * to.MipLevels;
    if (source.resource == destination.resource && from_index == to_index) throw std::invalid_argument("MTLBlitCommandEncoder copy inside one mip and slice");
    activate(list, source.resource.Get(), source.shared->activate);
    activate(list, destination.resource.Get(), destination.shared->activate);
    ResourceStates states;
    states.use(source.resource.Get(), {source_level, 1, source_slice, 1}, D3D12_RESOURCE_STATE_COPY_SOURCE);
    states.use(destination.resource.Get(), {destination_level, 1, destination_slice, 1}, D3D12_RESOURCE_STATE_COPY_DEST);
    states.flush(list);
    // Depth, stencil and multisample textures are copied as a whole.
    const bool whole = from.SampleDesc.Count > 1 || (from.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
    if (whole && (c.from[0] || c.from[1] || c.to[0] || c.to[1] || c.size[0] != std::max<UINT64>(1, from.Width >> source_level) ||
                  c.size[1] != std::max(1u, from.Height >> source_level) || c.size[0] != std::max<UINT64>(1, to.Width >> destination_level) ||
                  c.size[1] != std::max(1u, to.Height >> destination_level)))
        throw std::invalid_argument("MTLBlitCommandEncoder partial copy of a depth or multisample texture");
    const bool blocks = (from.Format >= DXGI_FORMAT_BC1_TYPELESS && from.Format <= DXGI_FORMAT_BC5_SNORM) ||
                        (from.Format >= DXGI_FORMAT_BC6H_TYPELESS && from.Format <= DXGI_FORMAT_BC7_UNORM_SRGB);
    const auto edge = [&](UINT value) { return blocks ? (value + 3) & ~3u : value; };
    const D3D12_BOX box{c.from[0], c.from[1], c.from[2], edge(c.from[0] + c.size[0]), edge(c.from[1] + c.size[1]), c.from[2] + c.size[2]};
    for (UINT plane = 0; plane < (from.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? 2u : 1u); ++plane) {
        D3D12_TEXTURE_COPY_LOCATION read{source.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        D3D12_TEXTURE_COPY_LOCATION write{destination.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
        read.SubresourceIndex = from_index + plane * from.MipLevels * slices_of(from);
        write.SubresourceIndex = to_index + plane * to.MipLevels * slices_of(to);
        list->CopyTextureRegion(&write, c.to[0], c.to[1], c.to[2], &read, whole ? nullptr : &box);
    }
    states.finish(list);
    // The blocks of a texture that is stored decoded, for getBytes.
    auto& kept = source.shared->compressed_mips;
    const auto original = kept.find(from_index);
    const bool full = original != kept.end() && !c.from[0] && !c.from[1] && !c.from[2] && !c.to[0] && !c.to[1] && !c.to[2] &&
        c.size[0] == std::max<UINT64>(1, from.Width >> source_level) && c.size[1] == std::max(1u, from.Height >> source_level) &&
        c.size[0] == std::max<UINT64>(1, to.Width >> destination_level) && c.size[1] == std::max(1u, to.Height >> destination_level) && c.size[2] == 1;
    auto bytes = full ? original->second : std::vector<uint8_t>();
    destination.shared->compressed_mips.erase(to_index);
    if (full) destination.shared->compressed_mips.emplace(to_index, std::move(bytes));
}

// MTLBlitCommandEncoder.h generateMipmapsForTexture: each level is filtered
// from the one before. The texture itself may lack render target usage.
void MetalGraphics::generate_mipmaps(ID3D12GraphicsCommandList* list, DescriptorTables& pages, std::vector<Ptr<ID3D12Resource>>& temporaries, uint64_t id) {
    static constexpr char shader[] = R"(
        struct Vertex { float4 pos : SV_Position; float2 uv : TEXCOORD; };
        Vertex vertex(uint id : SV_VertexID) {
            Vertex v;
            v.uv = float2((id << 1) & 2, id & 2);
            v.pos = float4(v.uv * float2(2,-2) + float2(-1,1), 0, 1);
            return v;
        }
        Texture2D<float4> source : register(t0);
        SamplerState filtering : register(s0);
        float4 pixel(Vertex v) : SV_Target { return source.SampleLevel(filtering, v.uv, 0); }
    )";
    auto& t = textures_.at(id);
    const auto desc = t.resource->GetDesc();
    const UINT levels = t.descriptor.levels, slices = slices_of(t.descriptor);
    if (levels < 2) return;
    const auto format = texture_format(t.descriptor.format);
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support{format};
    check(device_->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof(support)), "D3D12 format support");
    if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.SampleDesc.Count != 1 || !(support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) ||
        !(support.Support1 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE))
        throw std::invalid_argument("MTLBlitCommandEncoder generateMipmapsForTexture pixel format " + std::to_string(t.descriptor.format) +
            " type " + std::to_string(t.descriptor.type));
    if (!mipmap_root_) {
        D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0};
        D3D12_ROOT_PARAMETER table{};
        table.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        table.DescriptorTable = {1, &range};
        table.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC sampler{};
        sampler.Filter = D3D12_FILTER_MIN_MAG_LINEAR_MIP_POINT;
        sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sampler.MaxAnisotropy = 1;
        sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_ALWAYS;
        sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC root{1, &table, 1, &sampler, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        Ptr<ID3DBlob> blob;
        check(D3D12SerializeRootSignature(&root, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr), "Serialize mipmap root");
        check(device_->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&mipmap_root_)), "Create mipmap root");
    }
    auto& pipeline = mipmap_pipelines_[format];
    if (!pipeline) {
        Ptr<ID3DBlob> vs, ps, error;
        check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "vertex", "vs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vs, &error), "mipmap vertex shader");
        check(D3DCompile(shader, sizeof(shader) - 1, nullptr, nullptr, nullptr, "pixel", "ps_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &ps, &error), "mipmap pixel shader");
        D3D12_GRAPHICS_PIPELINE_STATE_DESC state{};
        state.pRootSignature = mipmap_root_.Get();
        state.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
        state.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
        state.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        state.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        state.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        state.RasterizerState.DepthClipEnable = TRUE;
        state.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        state.SampleMask = UINT_MAX;
        state.SampleDesc.Count = state.NumRenderTargets = 1;
        state.RTVFormats[0] = format;
        check(device_->CreateGraphicsPipelineState(&state, IID_PPV_ARGS(&pipeline)), "Create mipmap pipeline");
    }
    auto chain = desc;
    chain.Width = std::max<UINT64>(1, desc.Width >> t.first_level);
    chain.Height = std::max(1u, desc.Height >> t.first_level);
    chain.DepthOrArraySize = 1;
    chain.MipLevels = UINT16(levels);
    chain.Format = format;
    chain.Alignment = 0;
    chain.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    std::shared_ptr<Placement> none;
    auto work = allocate_resource(chain, 0, none);
    if (!work) throw std::runtime_error("mipmap storage");
    Ptr<ID3D12DescriptorHeap> sources, targets;
    D3D12_DESCRIPTOR_HEAP_DESC heap{D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, levels, D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE, 0};
    check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&sources)), "mipmap views");
    heap = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, levels, D3D12_DESCRIPTOR_HEAP_FLAG_NONE, 0};
    check(device_->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&targets)), "mipmap targets");
    const UINT target_step = device_->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (UINT level = 0; level < levels; ++level) {
        auto source = sources->GetCPUDescriptorHandleForHeapStart(), target = targets->GetCPUDescriptorHandleForHeapStart();
        source.ptr += size_t(level) * descriptor_step_[0];
        target.ptr += size_t(level) * target_step;
        D3D12_SHADER_RESOURCE_VIEW_DESC srv{};
        srv.Format = format;
        srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        srv.Texture2D = {level, 1, 0, 0};
        device_->CreateShaderResourceView(work.Get(), &srv, source);
        D3D12_RENDER_TARGET_VIEW_DESC rtv{};
        rtv.Format = format;
        rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        rtv.Texture2D = {level, 0};
        device_->CreateRenderTargetView(work.Get(), &rtv, target);
    }
    activate(list, t.resource.Get(), t.shared->activate);
    pages.bound[0] = pages.bound[1] = nullptr; // this call binds a heap of its own
    list->SetDescriptorHeaps(1, sources.GetAddressOf());
    list->SetPipelineState(pipeline.Get());
    list->SetGraphicsRootSignature(mipmap_root_.Get());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ResourceStates states;
    D3D12_TEXTURE_COPY_LOCATION texture{t.resource.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, part{work.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    for (UINT slice = 0; slice < slices; ++slice) {
        const UINT first = t.first_level + (t.first_slice + slice) * desc.MipLevels;
        states.use(t.resource.Get(), {t.first_level, 1, t.first_slice + slice, 1}, D3D12_RESOURCE_STATE_COPY_SOURCE);
        states.use(work.Get(), {0, 1, 0, 1}, D3D12_RESOURCE_STATE_COPY_DEST);
        states.flush(list);
        texture.SubresourceIndex = first;
        part.SubresourceIndex = 0;
        list->CopyTextureRegion(&part, 0, 0, 0, &texture, nullptr);
        for (UINT level = 1; level < levels; ++level) {
            states.use(work.Get(), {level - 1, 1, 0, 1}, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            states.use(work.Get(), {level, 1, 0, 1}, D3D12_RESOURCE_STATE_RENDER_TARGET);
            states.flush(list);
            auto target = targets->GetCPUDescriptorHandleForHeapStart();
            target.ptr += size_t(level) * target_step;
            auto source = sources->GetGPUDescriptorHandleForHeapStart();
            source.ptr += uint64_t(level - 1) * descriptor_step_[0];
            list->SetGraphicsRootDescriptorTable(0, source);
            list->OMSetRenderTargets(1, &target, FALSE, nullptr);
            const D3D12_RECT area{0, 0, LONG(std::max<UINT64>(1, chain.Width >> level)), LONG(std::max(1u, chain.Height >> level))};
            const D3D12_VIEWPORT viewport{0, 0, float(area.right), float(area.bottom), 0, 1};
            list->RSSetViewports(1, &viewport);
            list->RSSetScissorRects(1, &area);
            list->DrawInstanced(3, 1, 0, 0);
        }
        states.use(work.Get(), {1, levels - 1, 0, 1}, D3D12_RESOURCE_STATE_COPY_SOURCE);
        states.use(t.resource.Get(), {t.first_level + 1, levels - 1, t.first_slice + slice, 1}, D3D12_RESOURCE_STATE_COPY_DEST);
        states.flush(list);
        for (UINT level = 1; level < levels; ++level) {
            texture.SubresourceIndex = first + level;
            part.SubresourceIndex = level;
            list->CopyTextureRegion(&texture, 0, 0, 0, &part, nullptr);
            t.shared->compressed_mips.erase(first + level);
        }
    }
    states.finish(list);
    pages.compute.push_back(std::move(sources));
    temporaries.push_back(std::move(work));
}
} // namespace ipa
