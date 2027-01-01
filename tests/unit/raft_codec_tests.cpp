#include "raft_string_makers.h" // IWYU pragma: keep

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <hammurabi/raft/codec.h>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/wire/codec.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <utility>
#include <variant>
#include <vector>

namespace {

// Two voters and a learner; one of them with an IPv6 address. The core never parses the addresses.
hammurabi::raft::configuration sample_configuration() {
    using namespace hammurabi::raft;
    return configuration{
        .members = {
            member{.id = 1, .raft_address = "10.0.0.1:7001", .client_address = "10.0.0.1:8001"},
            member{.id = 2, .raft_address = "10.0.0.2:7002", .client_address = "10.0.0.2:8002"},
            member{.id = 4, .raft_address = "[::1]:7004", .client_address = "[::1]:8004", .voter = false},
        }};
}

// A configuration as the codec writes it, but with the given ids in the given order.
std::vector<std::byte> configuration_with_ids(const std::vector<std::uint32_t>& ids) {
    hammurabi::wire::writer w;
    w.u32(static_cast<std::uint32_t>(ids.size()));
    for (const auto id : ids) {
        w.u32(id);
        w.string("127.0.0.1:7000");
        w.string("127.0.0.1:8000");
        w.boolean(true);
    }
    return std::move(w).take();
}

// One envelope per message kind, with entries and data so truncation also cuts inside nested fields.
std::vector<hammurabi::raft::envelope> sample_envelopes() {
    using namespace hammurabi::raft;
    return {
        envelope{.from = 1, .to = 2, .msg = request_vote{.term = 3, .last_log_index = 4, .last_log_term = 5}},
        envelope{.from = 1, .to = 2, .msg = request_vote_reply{.term = 3, .granted = true}},
        envelope{
            .from = 1,
            .to = 2,
            .msg =
                append_entries{
                    .term = 3,
                    .prev_log_index = 4,
                    .prev_log_term = 5,
                    .entries = {{.term = 3, .kind = entry_kind::noop},
                                {.term = 3, .kind = entry_kind::command, .data = {std::byte{0xff}, std::byte{0x01}}},
                                {.term = 3, .kind = entry_kind::configuration, .data = encode(sample_configuration())}},
                    .leader_commit = 6}},
        envelope{.from = 1,
                 .to = 2,
                 .msg = append_entries_reply{.term = 3, .success = true, .match_index = 4, .last_log_index = 5}},
        envelope{.from = 1,
                 .to = 2,
                 .msg = install_snapshot{.term = 3,
                                         .last_index = 4,
                                         .last_term = 2,
                                         .offset = 1300,
                                         .data = {std::byte{0xff}, std::byte{0x01}},
                                         .done = true,
                                         .crc = 0xdeadbeef,
                                         .round = 6}},
        envelope{.from = 2,
                 .to = 1,
                 .msg = install_snapshot_reply{.term = 3, .last_index = 4, .offset = 1302, .done = true, .round = 6}},
    };
}

// Byte offsets inside an encoded append_entries, following the layout in codec.cpp.
constexpr std::size_t header_size = 1 + 1 + 4 + 4;                          // version, type, from, to
constexpr std::size_t entry_count_offset = header_size + 8 + 8 + 8;         // after term, prev_log_index, prev_log_term
constexpr std::size_t first_entry_kind_offset = entry_count_offset + 4 + 8; // after the count and the entry's term

} // namespace

TEST_CASE("round trip for append entries", "[raft][codec]") {
    using namespace hammurabi::raft;

    {
        const auto a = envelope{.from = 1, .to = 2, .msg = append_entries{.term = 3, .entries = {}}};
        CHECK(a == decode_envelope(encode(a)));
    }
    {
        const auto a = envelope{
            .from = 1, .to = 2, .msg = append_entries{.term = 3, .entries = {{.term = 3, .kind = entry_kind::noop}}}};
        CHECK(a == decode_envelope(encode(a)));
    }
    {
        const auto a = envelope{
            .from = 1,
            .to = 2,
            .msg = append_entries{.term = 3,
                                  .entries = {{.term = 3, .kind = entry_kind::noop},
                                              {.term = 3, .kind = entry_kind::command, .data = {std::byte(0xff)}}},
                                  .leader_commit = 2,
                                  .round = 9}};
        CHECK(a == decode_envelope(encode(a)));
    }
}

TEST_CASE("round trip for append entries reply", "[raft][codec]") {
    using namespace hammurabi::raft;

    const auto a = envelope{.from = 1,
                            .to = 2,
                            .msg = append_entries_reply{
                                .term = 42, .success = false, .match_index = 123, .last_log_index = 67, .round = 9}};

    CHECK(a == decode_envelope(encode(a)));
}

TEST_CASE("round trip for request vote", "[raft][codec]") {
    using namespace hammurabi::raft;

    const auto a =
        envelope{.from = 1, .to = 2, .msg = request_vote{.term = 123, .last_log_index = 67, .last_log_term = 42}};

    CHECK(a == decode_envelope(encode(a)));
}

TEST_CASE("round trip for request vote reply", "[raft][codec]") {
    using namespace hammurabi::raft;

    const auto a = envelope{.from = 1, .to = 2, .msg = request_vote_reply{.term = 123, .granted = true}};

    CHECK(a == decode_envelope(encode(a)));
}

TEST_CASE("round trip for install snapshot and its reply", "[raft][codec]") {
    using namespace hammurabi::raft;

    for (const auto& env : sample_envelopes()) {
        if (std::holds_alternative<install_snapshot>(env.msg) ||
            std::holds_alternative<install_snapshot_reply>(env.msg)) {
            CHECK(env == decode_envelope(encode(env)));
        }
    }
    const auto empty = envelope{.from = 1, .to = 2, .msg = install_snapshot{.term = 3, .last_index = 4}};
    CHECK(empty == decode_envelope(encode(empty)));
}

TEST_CASE("an install_snapshot with a full piece fits in one datagram", "[raft][codec]") {
    using namespace hammurabi::raft;

    // max_append_bytes bounds the data; the header and the other fields must fit in what is left of 1400 bytes
    // (step 4.4).
    const auto full = envelope{
        .from = 1,
        .to = 2,
        .msg = install_snapshot{.term = 3, .last_index = 4, .data = std::vector<std::byte>(config{}.max_append_bytes)}};
    CHECK(encode(full).size() <= 1400);
}

TEST_CASE("decode datagram with invalid version", "[raft][codec]") {
    using namespace hammurabi::raft;

    const auto a = envelope{.from = 1, .to = 2, .msg = request_vote_reply{.term = 123, .granted = true}};

    auto datagram = encode(a);
    datagram[0] = std::byte(67);

    const auto result = decode_envelope(datagram);
    CHECK(!result);
    CHECK(result.error() == hammurabi::wire::decode_error::invalid_value);
}

TEST_CASE("every truncation of a valid datagram is a truncated error", "[raft][codec]") {
    using hammurabi::raft::decode_envelope;
    using hammurabi::raft::encode;

    for (const auto& env : sample_envelopes()) {
        const auto datagram = encode(env);
        CAPTURE(env.msg.index());
        for (std::size_t length = 0; length < datagram.size(); ++length) {
            CAPTURE(length);
            const auto result = decode_envelope(std::span{datagram}.first(length));
            REQUIRE_FALSE(result.has_value());
            CHECK(result.error() == hammurabi::wire::decode_error::truncated);
        }
    }
}

TEST_CASE("decode datagram with unknown message type", "[raft][codec]") {
    using namespace hammurabi::raft;

    const auto type = GENERATE(as<std::uint8_t>{}, 0, 7, 255);
    CAPTURE(static_cast<int>(type));

    auto datagram = encode(envelope{.from = 1, .to = 2, .msg = request_vote{.term = 3}});
    datagram[1] = std::byte{type};

    const auto result = decode_envelope(datagram);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == hammurabi::wire::decode_error::invalid_value);
}

TEST_CASE("encoded size matches the bytes an entry adds to a datagram", "[raft][codec]") {
    using namespace hammurabi::raft;

    const auto entry = GENERATE(log_entry{.term = 3, .kind = entry_kind::noop},
                                log_entry{.term = 3, .kind = entry_kind::command, .data = {std::byte{0xff}}},
                                log_entry{.term = 3, .kind = entry_kind::command, .data = std::vector<std::byte>(100)});
    CAPTURE(entry.data.size());

    const auto without = encode(envelope{.msg = append_entries{.term = 3}});
    const auto with = encode(envelope{.msg = append_entries{.term = 3, .entries = {entry}}});

    CHECK(with.size() - without.size() == encoded_size(entry));
}

TEST_CASE("decode entry with unknown kind", "[raft][codec]") {
    using namespace hammurabi::raft;

    const auto kind = GENERATE(as<std::uint8_t>{}, 0, 4, 255);
    CAPTURE(static_cast<int>(kind));

    auto datagram =
        encode(envelope{.msg = append_entries{.term = 3, .entries = {{.term = 3, .kind = entry_kind::noop}}}});
    // If the layout changes, fail here instead of overwriting some other field.
    REQUIRE(datagram[first_entry_kind_offset] == std::byte{std::to_underlying(entry_kind::noop)});
    datagram[first_entry_kind_offset] = std::byte{kind};

    const auto result = decode_envelope(datagram);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == hammurabi::wire::decode_error::invalid_value);
}

TEST_CASE("decode entry count larger than the datagram", "[raft][codec]") {
    using namespace hammurabi::raft;

    // Without the guard in read_entries this would reserve memory for 4 billion entries.
    auto datagram = encode(envelope{.msg = append_entries{.term = 3}});
    std::ranges::fill(std::span{datagram}.subspan(entry_count_offset, 4), std::byte{0xff});

    const auto result = decode_envelope(datagram);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == hammurabi::wire::decode_error::truncated);
}

TEST_CASE("decode datagram with trailing bytes", "[raft][codec]") {
    using hammurabi::raft::decode_envelope;
    using hammurabi::raft::encode;

    for (const auto& env : sample_envelopes()) {
        CAPTURE(env.msg.index());
        auto datagram = encode(env);
        datagram.push_back(std::byte{0});

        const auto result = decode_envelope(datagram);
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error() == hammurabi::wire::decode_error::trailing_bytes);
    }
}

TEST_CASE("a single log entry round-trips, in the layout it has inside AppendEntries", "[raft][codec]") {
    using namespace hammurabi::raft;

    const log_entry entry{.term = 7, .kind = entry_kind::command, .data = {std::byte{0xff}, std::byte{0x01}}};
    const auto bytes = encode(entry);
    CHECK(bytes.size() == encoded_size(entry));
    CHECK(decode_log_entry(bytes) == entry);

    for (std::size_t n = 0; n < bytes.size(); ++n) {
        CAPTURE(n);
        CHECK(decode_log_entry(std::span{bytes}.first(n)) == std::unexpected{hammurabi::wire::decode_error::truncated});
    }
    auto longer = bytes;
    longer.push_back(std::byte{0});
    CHECK(decode_log_entry(longer) == std::unexpected{hammurabi::wire::decode_error::trailing_bytes});
}

TEST_CASE("a configuration round-trips, with learners, and empty", "[raft][codec][membership]") {
    using namespace hammurabi::raft;

    const auto config = GENERATE(sample_configuration(), configuration{});
    const auto bytes = encode(config);
    CHECK(decode_configuration(bytes) == config);

    for (std::size_t n = 0; n < bytes.size(); ++n) {
        CAPTURE(n);
        CHECK(decode_configuration(std::span{bytes}.first(n)) ==
              std::unexpected{hammurabi::wire::decode_error::truncated});
    }
    auto longer = bytes;
    longer.push_back(std::byte{0});
    CHECK(decode_configuration(longer) == std::unexpected{hammurabi::wire::decode_error::trailing_bytes});
}

TEST_CASE("a configuration lists ascending ids, each once, none of them 0", "[raft][codec][membership]") {
    using namespace hammurabi::raft;

    CHECK(decode_configuration(configuration_with_ids({1, 2, 5})).has_value());
    const auto ids = GENERATE(std::vector<std::uint32_t>{2, 1}, std::vector<std::uint32_t>{1, 3, 3},
                              std::vector<std::uint32_t>{0, 1});
    CAPTURE(ids);
    CHECK(decode_configuration(configuration_with_ids(ids)) ==
          std::unexpected{hammurabi::wire::decode_error::invalid_value});
}

TEST_CASE("decode a member count larger than the bytes", "[raft][codec][membership]") {
    using namespace hammurabi::raft;

    // Without the guard in read_configuration this would reserve memory for 4 billion members.
    auto bytes = configuration_with_ids({1});
    std::ranges::fill(std::span{bytes}.first(4), std::byte{0xff});
    CHECK(decode_configuration(bytes) == std::unexpected{hammurabi::wire::decode_error::truncated});
}

TEST_CASE("a configuration entry must hold a configuration", "[raft][codec][membership]") {
    using namespace hammurabi::raft;

    // A node uses a configuration entry as soon as it has it: the decoder keeps out what it could not read.
    const auto data = GENERATE(std::vector<std::byte>{}, configuration_with_ids({2, 1}));
    const log_entry entry{.term = 3, .kind = entry_kind::configuration, .data = data};
    CHECK(decode_log_entry(encode(entry)) == std::unexpected{hammurabi::wire::decode_error::invalid_value});
    const auto result = decode_envelope(encode(envelope{.msg = append_entries{.term = 3, .entries = {entry}}}));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == hammurabi::wire::decode_error::invalid_value);
}

TEST_CASE("a snapshot's payload is its configuration, then its state", "[raft][codec][membership]") {
    using namespace hammurabi::raft;

    const auto config = sample_configuration();
    const auto state = GENERATE(std::vector<std::byte>{}, std::vector<std::byte>{std::byte{0}, std::byte{0xff}});
    auto payload = encode(config);
    payload.insert(payload.end(), state.begin(), state.end());

    const auto decoded = decode_snapshot_payload(payload);
    REQUIRE(decoded.has_value());
    CHECK(decoded->config == config);
    CHECK(std::ranges::equal(decoded->state, state));

    // Whatever follows the configuration is state, so only a cut configuration is an error.
    const auto config_size = payload.size() - state.size();
    for (std::size_t n = 0; n < config_size; ++n) {
        CAPTURE(n);
        const auto cut = decode_snapshot_payload(std::span{payload}.first(n));
        REQUIRE_FALSE(cut.has_value());
        CHECK(cut.error() == hammurabi::wire::decode_error::truncated);
    }
    CHECK(decode_snapshot_payload(configuration_with_ids({1, 1})).error() ==
          hammurabi::wire::decode_error::invalid_value);
}
