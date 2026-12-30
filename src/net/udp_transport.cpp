#include "hammurabi/net/udp_transport.h"

#include <asio/any_io_executor.hpp>
#include <asio/as_tuple.hpp>
#include <asio/awaitable.hpp>
#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/ip/udp.hpp>
#include <asio/use_awaitable.hpp>
#include <hammurabi/net/address.h>
#include <hammurabi/net/log.h>
#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/messages.h>

#include <cstddef>
#include <memory>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

namespace hammurabi::net {

namespace {

// The largest possible UDP payload. A buffer this big never cuts a datagram short, so one that fails to decode
// really is malformed, not just longer than expected.
constexpr std::size_t max_datagram_bytes = 65'507;

// Errors a datagram socket may report for one earlier packet (an ICMP message, an oversized datagram). The socket
// itself is fine.
bool is_transient(const std::error_code& error) {
    return error == asio::error::connection_refused || error == asio::error::connection_reset ||
           error == asio::error::message_size;
}

} // namespace

udp_transport::udp_transport(const asio::any_io_executor& executor, const asio::ip::udp::endpoint& bind_to)
: socket_{executor, bind_to}
, buffer_(max_datagram_bytes) {}

asio::ip::udp::endpoint udp_transport::local_endpoint() const {
    return socket_.local_endpoint();
}

void udp_transport::send(const raft::envelope& env, const asio::ip::udp::endpoint& to) {
    // The bytes must live until the send has completed, after this function returns: the handler owns them.
    auto data = std::make_shared<const std::vector<std::byte>>(raft::encode(env));
    socket_.async_send_to(asio::buffer(*data), to, [data, to](const std::error_code& error, std::size_t /*bytes*/) {
        if (error && error != asio::error::operation_aborted) {
            log::debug("send to {} failed: {}", to_string(to), error.message());
        }
    });
}

asio::awaitable<std::pair<raft::envelope, asio::ip::udp::endpoint>> udp_transport::receive() {
    asio::ip::udp::endpoint sender;
    for (;;) {
        // as_tuple: errors arrive as a value instead of an exception, so the transient ones are easy to skip.
        const auto [error, n] =
            co_await socket_.async_receive_from(asio::buffer(buffer_), sender, asio::as_tuple(asio::use_awaitable));
        if (error) {
            if (is_transient(error)) {
                log::debug("receive: {}", error.message());
                continue;
            }
            throw std::system_error(error, "udp receive"); // closed, or the socket is broken: the caller's loop ends
        }
        if (auto env = raft::decode_envelope(std::span{buffer_}.first(n))) {
            co_return std::pair{std::move(*env), sender};
        }
        log::debug("dropped a malformed datagram of {} bytes from {}", n, to_string(sender));
    }
}

void udp_transport::close() {
    std::error_code error;
    if (socket_.close(error)) {
        log::debug("close: {}", error.message()); // harmless: the socket is unusable either way
    }
}

} // namespace hammurabi::net
