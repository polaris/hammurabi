#include "run.h"
#include "test_cluster.h"

#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/address_v4.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/use_awaitable.hpp>
#include <catch2/catch_test_macros.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/net/client.h>
#include <hammurabi/net/frame_stream.h>
#include <hammurabi/net/log.h>
#include <unit/kv_string_makers.h> // IWYU pragma: keep

#include <chrono>
#include <expected>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace std::chrono_literals;
namespace kv = hammurabi::kv;
namespace net = hammurabi::net;
using hammurabi::testing::run;
using hammurabi::testing::test_cluster;

namespace {

using outcome = std::expected<kv::result, net::client_error>;

outcome ok(std::optional<std::string> value = std::nullopt) {
    return kv::result{.code = kv::status::ok, .value = std::move(value)};
}

std::vector<asio::ip::tcp::endpoint> client_endpoints(const test_cluster& cluster) {
    return cluster.nodes() | std::views::transform(&net::node_address::client_endpoint) |
           std::ranges::to<std::vector>();
}

// A port on which nothing listens: bound once by the OS, then released.
asio::ip::tcp::endpoint dead_endpoint(asio::io_context& io) {
    const asio::ip::tcp::acceptor acceptor{io, {asio::ip::address_v4::loopback(), 0}};
    return acceptor.local_endpoint();
}

// Answers register_client with client id 7 and swallows everything else: the answer to every write gets "lost".
asio::awaitable<void> swallow(net::frame_stream stream) {
    for (;;) {
        auto frame = co_await stream.read();
        if (!frame) {
            co_return;
        }
        const auto request = kv::decode_request(*frame);
        const auto* kv_request = request ? std::get_if<kv::request>(&*request) : nullptr;
        if (kv_request != nullptr && std::holds_alternative<kv::register_client>(kv_request->op)) {
            co_await stream.write(kv::encode(kv::response{kv::registered{.client_id = 7}}));
        }
    }
}

asio::awaitable<void> swallowing_server(asio::ip::tcp::acceptor acceptor) {
    for (;;) {
        auto socket = co_await acceptor.async_accept(asio::use_awaitable);
        asio::co_spawn(acceptor.get_executor(), swallow(net::frame_stream{std::move(socket)}), asio::detached);
    }
}

void quiet() {
    net::log::set_level(net::log::level::warning);
}

} // namespace

TEST_CASE("client: get, put, delete and cas against three real hosts", "[integration]") {
    quiet();
    test_cluster cluster{3};
    REQUIRE(cluster.run_until([&cluster] { return cluster.leader().has_value(); }, 2s));
    net::client client{cluster.io().get_executor(), client_endpoints(cluster)};
    const auto execute = [&](kv::operation op) { return run(cluster.io(), client.execute(std::move(op)), 6s); };

    CHECK(execute(kv::get{.key = "a"}) == outcome{kv::result{.code = kv::status::not_found}});
    CHECK(execute(kv::put{.key = "a", .value = "1"}) == ok());
    CHECK(execute(kv::get{.key = "a"}) == ok("1"));
    CHECK(execute(kv::cas{.key = "a", .expected = "1", .desired = "2"}) == ok());
    CHECK(execute(kv::cas{.key = "a", .expected = "1", .desired = "3"}) ==
          outcome{kv::result{.code = kv::status::cas_failed, .value = "2"}});
    CHECK(execute(kv::cas{.key = "b", .expected = std::nullopt, .desired = "new"}) == ok());
    CHECK(execute(kv::remove{.key = "a"}) == ok());
    CHECK(execute(kv::remove{.key = "a"}) == outcome{kv::result{.code = kv::status::not_found}});
    CHECK(execute(kv::get{.key = "b"}) == ok("new"));
}

TEST_CASE("client: when the leader stops, the next write goes through the new leader", "[integration]") {
    quiet();
    test_cluster cluster{3};
    REQUIRE(cluster.run_until([&cluster] { return cluster.leader().has_value(); }, 2s));
    net::client client{cluster.io().get_executor(), client_endpoints(cluster)};
    const auto execute = [&](kv::operation op) { return run(cluster.io(), client.execute(std::move(op)), 6s); };

    REQUIRE(execute(kv::put{.key = "a", .value = "1"}) == ok());
    const auto old_leader = cluster.require_leader();
    cluster.stop(old_leader); // the client still prefers it: its first attempt fails, then it searches

    CHECK(execute(kv::put{.key = "a", .value = "2"}) == ok());
    CHECK(execute(kv::get{.key = "a"}) == ok("2"));
    CHECK(cluster.require_leader() != old_leader);
}

TEST_CASE("client: without a reachable server, it gives up with unavailable", "[integration]") {
    quiet();
    asio::io_context io;
    net::client client{io.get_executor(),
                       {dead_endpoint(io), dead_endpoint(io)},
                       net::client_options{.timeout = 300ms, .attempt_timeout = 100ms, .retry_pause = 20ms}};
    CHECK(run(io, client.execute(kv::put{.key = "a", .value = "1"})) ==
          outcome{std::unexpected(net::client_error::unavailable)});
    CHECK(run(io, client.execute(kv::get{.key = "a"})) == outcome{std::unexpected(net::client_error::unavailable)});
}

TEST_CASE("client: a write whose answer is lost is outcome_unknown, a get is unavailable", "[integration]") {
    quiet();
    asio::io_context io;
    asio::ip::tcp::acceptor acceptor{io, {asio::ip::address_v4::loopback(), 0}};
    const auto server = acceptor.local_endpoint();
    asio::co_spawn(io, swallowing_server(std::move(acceptor)), asio::detached);
    net::client client{io.get_executor(),
                       {server},
                       net::client_options{.timeout = 400ms, .attempt_timeout = 100ms, .retry_pause = 20ms}};

    // The write went out, so it may have been executed: claiming either way would be a lie.
    CHECK(run(io, client.execute(kv::put{.key = "a", .value = "1"})) ==
          outcome{std::unexpected(net::client_error::outcome_unknown)});
    // A get changes nothing, so a lost answer just means "no answer".
    CHECK(run(io, client.execute(kv::get{.key = "a"})) == outcome{std::unexpected(net::client_error::unavailable)});
}
