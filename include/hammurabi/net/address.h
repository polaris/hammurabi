#ifndef HAMMURABI_NET_ADDRESS_H
#define HAMMURABI_NET_ADDRESS_H

#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>

#include <string>

namespace hammurabi::net {

// "127.0.0.1:7001"
[[nodiscard]] std::string to_string(const asio::ip::udp::endpoint& endpoint);
[[nodiscard]] std::string to_string(const asio::ip::tcp::endpoint& endpoint);

} // namespace hammurabi::net

#endif // HAMMURABI_NET_ADDRESS_H
