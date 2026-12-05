#include "host_network.h"
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>

namespace ipa {
namespace {
// xnu-10002.81.5 bsd/sys/errno.h. Never expose Winsock's numeric ABI.
int darwin_error(int e) {
    switch (e) {
    case 0: return 0;
    case WSAEINTR: return 4; case WSAEBADF: return 9; case WSAEACCES: return 13;
    case WSAEFAULT: return 14; case WSAEINVAL: return 22; case WSAEMFILE: return 24;
    case WSAEWOULDBLOCK: return 35; case WSAEINPROGRESS: return 36; case WSAEALREADY: return 37;
    case WSAENOTSOCK: return 38; case WSAEDESTADDRREQ: return 39; case WSAEMSGSIZE: return 40;
    case WSAEPROTOTYPE: return 41; case WSAENOPROTOOPT: return 42; case WSAEPROTONOSUPPORT: return 43;
    case WSAESOCKTNOSUPPORT: return 44; case WSAEOPNOTSUPP: return 102; case WSAEPFNOSUPPORT: return 46;
    case WSAEAFNOSUPPORT: return 47; case WSAEADDRINUSE: return 48; case WSAEADDRNOTAVAIL: return 49;
    case WSAENETDOWN: return 50; case WSAENETUNREACH: return 51; case WSAENETRESET: return 52;
    case WSAECONNABORTED: return 53; case WSAECONNRESET: return 54; case WSAENOBUFS: return 55;
    case WSAEISCONN: return 56; case WSAENOTCONN: return 57; case WSAESHUTDOWN: return 58;
    case WSAETOOMANYREFS: return 59; case WSAETIMEDOUT: return 60; case WSAECONNREFUSED: return 61;
    case WSAELOOP: return 62; case WSAENAMETOOLONG: return 63;
    case WSAEHOSTDOWN: return 64; case WSAEHOSTUNREACH: return 65; case WSAENOTEMPTY: return 66;
    case WSAEPROCLIM: return 67; case WSAEUSERS: return 68; case WSAEDQUOT: return 69;
    case WSAESTALE: return 70; case WSAEREMOTE: return 71;
    case WSASYSNOTREADY: return 50; case WSA_OPERATION_ABORTED: return 89;
    case WSA_INVALID_PARAMETER: return 22; case WSA_NOT_ENOUGH_MEMORY: return 12;
    default: throw std::runtime_error("unimplemented Winsock error " + std::to_string(e));
    }
}
int last_error() { return darwin_error(WSAGetLastError()); }
// xnu bsd/netinet/in.h sockaddr_in and netinet6/in6.h sockaddr_in6:
// sin_len replaces the first byte of Windows' 16-bit family, IPv6 family is 30.
int host_address(std::span<const uint8_t> input, sockaddr_storage& out, int& size) {
    if (input.size() > 255) return 63;
    if (input.size() < 2) return 22;
    const int family = input[1] ? input[1] : input.size() == 16 ? 2 : 0;
    if (family != 2 && family != 30) return 47;
    size = family == 2 ? 16 : 28;
    if (input.size() < size_t(size)) return 22;
    std::memcpy(&out, input.data(), size);
    out.ss_family = family == 2 ? AF_INET : AF_INET6;
    return 0;
}
std::vector<uint8_t> guest_address(const sockaddr_storage& address, int size) {
    std::vector<uint8_t> out(size);
    std::memcpy(out.data(), &address, size);
    out[0] = uint8_t(size); out[1] = address.ss_family == AF_INET6 ? 30 : 2;
    return out;
}
}

struct HostSocket::Impl {
    SOCKET socket = INVALID_SOCKET;
    std::mutex mutex;
    State status;
    bool datagram = false, connected = false, bound = false, listener = false, shut_read = false, shut_write = false;
    WSAEVENT event = WSA_INVALID_EVENT;
    std::function<void(const std::shared_ptr<HostSocket>&)> register_socket;
    int domain = 2;
    int32_t requested_mss = 0;
    bool reuse_port = false;
    size_t backlog = 0;
    struct Pending {
        std::unique_ptr<Impl> child;
        std::vector<uint8_t> peer;
    };
    std::deque<Pending> pending;
    ~Impl() { if (socket != INVALID_SOCKET) closesocket(socket); }
    void refresh() {
        read_events();
        // A refused, reset or timed out stream is closed; a datagram error is temporary.
        const bool broken = !datagram && status.error != 0;
        status.read_closed = shut_read || status.eof || broken;
        status.write_closed = shut_write || broken;
        status.disconnected = broken || (connected && !datagram && status.read_closed && shut_write);
        status.connected = connected && !status.disconnected;
    }
    void read_events() {
        WSANETWORKEVENTS events{};
        if (WSAEnumNetworkEvents(socket, nullptr, &events)) {
            status.error = last_error(); return;
        }
        if (events.lNetworkEvents & FD_CONNECT) {
            status.connecting = false;
            status.error = darwin_error(events.iErrorCode[FD_CONNECT_BIT]);
            // A Windows filter (firewall, VPN) rejects the connection. An iOS app sees
            // a rejecting firewall as a refused connection: EACCES is only the missing
            // broadcast permission there. Network.framework depends on it to keep the
            // connection that it has made to another address of the host.
            if (status.error == 13) status.error = 61;
            connected = !status.error;
            ++status.write_sequence;
        }
        if (events.lNetworkEvents & FD_READ) ++status.read_sequence;
        if (events.lNetworkEvents & FD_WRITE) ++status.write_sequence;
        if (events.lNetworkEvents & FD_CLOSE) {
            status.eof = true;
            if (events.iErrorCode[FD_CLOSE_BIT]) status.error = darwin_error(events.iErrorCode[FD_CLOSE_BIT]);
            ++status.read_sequence; ++status.write_sequence;
        }
        if (listener) {
            // XNU filt_soread_common reports the number of queued connections.
            // Winsock exposes readiness but no queue length. Keep the completed
            // connections until the guest consumes them, bounded by its backlog.
            while (pending.size() < backlog) {
                sockaddr_storage peer{};
                int length = sizeof peer;
                auto child = std::make_unique<Impl>();
                child->socket = ::accept(socket, reinterpret_cast<sockaddr*>(&peer), &length);
                if (child->socket == INVALID_SOCKET) {
                    int error = last_error();
                    if (error != 35) status.error = error;
                    break;
                }
                child->event = event;
                child->domain = domain;
                child->reuse_port = reuse_port;
                child->connected = child->bound = true;
                if (WSAEventSelect(child->socket, event, FD_READ | FD_WRITE | FD_CLOSE)) {
                    status.error = last_error();
                    break;
                }
                pending.push_back({std::move(child), guest_address(peer, length)});
                ++status.read_sequence;
            }
            status.queued_connections = int(pending.size());
            status.readable = status.error || !pending.empty();
            status.writable = false;
            return;
        }
        if (!connected && !(datagram && bound)) {
            status.bytes = 0;
            status.readable = status.error != 0;
            status.writable = datagram || status.error != 0;
            return;
        }
        fd_set reads{}, writes{};
        FD_ZERO(&reads); FD_ZERO(&writes);
        FD_SET(socket, &reads); FD_SET(socket, &writes);
        timeval immediate{};
        if (::select(0, &reads, &writes, nullptr, &immediate) == SOCKET_ERROR) {
            status.error = last_error(); return;
        }
        u_long count = 0;
        if (ioctlsocket(socket, FIONREAD, &count)) status.error = last_error();
        status.bytes = count;
        status.readable = shut_read || status.eof || status.error || FD_ISSET(socket, &reads);
        status.writable = shut_write || status.error || ((connected || datagram) && FD_ISSET(socket, &writes));
    }
};

struct HostNetwork::Impl {
    WSAEVENT event = WSA_INVALID_EVENT;
    std::atomic<bool> stopping{false};
    std::mutex mutex;
    std::vector<std::weak_ptr<HostSocket>> sockets;
    std::function<void(const std::string&)> changed;
    std::thread worker;
    explicit Impl(std::function<void(const std::string&)> callback) : changed(std::move(callback)) {
        WSADATA data{};
        int error = WSAStartup(MAKEWORD(2, 2), &data);
        if (error) throw std::runtime_error("WSAStartup " + std::to_string(error));
        event = WSACreateEvent();
        if (event == WSA_INVALID_EVENT) { WSACleanup(); throw std::runtime_error("WSACreateEvent failed"); }
        worker = std::thread([this] {
            try { while (!stopping) {
                if (WSAWaitForMultipleEvents(1, &event, FALSE, WSA_INFINITE, FALSE) == WSA_WAIT_FAILED)
                    throw std::runtime_error("WSAWaitForMultipleEvents " + std::to_string(WSAGetLastError()));
                if (stopping) break;
                // One manual-reset event for the process. Reset BEFORE reading
                // each socket's recorded events; a concurrent arrival stays signaled.
                // Microsoft WSAEventSelect / WSAEnumNetworkEvents documentation.
                WSAResetEvent(event);
                std::vector<std::shared_ptr<HostSocket>> live;
                {
                    std::lock_guard lock(mutex);
                    std::erase_if(sockets, [&](auto& weak) {
                        auto socket = weak.lock();
                        if (socket) live.push_back(std::move(socket));
                        return weak.expired();
                    });
                }
                for (const auto& socket : live) socket->state();
                changed({});
            } } catch (const std::exception& e) { changed(e.what()); }
        });
    }
    ~Impl() {
        stop();
        WSACloseEvent(event); WSACleanup();
    }
    void stop() {
        stopping = true; WSASetEvent(event);
        if (worker.joinable()) worker.join();
    }
};
HostNetwork::HostNetwork(std::function<void(const std::string&)> changed) : impl_(std::make_unique<Impl>(std::move(changed))) {}
HostNetwork::~HostNetwork() = default;
void HostNetwork::stop() { impl_->stop(); }
void HostNetwork::wake() { WSASetEvent(impl_->event); }
std::shared_ptr<HostSocket> HostNetwork::open(int domain, int type, int& error) {
    auto socket = std::make_unique<HostSocket::Impl>();
    socket->datagram = type == 2;
    socket->domain = domain;
    socket->socket = ::socket(domain == 30 ? AF_INET6 : AF_INET, type == 2 ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (socket->socket == INVALID_SOCKET) { error = last_error(); return {}; }
    socket->event = impl_->event;
    socket->register_socket = [owner=impl_.get()](const std::shared_ptr<HostSocket>& accepted) {
        std::lock_guard lock(owner->mutex); owner->sockets.push_back(accepted);
    };
    if (WSAEventSelect(socket->socket, impl_->event, FD_READ | FD_WRITE | FD_CONNECT | FD_CLOSE | FD_ACCEPT)) {
        error = last_error(); return {};
    }
    auto result = std::shared_ptr<HostSocket>(new HostSocket(std::move(socket)));
    { std::lock_guard lock(impl_->mutex); impl_->sockets.push_back(result); }
    error = 0;
    return result;
}
HostSocket::HostSocket(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
HostSocket::~HostSocket() = default;
HostSocket::State HostSocket::state() { std::lock_guard lock(impl_->mutex); impl_->refresh(); return impl_->status; }
int HostSocket::bind(std::span<const uint8_t> address) {
    sockaddr_storage native{}; int size = 0;
    if (int e = host_address(address, native, size)) return e;
    if (native.ss_family != (impl_->domain == 30 ? AF_INET6 : AF_INET)) return 47;
    std::lock_guard lock(impl_->mutex);
    // XNU 10002.81.5 in_pcb.c::in_pcbbind / in6_pcb.c::in6_pcbbind
    // allow an occupied port only after checking both PCBs and credentials.
    // Winsock SO_REUSEADDR does not perform those checks. A sole binding can
    // use the normal transport; sharing must stop until we own a PCB registry.
    if (impl_->reuse_port) {
        int reuse_address = 0, length = sizeof reuse_address;
        if (getsockopt(impl_->socket, SOL_SOCKET, SO_REUSEADDR,
                       reinterpret_cast<char*>(&reuse_address), &length)) return last_error();
        if (reuse_address) return -1;
    }
    if (::bind(impl_->socket, reinterpret_cast<sockaddr*>(&native), size)) {
        const int error = last_error();
        return error == 48 && impl_->reuse_port ? -1 : error;
    }
    impl_->bound = true; return 0;
}
bool HostSocket::listening() { std::lock_guard lock(impl_->mutex); return impl_->listener; }
int HostSocket::listen(int backlog) {
    std::lock_guard lock(impl_->mutex);
    impl_->refresh();
    // xnu-10002.81.5 uipc_socket.c::solisten, tcp_usrreq.c::tcp_usr_listen.
    if (impl_->datagram) return 102; // EOPNOTSUPP
    if (impl_->connected || impl_->status.connecting || impl_->status.disconnected) return 22;
    if (!impl_->bound) {
        sockaddr_storage address{};
        address.ss_family = impl_->domain == 30 ? AF_INET6 : AF_INET;
        int length = impl_->domain == 30 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in);
        if (::bind(impl_->socket, reinterpret_cast<sockaddr*>(&address), length)) return last_error();
        impl_->bound = true;
    }
    if (backlog <= 0 || backlog > 128) backlog = 128;
    if (::listen(impl_->socket, backlog)) return last_error();
    impl_->backlog = backlog;
    impl_->bound = impl_->listener = true;
    return 0;
}
std::shared_ptr<HostSocket> HostSocket::accept(std::vector<uint8_t>& address, int& error) {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->listener) { error = 22; return {}; }
    impl_->refresh();
    if (impl_->pending.empty()) {
        error = impl_->status.error ? std::exchange(impl_->status.error, 0) : 35;
        return {};
    }
    auto& connection = impl_->pending.front();
    auto result = std::shared_ptr<HostSocket>(new HostSocket(std::move(connection.child)));
    address = std::move(connection.peer);
    impl_->pending.pop_front();
    impl_->register_socket(result);
    error = 0;
    return result;
}
int HostSocket::connect(std::span<const uint8_t> address) {
    sockaddr_storage native{}; int size = 0;
    if (int e = host_address(address, native, size)) return e;
    if (native.ss_family != (impl_->domain == 30 ? AF_INET6 : AF_INET)) return 47;
    std::lock_guard lock(impl_->mutex);
    impl_->refresh();
    if (impl_->status.connecting) return 37;
    if (impl_->connected && !impl_->datagram) return 56;
    const bool local = native.ss_family == AF_INET6 ? IN6_IS_ADDR_LOOPBACK(&reinterpret_cast<sockaddr_in6&>(native).sin6_addr) != 0
                                                    : reinterpret_cast<sockaddr_in&>(native).sin_addr.S_un.S_un_b.s_b1 == 127;
    if (local && !impl_->datagram) {
        // Windows repeats a refused SYN for two seconds. Darwin reports the first refusal.
        TCP_INITIAL_RTO_PARAMETERS once{TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS, TCP_INITIAL_RTO_NO_SYN_RETRANSMISSIONS};
        DWORD bytes = 0;
        WSAIoctl(impl_->socket, SIO_TCP_INITIAL_RTO, &once, sizeof once, nullptr, 0, &bytes, nullptr, nullptr);
    }
    if (::connect(impl_->socket, reinterpret_cast<sockaddr*>(&native), size)) {
        int error = last_error();
        if (error == 35) { impl_->bound = true; impl_->status.connecting = true; return 36; }
        return error;
    }
    impl_->connected = impl_->bound = true;
    ++impl_->status.write_sequence;
    return 0;
}
int HostSocket::name(bool peer, std::vector<uint8_t>& address) {
    sockaddr_storage native{}; int size = sizeof native;
    std::lock_guard lock(impl_->mutex);
    if (!peer && !impl_->bound && !impl_->connected && !impl_->status.connecting) {
        // XNU in_setsockaddr/in6_setsockaddr on an unbound PCB: ANY, port 0.
        address.assign(impl_->domain == 30 ? 28 : 16, 0);
        address[0] = uint8_t(address.size()); address[1] = uint8_t(impl_->domain);
        return 0;
    }
    int result = peer ? getpeername(impl_->socket, reinterpret_cast<sockaddr*>(&native), &size)
                      : getsockname(impl_->socket, reinterpret_cast<sockaddr*>(&native), &size);
    if (result) return last_error();
    address = guest_address(native, size); return 0;
}
int HostSocket::send(std::span<const uint8_t> data, int flags, std::span<const uint8_t> address, size_t& sent) {
    // sys/socket.h: MSG_OOB=1, MSG_DONTROUTE=4, MSG_DONTWAIT=0x80.
    if (flags & ~(1 | 4 | 0x80)) return -1;
    sockaddr_storage native{}; int size = 0;
    if (!address.empty()) if (int e = host_address(address, native, size)) return e;
    std::lock_guard lock(impl_->mutex);
    if (impl_->shut_write) return 32;
    int result = sendto(impl_->socket, reinterpret_cast<const char*>(data.data()), int(data.size()), flags & 5,
                       size ? reinterpret_cast<sockaddr*>(&native) : nullptr, size);
    if (result == SOCKET_ERROR) return last_error();
    impl_->bound = true;
    sent = result; return 0;
}
int HostSocket::receive(std::span<uint8_t> data, int flags, std::vector<uint8_t>& address, size_t& received, bool* truncated) {
    // MSG_PEEK=2, MSG_DONTWAIT=0x80. Unsupported flags stop at the guest boundary.
    if (flags & ~(1 | 2 | 0x80)) return -1;
    std::lock_guard lock(impl_->mutex);
    if (impl_->shut_read) { received = 0; return 0; }
    // An unbound UDP PCB has no destination port on which data can arrive.
    // XNU soreceive waits (or returns EWOULDBLOCK); Winsock would return EINVAL.
    if (impl_->datagram && !impl_->bound && !impl_->connected) return 35;
    sockaddr_storage native{}; int size = sizeof native;
    int result = recvfrom(impl_->socket, reinterpret_cast<char*>(data.data()), int(data.size()), flags & 3,
                          reinterpret_cast<sockaddr*>(&native), &size);
    if (result == SOCKET_ERROR) {
        const int error = last_error();
        // Winsock truncates a datagram into the supplied buffer and reports
        // WSAEMSGSIZE. XNU soreceive returns the copied bytes and drops the tail.
        if (impl_->datagram && error == 40) { result = int(data.size()); if (truncated) *truncated = true; }
        else return error;
    }
    received = result;
    if (size > 0) address = guest_address(native, size);
    if (!impl_->datagram && !result) impl_->status.eof = true;
    return 0;
}
int HostSocket::shutdown(int how) {
    if (how < 0 || how > 2) return 22;
    std::lock_guard lock(impl_->mutex);
    if (::shutdown(impl_->socket, how)) return last_error();
    if (how != 1) impl_->shut_read = true;
    if (how != 0) impl_->shut_write = true;
    ++impl_->status.read_sequence; ++impl_->status.write_sequence;
    return 0;
}
int HostSocket::linger(bool set, int32_t& on, int32_t& seconds) {
    std::lock_guard lock(impl_->mutex);
    ::linger value{u_short(on != 0), u_short(seconds)};
    int size = sizeof value;
    const int result = set ? setsockopt(impl_->socket, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char*>(&value), size)
                           : getsockopt(impl_->socket, SOL_SOCKET, SO_LINGER, reinterpret_cast<char*>(&value), &size);
    if (result) return last_error();
    on = value.l_onoff, seconds = value.l_linger;
    return 0;
}
HostSocket::Tcp HostSocket::tcp() {
    std::lock_guard lock(impl_->mutex);
    Tcp out;
    TCP_INFO_v0 info{};
    DWORD version = 0, size = 0;
    if (WSAIoctl(impl_->socket, SIO_TCP_INFO, &version, sizeof version, &info, sizeof info, &size, nullptr, nullptr)) return out; // closed
    // mstcpip.h TCPSTATE to xnu bsd/netinet/tcp_fsm.h.
    static constexpr uint8_t states[] = {0, 1, 2, 3, 4, 6, 9, 5, 7, 8, 10};
    if (size_t(info.State) < std::size(states)) out.state = states[info.State];
    out.segment = info.Mss;
    out.rtt = info.RttUs;
    out.best_rtt = info.MinRttUs == UINT32_MAX ? 0 : info.MinRttUs;
    out.in_flight = info.BytesInFlight;
    out.congestion = info.Cwnd;
    out.send_window = info.SndWnd;
    out.receive_window = info.RcvWnd;
    out.reordered = info.BytesReordered;
    out.retransmitted = info.BytesRetrans;
    out.syn_retransmitted = info.SynRetrans;
    out.sent = info.BytesOut;
    out.received = info.BytesIn;
    out.timestamps = info.TimestampsEnabled;
    return out;
}
int HostSocket::take_error() {
    std::lock_guard lock(impl_->mutex);
    impl_->refresh();
    int error = 0, size = sizeof error;
    if (getsockopt(impl_->socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &size)) return last_error();
    const int recorded = std::exchange(impl_->status.error, 0);
    return recorded ? recorded : darwin_error(error);
}
int HostSocket::option(bool set, int level, int name, int32_t& value) {
    // xnu bsd/sys/socket.h, netinet/in.h, netinet/tcp.h, netinet6/in6.h.
    if (level == 0xffff && name == 0x200) {
        // uipc_socket.c::sosetoptlock stores a bit for any nonzero int;
        // sogetoptlock returns the mask, not boolean 1. Retain this in the
        // transport object so dup shares it and accept inherits it. Automatic
        // ephemeral binds remain exclusive; explicit sharing stops in bind.
        std::lock_guard lock(impl_->mutex);
        if (set) impl_->reuse_port = value != 0;
        else value = impl_->reuse_port ? 0x200 : 0;
        return 0;
    }
    int native_level = level, native_name = -1;
    if (level == 0xffff) {
        native_level = SOL_SOCKET;
        switch (name) {
        case 2: if (!set) { value = listening() ? 2 : 0; return 0; } return 42; // SO_ACCEPTCONN
        case 4: native_name = SO_REUSEADDR; break; case 8: native_name = SO_KEEPALIVE; break;
        case 0x10: native_name = SO_DONTROUTE; break; case 0x20: native_name = SO_BROADCAST; break;
        case 0x1001: native_name = SO_SNDBUF; break; case 0x1002: native_name = SO_RCVBUF; break;
        default: return -1;
        }
    } else if (level == 6) {
        switch (name) {
        case 1: native_name = TCP_NODELAY; break;
        case 2: native_name = TCP_MAXSEG; break;
        case 0x10: native_name = TCP_KEEPIDLE; break;
        case 0x101: native_name = TCP_KEEPINTVL; break;
        case 0x102: native_name = TCP_KEEPCNT; break;
        default: return -1;
        }
    } else if (level == 0) {
        native_name = name == 3 ? IP_TOS : name == 4 ? IP_TTL : name == 28 ? IP_DONTFRAGMENT : -1;
    } else if (level == 41) {
        native_name = name == 4 ? IPV6_UNICAST_HOPS : name == 27 ? IPV6_V6ONLY : -1;
    }
    if (native_name < 0) return -1;
    std::lock_guard lock(impl_->mutex);
    if (level == 6 && name == 2) {
        if (impl_->datagram) return 42; // ENOPROTOOPT
        // XNU 10002.81.5 tcp_subr.c::tcp_newtcpcb starts with the IPv4
        // or IPv6 default. After negotiation the transport owns the MSS.
        TCP_INFO_v0 info{};
        DWORD version = 0, bytes = 0;
        int32_t current = impl_->domain == 30 ? 1024 : 512;
        if (impl_->connected) {
            if (WSAIoctl(impl_->socket, SIO_TCP_INFO, &version, sizeof version, &info, sizeof info,
                         &bytes, nullptr, nullptr)) return last_error();
            if (!info.Mss) return 42;
            current = int32_t(info.Mss);
        }
        if (impl_->requested_mss) current = std::min(current, impl_->requested_mss);
        if (!set) { value = current; return 0; }
        // tcp_usrreq.c::tcp_ctloutput: reductions must satisfy TCP_MINMSS
        // including the 40-byte headers. A real change requires transport
        // support; propagate the Winsock result for providers without it.
        if (value < 216 - 40 || value > current) return 22;
        if (value == current) return 0;
    }
    int size = sizeof value;
    int result = set ? setsockopt(impl_->socket, native_level, native_name, reinterpret_cast<const char*>(&value), size)
                     : getsockopt(impl_->socket, native_level, native_name, reinterpret_cast<char*>(&value), &size);
    if (result) return last_error();
    if (set && level == 6 && name == 2) impl_->requested_mss = value;
    // sogetoptlock returns the option bit; tcp_ctloutput returns TF_NODELAY.
    if (!set && value && level == 0xffff && (name == 4 || name == 8 || name == 0x10 || name == 0x20)) value = name;
    if (!set && value && level == 6 && name == 1) value = 4;
    return 0;
}
}
#endif
