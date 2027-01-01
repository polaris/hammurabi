#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/raft/types.h>
#include <sim/admin.h>
#include <sim/client_packet.h>
#include <sim/types.h>

#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

// The admin alone, driven by hand-made packets: no cluster, no network.

namespace {

using namespace hammurabi;
using namespace hammurabi::sim;

constexpr admin_config quick{.retry_after = 10, .no_leader_backoff = 3, .pause = 5};

const kv::admin_request add_4 = kv::add_member{.id = 4, .raft_address = "n4", .client_address = "n4"};
const kv::admin_request remove_1 = kv::remove_member{.id = 1};

admin make_admin() {
    admin a{quick};
    a.learn("n1", 1);
    a.learn("n2", 2);
    a.learn("n3", 3);
    return a;
}

// The one packet the admin sent since the last call.
client_packet sent(admin& a) {
    auto out = a.take_output();
    REQUIRE(out.size() == 1);
    return out.front();
}

kv::admin_request request_in(const client_packet& packet) {
    return std::get<kv::admin_request>(packet.body);
}

// What the addressed node would send back.
client_packet answer(const client_packet& request, kv::response response) {
    return {.from = request.to, .to = request.from, .op_number = request.op_number, .body = std::move(response)};
}

} // namespace

TEST_CASE("admin: sends one request at a time, the next once a leader answers ok", "[sim][membership]") {
    auto a = make_admin();
    CHECK(a.idle());
    a.enqueue(add_4);
    a.enqueue(remove_1);
    CHECK_FALSE(a.idle());

    a.tick(1);
    const auto first = sent(a);
    CHECK(first.from == endpoint::admin());
    CHECK(first.to == endpoint::node(1)); // the lowest id, as long as no leader is known
    CHECK(request_in(first) == add_4);
    a.tick(2);
    CHECK(a.take_output().empty()); // remove_1 waits its turn

    a.receive(answer(first, kv::result{}), 3);
    CHECK(a.take_done() == std::vector{add_4});
    a.tick(3);
    const auto second = sent(a);
    CHECK(second.to == first.to); // the node that answered ok is the leader
    CHECK(second.op_number != first.op_number);
    CHECK(request_in(second) == remove_1);

    a.receive(answer(second, kv::result{}), 4);
    CHECK(a.take_done() == std::vector{remove_1});
    CHECK(a.idle());
}

TEST_CASE("admin: follows a leader hint at once", "[sim][membership]") {
    auto a = make_admin();
    a.enqueue(add_4);
    a.tick(1);
    const auto first = sent(a);
    a.receive(answer(first, kv::not_leader{.leader_address = "n3"}), 2);
    const auto redirected = sent(a); // without waiting for a tick
    CHECK(redirected.to == endpoint::node(3));
    CHECK(redirected.op_number == first.op_number);
    CHECK(request_in(redirected) == add_4);
}

TEST_CASE("admin: without a hint, waits, then tries the next node", "[sim][membership]") {
    auto a = make_admin();
    a.enqueue(add_4);
    a.tick(1);
    const auto first = sent(a);
    a.receive(answer(first, kv::not_leader{}), 2); // no_leader_backoff = 3: next try at tick 5
    a.tick(4);
    CHECK(a.take_output().empty());
    a.tick(5);
    CHECK(sent(a).to == endpoint::node(2));
}

TEST_CASE("admin: without an answer, goes round the nodes and never gives up", "[sim][membership]") {
    auto a = make_admin();
    a.enqueue(add_4);
    a.tick(1);
    CHECK(sent(a).to == endpoint::node(1));
    // retry_after = 10: a retry every 10 ticks, to the next node in id order, around and around.
    for (const auto& [tick, node] : std::vector<std::pair<tick_t, raft::node_id>>{{11, 2}, {21, 3}, {31, 1}, {41, 2}}) {
        a.tick(tick - 1);
        CHECK(a.take_output().empty());
        a.tick(tick);
        const auto retry = sent(a);
        CHECK(retry.to == endpoint::node(node));
        CHECK(request_in(retry) == add_4);
    }
    a.tick(10'000);
    CHECK_FALSE(a.idle());
}

TEST_CASE("admin: change_in_progress: asks the same node again after a pause", "[sim][membership]") {
    auto a = make_admin();
    a.enqueue(add_4);
    a.tick(1);
    const auto first = sent(a);
    a.receive(answer(first, kv::not_leader{.leader_address = "n2"}), 2);
    const auto at_leader = sent(a);
    a.receive(answer(at_leader, kv::rejection::change_in_progress), 3); // pause = 5: again at tick 8
    a.tick(7);
    CHECK(a.take_output().empty());
    a.tick(8);
    const auto again = sent(a);
    CHECK(again.to == endpoint::node(2)); // not the next node: the leader is busy, not gone
    CHECK(request_in(again) == add_4);
}

TEST_CASE("admin: learns a node started later and follows a hint to it", "[sim][membership]") {
    auto a = make_admin();
    a.learn("n4", 4);
    a.enqueue(remove_1);
    a.tick(1);
    const auto first = sent(a);
    a.receive(answer(first, kv::not_leader{.leader_address = "n4"}), 2);
    CHECK(sent(a).to == endpoint::node(4));
}

TEST_CASE("admin: ignores answers to an older request", "[sim][membership]") {
    auto a = make_admin();
    a.enqueue(add_4);
    a.enqueue(remove_1);
    a.tick(1);
    const auto first = sent(a);
    a.receive(answer(first, kv::result{}), 2);
    a.tick(2);
    const auto second = sent(a);

    a.receive(answer(first, kv::result{}), 3); // a duplicate of the first answer
    CHECK(a.take_done() == std::vector{add_4});
    CHECK_FALSE(a.idle());
    a.receive(answer(second, kv::result{}), 4);
    CHECK(a.take_done() == std::vector{remove_1});
}

TEST_CASE("admin: any other rejection, or an answer it never asked for, means a broken test: it throws",
          "[sim][membership]") {
    const auto response = GENERATE(kv::response{kv::rejection::invalid_change}, kv::response{kv::rejection::malformed},
                                   kv::response{kv::registered{.client_id = 7}}, kv::response{kv::members{}});
    auto a = make_admin();
    a.enqueue(add_4);
    a.tick(1);
    CHECK_THROWS_AS(a.receive(answer(sent(a), response), 2), std::logic_error);
}
