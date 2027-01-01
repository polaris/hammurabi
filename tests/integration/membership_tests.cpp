// Membership changes with real hosts, sockets and files (step 11.3): a new host joins through the admin requests,
// catches up, becomes a voter and counts; a removed host is left behind.
#include "run.h"
#include "test_cluster.h"

#include <asio/ip/tcp.hpp>
#include <catch2/catch_test_macros.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/net/address.h>
#include <hammurabi/net/client.h>
#include <hammurabi/net/log.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <unit/kv_string_makers.h> // IWYU pragma: keep

#include <algorithm>
#include <chrono>
#include <ranges>
#include <vector>

using namespace std::chrono_literals;
namespace kv = hammurabi::kv;
namespace net = hammurabi::net;
namespace raft = hammurabi::raft;
using hammurabi::testing::run;
using hammurabi::testing::test_cluster;

namespace {

std::vector<asio::ip::tcp::endpoint> client_endpoints(const test_cluster& cluster) {
    return cluster.nodes() | std::views::transform(&net::node_address::client_endpoint) |
           std::ranges::to<std::vector>();
}

kv::add_member add(const net::node_address& node) {
    return kv::add_member{.id = node.id,
                          .raft_address = net::to_string(node.raft_endpoint()),
                          .client_address = net::to_string(node.client_endpoint())};
}

} // namespace

TEST_CASE("a new host joins, catches up and votes, and a removed host is left behind", "[integration][membership]") {
    net::log::set_level(net::log::level::warning);
    test_cluster cluster{3};
    REQUIRE(cluster.run_until([&cluster] { return cluster.leader().has_value(); }, 2s));
    net::client first{cluster.io().get_executor(), client_endpoints(cluster)};
    REQUIRE(run(cluster.io(), first.execute(kv::put{.key = "law", .value = "196"}), 5s).has_value());

    // Node 4 starts without bootstrap and waits. Its first messages come from a leader it does not know as a member:
    // its host accepts them, and answers at the address they came from.
    const auto joining = cluster.add_host();
    CHECK(cluster.host(joining.id).node().current_configuration().members.empty());
    REQUIRE(run(cluster.io(), first.add_member(add(joining)), 5s).has_value());

    // The leader makes it a voter once it has caught up, and it learns the members from the log.
    REQUIRE(cluster.run_until(
        [&] {
            const auto leader = cluster.leader();
            return leader && cluster.host(*leader).node().current_configuration().is_voter(joining.id) &&
                   cluster.host(joining.id).node().current_configuration().is_voter(joining.id);
        },
        5s));

    net::client client{cluster.io().get_executor(), client_endpoints(cluster)}; // all four
    const auto listed = run(cluster.io(), client.members(), 5s);
    REQUIRE(listed.has_value());
    CHECK(listed->list.size() == 4);
    CHECK(std::ranges::all_of(listed->list, &kv::member::voter));
    CHECK(listed->list.back() == kv::member{.id = joining.id,
                                            .raft_address = net::to_string(joining.raft_endpoint()),
                                            .client_address = net::to_string(joining.client_endpoint()),
                                            .voter = true});

    // Remove node 1, whatever its role, and stop it. Adding node 4 again, or removing node 1 again, changes nothing.
    REQUIRE(run(cluster.io(), client.remove_member(kv::remove_member{.id = 1}), 5s).has_value());
    cluster.stop(1);
    CHECK(run(cluster.io(), client.remove_member(kv::remove_member{.id = 1}), 5s).has_value());
    CHECK(run(cluster.io(), client.add_member(add(joining)), 5s).has_value());

    // Now stop one more: of the voters 2, 3 and 4 only two are left, so every commit needs node 4.
    cluster.stop(2);
    REQUIRE(run(cluster.io(), client.execute(kv::put{.key = "law", .value = "282"}), 10s).has_value());
    CHECK(run(cluster.io(), client.execute(kv::get{.key = "law"}), 5s) == kv::result{.value = "282"});
    const auto leader = cluster.require_leader();
    CHECK((leader == 3 || leader == joining.id));
    CHECK(cluster.host(leader).node().current_configuration().find(1) == nullptr);
}

TEST_CASE("an admin request with an address the host cannot parse is an invalid change", "[integration][membership]") {
    net::log::set_level(net::log::level::warning);
    test_cluster cluster{1};
    REQUIRE(cluster.run_until([&cluster] { return cluster.leader().has_value(); }, 2s));
    net::client client{cluster.io().get_executor(), client_endpoints(cluster)};

    for (const auto& bad : {"localhost:7004", "127.0.0.1", "127.0.0.1:07004", ""}) {
        CAPTURE(bad);
        const auto added = run(
            cluster.io(),
            client.add_member(kv::add_member{.id = 4, .raft_address = bad, .client_address = "127.0.0.1:8004"}), 5s);
        REQUIRE_FALSE(added.has_value());
        CHECK(added.error() == net::client_error::invalid_change);
    }
    CHECK(cluster.host(1).node().current_configuration().members.size() == 1);
}
