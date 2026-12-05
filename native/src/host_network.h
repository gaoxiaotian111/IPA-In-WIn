// Windows transport. All addresses and errors at this boundary use Darwin ABI.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace ipa {
class HostSocket;
class HostNetwork {
public:
    explicit HostNetwork(std::function<void(const std::string&)> changed);
    ~HostNetwork();
    void stop();
    void wake();
    std::shared_ptr<HostSocket> open(int domain, int type, int& error);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
class HostSocket {
public:
    ~HostSocket();
    struct State {
        bool readable = false, writable = false, eof = false, connecting = false, read_closed = false, write_closed = false,
             connected = false, disconnected = false;
        int error = 0;
        int64_t bytes = 0;
        int queued_connections = -1; // only meaningful on a listening socket
        uint64_t read_sequence = 0, write_sequence = 0;
    };
    State state();
    int bind(std::span<const uint8_t> address);
    int listen(int backlog);
    std::shared_ptr<HostSocket> accept(std::vector<uint8_t>& address, int& error);
    int connect(std::span<const uint8_t> address);
    int name(bool peer, std::vector<uint8_t>& address);
    int send(std::span<const uint8_t> data, int flags, std::span<const uint8_t> address, size_t& sent);
    int receive(std::span<uint8_t> data, int flags, std::vector<uint8_t>& address, size_t& received, bool* truncated = nullptr);
    int shutdown(int how);
    int option(bool set, int level, int name, int32_t& value);
    int linger(bool set, int32_t& on, int32_t& seconds);
    int take_error();
    bool listening();
    // Byte counts, sizes in bytes, times in microseconds. `state` is a Darwin TCPS_*.
    struct Tcp {
        uint32_t state = 0, segment = 0, rtt = 0, best_rtt = 0, in_flight = 0, congestion = 0, send_window = 0,
                 receive_window = 0, reordered = 0, retransmitted = 0, syn_retransmitted = 0;
        uint64_t sent = 0, received = 0;
        bool timestamps = false;
    };
    Tcp tcp();
private:
    friend class HostNetwork;
    struct Impl;
    explicit HostSocket(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
}
