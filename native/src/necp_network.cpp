#include "necp_client.h"
#include "network_interfaces.h"
#include <algorithm>
#include <cstring>

namespace ipa {
namespace {
template<class T> void tlv(std::vector<uint8_t>& out, uint8_t type, const T& value) {
    out.push_back(type);
    uint32_t size = sizeof value;
    const auto* p = reinterpret_cast<const uint8_t*>(&size); out.insert(out.end(), p, p + 4);
    p = reinterpret_cast<const uint8_t*>(&value); out.insert(out.end(), p, p + size);
}
std::vector<uint8_t> any(int family) {
    std::vector<uint8_t> address(family == 2 ? 16 : 28);
    address[0] = uint8_t(address.size()); address[1] = uint8_t(family); return address;
}
}

std::vector<uint8_t> necp_online_result(const NecpDescriptor::Id& id, const std::vector<uint8_t>& parameters,
                                       std::string& unsupported) {
    // xnu-10002.81.5 necp.c necp_application_find_policy_match_internal and
    // necp_client.c necp_update_client_result. The bridge has no NECP rules or
    // netagents; routability is determined by the actual Windows route table.
    std::vector<uint8_t> remote;
    std::vector<uint8_t> prohibited_types;
    std::vector<std::string> prohibited_names;
    std::string required_name;
    uint8_t required_type = 0;
    uint32_t request_flags = 0;
    for (size_t at = 0; parameters.size() - at >= 5;) {
        uint8_t type = parameters[at]; uint32_t size;
        std::memcpy(&size, parameters.data()+at+1, 4); at += 5;
        if (size > parameters.size() - at) break;
        const uint8_t* data = parameters.data() + at; at += size;
        if (!size) continue;
        if (type == 101) prohibited_types.push_back(*data);
        if (type == 111) required_type = *data;
        if (type == 8 || type == 100) {
            const auto end = std::find(data, data + size, uint8_t(0));
            std::string name(reinterpret_cast<const char*>(data), size_t(end-data));
            if (type == 8) required_name = name; else prohibited_names.push_back(name);
        }
        if (type == 250 && size >= 4) std::memcpy(&request_flags, data, 4);
        if ((type == 12 || type == 200) && size >= (type == 12 ? 29u : 28u)) {
            const auto* local = data + (type == 12);
            const size_t begin = local[1] == 2 ? 4 : 8, end = local[1] == 2 ? 8 : 24;
            if ((local[1] == 2 || local[1] == 30) &&
                std::any_of(local+begin, local+end, [](uint8_t b) { return b != 0; })) {
                unsupported = "NECP online bound local address"; return {};
            }
        }
        if ((type == 13 || type == 201) && size >= (type == 13 ? 29u : 28u)) {
            const auto* address = data + (type == 13);
            if ((address[0] == 16 && address[1] == 2) || (address[0] == 28 && address[1] == 30))
                remote.assign(address, address + address[0]);
        }
    }
    auto interfaces = network_interfaces();
    // xnu-10002.81.5 necp_client.c::necp_update_client_result: the routed
    // interface comes first, then matching members of ifnet_ordered_head.
    // GetAdaptersAddresses enumerates in route preference order on Windows 10+.
    const bool multipath = (request_flags & 1) != 0;
    if (multipath && (request_flags & (0x4 | 0x1000))) {
        unsupported = "NECP multipath per-interface cost restrictions";
        return {};
    }
    std::vector<const NetworkInterface*> alternatives;
    std::optional<NetworkRoute> selected;
    const NetworkInterface* chosen = nullptr;
    for (const auto& iface : interfaces) {
        if (!(iface.flags & 1) || (!required_name.empty() && required_name != iface.name) ||
            (required_type && required_type != iface.functional_type) ||
            std::find(prohibited_names.begin(), prohibited_names.end(), iface.name) != prohibited_names.end() ||
            std::find(prohibited_types.begin(), prohibited_types.end(), iface.functional_type) != prohibited_types.end()) continue;
        if (multipath && !(iface.flags & 8) && !iface.addresses.empty())
            alternatives.push_back(&iface);
        for (int family : {2, 30}) {
            if (!remote.empty() && remote[1] != family) continue;
            auto route = network_route(remote.empty() ? any(family) : remote, iface.index);
            // Longest matching prefix wins before route/interface metric.
            if (route && (!selected || route->prefix_length > selected->prefix_length ||
                (route->prefix_length == selected->prefix_length && route->metric < selected->metric))) {
                selected = route; chosen = &iface;
            }
        }
    }
    uint32_t flags = 0, reason = 0;
    if (selected && (request_flags & 4)) {
        auto expensive = network_is_expensive(remote);
        if (!expensive) { unsupported = "NECP network cost unavailable"; return {}; }
        if (*expensive) { selected.reset(); chosen = nullptr; reason = 1; }
    }
    std::optional<NetworkRoute> v4, v6;
    if (selected) {
        flags |= 0x20; // SATISFIED only for a real matching route
        if (selected->local) flags |= 1;
        if (selected->direct) flags |= 2;
        v4 = network_route(any(2), selected->index); v6 = network_route(any(30), selected->index);
        if (v4) flags |= 4;
        if (v6) flags |= 8;
    }
    std::vector<uint8_t> result;
    tlv(result, 7, flags);
    if (reason) tlv(result, 18, reason);
    tlv(result, 1, id); tlv(result, 2, uint32_t(0)); // no installed NECP routing rules
    if (selected) {
        tlv(result, 5, selected->index);
        tlv(result, 10, chosen->mtu);
        for (const auto* route : {&v4, &v6}) if (*route) {
            const auto& bytes = (*route)->gateway;
            const auto offset = bytes[1] == 2 ? 4 : 8, end = bytes[1] == 2 ? 8 : 24;
            if (std::any_of(bytes.begin()+offset, bytes.begin()+end, [](uint8_t b) { return b != 0; })) {
                std::array<uint8_t, 28> endpoint{};
                std::copy(bytes.begin(), bytes.end(), endpoint.begin()); tlv(result, 212, endpoint);
            }
        }
        tlv(result, 8, std::array<uint32_t, 2>{chosen->generation, chosen->index});
    }
    if (multipath) {
        // necp.h::necp_client_interface_option (no registered nexus agents).
        struct Option {
            uint32_t index, generation;
            std::array<uint8_t, 16> nexus;
        };
        static_assert(sizeof(Option) == 24);
        auto append_option = [&](const NetworkInterface& iface) {
            tlv(result, 9, Option{iface.index, iface.generation, {}});
        };
        size_t count = 0;
        if (chosen) {
            append_option(*chosen);
            ++count;
        }
        std::sort(alternatives.begin(), alternatives.end(), [](const auto* a, const auto* b) {
            return a->adapter_order < b->adapter_order;
        });
        for (const auto* iface : alternatives) {
            if (count == 32) break; // necp_client.c NECP_CLIENT_MAX_INTERFACE_OPTIONS
            if (iface == chosen) continue;
            append_option(*iface);
            ++count;
        }
    }
    return result;
}
}
