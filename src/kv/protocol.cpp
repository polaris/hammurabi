#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/kv/state_machine.h>
#include <hammurabi/wire/codec.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi::kv {

namespace {

enum class request_kind : std::uint8_t { key_value = 1, admin = 2 };
enum class admin_type : std::uint8_t { add_member = 1, remove_member = 2, get_members = 3 };
enum class response_type : std::uint8_t { result = 1, not_leader = 2, rejection = 3, registered = 4, members = 5 };

// The smallest encoded member: u32 id, the u32 lengths of two empty addresses, u8 voter.
constexpr std::size_t min_encoded_member_size = 4 + 4 + 4 + 1;

void write(wire::writer& w, const request& req) {
    w.u8(std::to_underlying(request_kind::key_value));
    w.u64(req.client_id);
    w.u64(req.sequence);
    write(w, req.op);
}

void write(wire::writer& w, const add_member& req) {
    w.u8(std::to_underlying(admin_type::add_member));
    w.u32(req.id);
    w.string(req.raft_address);
    w.string(req.client_address);
}

void write(wire::writer& w, const remove_member& req) {
    w.u8(std::to_underlying(admin_type::remove_member));
    w.u32(req.id);
}

void write(wire::writer& w, const get_members& /*req*/) {
    w.u8(std::to_underlying(admin_type::get_members)); // no fields: the type byte says it all
}

void write(wire::writer& w, const admin_request& req) {
    w.u8(std::to_underlying(request_kind::admin));
    std::visit([&w](const auto& r) { write(w, r); }, req);
}

void write(wire::writer& w, const result& r) {
    w.u8(std::to_underlying(response_type::result));
    write_result(w, r);
}

void write(wire::writer& w, const registered& r) {
    w.u8(std::to_underlying(response_type::registered));
    w.u64(r.client_id);
}

void write(wire::writer& w, const not_leader& r) {
    w.u8(std::to_underlying(response_type::not_leader));
    w.optional_string(r.leader_address);
}

void write(wire::writer& w, const rejection& r) {
    w.u8(std::to_underlying(response_type::rejection));
    w.u8(std::to_underlying(r));
}

void write(wire::writer& w, const members& r) {
    w.u8(std::to_underlying(response_type::members));
    w.u32(static_cast<std::uint32_t>(r.list.size()));
    for (const auto& m : r.list) {
        w.u32(m.id);
        w.string(m.raft_address);
        w.string(m.client_address);
        w.boolean(m.voter);
    }
    w.boolean(r.change_pending);
}

request read_key_value(wire::reader& r) {
    // Separate statements: the members must be read in this order.
    const auto client_id = r.u64();
    const auto sequence = r.u64();
    auto op = read_operation(r);
    return request{.client_id = client_id, .sequence = sequence, .op = std::move(op)};
}

admin_request read_admin(wire::reader& r) {
    switch (static_cast<admin_type>(r.u8())) {
        case admin_type::add_member:
            // A braced initializer evaluates its elements in order, so the fields are read in the order written.
            return add_member{.id = r.u32(), .raft_address = r.string(), .client_address = r.string()};
        case admin_type::remove_member:
            return remove_member{.id = r.u32()};
        case admin_type::get_members:
            return get_members{};
    }
    r.fail(wire::decode_error::invalid_value);
    return get_members{}; // never used: finish() reports the error
}

rejection read_rejection(wire::reader& r) {
    const auto rej = static_cast<rejection>(r.u8());
    switch (rej) {
        case rejection::malformed:
        case rejection::session_expired:
        case rejection::too_large:
        case rejection::change_in_progress:
        case rejection::invalid_change:
            return rej;
    }
    r.fail(wire::decode_error::invalid_value);
    return rejection::too_large; // never used: finish() reports the error
}

members read_members(wire::reader& r) {
    members result;
    const std::uint32_t count = r.u32();
    // The count comes from outside. Check it against the bytes we actually have before reserving memory for it.
    if (count > r.remaining() / min_encoded_member_size) {
        r.fail(wire::decode_error::truncated);
        return result;
    }
    result.list.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        result.list.push_back(
            member{.id = r.u32(), .raft_address = r.string(), .client_address = r.string(), .voter = r.boolean()});
    }
    result.change_pending = r.boolean();
    return result;
}

std::unexpected<wire::decode_error> reject(wire::reader& r, wire::decode_error error) {
    r.fail(error);
    return std::unexpected(r.finish().error());
}

} // namespace

std::vector<std::byte> encode(const client_request& req) {
    wire::writer w;
    w.u8(client_wire_version);
    std::visit([&w](const auto& r) { write(w, r); }, req);
    return std::move(w).take();
}

std::vector<std::byte> encode(const response& resp) {
    wire::writer w;
    w.u8(client_wire_version);
    std::visit([&w](const auto& r) { write(w, r); }, resp);
    return std::move(w).take();
}

std::expected<client_request, wire::decode_error> decode_request(std::span<const std::byte> bytes) {
    wire::reader r{bytes};
    const auto version = r.u8();
    if (version != client_wire_version) {
        return reject(r, wire::decode_error::invalid_value);
    }
    const auto kind = static_cast<request_kind>(r.u8());
    client_request req{};
    switch (kind) {
        case request_kind::key_value:
            req = read_key_value(r);
            break;
        case request_kind::admin:
            req = read_admin(r);
            break;
        default:
            return reject(r, wire::decode_error::invalid_value);
    }
    const auto done = r.finish();
    if (!done) {
        return std::unexpected(done.error());
    }
    return req;
}

std::expected<response, wire::decode_error> decode_response(std::span<const std::byte> bytes) {
    wire::reader r{bytes};
    const auto version = r.u8();
    if (version != client_wire_version) {
        return reject(r, wire::decode_error::invalid_value);
    }
    const auto type = static_cast<response_type>(r.u8());
    response resp{};
    switch (type) {
        case response_type::result:
            resp = read_result(r);
            break;
        case response_type::not_leader:
            resp = not_leader{.leader_address = r.optional_string()};
            break;
        case response_type::rejection:
            resp = read_rejection(r);
            break;
        case response_type::registered:
            resp = registered{.client_id = r.u64()};
            break;
        case response_type::members:
            resp = read_members(r);
            break;
        default:
            return reject(r, wire::decode_error::invalid_value);
    }
    const auto done = r.finish();
    if (!done) {
        return std::unexpected(done.error());
    }
    return resp;
}

} // namespace hammurabi::kv
