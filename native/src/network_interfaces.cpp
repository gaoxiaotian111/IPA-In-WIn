#include "network_interfaces.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <netlistmgr.h>
#include <algorithm>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>

namespace ipa {
namespace {
template<class T> void put(std::vector<uint8_t>& data, size_t at, T value) {
    std::memcpy(data.data() + at, &value, sizeof value);
}
std::vector<uint8_t> address(const SOCKADDR* input) {
    const size_t size = input->sa_family == AF_INET ? 16 : input->sa_family == AF_INET6 ? 28 : 0;
    if (!size) return {};
    std::vector<uint8_t> result(size);
    std::memcpy(result.data(), input, size);
    result[0] = uint8_t(size); result[1] = size == 16 ? 2 : 30;
    return result;
}
uint32_t generation(uint32_t index, uint64_t identity) {
    // These are virtual ifnet objects. Allocate a generation on attachment,
    // retain it for the same Windows LUID, replace it when the index is reused.
    static std::mutex mutex;
    static uint32_t next = 0;
    static std::map<uint32_t, std::pair<uint64_t, uint32_t>> attached;
    std::lock_guard lock(mutex);
    auto& item = attached[index];
    if (!item.second || item.first != identity) item = {identity, ++next};
    return item.second;
}
std::vector<uint8_t> default_address(int family) {
    std::vector<uint8_t> result(family == 2 ? 16 : 28);
    result[0] = uint8_t(result.size()); result[1] = uint8_t(family);
    return result;
}
std::vector<uint8_t> netmask(const NetworkAddress& addr) {
    auto mask = default_address(addr.bytes[1]);
    const size_t offset = mask[1] == 2 ? 4 : 8;
    const size_t size = mask[1] == 2 ? 4 : 16;
    for (size_t i = 0; i < size; ++i) {
        const int bits = std::clamp(int(addr.prefix) - int(i * 8), 0, 8);
        mask[offset + i] = uint8_t(0xff << (8 - bits));
    }
    return mask;
}
void append_address(std::vector<uint8_t>& out, const std::vector<uint8_t>& data) {
    out.insert(out.end(), data.begin(), data.end());
    out.resize((out.size() + 3) & ~size_t(3)); // rtsock.c ROUNDUP32, including on LP64
}
}

std::vector<NetworkInterface> network_interfaces() {
    ULONG size = 16384;
    std::vector<uint8_t> storage(size);
    ULONG error;
    for (;;) {
        error = GetAdaptersAddresses(AF_UNSPEC, GAA_FLAG_INCLUDE_PREFIX,
            nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()), &size);
        if (error != ERROR_BUFFER_OVERFLOW) break;
        storage.resize(size);
    }
    if (error == ERROR_NO_DATA) return {};
    if (error) throw std::runtime_error("GetAdaptersAddresses " + std::to_string(error));
    std::vector<NetworkInterface> result;
    for (auto* adapter = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()); adapter; adapter = adapter->Next) {
        NetworkInterface item;
        item.adapter_order = result.size();
        item.index = adapter->IfIndex ? adapter->IfIndex : adapter->Ipv6IfIndex;
        if (!item.index) continue;
        if (item.index > UINT16_MAX) throw std::runtime_error("interface index exceeds Darwin routing message ABI");
        item.generation = generation(item.index, adapter->Luid.Value);
        const bool loopback = adapter->IfType == IF_TYPE_SOFTWARE_LOOPBACK;
        const bool ethernet = adapter->IfType == IF_TYPE_ETHERNET_CSMACD;
        const bool wifi = adapter->IfType == IF_TYPE_IEEE80211;
        const bool ppp = adapter->IfType == IF_TYPE_PPP || adapter->IfType == IF_TYPE_TUNNEL;
        // xnu bsd/net/if.h IFRTYPE_FUNCTIONAL_*, if_types.h IFT_*.
        item.functional_type = loopback ? 1 : ethernet ? 2 : wifi ? 3 : 0;
        item.type = uint8_t(adapter->IfType <= UINT8_MAX ? adapter->IfType : 1);
        item.name = (loopback ? "lo" : ppp ? "utun" : "en") + std::to_string(item.index);
        item.mtu = adapter->Mtu;
        item.flags = (adapter->OperStatus == IfOperStatusUp ? 0x41 : 0) |
                     (loopback ? 8 : ppp ? 0x10 : 2) | (adapter->NoMulticast ? 0 : 0x8000);
        item.has_dns = adapter->FirstDnsServerAddress != nullptr;
        item.hardware.assign(adapter->PhysicalAddress, adapter->PhysicalAddress + adapter->PhysicalAddressLength);
        item.speed = adapter->TransmitLinkSpeed;
        for (auto* a = adapter->FirstUnicastAddress; a; a = a->Next) {
            auto bytes = address(a->Address.lpSockaddr);
            if (!bytes.empty() && a->DadState != IpDadStateInvalid && a->DadState != IpDadStateDuplicate)
                item.addresses.push_back({std::move(bytes), a->OnLinkPrefixLength});
        }
        MIB_IF_ROW2 stats{}; stats.InterfaceLuid = adapter->Luid;
        if (!GetIfEntry2(&stats)) {
            item.counters = {stats.InUcastPkts + stats.InNUcastPkts, stats.InErrors,
                stats.OutUcastPkts + stats.OutNUcastPkts, stats.OutErrors, 0,
                stats.InOctets, stats.OutOctets, stats.InNUcastPkts, stats.OutNUcastPkts,
                stats.InDiscards, stats.InUnknownProtos};
        }
        result.push_back(std::move(item));
    }
    std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) { return a.index < b.index; });
    return result;
}

std::string network_resolver_config() {
    // Apple's libresolv res_init.c falls back to /etc/resolv.conf when
    // dns_configuration_copy has no daemon configuration. Project actual
    // Windows adapter DNS servers, in GetAdaptersAddresses metric order.
    ULONG size = 16384, error;
    std::vector<uint8_t> storage(size);
    for (;;) {
        error = GetAdaptersAddresses(AF_UNSPEC, 0, nullptr,
            reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()), &size);
        if (error != ERROR_BUFFER_OVERFLOW) break;
        storage.resize(size);
    }
    if (error == ERROR_NO_DATA) return {};
    if (error) throw std::runtime_error("GetAdaptersAddresses DNS " + std::to_string(error));
    std::vector<std::string> seen;
    std::string result;
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(storage.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        for (auto* server = a->FirstDnsServerAddress; server; server = server->Next) {
            const auto* sa = server->Address.lpSockaddr;
            char text[INET6_ADDRSTRLEN]{};
            const void* bytes = sa->sa_family == AF_INET ?
                static_cast<const void*>(&reinterpret_cast<const sockaddr_in*>(sa)->sin_addr) :
                sa->sa_family == AF_INET6 ? static_cast<const void*>(&reinterpret_cast<const sockaddr_in6*>(sa)->sin6_addr) : nullptr;
            if (!bytes || !InetNtopA(sa->sa_family, const_cast<void*>(bytes), text, sizeof text)) continue;
            std::string name(text);
            if (sa->sa_family == AF_INET6) {
                const auto scope = reinterpret_cast<const sockaddr_in6*>(sa)->sin6_scope_id;
                if (scope) name += "%" + std::to_string(scope);
            }
            if (std::find(seen.begin(), seen.end(), name) != seen.end()) continue;
            seen.push_back(name);
            result += "nameserver " + name + "\n";
        }
    }
    return result;
}

std::optional<NetworkRoute> network_route(std::span<const uint8_t> destination, uint32_t scope) {
    if (destination.size() < 2 || (destination[1] != 2 && destination[1] != 30)) return {};
    const size_t size = destination[1] == 2 ? 16 : 28;
    if (destination.size() < size) return {};
    SOCKADDR_INET target{}, source{};
    std::memcpy(&target, destination.data(), size);
    target.si_family = destination[1] == 2 ? AF_INET : AF_INET6;
    // Loopback destinations belong to the loopback interface. Windows returns
    // ERROR_INVALID_PARAMETER (not ERROR_NOT_FOUND) when scoped to Ethernet or
    // a tunnel; do not turn this valid no-route case into a host exception.
    const bool loopback = target.si_family == AF_INET ? destination[4] == 127 :
        IN6_IS_ADDR_LOOPBACK(&target.Ipv6.sin6_addr);
    if (scope && loopback) {
        MIB_IF_ROW2 iface{}; iface.InterfaceIndex = scope;
        const auto status = GetIfEntry2(&iface);
        if (status == ERROR_NOT_FOUND) return {};
        if (status) throw std::runtime_error("GetIfEntry2 " + std::to_string(status));
        if (iface.Type != IF_TYPE_SOFTWARE_LOOPBACK) return {};
    }
    MIB_IPFORWARD_ROW2 route{};
    const auto error = GetBestRoute2(nullptr, scope, nullptr, &target, 0, &route, &source);
    if (error == ERROR_NOT_FOUND || error == ERROR_NETWORK_UNREACHABLE || error == ERROR_HOST_UNREACHABLE) return {};
    if (error) throw std::runtime_error("GetBestRoute2 " + std::to_string(error));
    NetworkRoute result;
    result.index = route.InterfaceIndex; result.metric = route.Metric;
    result.prefix_length = route.DestinationPrefix.PrefixLength;
    result.source = address(reinterpret_cast<SOCKADDR*>(&source));
    result.gateway = address(reinterpret_cast<SOCKADDR*>(&route.NextHop));
    const size_t offset = destination[1] == 2 ? 4 : 8;
    const size_t length = destination[1] == 2 ? 4 : 16;
    result.local = !std::memcmp(destination.data() + offset, result.source.data() + offset, length);
    result.direct = route.Loopback || std::all_of(result.gateway.begin() + offset,
        result.gateway.begin() + offset + length, [](uint8_t b) { return b == 0; });
    result.local |= route.Loopback != 0;
    MIB_IPINTERFACE_ROW iface{}; iface.Family = target.si_family; iface.InterfaceIndex = result.index;
    if (!GetIpInterfaceEntry(&iface)) result.metric += iface.Metric;
    return result;
}

std::vector<uint8_t> network_route_list(int family, bool gateways_only, bool extended) {
    // XNU 10002.81.5 rtsock.c::sysctl_dumpentry / rt_msg2. NET_RT_FLAGS
    // with RTF_GATEWAY walks only routes whose next hop is another host.
    const ADDRESS_FAMILY af = family == 2 ? AF_INET : family == 30 ? AF_INET6 : AF_UNSPEC;
    MIB_IPFORWARD_TABLE2* table = nullptr;
    DWORD status = GetIpForwardTable2(af, &table);
    if (status == ERROR_NOT_FOUND) return {};
    if (status) throw std::runtime_error("GetIpForwardTable2 " + std::to_string(status));
    std::unique_ptr<MIB_IPFORWARD_TABLE2, decltype(&FreeMibTable)> owner(table, FreeMibTable);
    auto interfaces = network_interfaces();
    std::vector<uint8_t> out;
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const auto& route = table->Table[i];
        auto gateway = address(reinterpret_cast<const SOCKADDR*>(&route.NextHop));
        if (gateway.empty() || !route.ValidLifetime) continue;
        const bool ipv6 = gateway[1] == 30;
        const size_t offset = ipv6 ? 8 : 4, address_size = ipv6 ? 16 : 4;
        const bool direct = route.Loopback || std::all_of(gateway.begin() + offset,
            gateway.begin() + offset + address_size, [](uint8_t b) { return b == 0; });
        if (direct && gateways_only) continue;
        auto dst = address(reinterpret_cast<const SOCKADDR*>(&route.DestinationPrefix.Prefix));
        if (dst.size() != gateway.size() || route.InterfaceIndex > UINT16_MAX)
            throw std::runtime_error("route exceeds Darwin RTM_GET address or index range");
        if (ipv6) put<uint32_t>(dst, 24, 0); // route.c::rtm_scrub clears the destination scope
        const auto prefix = route.DestinationPrefix.PrefixLength;
        const bool host = prefix == address_size * 8;
        std::vector<uint8_t> row(92); // Darwin rt_msghdr, including its 56-byte rt_metrics
        // The guest routing table holds no extra references to a route and has
        // no cloned children. rt_msghdr2 uses the same offsets for use/metrics.
        row[2] = 5; row[3] = extended ? 0x14 : 4; // RTM_GET2 / RTM_GET
        put<uint16_t>(row, 4, uint16_t(route.InterfaceIndex));
        auto iface_entry = std::find_if(interfaces.begin(), interfaces.end(),
            [&](const NetworkInterface& item) { return item.index == route.InterfaceIndex; });
        uint32_t flags = 1 | (direct ? 0 : 2) | (host ? 4 : 0) | (route.Protocol == MIB_IPPROTO_NETMGMT ? 0x800 : 0);
        if (route.Loopback && host) flags |= 0x200000; // RTF_LOCAL
        if (ipv6 ? dst[offset] == 0xff : (dst[offset] & 0xf0) == 0xe0) flags |= 0x800000;
        put<uint32_t>(row, 8, flags);
        uint32_t addrs = 3; // RTAX_DST, RTAX_GATEWAY
        append_address(row, dst);
        if (direct) {
            std::vector<uint8_t> link(20); // directly attached prefix, sockaddr_dl
            link[0] = 20; link[1] = 18;
            put<uint16_t>(link, 2, uint16_t(route.InterfaceIndex));
            if (iface_entry != interfaces.end()) link[4] = iface_entry->type;
            append_address(row, link);
        } else {
            append_address(row, gateway);
        }
        if (!host) {
            addrs |= 4;
            auto mask = netmask({dst, prefix});
            const size_t len = prefix ? offset + (prefix + 7) / 8 : 0;
            mask.resize(std::max<size_t>(4, len)); // ROUNDUP32(0) occupies four zero bytes
            std::fill_n(mask.begin(), std::min(offset, mask.size()), uint8_t(0));
            mask[0] = uint8_t(len);
            append_address(row, mask);
        }
        MIB_IPFORWARD_ROW2 best{};
        SOCKADDR_INET source{};
        const auto* target = direct ? &route.DestinationPrefix.Prefix : &route.NextHop;
        if (!GetBestRoute2(nullptr, route.InterfaceIndex, nullptr, target, 0, &best, &source)) {
            auto ifa = address(reinterpret_cast<const SOCKADDR*>(&source));
            if (!ifa.empty()) { addrs |= 0x20; append_address(row, ifa); }
        }
        MIB_IPINTERFACE_ROW iface{};
        iface.Family = route.NextHop.si_family;
        iface.InterfaceLuid = route.InterfaceLuid;
        if (!GetIpInterfaceEntry(&iface)) put<uint32_t>(row, 40, iface.NlMtu);
        put<uint32_t>(row, 12, addrs);
        put<uint16_t>(row, 0, uint16_t(row.size()));
        out.insert(out.end(), row.begin(), row.end());
    }
    return out;
}

std::vector<uint8_t> network_interface_list(int family, uint32_t index, bool extended) {
    std::vector<uint8_t> out;
    for (const auto& iface : network_interfaces()) {
        if (index && index != iface.index) continue;
        // xnu bsd/net/if.h if_msghdr(112), if_msghdr2(160); if_var.h
        // if_data/if_data64 are packed at 4 bytes, with 32-bit timeval fields.
        std::vector<uint8_t> row(extended ? 160 : 112);
        row[2] = 5; row[3] = extended ? 0x12 : 0x0e; // RTM_VERSION / RTM_IFINFO[2]
        put<uint32_t>(row, 4, 0x10); // RTA_IFP
        put<uint32_t>(row, 8, iface.flags); put<uint16_t>(row, 12, uint16_t(iface.index));
        const size_t data = extended ? 32 : 16;
        row[data] = iface.type; row[data+3] = uint8_t(iface.hardware.size());
        row[data+4] = iface.type == 6 ? 14 : 0; // Ethernet header; no invented hardware framing for tunnels
        put<uint32_t>(row, data+8, iface.mtu);
        if (extended) {
            put<uint64_t>(row, data+16, iface.speed);
            for (size_t i = 0; i < 11; ++i) put<uint64_t>(row, data+24+i*8, iface.counters[i]);
        } else {
            put<uint32_t>(row, data+16, uint32_t(std::min<uint64_t>(iface.speed, UINT32_MAX)));
            for (size_t i = 0; i < 11; ++i) put<uint32_t>(row, data+20+i*4, uint32_t(iface.counters[i]));
        }
        std::vector<uint8_t> link(std::max<size_t>(20, 8 + iface.name.size() + iface.hardware.size()));
        link[0] = uint8_t(link.size()); link[1] = 18; // AF_LINK, sockaddr_dl
        put<uint16_t>(link, 2, uint16_t(iface.index)); link[4] = iface.type;
        link[5] = uint8_t(iface.name.size()); link[6] = uint8_t(iface.hardware.size());
        std::memcpy(link.data()+8, iface.name.data(), iface.name.size());
        std::copy(iface.hardware.begin(), iface.hardware.end(), link.begin()+8+iface.name.size());
        append_address(row, link); put<uint16_t>(row, 0, uint16_t(row.size()));
        out.insert(out.end(), row.begin(), row.end());
        for (const auto& addr : iface.addresses) {
            if (family && family != addr.bytes[1]) continue;
            row.assign(20, 0); row[2] = 5; row[3] = 0x0c; // RTM_NEWADDR
            const bool broadcast = (iface.flags & 2) && addr.bytes[1] == 2;
            put<uint32_t>(row, 4, 0x24 | (broadcast ? 0x80 : 0)); // NETMASK, IFA, BRD
            put<uint16_t>(row, 12, uint16_t(iface.index));
            auto mask = netmask(addr); append_address(row, mask); append_address(row, addr.bytes);
            if (broadcast) {
                auto b = addr.bytes;
                for (size_t i = 4; i < 8; ++i) b[i] |= ~mask[i];
                append_address(row, b);
            }
            put<uint16_t>(row, 0, uint16_t(row.size())); out.insert(out.end(), row.begin(), row.end());
        }
    }
    return out;
}

std::vector<uint8_t> network_interface_details(uint32_t index) {
    // necp.h necp_interface_details: IFXNAMSIZ=24, two 21-byte signatures,
    // padding to 4, netmask/broadcast, three offload words and two radio bytes.
    std::vector<uint8_t> out(116);
    for (const auto& iface : network_interfaces()) if (iface.index == index) {
        std::memcpy(out.data(), iface.name.data(), std::min<size_t>(23, iface.name.size()));
        put<uint32_t>(out, 24, index); put<uint32_t>(out, 28, iface.generation);
        put<uint32_t>(out, 32, iface.functional_type); put<uint32_t>(out, 44, iface.mtu);
        uint32_t flags = (iface.flags & 0x8000 ? 0x200 : 0);
        // The dnssd_ipc service uses the host's configured DNS resolver.
        if (iface.has_dns) flags |= 0x0400;
        if (network_route(default_address(2), index)) flags |= 0x1000;
        if (network_route(default_address(30), index)) flags |= 0x2000;
        for (const auto& addr : iface.addresses) if (addr.bytes[1] == 2) {
            auto mask = netmask(addr); std::memcpy(out.data()+92, mask.data()+4, 4); flags |= 0x80;
            if (iface.flags & 2) {
                for (size_t i = 0; i < 4; ++i) out[96+i] = addr.bytes[4+i] | ~mask[4+i];
                flags |= 0x100;
            }
        }
        put<uint32_t>(out, 40, flags); break;
    }
    return out; // XNU copy_interface returns a zeroed struct for an unknown nonzero index.
}

std::optional<bool> network_is_expensive(std::span<const uint8_t> destination) {
    // Windows Network Cost Manager queries policy only; it sends no traffic.
    const HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    INetworkCostManager* manager = nullptr;
    auto hr = CoCreateInstance(__uuidof(NetworkListManager), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&manager));
    std::optional<bool> result;
    if (SUCCEEDED(hr)) {
        NLM_SOCKADDR target{};
        const bool valid = destination.size() >= 2 && (destination[1] == 2 || destination[1] == 30);
        if (valid) {
            std::memcpy(target.data, destination.data(), std::min(destination.size(), sizeof target.data));
            reinterpret_cast<SOCKADDR*>(target.data)->sa_family = destination[1] == 2 ? AF_INET : AF_INET6;
        }
        DWORD cost = 0;
        hr = manager->GetCost(&cost, valid ? &target : nullptr);
        if (SUCCEEDED(hr) && cost != NLM_CONNECTION_COST_UNKNOWN)
            result = (cost & (NLM_CONNECTION_COST_FIXED | NLM_CONNECTION_COST_VARIABLE | NLM_CONNECTION_COST_ROAMING)) != 0;
        manager->Release();
    }
    if (SUCCEEDED(initialized)) CoUninitialize();
    return result;
}
}
#endif
