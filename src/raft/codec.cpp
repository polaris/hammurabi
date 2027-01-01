#include <hammurabi/raft/codec.h>

#include <utility>
#include <variant>

namespace hammurabi::raft {

namespace {

void write(wire::writer& w, const request_vote& m) {
    w.u64(m.term);
    w.u64(m.last_log_index);
    w.u64(m.last_log_term);
}

void write(wire::writer& w, const request_vote_reply& m) {
    w.u64(m.term);
    w.boolean(m.granted);
}

void write(wire::writer& w, const log_entry& e) {
    w.u64(e.term);
    w.u8(std::to_underlying(e.kind));
    w.bytes(e.data);
}

void write(wire::writer& w, const configuration& config) {
    w.u32(static_cast<std::uint32_t>(config.members.size()));
    for (const auto& m : config.members) {
        w.u32(m.id);
        w.string(m.raft_address);
        w.string(m.client_address);
        w.boolean(m.voter);
    }
}

void write(wire::writer& w, const append_entries& m) {
    w.u64(m.term);
    w.u64(m.prev_log_index);
    w.u64(m.prev_log_term);
    w.u32(static_cast<std::uint32_t>(m.entries.size()));
    for (const auto& entry : m.entries) {
        write(w, entry);
    }
    w.u64(m.leader_commit);
    w.u64(m.round);
}

void write(wire::writer& w, const append_entries_reply& m) {
    w.u64(m.term);
    w.boolean(m.success);
    w.u64(m.match_index);
    w.u64(m.last_log_index);
    w.u64(m.round);
}

void write(wire::writer& w, const install_snapshot& m) {
    w.u64(m.term);
    w.u64(m.last_index);
    w.u64(m.last_term);
    w.u64(m.offset);
    w.bytes(m.data);
    w.boolean(m.done);
    w.u32(m.crc);
    w.u64(m.round);
}

void write(wire::writer& w, const install_snapshot_reply& m) {
    w.u64(m.term);
    w.u64(m.last_index);
    w.u64(m.offset);
    w.boolean(m.done);
    w.u64(m.round);
}

request_vote read_request_vote(wire::reader& r) {
    return request_vote{.term = r.u64(), .last_log_index = r.u64(), .last_log_term = r.u64()};
}

request_vote_reply read_request_vote_reply(wire::reader& r) {
    return request_vote_reply{.term = r.u64(), .granted = r.boolean()};
}

entry_kind read_entry_kind(wire::reader& r) {
    const auto kind = static_cast<entry_kind>(r.u8());
    if (kind != entry_kind::noop && kind != entry_kind::command && kind != entry_kind::configuration) {
        r.fail(wire::decode_error::invalid_value);
    }
    return kind;
}

// The smallest encoded member: u32 id, the u32 lengths of two empty addresses, u8 voter.
constexpr std::size_t min_encoded_member_size = 4 + 4 + 4 + 1;

configuration read_configuration(wire::reader& r) {
    configuration config;
    const std::uint32_t count = r.u32();
    // The count comes from outside. Check it against the bytes we actually have before reserving memory for it.
    if (count > r.remaining() / min_encoded_member_size) {
        r.fail(wire::decode_error::truncated);
        return config;
    }
    config.members.reserve(count);
    for (std::uint32_t i = 0; i < count; ++i) {
        auto m = member{.id = r.u32(), .raft_address = r.string(), .client_address = r.string(), .voter = r.boolean()};
        // Ascending and each once: one encoding per configuration, and find() can rely on it. 0 is no node.
        if (m.id == 0 || (!config.members.empty() && m.id <= config.members.back().id)) {
            r.fail(wire::decode_error::invalid_value);
            return config;
        }
        config.members.push_back(std::move(m));
    }
    return config;
}

// The smallest encoded entry: u64 term, u8 kind and the u32 length of empty data.
constexpr std::size_t min_encoded_entry_size = 8 + 1 + 4;

log_entry read_log_entry(wire::reader& r) {
    auto entry = log_entry{.term = r.u64(), .kind = read_entry_kind(r), .data = r.bytes()};
    // A node acts on a configuration entry as soon as it has it, so it must never hold one it cannot read.
    if (entry.kind == entry_kind::configuration && !decode_configuration(entry.data)) {
        r.fail(wire::decode_error::invalid_value);
    }
    return entry;
}

std::vector<log_entry> read_entries(wire::reader& r) {
    std::vector<log_entry> entries;
    const std::uint32_t count = r.u32();
    // The count comes from the peer. Check it against the bytes we actually have before reserving memory for it.
    if (count > r.remaining() / min_encoded_entry_size) {
        r.fail(wire::decode_error::truncated);
        return entries;
    }
    entries.reserve(count);
    for (std::uint32_t i = 0; i < count; i++) {
        entries.push_back(read_log_entry(r));
    }
    return entries;
}

append_entries read_append_entries(wire::reader& r) {
    return append_entries{.term = r.u64(),
                          .prev_log_index = r.u64(),
                          .prev_log_term = r.u64(),
                          .entries = read_entries(r),
                          .leader_commit = r.u64(),
                          .round = r.u64()};
}

append_entries_reply read_append_entries_reply(wire::reader& r) {
    return append_entries_reply{
        .term = r.u64(), .success = r.boolean(), .match_index = r.u64(), .last_log_index = r.u64(), .round = r.u64()};
}

install_snapshot read_install_snapshot(wire::reader& r) {
    return install_snapshot{.term = r.u64(),
                            .last_index = r.u64(),
                            .last_term = r.u64(),
                            .offset = r.u64(),
                            .data = r.bytes(),
                            .done = r.boolean(),
                            .crc = r.u32(),
                            .round = r.u64()};
}

install_snapshot_reply read_install_snapshot_reply(wire::reader& r) {
    return install_snapshot_reply{
        .term = r.u64(), .last_index = r.u64(), .offset = r.u64(), .done = r.boolean(), .round = r.u64()};
}

constexpr message_type type_of(const request_vote&) {
    return message_type::request_vote;
}

constexpr message_type type_of(const request_vote_reply&) {
    return message_type::request_vote_reply;
}

constexpr message_type type_of(const append_entries&) {
    return message_type::append_entries;
}

constexpr message_type type_of(const append_entries_reply&) {
    return message_type::append_entries_reply;
}

constexpr message_type type_of(const install_snapshot&) {
    return message_type::install_snapshot;
}

constexpr message_type type_of(const install_snapshot_reply&) {
    return message_type::install_snapshot_reply;
}

} // namespace

std::vector<std::byte> encode(const envelope& env) {
    wire::writer w;
    w.u8(wire_version);
    w.u8(std::to_underlying(std::visit([](const auto& m) { return type_of(m); }, env.msg)));
    w.u32(env.from);
    w.u32(env.to);
    std::visit([&w](const auto& m) { write(w, m); }, env.msg);
    return std::move(w).take();
}

std::size_t encoded_size(const log_entry& entry) {
    return min_encoded_entry_size + entry.data.size();
}

std::vector<std::byte> encode(const log_entry& entry) {
    wire::writer w;
    write(w, entry);
    return std::move(w).take();
}

std::expected<log_entry, wire::decode_error> decode_log_entry(std::span<const std::byte> bytes) {
    wire::reader r{bytes};
    auto entry = read_log_entry(r);
    if (const auto done = r.finish(); !done) {
        return std::unexpected(done.error());
    }
    return entry;
}

std::vector<std::byte> encode(const configuration& config) {
    wire::writer w;
    write(w, config);
    return std::move(w).take();
}

std::expected<configuration, wire::decode_error> decode_configuration(std::span<const std::byte> bytes) {
    wire::reader r{bytes};
    auto config = read_configuration(r);
    if (const auto done = r.finish(); !done) {
        return std::unexpected(done.error());
    }
    return config;
}

std::expected<snapshot_payload, wire::decode_error> decode_snapshot_payload(std::span<const std::byte> bytes) {
    wire::reader r{bytes};
    auto config = read_configuration(r);
    const auto state = bytes.last(r.remaining()); // everything after the configuration
    // finish() calls the state trailing bytes; any other error is about the configuration.
    if (const auto done = r.finish(); !done && done.error() != wire::decode_error::trailing_bytes) {
        return std::unexpected(done.error());
    }
    return snapshot_payload{.config = std::move(config), .state = state};
}

std::expected<envelope, wire::decode_error> decode_envelope(std::span<const std::byte> datagram) {
    wire::reader r{datagram};
    // The reader keeps its first error, so a datagram too short for its header is reported as truncated,
    // not as having an unknown version or type.
    const auto reject = [&r](wire::decode_error error) {
        r.fail(error);
        return std::unexpected(r.finish().error());
    };
    const auto version = r.u8();
    if (version != wire_version) {
        return reject(wire::decode_error::invalid_value);
    }
    const auto type = static_cast<message_type>(r.u8());
    const auto from = r.u32();
    const auto to = r.u32();
    message m{};
    switch (type) {
        case message_type::request_vote:
            m = read_request_vote(r);
            break;
        case message_type::request_vote_reply:
            m = read_request_vote_reply(r);
            break;
        case message_type::append_entries:
            m = read_append_entries(r);
            break;
        case message_type::append_entries_reply:
            m = read_append_entries_reply(r);
            break;
        case message_type::install_snapshot:
            m = read_install_snapshot(r);
            break;
        case message_type::install_snapshot_reply:
            m = read_install_snapshot_reply(r);
            break;
        default:
            return reject(wire::decode_error::invalid_value);
    }
    const auto result = r.finish();
    if (!result) {
        return std::unexpected(result.error());
    }
    return envelope{.from = from, .to = to, .msg = std::move(m)};
}

} // namespace hammurabi::raft
