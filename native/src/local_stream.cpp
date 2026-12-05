#include "local_stream.h"
#include <algorithm>
#include <deque>
#include <mutex>
#include <utility>
namespace ipa {
struct LocalStream::Channel {
    struct Chunk { std::vector<uint8_t> data; size_t offset = 0; Rights rights; };
    struct End {
        std::deque<Chunk> chunks;
        size_t bytes = 0, protocol_bytes = 0;
        bool detached = false;
        int error = 0;
        size_t send_capacity = 8192, receive_capacity = 8192;
        bool read_closed = false, write_closed = false;
        uint64_t read_sequence = 0, write_sequence = 0;
    } ends[2];
    // xnu uipc_usrreq.c unpst_sendspace/unpst_recvspace, stream flow control.
    bool datagram = false;
    std::mutex mutex;
    std::function<void()> changed;
};
LocalStream::LocalStream(std::shared_ptr<Channel> c, unsigned side) : channel_(std::move(c)), side_(side) {}
std::array<std::shared_ptr<LocalStream>, 2> LocalStream::pair(std::function<void()> changed, bool datagram) {
    auto c = std::make_shared<Channel>(); c->changed = std::move(changed);
    c->datagram = datagram;
    if (datagram) for (auto& end : c->ends) {
        // xnu-10002.81.5 uipc_usrreq.c: unpdg_sendspace and unpdg_recvspace.
        end.send_capacity = 2048;
        end.receive_capacity = 4096;
    }
    return {std::shared_ptr<LocalStream>(new LocalStream(c, 0)), std::shared_ptr<LocalStream>(new LocalStream(c, 1))};
}
LocalStream::~LocalStream() {
    if (channel_->datagram) {
        // unp_detach drops references from connected datagram peers with
        // ECONNRESET. A SHUT_WR alone does not disconnect the other end.
        std::lock_guard lock(channel_->mutex);
        channel_->ends[side_].detached = true;
        channel_->ends[1-side_].error = 54;
    }
    shutdown(2);
}
int LocalStream::take_error() {
    std::lock_guard lock(channel_->mutex);
    return std::exchange(channel_->ends[side_].error, 0);
}
bool LocalStream::same_channel(const LocalStream& other) const { return channel_ == other.channel_; }
LocalStream::State LocalStream::state() const {
    std::lock_guard lock(channel_->mutex);
    auto& own = channel_->ends[side_]; auto& peer = channel_->ends[1-side_];
    if (channel_->datagram) {
        return {own.bytes, own.send_capacity, own.read_closed, own.write_closed, own.read_sequence,
                own.write_sequence, own.bytes + own.protocol_bytes, own.error};
    }
    const size_t capacity = std::min(own.send_capacity,peer.receive_capacity);
    return {own.bytes, capacity-std::min(capacity,peer.bytes), own.read_closed || peer.write_closed,
            own.write_closed || peer.read_closed, own.read_sequence, own.write_sequence, own.bytes, 0};
}
int LocalStream::send(std::span<const uint8_t> data, const Rights& rights, size_t& count) {
    count = 0;
    {
        std::lock_guard lock(channel_->mutex);
        auto& own = channel_->ends[side_]; auto& peer = channel_->ends[1-side_];
        if (channel_->datagram) {
            if (own.write_closed) return 32;
            if (own.error) return std::exchange(own.error, 0);
            if (peer.detached) return 39; // sosendcheck: disconnected, no destination
            if (peer.read_closed) return 22; // sbappendaddr: SB_DROP
            const size_t control = rights.empty() ? 0 : 12 + rights.size() * sizeof(int32_t);
            if (data.size() > own.send_capacity || control > own.send_capacity) return 40;
            // sbconcat_mbufs charges sun_noname (16 bytes) and ancillary
            // bytes to the receive buffer. An entire record fits or fails.
            const size_t overhead = 16 + control;
            const size_t used = peer.bytes + peer.protocol_bytes;
            if (data.size() + overhead > peer.receive_capacity - std::min(used, peer.receive_capacity)) return 55;
            count = data.size();
            peer.chunks.push_back({std::vector<uint8_t>(data.begin(), data.end()), 0, rights});
            peer.protocol_bytes += overhead;
        } else {
            if (own.write_closed || peer.read_closed) return 32;
            if (data.empty()) return rights.empty() ? 0 : 22;
            const size_t capacity = std::min(own.send_capacity,peer.receive_capacity);
            count = std::min(data.size(), capacity-std::min(capacity,peer.bytes));
            if (!count) return 35;
            peer.chunks.push_back({std::vector<uint8_t>(data.begin(), data.begin()+count), 0, rights});
        }
        peer.bytes += count; ++peer.read_sequence;
    }
    channel_->changed(); return 0;
}
int LocalStream::receive(std::span<uint8_t> data, Rights& rights, bool peek, size_t& count, bool* truncated, bool* record) {
    count = 0; rights.clear();
    if (record) *record = false;
    if (truncated) *truncated = false;
    // Drop undelivered descriptors outside the channel lock: their destructors
    // may close another socket or even the other end of this channel.
    std::deque<Channel::Chunk> consumed;
    {
        std::lock_guard lock(channel_->mutex);
        auto& own = channel_->ends[side_]; auto& peer = channel_->ends[1-side_];
        if (channel_->datagram) {
            if (own.chunks.empty()) {
                if (own.error) return peek ? own.error : std::exchange(own.error, 0);
                return data.empty() || own.read_closed ? 0 : 35;
            }
            const auto& chunk = own.chunks.front();
            count = std::min(data.size(), chunk.data.size());
            std::copy_n(chunk.data.begin(), count, data.begin());
            rights = chunk.rights;
            if (record) *record = true;
            if (truncated) *truncated = count != chunk.data.size();
            if (!peek) {
                own.bytes -= chunk.data.size();
                own.protocol_bytes -= 16 + (rights.empty() ? 0 : 12 + rights.size() * sizeof(int32_t));
                consumed.push_back(std::move(own.chunks.front()));
                own.chunks.pop_front();
            }
        } else {
            if (data.empty() || own.read_closed) return 0;
            if (!own.bytes) return peer.write_closed ? 0 : 35;
            for (auto& chunk : own.chunks) {
                // A control message is a stream boundary; preserve its association
                // with the first byte. uipc_socket.c::soreceive control processing.
                if (count && !chunk.rights.empty()) break;
                rights.insert(rights.end(), chunk.rights.begin(), chunk.rights.end());
                size_t n = std::min(data.size()-count, chunk.data.size()-chunk.offset);
                std::copy_n(chunk.data.data()+chunk.offset, n, data.data()+count); count += n;
                if (!peek) { chunk.offset += n; own.bytes -= n; chunk.rights.clear(); }
                if (count == data.size()) break;
            }
            if (!peek) {
                while (!own.chunks.empty() && own.chunks.front().offset == own.chunks.front().data.size()) {
                    consumed.push_back(std::move(own.chunks.front())); own.chunks.pop_front();
                }
                ++peer.write_sequence;
            }
        }
    }
    if (!peek) channel_->changed();
    return 0;
}
int LocalStream::shutdown(int how) {
    if (how < 0 || how > 2) return 22;
    std::deque<Channel::Chunk> discarded;
    {
        std::lock_guard lock(channel_->mutex);
        auto& own = channel_->ends[side_]; auto& peer = channel_->ends[1-side_];
        if (how != 1) { own.read_closed = true; own.bytes = 0; own.protocol_bytes = 0; discarded.swap(own.chunks); ++peer.write_sequence; }
        if (how != 0) { own.write_closed = true; ++peer.read_sequence; }
    }
    channel_->changed(); return 0;
}
size_t LocalStream::capacity(bool send) const {
    std::lock_guard lock(channel_->mutex);
    auto& own=channel_->ends[side_];
    return send?own.send_capacity:own.receive_capacity;
}
void LocalStream::capacity(bool send,size_t bytes) {
    {
        std::lock_guard lock(channel_->mutex);
        auto& own=channel_->ends[side_]; auto& peer=channel_->ends[1-side_];
        (send?own.send_capacity:own.receive_capacity)=bytes;
        ++own.write_sequence; ++peer.write_sequence;
    }
    channel_->changed();
}
}
