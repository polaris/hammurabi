#include "kv_string_makers.h" // IWYU pragma: keep

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/generators/catch_generators_range.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/wire/codec.h>

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <optional>
#include <ranges>
#include <span>
#include <vector>

namespace {

std::vector<std::byte> to_bytes(std::initializer_list<std::uint8_t> values) {
    return values | std::views::transform([](std::uint8_t v) { return std::byte{v}; }) | std::ranges::to<std::vector>();
}

std::vector<hammurabi::kv::client_request> sample_requests() {
    using namespace hammurabi;
    return {
        kv::request{.client_id = 0, .sequence = 0, .op = kv::get{.key = "foo"}},
        kv::request{.client_id = 7, .sequence = 1, .op = kv::put{.key = "foo", .value = "bar"}},
        kv::request{.client_id = 7, .sequence = 2, .op = kv::remove{.key = "foo"}},
        kv::request{.client_id = 7, .sequence = 3, .op = kv::cas{.key = "foo", .expected = "bar", .desired = "baz"}},
        kv::request{
            .client_id = 7, .sequence = 4, .op = kv::cas{.key = "foo", .expected = std::nullopt, .desired = "baz"}},
        kv::request{.client_id = 0, .sequence = 0, .op = kv::register_client{}},
        // large values: every byte of both u64 fields must survive
        kv::request{.client_id = 0x0102030405060708, .sequence = 0xfffffffffffffffe, .op = kv::get{.key = ""}},
        kv::admin_request{
            kv::add_member{.id = 4, .raft_address = "127.0.0.1:7004", .client_address = "127.0.0.1:8004"}},
        kv::admin_request{kv::add_member{.id = 0x01020304, .raft_address = "", .client_address = ""}},
        kv::admin_request{kv::remove_member{.id = 1}},
        kv::admin_request{kv::get_members{}},
    };
}

std::vector<hammurabi::kv::response> sample_responses() {
    using namespace hammurabi;
    return {
        kv::result{.code = kv::status::ok, .value = "bar"},
        kv::result{.code = kv::status::ok, .value = std::nullopt},
        kv::result{.code = kv::status::not_found, .value = std::nullopt},
        kv::result{.code = kv::status::cas_failed, .value = "old"},
        kv::registered{.client_id = 42},
        kv::registered{.client_id = 0x0102030405060708},
        kv::not_leader{.leader_address = "127.0.0.1:7001"},
        kv::not_leader{.leader_address = std::nullopt},
        kv::rejection::too_large,
        kv::rejection::malformed,
        kv::rejection::session_expired,
        kv::rejection::change_in_progress,
        kv::rejection::invalid_change,
        kv::members{},
        kv::members{
            .list = {{.id = 1, .raft_address = "127.0.0.1:7001", .client_address = "127.0.0.1:8001", .voter = true},
                     {.id = 4, .raft_address = "127.0.0.1:7004", .client_address = "127.0.0.1:8004"}},
            .change_pending = true},
    };
}

} // namespace

TEST_CASE("round trip for every request", "[kv][protocol]") {
    using namespace hammurabi;

    const auto req = GENERATE(from_range(sample_requests()));
    CAPTURE(req);

    const auto actual = kv::decode_request(kv::encode(req));
    REQUIRE(actual.has_value());
    CHECK(*actual == req);
}

TEST_CASE("round trip for every response", "[kv][protocol]") {
    using namespace hammurabi;

    const auto resp = GENERATE(from_range(sample_responses()));
    CAPTURE(resp.index());

    const auto actual = kv::decode_response(kv::encode(resp));
    REQUIRE(actual.has_value());
    CHECK(*actual == resp);
}

TEST_CASE("every truncation of an encoded request is a truncated error", "[kv][protocol]") {
    using namespace hammurabi;

    const auto req = GENERATE(from_range(sample_requests()));
    CAPTURE(req);

    const auto bytes = kv::encode(req);
    for (std::size_t length = 0; length < bytes.size(); ++length) {
        CAPTURE(length);
        const auto result = kv::decode_request(std::span{bytes}.first(length));
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error() == wire::decode_error::truncated);
    }
}

TEST_CASE("every truncation of an encoded response is a truncated error", "[kv][protocol]") {
    using namespace hammurabi;

    const auto resp = GENERATE(from_range(sample_responses()));
    CAPTURE(resp.index());

    const auto bytes = kv::encode(resp);
    for (std::size_t length = 0; length < bytes.size(); ++length) {
        CAPTURE(length);
        const auto result = kv::decode_response(std::span{bytes}.first(length));
        REQUIRE_FALSE(result.has_value());
        CHECK(result.error() == wire::decode_error::truncated);
    }
}

TEST_CASE("decoding a request or response with trailing bytes fails", "[kv][protocol]") {
    using namespace hammurabi;

    auto req = kv::encode(kv::request{.op = kv::get{.key = "foo"}});
    req.push_back(std::byte{0});
    const auto req_result = kv::decode_request(req);
    REQUIRE_FALSE(req_result.has_value());
    CHECK(req_result.error() == wire::decode_error::trailing_bytes);

    auto resp = kv::encode(kv::response{kv::rejection::too_large});
    resp.push_back(std::byte{0});
    const auto resp_result = kv::decode_response(resp);
    REQUIRE_FALSE(resp_result.has_value());
    CHECK(resp_result.error() == wire::decode_error::trailing_bytes);
}

TEST_CASE("decoding a request or response with an unknown version fails", "[kv][protocol]") {
    using namespace hammurabi;

    const auto version = GENERATE(as<std::uint8_t>{}, 0, 1, 3, 255);
    CAPTURE(static_cast<int>(version));

    auto req = kv::encode(kv::request{.op = kv::get{.key = "foo"}});
    req.front() = std::byte{version};
    const auto req_result = kv::decode_request(req);
    REQUIRE_FALSE(req_result.has_value());
    CHECK(req_result.error() == wire::decode_error::invalid_value);

    auto resp = kv::encode(kv::response{kv::rejection::too_large});
    resp.front() = std::byte{version};
    const auto resp_result = kv::decode_response(resp);
    REQUIRE_FALSE(resp_result.has_value());
    CHECK(resp_result.error() == wire::decode_error::invalid_value);
}

TEST_CASE("decoding a request with an invalid byte fails with invalid_value", "[kv][protocol]") {
    using namespace hammurabi;

    // version 2, then the bytes below
    const auto input = GENERATE(to_bytes({2, 0}),     // request kind 0
                                to_bytes({2, 3}),     // request kind 3
                                to_bytes({2, 2, 0}),  // admin request type 0
                                to_bytes({2, 2, 4})); // admin request type 4

    const auto result = kv::decode_request(input);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == wire::decode_error::invalid_value);
}

TEST_CASE("decoding a response with an invalid byte fails with invalid_value", "[kv][protocol]") {
    using namespace hammurabi;

    // version 2, then the bytes below
    const auto input = GENERATE(to_bytes({2, 0, 3}),              // response type 0
                                to_bytes({2, 6, 3}),              // response type 6
                                to_bytes({2, 1, 0, 0}),           // result with status 0
                                to_bytes({2, 1, 99, 0}),          // result with status 99
                                to_bytes({2, 1, 1, 2}),           // result with present flag 2
                                to_bytes({2, 2, 2}),              // not_leader with present flag 2
                                to_bytes({2, 3, 0}),              // rejection 0
                                to_bytes({2, 3, 99}),             // rejection 99
                                to_bytes({2, 5, 0, 0, 0, 0, 2}),  // members: none, change_pending flag 2
                                to_bytes({2, 5, 0, 0, 0, 1,       // members: one,
                                          0, 0, 0, 4,             //   id 4,
                                          0, 0, 0, 0, 0, 0, 0, 0, //   two empty addresses,
                                          2, 0}));                //   voter flag 2

    const auto result = kv::decode_response(input);
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == wire::decode_error::invalid_value);
}

TEST_CASE("a member count larger than the bytes that follow is a truncated error", "[kv][protocol]") {
    using namespace hammurabi;

    // version 2, members, 0xffffffff members: checked before anything is reserved for them
    const auto result = kv::decode_response(to_bytes({2, 5, 0xff, 0xff, 0xff, 0xff, 0}));
    REQUIRE_FALSE(result.has_value());
    CHECK(result.error() == wire::decode_error::truncated);
}

TEST_CASE("request encoding is stable", "[kv][protocol]") {
    using namespace hammurabi;

    // version, kind key-value, client 7, sequence 2, operation type put, key "k", value "v"
    CHECK(kv::encode(kv::request{.client_id = 7, .sequence = 2, .op = kv::put{.key = "k", .value = "v"}}) ==
          to_bytes({2, 1, 0, 0, 0, 0,   0, 0, 0, 7, 0,  0, 0, 0, 0, 0, 0, 2, //
                    2, 0, 0, 0, 1, 'k', 0, 0, 0, 1, 'v'}));
    // version, kind key-value, no session, operation type register_client: no fields
    CHECK(kv::encode(kv::request{.op = kv::register_client{}}) ==
          to_bytes({2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5}));
    // version, kind admin, add_member, id 4, raft address "r", client address "c"
    CHECK(kv::encode(kv::admin_request{kv::add_member{.id = 4, .raft_address = "r", .client_address = "c"}}) ==
          to_bytes({2, 2, 1, 0, 0, 0, 4, 0, 0, 0, 1, 'r', 0, 0, 0, 1, 'c'}));
    // version, kind admin, remove_member, id 1
    CHECK(kv::encode(kv::admin_request{kv::remove_member{.id = 1}}) == to_bytes({2, 2, 2, 0, 0, 0, 1}));
    // version, kind admin, get_members: no fields
    CHECK(kv::encode(kv::admin_request{kv::get_members{}}) == to_bytes({2, 2, 3}));
}

TEST_CASE("response encoding is stable", "[kv][protocol]") {
    using namespace hammurabi;

    // version, response type result, status ok, value present, value "v"
    CHECK(kv::encode(kv::response{kv::result{.code = kv::status::ok, .value = "v"}}) ==
          to_bytes({2, 1, 1, 1, 0, 0, 0, 1, 'v'}));
    // version, response type not_leader, address absent
    CHECK(kv::encode(kv::response{kv::not_leader{}}) == to_bytes({2, 2, 0}));
    // version, response type rejection, malformed
    CHECK(kv::encode(kv::response{kv::rejection::malformed}) == to_bytes({2, 3, 2}));
    // version, response type rejection, change_in_progress and invalid_change
    CHECK(kv::encode(kv::response{kv::rejection::change_in_progress}) == to_bytes({2, 3, 4}));
    CHECK(kv::encode(kv::response{kv::rejection::invalid_change}) == to_bytes({2, 3, 5}));
    // version, response type registered, client id 258
    CHECK(kv::encode(kv::response{kv::registered{.client_id = 258}}) == to_bytes({2, 4, 0, 0, 0, 0, 0, 0, 1, 2}));
    // version, response type members, one member: id 4, raft address "r", client address "c", a learner;
    // then change_pending
    CHECK(kv::encode(kv::response{
              kv::members{.list = {{.id = 4, .raft_address = "r", .client_address = "c"}}, .change_pending = true}}) ==
          to_bytes({2, 5, 0, 0, 0, 1, 0, 0, 0, 4, 0, 0, 0, 1, 'r', 0, 0, 0, 1, 'c', 0, 1}));
}
