#include "hammurabi/net/address.h"

#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>

#include <format>
#include <string>

namespace hammurabi::net {

std::string to_string(const asio::ip::udp::endpoint& endpoint) {
    return std::format("{}:{}", endpoint.address().to_string(), endpoint.port());
}

std::string to_string(const asio::ip::tcp::endpoint& endpoint) {
    return std::format("{}:{}", endpoint.address().to_string(), endpoint.port());
}

} // namespace hammurabi::net
