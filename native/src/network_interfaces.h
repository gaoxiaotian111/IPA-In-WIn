// Read-only projection of Windows interfaces/routes into the Darwin namespace.
#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>
namespace ipa {
struct NetworkAddress { std::vector<uint8_t> bytes; uint8_t prefix = 0; };
struct NetworkInterface {
    uint32_t index = 0, generation = 0, functional_type = 0, mtu = 0, flags = 0;
    size_t adapter_order = 0; // Windows route preference before sorting by guest ifindex
    uint8_t type = 0;
    std::string name;
    std::vector<uint8_t> hardware;
    std::vector<NetworkAddress> addresses;
    bool has_dns = false;
    uint64_t speed = 0;
    // if_data order: ipackets,ierrors,opackets,oerrors,collisions,ibytes,
    // obytes,imcasts,omcasts,iqdrops,noproto.
    std::array<uint64_t, 11> counters{};
};
struct NetworkRoute {
    uint32_t index = 0, metric = 0;
    uint8_t prefix_length = 0;
    bool local = false, direct = false;
    std::vector<uint8_t> source, gateway;
};
std::vector<NetworkInterface> network_interfaces();
std::string network_resolver_config();
std::optional<NetworkRoute> network_route(std::span<const uint8_t> destination, uint32_t scope = 0);
std::vector<uint8_t> network_interface_list(int family, uint32_t index, bool extended);
std::vector<uint8_t> network_route_list(int family, bool gateways_only, bool extended);
std::vector<uint8_t> network_interface_details(uint32_t index);
std::optional<bool> network_is_expensive(std::span<const uint8_t> destination);
}
