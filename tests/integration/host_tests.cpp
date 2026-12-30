#include "test_cluster.h"

#include <catch2/catch_test_macros.hpp>
#include <hammurabi/net/address.h>
#include <hammurabi/net/log.h>
#include <hammurabi/raft/node.h>

#include <chrono>
#include <optional>

using namespace std::chrono_literals;

TEST_CASE("address: --node and HOST:PORT parse, and errors say what is wrong", "[integration]") {
    using hammurabi::net::parse_endpoint;
    using hammurabi::net::parse_node_address;

    const auto node = parse_node_address("2=127.0.0.1:7002:8002");
    REQUIRE(node.has_value());
    CHECK(node->id == 2);
    CHECK(node->host.to_string() == "127.0.0.1");
    CHECK(node->raft_port == 7002);
    CHECK(node->client_port == 8002);
    CHECK(parse_node_address("3=::1:7003:8003").value().host.to_string() == "::1"); // ports split from the right

    CHECK_FALSE(parse_node_address("2=127.0.0.1:7002").has_value());
    CHECK_FALSE(parse_node_address("0=127.0.0.1:7002:8002").has_value());
    CHECK_FALSE(parse_node_address("x=127.0.0.1:7002:8002").has_value());
    CHECK_FALSE(parse_node_address("2=localhost:7002:8002").has_value()); // numeric addresses only
    CHECK_FALSE(parse_node_address("2=127.0.0.1:70000:8002").has_value());
    CHECK_FALSE(parse_node_address("2=127.0.0.1:7002:0").has_value());
    CHECK(parse_node_address("2=127.0.0.1:7x:8002").error().contains("not a port"));

    CHECK(parse_endpoint("127.0.0.1:8001").value().port() == 8001);
    CHECK_FALSE(parse_endpoint("127.0.0.1").has_value());
    CHECK_FALSE(parse_endpoint("127.0.0.1:").has_value());
}

TEST_CASE("host: three real hosts elect a leader over UDP", "[integration]") {
    hammurabi::net::log::set_level(hammurabi::net::log::level::warning);
    hammurabi::testing::test_cluster cluster{3};
    REQUIRE(cluster.run_until([&cluster] { return cluster.leader().has_value(); }, 2s));
}

TEST_CASE("host: when the leader stops, another node takes over", "[integration]") {
    hammurabi::net::log::set_level(hammurabi::net::log::level::warning);
    hammurabi::testing::test_cluster cluster{3};
    REQUIRE(cluster.run_until([&cluster] { return cluster.leader().has_value(); }, 2s));
    const auto old_leader = cluster.require_leader();
    const auto old_term = cluster.host(old_leader).node().current_term();

    cluster.stop(old_leader);
    REQUIRE(cluster.run_until(
        [&] {
            const auto l = cluster.leader();
            return l.has_value() && *l != old_leader;
        },
        2s));
    CHECK(cluster.host(cluster.require_leader()).node().current_term() > old_term);
}
