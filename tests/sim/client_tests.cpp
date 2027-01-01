#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/raft/types.h>
#include <sim/client.h>
#include <sim/client_packet.h>
#include <sim/history.h>
#include <sim/sim_string_makers.h> // IWYU pragma: keep
#include <sim/types.h>

#include <cstddef>
#include <cstdint>
#include <format>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <variant>

// The client alone, driven by hand-made packets: no cluster, no network.

namespace {

using namespace hammurabi;
using namespace hammurabi::sim;

// Short timeouts and no think time keep the tick arithmetic small.
constexpr client_config quick{
    .retry_after = 10,
    .give_up_after = 50,
    .no_leader_backoff = 3,
    .max_think = 0,
    .operations = 20,
    .keys = 1,
};

client make_client() {
    return client{1, std::map<std::string, raft::node_id>{{"n1", 1}, {"n2", 2}, {"n3", 3}}, 42, quick};
}

// The one packet the client sent since the last call.
client_packet sent(client& c) {
    auto out = c.take_output();
    REQUIRE(out.size() == 1);
    return out.front();
}

kv::request request_in(const client_packet& packet) {
    return std::get<kv::request>(packet.body);
}

bool is_get(const client_packet& packet) {
    return std::holds_alternative<kv::get>(request_in(packet).op);
}

// What the addressed node would send back.
client_packet answer(const client_packet& request, kv::response response) {
    return {.from = request.to, .to = request.from, .op_number = request.op_number, .body = std::move(response)};
}

// The node after the one this packet went to, in id order: where a retry goes.
endpoint next_after(const client_packet& packet) {
    return endpoint::node(packet.to.id % 3 + 1);
}

// Registers at tick 1 (answered as client 7 at tick 2) and returns the first data request, sent at tick 2.
client_packet register_as_7(client& c) {
    c.tick(1);
    const auto registration = sent(c);
    c.receive(answer(registration, kv::registered{.client_id = 7}), 2);
    c.tick(2);
    return sent(c);
}

// Which operation comes next is random. This answers requests one tick apart until the client sends a get
// (want_get) or a write, and returns that request. now is the tick of the request passed in, and ends as the tick
// of the request returned.
client_packet next_of_kind(client& c, client_packet packet, tick_t& now, bool want_get) {
    while (is_get(packet) != want_get) {
        c.receive(answer(packet, kv::result{.code = kv::status::not_found, .value = std::nullopt}), ++now);
        c.tick(now);
        packet = sent(c);
    }
    return packet;
}

} // namespace

TEST_CASE("client: registers first, then numbers its writes from 1 and sends gets without a session", "[sim]") {
    auto c = make_client();
    c.tick(1);
    const auto registration = sent(c);
    CHECK(registration.from == endpoint::client(1));
    CHECK(request_in(registration) == kv::request{.client_id = 0, .sequence = 0, .op = kv::register_client{}});
    c.receive(answer(registration, kv::registered{.client_id = 7}), 2);

    std::uint64_t next_sequence = 1;
    std::size_t gets = 0;
    for (tick_t t = 2; !c.done(); ++t) {
        c.tick(t);
        const auto packet = sent(c);
        CHECK(packet.op_number != registration.op_number);
        const auto req = request_in(packet);
        CAPTURE(req);
        if (std::holds_alternative<kv::get>(req.op)) {
            CHECK(req.client_id == 0); // changes nothing, so it needs no session
            CHECK(req.sequence == 0);
            ++gets;
        } else {
            CHECK(req.client_id == 7);
            CHECK(req.sequence == next_sequence++); // gap-free, gets in between take no number
        }
        c.receive(answer(packet, kv::result{}), t + 1);
    }
    CHECK(gets > 0);
    CHECK(next_sequence > 1);
}

TEST_CASE("client: records call and return tick, and is done after its operations", "[sim]") {
    auto c = make_client();
    const auto first = register_as_7(c);
    c.receive(answer(first, kv::result{.code = kv::status::not_found, .value = std::nullopt}), 5);
    REQUIRE(c.history().size() == 1);
    CHECK(c.history()[0] == recorded_op{
                                .client = 1,
                                .op = request_in(first).op,
                                .result = kv::result{.code = kv::status::not_found, .value = std::nullopt},
                                .call = 2,
                                .ret = 5,
                            });
    CHECK_FALSE(c.done());

    for (tick_t t = 5; !c.done(); t += 2) {
        c.tick(t);
        c.receive(answer(sent(c), kv::result{}), t + 1);
    }
    CHECK(c.history().size() == quick.operations);
    c.tick(1000);
    CHECK(c.take_output().empty());
}

TEST_CASE("client: without an answer, sends the same request to the next node", "[sim]") {
    auto c = make_client();
    const auto first = register_as_7(c); // retry_after = 10: the retry goes out at tick 12
    for (tick_t t = 3; t < 12; ++t) {
        c.tick(t);
    }
    CHECK(c.take_output().empty());

    c.tick(12);
    const auto retry = sent(c);
    CHECK(retry.to == next_after(first));
    CHECK(retry.op_number == first.op_number);
    CHECK(request_in(retry) == request_in(first)); // the same sequence number: safe to execute twice
}

TEST_CASE("client: follows a leader hint at once", "[sim]") {
    auto c = make_client();
    const auto first = register_as_7(c);
    const auto leader = next_after(first);
    c.receive(answer(first, kv::not_leader{.leader_address = std::format("{}", leader)}), 3);
    const auto redirected = sent(c); // without waiting for a tick
    CHECK(redirected.to == leader);
    CHECK(request_in(redirected) == request_in(first));
}

TEST_CASE("client: learns a node started later, follows a hint to it and tries it in turn", "[sim][membership]") {
    auto c = make_client();
    c.learn("n4", 4);
    const auto first = register_as_7(c);
    c.receive(answer(first, kv::not_leader{.leader_address = "n4"}), 3);
    const auto redirected = sent(c);
    CHECK(redirected.to == endpoint::node(4));
    c.receive(answer(redirected, kv::not_leader{}), 4); // no_leader_backoff = 3
    c.tick(7);
    CHECK(sent(c).to == endpoint::node(1)); // after 4 comes 1 again
}

TEST_CASE("client: without a hint, waits, then tries the next node", "[sim]") {
    auto c = make_client();
    const auto first = register_as_7(c);
    c.receive(answer(first, kv::not_leader{}), 3); // no_leader_backoff = 3: next try at tick 6
    for (tick_t t = 3; t < 6; ++t) {
        c.tick(t);
    }
    CHECK(c.take_output().empty());

    c.tick(6);
    const auto retry = sent(c);
    CHECK(retry.to == next_after(first));
    CHECK(request_in(retry) == request_in(first));
}

TEST_CASE("client: ignores answers to an older operation", "[sim]") {
    auto c = make_client();
    c.tick(1);
    const auto registration = sent(c);
    c.receive(answer(registration, kv::registered{.client_id = 7}), 2);
    c.tick(2);
    const auto first = sent(c);

    // A duplicate of the registration's answer, and a result carrying the registration's number.
    c.receive(answer(registration, kv::registered{.client_id = 8}), 3);
    c.receive(answer(registration, kv::result{}), 3);
    CHECK(c.history().empty());
    CHECK(c.take_output().empty());

    c.receive(answer(first, kv::result{}), 4);
    CHECK(c.history().size() == 1);
    tick_t now = 4;
    c.tick(now);
    CHECK(request_in(next_of_kind(c, sent(c), now, false)).client_id == 7); // still the first session
}

TEST_CASE("client: gives up on a write after give_up_after, records unknown and registers again", "[sim]") {
    auto c = make_client();
    tick_t call = 2;
    const auto write = next_of_kind(c, register_as_7(c), call, false); // gives up at call + 50
    const auto before = c.history().size();
    for (tick_t t = call + 1; t < call + 50; ++t) {
        c.tick(t);
        [[maybe_unused]] const auto retries = c.take_output();
    }
    CHECK(c.history().size() == before);

    c.tick(call + 50);
    REQUIRE(c.history().size() == before + 1);
    CHECK(c.history().back() == recorded_op{
                                    .client = 1,
                                    .op = request_in(write).op,
                                    .result = std::nullopt,
                                    .call = call,
                                    .ret = never,
                                });

    c.tick(call + 51); // if the write never ran, its successor would leave a gap: a new session instead
    CHECK(std::holds_alternative<kv::register_client>(request_in(sent(c)).op));

    c.receive(answer(write, kv::result{}), call + 52); // too late: the operation stays unknown
    CHECK(c.history().size() == before + 1);
}

TEST_CASE("client: gives up on a get, records unknown and keeps its session", "[sim]") {
    auto c = make_client();
    tick_t call = 2;
    const auto read = next_of_kind(c, register_as_7(c), call, true);
    for (tick_t t = call + 1; t < call + 50; ++t) {
        c.tick(t);
        [[maybe_unused]] const auto retries = c.take_output();
    }
    c.tick(call + 50);
    REQUIRE_FALSE(c.history().empty());
    CHECK(c.history().back() == recorded_op{
                                    .client = 1,
                                    .op = request_in(read).op,
                                    .result = std::nullopt,
                                    .call = call,
                                    .ret = never,
                                });

    tick_t now = call + 51; // the get took no sequence number, so no gap: the session goes on
    c.tick(now);
    const auto next = sent(c);
    CHECK_FALSE(std::holds_alternative<kv::register_client>(request_in(next).op));
    CHECK(request_in(next_of_kind(c, next, now, false)).client_id == 7);
}

TEST_CASE("client: gives up on a registration without recording anything", "[sim]") {
    auto c = make_client();
    c.tick(1);
    const auto registration = sent(c);
    for (tick_t t = 2; t <= 51; ++t) {
        c.tick(t);
        [[maybe_unused]] const auto retries = c.take_output();
    }
    CHECK(c.history().empty());

    c.tick(52);
    const auto again = sent(c);
    CHECK(std::holds_alternative<kv::register_client>(request_in(again).op));
    CHECK(again.op_number != registration.op_number);
}

TEST_CASE("client: session_expired is recorded as unknown, then the client registers again", "[sim]") {
    auto c = make_client();
    tick_t now = 2;
    const auto write = next_of_kind(c, register_as_7(c), now, false);
    const auto before = c.history().size();
    c.receive(answer(write, kv::rejection::session_expired), now + 1);
    REQUIRE(c.history().size() == before + 1);
    CHECK_FALSE(c.history().back().result.has_value());
    CHECK(c.history().back().ret == never);

    c.tick(now + 1);
    CHECK(std::holds_alternative<kv::register_client>(request_in(sent(c)).op));
}

TEST_CASE("client: malformed and too_large mean the client is broken: it throws", "[sim]") {
    const auto rejection = GENERATE(kv::rejection::malformed, kv::rejection::too_large);
    auto c = make_client();
    const auto first = register_as_7(c);
    CHECK_THROWS_AS(c.receive(answer(first, rejection), 3), std::logic_error);
}
