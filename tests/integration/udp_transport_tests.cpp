#include "run.h"

#include <asio/awaitable.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/address_v4.hpp>
#include <asio/ip/udp.hpp>
#include <catch2/catch_test_macros.hpp>
#include <hammurabi/net/udp_transport.h>
#include <hammurabi/raft/messages.h>
#include <hammurabi/raft/types.h>
#include <unit/raft_string_makers.h> // IWYU pragma: keep

#include <chrono>
#include <cstddef>
#include <exception>
#include <utility>
#include <vector>

namespace {

using namespace hammurabi;
using asio::ip::udp;

const udp::endpoint any_local_port{asio::ip::address_v4::loopback(), 0}; // the OS picks a free port

std::vector<raft::envelope> one_of_each() {
    return {
        {.from = 1, .to = 2, .msg = raft::request_vote{.term = 3, .last_log_index = 4, .last_log_term = 2}},
        {.from = 1, .to = 2, .msg = raft::request_vote_reply{.term = 3, .granted = true}},
        {.from = 1,
         .to = 2,
         .msg = raft::append_entries{.term = 3,
                                     .prev_log_index = 4,
                                     .prev_log_term = 2,
                                     .entries = {{.term = 3, .kind = raft::entry_kind::noop, .data = {}},
                                                 {.term = 3,
                                                  .kind = raft::entry_kind::command,
                                                  .data = std::vector<std::byte>(1000, std::byte{0x5A})}},
                                     .leader_commit = 4}},
        {.from = 1,
         .to = 2,
         .msg = raft::append_entries_reply{.term = 3, .success = false, .match_index = 0, .last_log_index = 7}},
    };
}

} // namespace

TEST_CASE("udp_transport: every message type arrives as sent", "[integration]") {
    asio::io_context io;
    net::udp_transport a{io.get_executor(), any_local_port};
    net::udp_transport b{io.get_executor(), any_local_port};
    REQUIRE(b.local_endpoint().port() != 0);

    for (const auto& env : one_of_each()) {
        CAPTURE(env);
        a.send(env, b.local_endpoint());
        const auto [received, sender] = testing::run(io, b.receive());
        CHECK(received == env);
        CHECK(sender == a.local_endpoint());
    }
}

TEST_CASE("udp_transport: datagrams that do not decode are skipped", "[integration]") {
    asio::io_context io;
    net::udp_transport a{io.get_executor(), any_local_port};
    net::udp_transport b{io.get_executor(), any_local_port};
    udp::socket raw{io, any_local_port};

    const std::vector garbage{std::byte{1}, std::byte{99}, std::byte{0}};
    raw.send_to(asio::buffer(garbage), b.local_endpoint());
    raw.send_to(asio::buffer(std::vector<std::byte>{}), b.local_endpoint()); // an empty datagram
    const raft::envelope good{.from = 1, .to = 2, .msg = raft::request_vote_reply{.term = 1, .granted = false}};
    a.send(good, b.local_endpoint());

    const auto [received, sender] = testing::run(io, b.receive());
    CHECK(received == good);
    CHECK(sender == a.local_endpoint());
}

TEST_CASE("udp_transport: close ends a waiting receive", "[integration]") {
    asio::io_context io;
    net::udp_transport b{io.get_executor(), any_local_port};
    bool ended_with_error = false;
    asio::co_spawn(io, b.receive(), [&ended_with_error](const std::exception_ptr& error, const auto& /*result*/) {
        ended_with_error = error != nullptr;
    });
    io.run_for(std::chrono::milliseconds{20}); // receive() is waiting now
    b.close();
    io.run_for(std::chrono::milliseconds{100});
    CHECK(ended_with_error);
}
