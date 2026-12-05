#include "necp_client.h"
#include "guest_process.h"
#include "network_interfaces.h"
#include <algorithm>
#include <cstring>
#include <random>

namespace ipa {
namespace {
// xnu-10002.81.5 bsd/net/necp.h and necp_client.c::necp_client_parse_parameters.
// Without --network this guest has no IP interfaces/routes. With --network,
// necp_online_result selects a real host route. Neither mode installs NECP rules.
// necp.c looks at the endpoint family, port and (for AF_UNSPEC) endpoint type.
// No interface/route or socket policy matches ordinary remote endpoints here.
// Loopback has a separate policy bypass returning lo_ifp, which is not modeled.
std::string unsupported_address_parameter(uint8_t type, const uint8_t* value, size_t length) {
    // The packed necp_policy_condition_addr has a prefix byte before the
    // 28-byte sockaddr union. XNU ignores that prefix for client queries.
    const size_t address_offset = (type == 12 || type == 13) ? 1 : 0;
    if (length < address_offset + 28) return {};
    const uint8_t* data = value + address_offset;
    if (data[1] == 0 && type == 201) {
        uint32_t endpoint_type;
        std::memcpy(&endpoint_type, data + 4, sizeof(endpoint_type));
        if (endpoint_type == 6) return "NECP application service endpoint policy";
    }
    // necp_client_address_is_valid and necp_addr_is_loopback from xnu-10002.81.5.
    static const uint8_t ipv4[] = {127,0,0,1};
    static const uint8_t ipv6[] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
    static const uint8_t mapped[] = {0,0,0,0,0,0,0,0,0,0,255,255,127,0,0,1};
    if ((data[0] == 16 && data[1] == 2 && !std::memcmp(data+4, ipv4, sizeof(ipv4))) ||
        (data[0] == 28 && data[1] == 30 &&
         (!std::memcmp(data+8, ipv6, sizeof(ipv6)) || !std::memcmp(data+8, mapped, sizeof(mapped)))))
        return "NECP loopback interface and route";
    return {};
}

std::string unsupported_parameter(const Process& p, const std::vector<uint8_t>& bytes) {
    for (size_t at = 0; bytes.size() - at >= 5;) {
        const uint8_t type = bytes[at];
        uint32_t length;
        std::memcpy(&length, &bytes[at+1], sizeof length);
        at += 5;
        if (length > bytes.size()-at) break; // XNU stops parsing at the first truncated TLV
        const uint8_t* value = bytes.data()+at;
        at += length;
        if (!length) continue;
        switch (type) {
        case 1: case 2: case 6: case 7: { // APPLICATION, REAL_APPLICATION, PID, UID
            // necp.c::necp_application_find_policy_match_internal uses these
            // only for policy attribution. NECP_VERIFY_DELEGATION_ENTITLEMENT
            // ignores an unauthorized override; it does not fail client ADD.
            // This device installs no NECP policies, netagents or drop rules,
            // so either attributed identity gives the same real host route.
            // Preserve the original TLVs for COPY_PARAMETERS, without granting
            // privilege or changing the client owner's process credentials.
            // Future policy/nexus/netstat support must implement its respective
            // attribution and authorization before consuming these TLVs.
            // DELEGATED_UPID (210) remains unsupported:
            // necp_client_add handles its authorization separately.
            break;
        }
        // necp_application_find_policy_match_internal uses DOMAIN, ACCOUNT,
        // TRAFFIC_CLASS, IP_PROTOCOL and URL as inputs to local policy lookup.
        // TRANSPORT_PROTOCOL is also parsed for flow registration. No policy,
        // flow or routable interface is present for these offline path queries.
        case 3: case 4: case 10: case 11: case 42: case 221: break;
        // necp.c::necp_application_find_policy_match_internal parses SCHEME_PORT
        // as uint16_t. Only socket policies with that condition consult it.
        case 37: break;
        // necp.h DOMAIN_CONTEXT: the eTLD+1 that triggered the activity, not
        // a remote endpoint. necp_find_domain_info_common reads the raw TLV
        // only for network statistics. Path and policy parsers ignore it;
        // preserve it verbatim, without DNS or statistics-output truncation.
        case 34: break;
        case 101: break; // PROHIBIT_IF_TYPE; no interface to select
        // PROHIBIT, PREFER, AVOID, TRIGGER, ASSERT and UNASSERT agents: this
        // device has no network agents, so none of them selects anything.
        case 102: case 103: case 122: case 123: case 124: case 125: case 130: case 131: case 132: break;
        // FALLBACK_MODE, PARENT_ID and LOCAL_ADDRESS_PREFERENCE are kept for
        // flows of the client and do not take part in path selection
        // (necp_client_add stores parent_client_id for a later claim).
        case 140: case 150: case 230: break;
        case 8: case 100: case 111:
            if (!p.opts.network) return "NECP interface selection";
            break;
        case 12: case 13: // LOCAL_ADDRESS, REMOTE_ADDRESS
        case 200: case 201: { // LOCAL_ENDPOINT, REMOTE_ENDPOINT
            auto missing = unsupported_address_parameter(type, value, length);
            if (!missing.empty() && (!p.opts.network || missing != "NECP loopback interface and route")) return missing;
            break;
        }
        // For both TLVs the 21D61 client parser's signed jump offsets at
        // 0xfffffff0280945bc[type-1] lead to the default (0xfffffff0280927c8).
        // The policy parser skips these types at 0xfffffff02807e560.
        case 151: case 152: break;
        case 250: {
            // xnu-10002.81.5 necp_client_parse_parameters reads a uint32;
            // necp_application_find_policy_match_internal consults these
            // flags for interface selection, policy and flow metadata. With
            // no interface, policies or flows they leave an outgoing path
            // unsatisfied. Listener/multipath/nexus creation has other rules.
            if (length < sizeof(uint32_t)) break;
            uint32_t flags;
            std::memcpy(&flags, value, sizeof(flags));
            constexpr uint32_t offline_flags =
                0x1 | 0x4 | 0x10 | 0x20 | 0x40 | 0x80 | 0x1000 | 0x2000 | // multipath, interface restrictions, ECN, TFO, fallback
                0x10000 | 0x20000 | 0x40000 | 0x80000 | 0x100000 | 0x200000 | // tracker, direct socket access, initiator, content, silent, approved
                0x400000 | 0x1000000 | 0x2000000; // no wake, privacy, search
            if (flags & ~offline_flags) return "NECP client flags " + std::to_string(flags);
            break;
        }
        default: return "NECP path parameter " + std::to_string(type);
        }
    }
    return {};
}

NecpDescriptor::Id new_id(bool flow = false) {
    // XNU necp_generate_client_id: uuid_generate_random and clear the flow bit.
    std::random_device random;
    NecpDescriptor::Id id;
    for (auto& byte : id) byte = static_cast<uint8_t>(random());
    id[6] = (id[6] & 15) | 0x40;
    id[8] = (id[8] & 63) | 0x80;
    id[9] = (id[9] & 0xfe) | uint8_t(flow);
    return id;
}
}

NecpDescriptor::Id NecpDescriptor::add_flow(const Id& client) {
    Id id;
    do { id = new_id(true); } while (flows.contains(id));
    flows[id].client = client; // necp_client_create_flow_registration: nothing to read yet
    return id;
}
void NecpDescriptor::mark(Flow& flow, bool unread) {
    if (flow.unread == unread) return;
    flow.unread = unread;
    if (unread) ++unread_count;
    else --unread_count;
}
bool NecpDescriptor::attach_socket(const Id& id, const void* socket) {
    // necp_client.c::necp_client_register_socket_inner.
    std::lock_guard lock(mutex_);
    auto flow = flows.find(id);
    if (flow == flows.end()) {
        if (!clients.contains(id) || std::any_of(flows.begin(), flows.end(), [&](auto& f) { return f.second.client == id; })) return false;
        flow = flows.find(add_flow(id));
    }
    flow->second.socket = socket;
    return true;
}
bool NecpDescriptor::connect_socket(const void* socket, const std::vector<uint8_t>& local, const std::vector<uint8_t>& remote, uint32_t interface_index) {
    // necp_client_assign_from_socket and necp_client_fillout_flow_tlvs. Every
    // route is usable without NECP rules, so a connected flow is viable.
    std::lock_guard lock(mutex_);
    for (auto& [id, flow] : flows) {
        if (flow.socket != socket) continue;
        std::vector<uint8_t> inner;
        const auto tlv = [&](uint8_t type, const void* value, uint32_t size) {
            inner.push_back(type);
            inner.insert(inner.end(), reinterpret_cast<const uint8_t*>(&size), reinterpret_cast<const uint8_t*>(&size) + 4);
            inner.insert(inner.end(), static_cast<const uint8_t*>(value), static_cast<const uint8_t*>(value) + size);
        };
        const uint32_t flags = 0x40 | 0x80, interface_value[2] = {0, interface_index}, advisory = 0;
        std::array<uint8_t, 28> endpoints[2]{};
        std::copy_n(local.begin(), std::min<size_t>(28, local.size()), endpoints[0].begin());
        std::copy_n(remote.begin(), std::min<size_t>(28, remote.size()), endpoints[1].begin());
        tlv(16, id.data(), 16);
        tlv(7, &flags, 4);
        tlv(8, interface_value, 8);
        tlv(103, &advisory, 4);
        tlv(200, endpoints[0].data(), 28);
        tlv(201, endpoints[1].data(), 28);
        const uint32_t size = uint32_t(inner.size());
        flow.result.assign(1, 11);
        flow.result.insert(flow.result.end(), reinterpret_cast<const uint8_t*>(&size), reinterpret_cast<const uint8_t*>(&size) + 4);
        flow.result.insert(flow.result.end(), inner.begin(), inner.end());
        mark(flow, true);
        return true;
    }
    return false;
}
void NecpDescriptor::detach_socket(const void* socket) {
    std::lock_guard lock(mutex_);
    for (auto& [id, flow] : flows) if (flow.socket == socket) {
        flow.socket = nullptr;
        flow.result.clear();
        mark(flow, true);
    }
}

int NecpDescriptor::action(Cpu& c, uint64_t& copied, std::string& unsupported) {
    // xnu-10002.81.5 bsd/net/necp_client.c::necp_client_{add,remove,copy,copy_internal}.
    const auto op = uint32_t(c.x(1));
    const uint64_t id_addr = c.x(2), id_len = c.x(3), buf = c.x(4), length = c.x(5);
    std::lock_guard lock(mutex_);
    if (c.proc.opts.network && op == 9) {
        if (!id_addr || id_len != 4 || !buf || length < 116) return 22;
        auto index = c.proc.mem.load<uint32_t>(id_addr);
        if (!index) return 14;
        if (!*index) return 2;
        auto details = network_interface_details(*index);
        return c.proc.mem.write(buf, details.data(), details.size()) ? 0 : 14;
    }
    Id id{};
    if (op == 1) {
        if (!id_addr || id_len != id.size() || !buf || !length || length > 1024) return 22;
        Client client;
        client.parameters.resize(size_t(length));
        if (!c.proc.mem.read(buf, client.parameters.data(), size_t(length))) return 14;
        unsupported = unsupported_parameter(c.proc, client.parameters);
        if (!unsupported.empty()) return 0;
        do { id = new_id(); } while (clients.contains(id));
        if (c.proc.opts.network) {
            client.online_result = necp_online_result(id, client.parameters, unsupported);
            if (!unsupported.empty()) return 0;
        }
        if (!c.proc.mem.write(id_addr, id.data(), id.size())) return 14;
        clients.emplace(id, std::move(client));
        ++unread_count;
        return 0;
    }
    if (op == 2) {
        if (!id_addr || id_len != id.size()) return 22;
        if (!c.proc.mem.read(id_addr, id.data(), id.size())) return 14;
        // The optional packet counts of the flows only feed interface statistics.
        auto it = clients.find(id);
        if (it == clients.end()) return 2;
        if (it->second.unread) --unread_count;
        clients.erase(it);
        std::erase_if(flows, [&](auto& f) {
            if (f.second.client != id) return false;
            mark(f.second, false);
            return true;
        });
        return 0;
    }
    if (op == 17) {
        // necp_client_add_flow, struct necp_client_add_flow: agent uuid,
        // registration uuid, flags, number of statistics requests.
        constexpr size_t header = 36;
        if (!id_addr || id_len != id.size() || !buf || length < header || length > 4096) return 22;
        std::vector<uint8_t> request(static_cast<size_t>(length));
        if (!c.proc.mem.read(id_addr, id.data(), id.size()) || !c.proc.mem.read(buf, request.data(), request.size())) return 14;
        auto it = clients.find(id);
        if (it == clients.end()) return 2;
        uint16_t flags, statistics;
        std::memcpy(&flags, &request[32], 2);
        std::memcpy(&statistics, &request[34], 2);
        // ALLOW_NEXUS finds none here: the registration is then for a socket.
        if (flags & (4 | 8)) { unsupported = "NECP flow of a browse or resolution agent"; return 0; }
        if (statistics) { unsupported = "NECP flow statistics"; return 0; }
        const Id flow = add_flow(id);
        return c.proc.mem.write(buf + 16, flow.data(), flow.size()) ? 0 : 14;
    }
    if (op == 18) {
        // necp_client_remove_flow: an unknown flow is not an error, and the
        // optional interface statistics have no counterpart here.
        if (!id_addr || id_len != id.size()) return 22;
        if (!c.proc.mem.read(id_addr, id.data(), id.size())) return 14;
        if (auto it = flows.find(id); it != flows.end()) { mark(it->second, false); flows.erase(it); }
        return 0;
    }
    if (op == 11) {
        // necp_client_copy_route_statistics: a route without collected statistics gives zeros.
        const std::array<uint8_t, 72> counts{};
        if (!id_addr || id_len != id.size() || length < counts.size() || !buf) return 22;
        if (!c.proc.mem.read(id_addr, id.data(), id.size())) return 14;
        if (!clients.contains(id) && !flows.contains(id)) return 2;
        return c.proc.mem.write(buf, counts.data(), counts.size()) ? 0 : 14;
    }
    if (op == 7 || op == 8) return 2; // There are no network agents.
    if (op != 3 && op != 4 && op != 16) {
        unsupported = "necp_client_action " + std::to_string(op);
        return 0;
    }
    if (!length || !buf) return 22;
    if (id_addr) {
        if (id_len != id.size()) return 34;
        if (!c.proc.mem.read(id_addr, id.data(), id.size())) return 14;
    }
    const auto single = flows.find(id);
    auto it = clients.find(single == flows.end() ? id : single->second.client);
    const auto has_unread_flow = [&](const Id& client) {
        return std::any_of(flows.begin(), flows.end(), [&](auto& f) { return f.second.client == client && f.second.unread; });
    };
    if (id == Id{} && op != 3)
        it = std::find_if(clients.begin(), clients.end(), [&](const auto& item) { return item.second.unread || has_unread_flow(item.first); });
    if (it == clients.end()) return 2;
    auto& client = it->second;
    if (op == 3) {
        if (length < client.parameters.size()) return 22;
        if (!c.proc.mem.write(buf, client.parameters.data(), client.parameters.size())) return 14;
        copied = client.parameters.size();
        return 0;
    }
    if (c.proc.opts.network) {
        auto result = necp_online_result(it->first, client.parameters, unsupported);
        if (!unsupported.empty()) return 0;
        if (result != client.online_result) {
            client.online_result = std::move(result);
            if (!client.unread) { client.unread = true; ++unread_count; }
        }
        if (op == 16 && !client.unread && !has_unread_flow(it->first)) return 0;
        auto all = client.online_result;
        for (auto& [flow_id, flow] : flows)
            if (single == flows.end() ? flow.client == it->first : flow_id == id) all.insert(all.end(), flow.result.begin(), flow.result.end());
        if (length < all.size()) return 22;
        if (!c.proc.mem.write(buf, all.data(), all.size())) return 14;
        copied = all.size();
        for (auto& [flow_id, flow] : flows)
            if (single == flows.end() ? flow.client == it->first : flow_id == id) mark(flow, false);
        if (client.unread) { client.unread = false; --unread_count; }
        return 0;
    }
    if (op == 16 && !client.unread) return 0;
    // necp_update_client_result always emits FLAGS, CLIENT_ID, POLICY_RESULT.
    // No IP route => SATISFIED is clear. No matching socket policy => RESULT_NONE
    // (necp.c::necp_application_find_policy_match_internal). No optional TLVs apply.
    uint8_t result[39] = {7,4,0,0,0, 0,0,0,0, 1,16,0,0,0};
    std::memcpy(result+14, it->first.data(), it->first.size());
    result[30] = 2;
    result[31] = 4;
    if (length < sizeof result) return 22;
    if (!c.proc.mem.write(buf, result, sizeof result)) return 14;
    copied = sizeof result;
    if (client.unread) {
        client.unread = false;
        --unread_count;
    }
    return 0;
}
}
