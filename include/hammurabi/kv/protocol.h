#ifndef HAMMURABI_KV_PROTOCOL_H
#define HAMMURABI_KV_PROTOCOL_H

#include <hammurabi/kv/command.h>
#include <hammurabi/wire/codec.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace hammurabi::kv {

// Version 2 added the admin requests (step 11.3).
inline constexpr std::uint8_t client_wire_version = 2;

// Same fields as command, but the client format: it evolves independently of the log format.
// The rules for client_id and sequence are checked by the replica, not by the decoder (shape, not policy).
struct request {
    std::uint64_t client_id = 0;
    std::uint64_t sequence = 0;
    operation op;
    bool operator==(const request&) const = default;
};

// Admin requests change or list the members (section 5.14). They need no session: a retry is harmless, because adding
// a member that is there already, or removing one that is gone, changes nothing. Node ids are plain integers here, as
// in raft::node_id: hammurabi_kv does not depend on hammurabi_raft.

// Adds a learner; the leader makes it a voter once it has caught up. The addresses are HOST:PORT, as the host
// writes them.
struct add_member {
    std::uint32_t id = 0;
    std::string raft_address;
    std::string client_address;
    bool operator==(const add_member&) const = default;
};

struct remove_member {
    std::uint32_t id = 0;
    bool operator==(const remove_member&) const = default;
};

struct get_members {
    bool operator==(const get_members&) const = default;
};

using admin_request = std::variant<add_member, remove_member, get_members>;

// What a client sends.
using client_request = std::variant<request, admin_request>;

struct not_leader {
    std::optional<std::string> leader_address{};
    bool operator==(const not_leader&) const = default;
}; // client address of the leader, if known

struct member {
    std::uint32_t id = 0;
    std::string raft_address;
    std::string client_address;
    bool voter = false;
    bool operator==(const member&) const = default;
};

// The answer to get_members: the leader's configuration, in ascending ids.
struct members {
    std::vector<member> list;
    bool change_pending = false; // the configuration's entry is not committed yet
    bool operator==(const members&) const = default;
};

using response = std::variant<result, registered, not_leader, rejection, members>;

[[nodiscard]] std::vector<std::byte> encode(const client_request& req);
[[nodiscard]] std::vector<std::byte> encode(const response& resp);
[[nodiscard]] std::expected<client_request, wire::decode_error> decode_request(std::span<const std::byte> bytes);
[[nodiscard]] std::expected<response, wire::decode_error> decode_response(std::span<const std::byte> bytes);

} // namespace hammurabi::kv

#endif // HAMMURABI_KV_PROTOCOL_H
