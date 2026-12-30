#include "hammurabi/net/client.h"

#include <asio/any_io_executor.hpp>
#include <asio/as_tuple.hpp>
#include <asio/awaitable.hpp>
#include <asio/cancel_after.hpp>
#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/net/address.h>
#include <hammurabi/net/frame_stream.h>
#include <hammurabi/net/log.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <exception>
#include <expected>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi::net {

namespace {

// What a definite answer other than a result means for the caller.
client_error to_error(const kv::response& answer) {
    if (const auto* rejection = std::get_if<kv::rejection>(&answer)) {
        switch (*rejection) {
            case kv::rejection::too_large:
                return client_error::too_large;
            case kv::rejection::session_expired:
                // The cluster forgot our session, so it cannot tell whether an earlier attempt, whose answer we
                // lost, was executed. Saying "unknown" is the only honest answer.
                return client_error::outcome_unknown;
            case kv::rejection::malformed:
                return client_error::protocol_error;
        }
    }
    return client_error::protocol_error; // a result where we expected registered, or the other way round
}

} // namespace

std::string_view describe(client_error error) {
    switch (error) {
        case client_error::unavailable:
            return "no server answered in time; nothing was changed";
        case client_error::outcome_unknown:
            return "no answer in time; the write may or may not have been executed";
        case client_error::too_large:
            return "key and value are too large";
        case client_error::protocol_error:
            return "the server did not understand the request (different versions?)";
    }
    return "unknown error";
}

client::client(asio::any_io_executor executor, std::vector<asio::ip::tcp::endpoint> servers, client_options options)
: executor_{std::move(executor)}
, servers_{std::move(servers)}
, options_{options} {
    if (servers_.empty()) {
        throw std::invalid_argument("client: no servers");
    }
}

asio::awaitable<std::expected<kv::result, client_error>> client::execute(kv::operation op) {
    const auto deadline = std::chrono::steady_clock::now() + options_.timeout;
    kv::request request{.op = std::move(op)};
    const bool is_write = !std::holds_alternative<kv::get>(request.op);
    if (is_write) {
        // A session makes retries safe: the cluster executes each (client id, sequence) at most once. A one-shot
        // client registers for each write; the session it leaves behind is evicted eventually (section 5.8).
        const auto registration = co_await send(kv::request{.op = kv::register_client{}}, deadline);
        if (!registration.answer) {
            co_return std::unexpected(client_error::unavailable); // the write itself never left
        }
        const auto* registered = std::get_if<kv::registered>(&*registration.answer);
        if (registered == nullptr) {
            co_return std::unexpected(to_error(*registration.answer));
        }
        request.client_id = registered->client_id;
        request.sequence = 1;
    }

    // The same request, same sequence number included, until a server answers it.
    const auto attempt = co_await send(request, deadline);
    if (!attempt.answer) {
        co_return std::unexpected(is_write && attempt.sent ? client_error::outcome_unknown : client_error::unavailable);
    }
    if (const auto* result = std::get_if<kv::result>(&*attempt.answer)) {
        co_return *result;
    }
    co_return std::unexpected(to_error(*attempt.answer));
}

asio::awaitable<client::send_result> client::send(kv::request request, std::chrono::steady_clock::time_point deadline) {
    const auto bytes = kv::encode(request);
    send_result result;
    for (;;) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            co_return result;
        }
        const auto server = next_server();
        const auto timeout = std::min(
            std::chrono::duration_cast<std::chrono::steady_clock::duration>(options_.attempt_timeout), deadline - now);
        // The attempt runs as its own coroutine so that one timeout covers all of it. When cancel_after fires, it
        // cancels whatever the attempt waits for at that moment: connect, write or read.
        const auto [error, attempt] = co_await asio::co_spawn(
            executor_, try_server(server, bytes), asio::cancel_after(timeout, asio::as_tuple(asio::use_awaitable)));
        if (error) {
            std::rethrow_exception(error); // not a network problem: try_server turns those into values
        }
        result.sent = result.sent || attempt.sent;

        bool sent_to_leader = false;
        if (attempt.response) {
            const auto* redirect = std::get_if<kv::not_leader>(&*attempt.response);
            if (redirect == nullptr) {
                preferred_ = server; // it answered, so it leads (or did a moment ago): start there next time
                result.answer = *attempt.response;
                co_return result;
            }
            if (redirect->leader_address) {
                if (const auto leader = parse_endpoint(*redirect->leader_address)) {
                    preferred_ = *leader;
                    sent_to_leader = true;
                }
            }
        }
        if (!sent_to_leader) {
            preferred_.reset();
            // No leader known (an election may be running), or the server did not answer: wait a little rather
            // than hammer the next one.
            asio::steady_timer pause{
                executor_,
                std::min(std::chrono::duration_cast<std::chrono::steady_clock::duration>(options_.retry_pause),
                         deadline - std::chrono::steady_clock::now())};
            co_await pause.async_wait(asio::as_tuple(asio::use_awaitable));
        }
    }
}

asio::awaitable<client::attempt_result> client::try_server(asio::ip::tcp::endpoint server,
                                                           std::vector<std::byte> request) {
    attempt_result result;
    try {
        asio::ip::tcp::socket socket{executor_};
        const auto [connect_error] = co_await socket.async_connect(server, asio::as_tuple(asio::use_awaitable));
        if (connect_error) {
            log::debug("connect to {}: {}", to_string(server), connect_error.message());
            co_return result;
        }
        frame_stream stream{std::move(socket)};
        if (!co_await stream.write(std::move(request))) {
            co_return result; // not all of it went out, so no server can have a complete request
        }
        result.sent = true;
        auto frame = co_await stream.read();
        if (!frame) {
            co_return result;
        }
        if (auto response = kv::decode_response(*frame)) {
            result.response = std::move(*response);
        }
    } catch (const std::system_error& e) {
        // The timeout fired between two operations: the next co_await throws instead of starting one.
        if (e.code() != asio::error::operation_aborted) {
            throw;
        }
    }
    co_return result;
}

asio::ip::tcp::endpoint client::next_server() {
    if (preferred_) {
        return *preferred_;
    }
    const auto server = servers_[next_ % servers_.size()];
    ++next_;
    return server;
}

} // namespace hammurabi::net
