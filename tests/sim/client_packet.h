#ifndef HAMMURABI_SIM_CLIENT_PACKET_H
#define HAMMURABI_SIM_CLIENT_PACKET_H

#include <hammurabi/kv/format.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/raft/types.h>

#include <compare> // IWYU pragma: keep (the defaulted operator<=> returns std::strong_ordering)
#include <cstdint>
#include <format>
#include <variant>

namespace hammurabi::sim {

// An address in the client network, which nodes, clients and the admin share.
struct endpoint {
    enum class kind : std::uint8_t { node, client, admin };
    kind role = kind::node;
    std::uint32_t id = 0;

    static constexpr endpoint node(raft::node_id number) { return {.role = kind::node, .id = number}; }
    static constexpr endpoint client(std::uint32_t number) { return {.role = kind::client, .id = number}; }
    static constexpr endpoint admin() { return {.role = kind::admin, .id = 1}; } // there is only one

    // Memberwise in declaration order: role first, then id. network needs operator< (routable).
    auto operator<=>(const endpoint&) const = default;
};

// A request from a client or the admin to a node, or a response back. The body is typed, not encoded: the client
// format has its own tests ([protocol]).
struct client_packet {
    endpoint from;
    endpoint to;
    // Which operation of the client this belongs to; the cluster echoes it in the response. Simulation only: over
    // TCP (phase 7) one connection carries one request, so the connection itself tells.
    std::uint64_t op_number = 0;
    std::variant<kv::request, kv::admin_request, kv::response> body{};
};

} // namespace hammurabi::sim

// "n1", "c2", "a1": also the client address of a node in the simulation.
template<>
struct std::formatter<hammurabi::sim::endpoint> {
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }
    auto format(const hammurabi::sim::endpoint& e, std::format_context& ctx) const {
        using kind = hammurabi::sim::endpoint::kind;
        const char prefix = e.role == kind::node ? 'n' : e.role == kind::client ? 'c' : 'a';
        return std::format_to(ctx.out(), "{}{}", prefix, e.id);
    }
};

// "c1→n2 #3 Request{…}"
template<>
struct std::formatter<hammurabi::sim::client_packet> {
    constexpr auto parse(std::format_parse_context& ctx) { return ctx.begin(); }
    auto format(const hammurabi::sim::client_packet& p, std::format_context& ctx) const {
        auto out = std::format_to(ctx.out(), "{}→{} #{} ", p.from, p.to, p.op_number);
        return std::visit([&out](const auto& body) { return std::format_to(out, "{}", body); }, p.body);
    }
};

#endif // HAMMURABI_SIM_CLIENT_PACKET_H
