#pragma once
#include <d3d12.h>
#include <algorithm>
#include <unordered_map>
#include <vector>

namespace ipa {
// Mips and slices of a texture. Zero levels stand for the whole resource.
struct SubresourceRange {
    UINT level = 0, levels = 0, slice = 0, slices = 0;
    bool operator==(const SubresourceRange&) const = default;
    bool overlaps(const SubresourceRange& o) const {
        return !levels || !o.levels || (level < o.level + o.levels && o.level < level + levels &&
                                        slice < o.slice + o.slices && o.slice < slice + slices);
    }
};

// States of the resources of one command list. Each one starts in COMMON and
// returns to it in finish(), for the parts of the list that do not use this.
class ResourceStates {
public:
    void use(ID3D12Resource* resource, const SubresourceRange& range, D3D12_RESOURCE_STATES state) {
        auto& e = entries_[resource];
        if (!range.levels && e.each.empty()) {
            if (e.state != state) barrier(resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, e.state, state);
            else if (state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS) ordered_writes(resource);
            e.state = state;
            return;
        }
        if (e.each.empty()) {
            if (e.state == state && state != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) return;
            const auto desc = resource->GetDesc();
            e.levels = desc.MipLevels;
            e.slices = desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? 1 : desc.DepthOrArraySize;
            const UINT planes = desc.Format == DXGI_FORMAT_R32G8X24_TYPELESS ? 2 : 1;
            e.each.assign(size_t(e.levels) * e.slices * planes, e.state);
        }
        bool same_writes = false, uniform = true;
        const UINT plane = e.levels * e.slices;
        for (UINT i = 0; i < e.each.size(); ++i) {
            const UINT level = i % plane % e.levels, slice = i % plane / e.levels;
            if (!range.levels || (level >= range.level && level < range.level + range.levels &&
                                  slice >= range.slice && slice < range.slice + range.slices)) {
                if (e.each[i] != state) barrier(resource, i, e.each[i], state);
                else same_writes |= state == D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
                e.each[i] = state;
            }
            uniform &= e.each[i] == e.each[0];
        }
        if (same_writes) ordered_writes(resource);
        if (uniform) { e.state = e.each[0]; e.each.clear(); }
    }
    void flush(ID3D12GraphicsCommandList* list) {
        if (!barriers_.empty()) list->ResourceBarrier(UINT(barriers_.size()), barriers_.data());
        barriers_.clear();
    }
    void finish(ID3D12GraphicsCommandList* list) {
        for (const auto& [resource, e] : entries_) {
            if (e.each.empty()) barrier(resource, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, e.state, D3D12_RESOURCE_STATE_COMMON);
            else for (UINT i = 0; i < e.each.size(); ++i) barrier(resource, i, e.each[i], D3D12_RESOURCE_STATE_COMMON);
        }
        entries_.clear();
        flush(list);
    }
private:
    struct Entry {
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
        UINT levels = 0, slices = 0;
        std::vector<D3D12_RESOURCE_STATES> each; // per subresource, while they differ
    };
    void barrier(ID3D12Resource* resource, UINT subresource, D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after) {
        if (before == after) return;
        auto& b = barriers_.emplace_back();
        b = {};
        b.Transition = {resource, subresource, before, after};
    }
    void ordered_writes(ID3D12Resource* resource) {
        auto& b = barriers_.emplace_back();
        b = {};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        b.UAV.pResource = resource;
    }
    std::unordered_map<ID3D12Resource*, Entry> entries_;
    std::vector<D3D12_RESOURCE_BARRIER> barriers_;
};
} // namespace ipa
