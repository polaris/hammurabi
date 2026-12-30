#ifndef HAMMURABI_TESTS_INTEGRATION_RUN_H
#define HAMMURABI_TESTS_INTEGRATION_RUN_H

#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/use_future.hpp>
#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <future>
#include <utility>

namespace hammurabi::testing {

// Runs task in io until it finishes, at most for timeout, and returns its result; exceptions propagate. The timeout
// keeps a lost datagram or a missing answer from hanging the test run.
template<typename T>
T run(asio::io_context& io, asio::awaitable<T> task, std::chrono::milliseconds timeout = std::chrono::seconds{2}) {
    auto result = asio::co_spawn(io, std::move(task), asio::use_future);
    io.restart(); // a previous run may have stopped it
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (result.wait_for(std::chrono::seconds{0}) != std::future_status::ready &&
           std::chrono::steady_clock::now() < deadline) {
        io.run_for(std::chrono::milliseconds{10});
    }
    REQUIRE(result.wait_for(std::chrono::seconds{0}) == std::future_status::ready);
    return result.get();
}

} // namespace hammurabi::testing

#endif // HAMMURABI_TESTS_INTEGRATION_RUN_H
