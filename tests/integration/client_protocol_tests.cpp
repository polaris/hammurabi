#include "run.h"
#include "test_cluster.h"

#include <asio/awaitable.hpp>
#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/address_v4.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/this_coro.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <catch2/catch_test_macros.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/net/address.h>
#include <hammurabi/net/frame_stream.h>
#include <hammurabi/net/log.h>
#include <unit/kv_string_makers.h> // IWYU pragma: keep

#include <array>
#include <chrono>
#include <cstddef>
#include <stdexcept>
#include <utility>
#include <variant>
#include <vector>

using namespace std::chrono_literals;
namespace kv = hammurabi::kv;
namespace net = hammurabi::net;
using hammurabi::testing::run;
using hammurabi::testing::test_cluster;

namespace {

asio::awaitable<net::frame_stream> connect(asio::ip::tcp::endpoint server) {
    asio::ip::tcp::socket socket{co_await asio::this_coro::executor};
    co_await socket.async_connect(server, asio::use_awaitable);
    co_return net::frame_stream{std::move(socket)};
}

// One connection; sends a request and waits for its answer, one at a time.
class raw_client {
public:
    explicit raw_client(net::frame_stream stream) : stream_{std::move(stream)} {}

    asio::awaitable<kv::response> ask(kv::request request) { co_return co_await ask_raw(kv::encode(request)); }

    asio::awaitable<kv::response> ask_raw(std::vector<std::byte> payload) {
        if (!co_await stream_.write(std::move(payload))) {
            throw std::runtime_error("write failed");
        }
        auto frame = co_await stream_.read();
        if (!frame) {
            throw std::runtime_error("no answer");
        }
        co_return kv::decode_response(*frame).value();
    }

private:
    net::frame_stream stream_;
};

asio::awaitable<kv::response> ask_once(asio::ip::tcp::endpoint server, kv::request request) {
    raw_client client{co_await connect(server)};
    co_return co_await client.ask(std::move(request));
}

asio::awaitable<std::pair<asio::ip::tcp::socket, asio::ip::tcp::socket>> socket_pair() {
    const auto executor = co_await asio::this_coro::executor;
    asio::ip::tcp::acceptor acceptor{executor, {asio::ip::address_v4::loopback(), 0}};
    asio::ip::tcp::socket client{executor};
    co_await client.async_connect(acceptor.local_endpoint(), asio::use_awaitable); // done once the kernel accepted
    auto server = co_await acceptor.async_accept(asio::use_awaitable);
    co_return std::pair{std::move(client), std::move(server)};
}

asio::awaitable<void> write_all(net::frame_stream stream, std::vector<std::vector<std::byte>> frames) {
    for (auto& frame : frames) {
        if (!co_await stream.write(std::move(frame))) {
            throw std::runtime_error("write failed");
        }
    }
}

asio::awaitable<std::vector<std::vector<std::byte>>> round_trip(std::vector<std::vector<std::byte>> frames) {
    auto [writer_socket, reader_socket] = co_await socket_pair();
    net::frame_stream writer{std::move(writer_socket)};
    net::frame_stream reader{std::move(reader_socket)};
    // The writer runs on its own, so a large frame cannot block it while nobody reads yet.
    asio::co_spawn(co_await asio::this_coro::executor, write_all(std::move(writer), frames), asio::detached);
    std::vector<std::vector<std::byte>> received;
    received.reserve(frames.size());
    for (std::size_t i = 0; i < frames.size(); ++i) {
        received.push_back((co_await reader.read()).value());
    }
    co_return received;
}

// Writes raw bytes, hangs up, and returns the reading frame_stream's first two results, which must be errors.
asio::awaitable<std::vector<net::frame_error>> read_errors(std::vector<std::byte> bytes) {
    auto [writer, reader_socket] = co_await socket_pair();
    co_await asio::async_write(writer, asio::buffer(bytes), asio::use_awaitable);
    writer.close();
    net::frame_stream reader{std::move(reader_socket)};
    std::vector<net::frame_error> errors;
    for (int i = 0; i < 2; ++i) {
        auto frame = co_await reader.read();
        if (frame) {
            throw std::logic_error("unexpected frame");
        }
        errors.push_back(frame.error());
    }
    co_return errors;
}

void quiet() {
    net::log::set_level(net::log::level::warning);
}

} // namespace

TEST_CASE("frame_stream: frames keep their boundaries, from empty up to max_frame_bytes", "[integration]") {
    asio::io_context io;
    const std::vector<std::vector<std::byte>> frames{
        {}, {std::byte{1}}, std::vector<std::byte>(net::max_frame_bytes, std::byte{7}), {std::byte{2}, std::byte{3}}};
    CHECK(run(io, round_trip(frames)) == frames);
}

TEST_CASE("frame_stream: a frame over the limit is too_large, one cut off is closed", "[integration]") {
    using enum net::frame_error;
    asio::io_context io;
    SECTION("the header announces max_frame_bytes + 1: too_large, and the payload is not waited for") {
        static_assert(net::max_frame_bytes + 1 == 0x0001'0001);
        CHECK(run(io, read_errors({std::byte{0}, std::byte{1}, std::byte{0}, std::byte{1}})) ==
              std::vector{too_large, closed});
    }
    // The second read() comes after end-of-file. On Linux it waited forever until frame_stream stopped reading
    // after its first error; macOS answered it with end-of-file again.
    SECTION("the peer hangs up after 3 of 10 announced bytes") {
        CHECK(run(io, read_errors({std::byte{0}, std::byte{0}, std::byte{0}, std::byte{10}, std::byte{1}, std::byte{2},
                                   std::byte{3}})) == std::vector{closed, closed});
    }
}

TEST_CASE("client protocol: a session's put reaches the leader, and a get reads it", "[integration]") {
    quiet();
    test_cluster cluster{3};
    REQUIRE(cluster.run_until([&cluster] { return cluster.leader().has_value(); }, 2s));
    const auto leader = cluster.client_endpoint(cluster.require_leader());

    const auto session = [](asio::ip::tcp::endpoint server) -> asio::awaitable<std::vector<kv::response>> {
        raw_client client{co_await connect(server)};
        std::vector<kv::response> answers;
        answers.push_back(co_await client.ask({.op = kv::register_client{}}));
        const auto id = std::get<kv::registered>(answers.back()).client_id;
        answers.push_back(
            co_await client.ask({.client_id = id, .sequence = 1, .op = kv::put{.key = "a", .value = "1"}}));
        answers.push_back(co_await client.ask({.op = kv::get{.key = "a"}}));
        co_return answers;
    };
    const auto answers = run(cluster.io(), session(leader));
    REQUIRE(answers.size() == 3);
    CHECK(std::holds_alternative<kv::registered>(answers[0]));
    CHECK(answers[1] == kv::response{kv::result{.code = kv::status::ok}});
    CHECK(answers[2] == kv::response{kv::result{.code = kv::status::ok, .value = "1"}});
}

TEST_CASE("client protocol: a follower answers not_leader with the leader's client address", "[integration]") {
    quiet();
    test_cluster cluster{3};
    REQUIRE(cluster.run_until([&cluster] { return cluster.leader().has_value(); }, 2s));
    const auto leader = cluster.require_leader();
    const auto follower = cluster.require_follower();
    // The follower learns who leads from the leader's first append_entries.
    REQUIRE(cluster.run_until([&] { return cluster.host(follower).node().leader_hint() == leader; }, 2s));

    const auto answer = run(cluster.io(), ask_once(cluster.client_endpoint(follower), {.op = kv::get{.key = "a"}}));
    CHECK(answer == kv::response{kv::not_leader{.leader_address = net::to_string(cluster.client_endpoint(leader))}});
}

TEST_CASE("client protocol: a malformed request is rejected, and the connection stays usable", "[integration]") {
    quiet();
    test_cluster cluster{3};
    REQUIRE(cluster.run_until([&cluster] { return cluster.leader().has_value(); }, 2s));

    const auto exchange = [](asio::ip::tcp::endpoint server) -> asio::awaitable<std::vector<kv::response>> {
        raw_client client{co_await connect(server)};
        std::vector<kv::response> answers;
        answers.push_back(co_await client.ask_raw({std::byte{0xFF}, std::byte{0xFF}}));
        answers.push_back(co_await client.ask({.op = kv::get{.key = "a"}}));
        co_return answers;
    };
    const auto answers = run(cluster.io(), exchange(cluster.client_endpoint(cluster.require_leader())));
    REQUIRE(answers.size() == 2);
    CHECK(answers[0] == kv::response{kv::rejection::malformed});
    CHECK(answers[1] == kv::response{kv::result{.code = kv::status::not_found}});
}

TEST_CASE("client protocol: a frame that announces 1 GiB is rejected before anything is allocated", "[integration]") {
    quiet();
    test_cluster cluster{3};
    REQUIRE(cluster.run_until([&cluster] { return cluster.leader().has_value(); }, 2s));

    // Only the header goes out, no payload: a server that tried to read 1 GiB would wait forever, and run() would
    // time out. Instead it answers at once and hangs up.
    const auto announce = [](asio::ip::tcp::endpoint server) -> asio::awaitable<std::pair<kv::response, bool>> {
        asio::ip::tcp::socket socket{co_await asio::this_coro::executor};
        co_await socket.async_connect(server, asio::use_awaitable);
        const std::array header{std::byte{0x40}, std::byte{0}, std::byte{0}, std::byte{0}}; // 2^30, big-endian
        co_await asio::async_write(socket, asio::buffer(header), asio::use_awaitable);
        net::frame_stream stream{std::move(socket)};
        const auto answer = co_await stream.read();
        const auto after = co_await stream.read();
        co_return std::pair{kv::decode_response(answer.value()).value(),
                            !after && after.error() == net::frame_error::closed};
    };
    const auto [answer, closed] = run(cluster.io(), announce(cluster.client_endpoint(cluster.require_leader())));
    CHECK(answer == kv::response{kv::rejection::too_large});
    CHECK(closed);
}
