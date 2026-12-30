#ifndef HAMMURABI_NET_UDP_TRANSPORT_H
#define HAMMURABI_NET_UDP_TRANSPORT_H

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/ip/udp.hpp>
#include <hammurabi/raft/messages.h>

#include <cstddef>
#include <utility>
#include <vector>

namespace hammurabi::net {

// Raft envelopes over UDP (section 5.6): one socket, no connections. Raft copes with lost, duplicated and reordered
// messages by itself, so the transport adds no reliability of its own.
class udp_transport {
public:
    udp_transport(const asio::any_io_executor& executor, const asio::ip::udp::endpoint& bind_to);

    [[nodiscard]] asio::ip::udp::endpoint local_endpoint() const; // the real port after binding to port 0

    // Starts sending and returns at once. Errors are logged and otherwise ignored: Raft treats them like lost packets.
    void send(const raft::envelope& env, const asio::ip::udp::endpoint& to);

    // The next datagram that decodes, and its sender. Datagrams that do not decode are skipped. At most one call at
    // a time: they share one buffer. Throws std::system_error when the socket is closed.
    asio::awaitable<std::pair<raft::envelope, asio::ip::udp::endpoint>> receive();

    void close(); // a waiting receive() ends with asio::error::operation_aborted

private:
    asio::ip::udp::socket socket_;
    std::vector<std::byte> buffer_;
};

} // namespace hammurabi::net

#endif // HAMMURABI_NET_UDP_TRANSPORT_H
