// Per-fileglob state of an ordinary XNU network policy client descriptor.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace ipa {
class Cpu;
struct NecpDescriptor {
    using Id = std::array<uint8_t, 16>;
    struct Client {
        std::vector<uint8_t> parameters;
        std::vector<uint8_t> online_result;
        bool unread = true;
    };
    // A flow registration. It has a result once a socket of it is connected.
    struct Flow {
        Id client{};
        const void* socket = nullptr;
        std::vector<uint8_t> result;
        bool unread = false;
    };
    std::map<Id, Client> clients;
    std::map<Id, Flow> flows;
    std::atomic<size_t> unread_count{0};
    int action(Cpu&, uint64_t& copied, std::string& unsupported);
    // SO_NECP_CLIENTUUID: `id` is a flow, or a client without flows, which gets one.
    bool attach_socket(const Id& id, const void* socket);
    bool connect_socket(const void* socket, const std::vector<uint8_t>& local, const std::vector<uint8_t>& remote, uint32_t interface_index);
    void detach_socket(const void* socket);
private:
    Id add_flow(const Id& client);
    void mark(Flow& flow, bool unread);
    std::mutex mutex_;
};
// knote_fdclose observes the individual descriptor, even when a dup still
// owns the shared fileglob. Only the descriptor table owns this token.
// The registration of one socket. The socket takes it along when it is closed.
struct NecpSocketFlow {
    std::weak_ptr<NecpDescriptor> owner;
    const void* socket;
    NecpDescriptor::Id id;
    ~NecpSocketFlow() { if (auto o = owner.lock()) o->detach_socket(socket); }
};
struct NecpReadSource { std::shared_ptr<NecpDescriptor> file; };
std::vector<uint8_t> necp_online_result(const NecpDescriptor::Id&, const std::vector<uint8_t>&, std::string& unsupported);
}
