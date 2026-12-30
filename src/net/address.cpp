#include "hammurabi/net/address.h"

#include <asio/ip/address.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <hammurabi/raft/types.h>

#include <charconv>
#include <cstdint>
#include <expected>
#include <format>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace hammurabi::net {

namespace {

// The whole text as a number, or nothing: from_chars stops at the first non-digit, so check that it consumed all.
template<typename T>
std::optional<T> parse_number(std::string_view text) {
    T value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) {
        return std::nullopt;
    }
    return value;
}

std::expected<std::uint16_t, std::string> parse_port(std::string_view text) {
    const auto port = parse_number<std::uint16_t>(text);
    if (!port || *port == 0) {
        return std::unexpected(std::format("'{}' is not a port (1-65535)", text));
    }
    return *port;
}

std::expected<asio::ip::address, std::string> parse_host(std::string_view text) {
    std::error_code error;
    auto address = asio::ip::make_address(std::string{text}, error);
    if (error) {
        return std::unexpected(std::format("'{}' is not an IP address", text));
    }
    return address;
}

} // namespace

std::expected<node_address, std::string> parse_node_address(std::string_view text) {
    const auto format_error = [text] {
        return std::unexpected(std::format("'{}': expected ID=HOST:RAFT_PORT:CLIENT_PORT", text));
    };
    const auto equals = text.find('=');
    const auto last_colon = text.rfind(':');
    if (equals == std::string_view::npos || last_colon == std::string_view::npos || last_colon < equals) {
        return format_error();
    }
    const auto middle_colon = text.rfind(':', last_colon - 1);
    if (middle_colon == std::string_view::npos || middle_colon <= equals) {
        return format_error();
    }

    const auto id = parse_number<raft::node_id>(text.substr(0, equals));
    if (!id || *id == 0) {
        return std::unexpected(std::format("'{}': the node id must be a positive number", text));
    }
    const auto host = parse_host(text.substr(equals + 1, middle_colon - equals - 1));
    const auto raft_port = parse_port(text.substr(middle_colon + 1, last_colon - middle_colon - 1));
    const auto client_port = parse_port(text.substr(last_colon + 1));
    if (!host || !raft_port || !client_port) {
        const auto& first_error = !host ? host.error() : !raft_port ? raft_port.error() : client_port.error();
        return std::unexpected(std::format("'{}': {}", text, first_error));
    }
    return node_address{.id = *id, .host = *host, .raft_port = *raft_port, .client_port = *client_port};
}

std::expected<asio::ip::tcp::endpoint, std::string> parse_endpoint(std::string_view text) {
    const auto colon = text.rfind(':');
    if (colon == std::string_view::npos) {
        return std::unexpected(std::format("'{}': expected HOST:PORT", text));
    }
    const auto host = parse_host(text.substr(0, colon));
    const auto port = parse_port(text.substr(colon + 1));
    if (!host || !port) {
        return std::unexpected(std::format("'{}': {}", text, !host ? host.error() : port.error()));
    }
    return asio::ip::tcp::endpoint{*host, *port};
}

std::string to_string(const asio::ip::udp::endpoint& endpoint) {
    return std::format("{}:{}", endpoint.address().to_string(), endpoint.port());
}

std::string to_string(const asio::ip::tcp::endpoint& endpoint) {
    return std::format("{}:{}", endpoint.address().to_string(), endpoint.port());
}

} // namespace hammurabi::net
