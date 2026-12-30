#ifndef HAMMURABI_NET_ADDRESS_H
#define HAMMURABI_NET_ADDRESS_H

#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <hammurabi/raft/types.h>

#include <cstdint>
#include <expected>
#include <string>
#include <string_view>

namespace hammurabi::net {

// One member of the cluster, as the server's --node option names it: "2=127.0.0.1:7002:8002".
struct node_address {
    raft::node_id id = 0;
    asio::ip::address host;
    std::uint16_t raft_port = 0;   // UDP, between the nodes
    std::uint16_t client_port = 0; // TCP, for clients
    bool operator==(const node_address&) const = default;

    [[nodiscard]] asio::ip::udp::endpoint raft_endpoint() const { return {host, raft_port}; }
    [[nodiscard]] asio::ip::tcp::endpoint client_endpoint() const { return {host, client_port}; }
};

// "ID=HOST:RAFT_PORT:CLIENT_PORT". HOST is a numeric IP address; the ports are split off from the right, so an IPv6
// address with its colons works too. The error says what is wrong, for the command line.
[[nodiscard]] std::expected<node_address, std::string> parse_node_address(std::string_view text);

// "HOST:PORT", as in --servers and in leader hints.
[[nodiscard]] std::expected<asio::ip::tcp::endpoint, std::string> parse_endpoint(std::string_view text);

// "127.0.0.1:7001"
[[nodiscard]] std::string to_string(const asio::ip::udp::endpoint& endpoint);
[[nodiscard]] std::string to_string(const asio::ip::tcp::endpoint& endpoint);

} // namespace hammurabi::net

#endif // HAMMURABI_NET_ADDRESS_H
