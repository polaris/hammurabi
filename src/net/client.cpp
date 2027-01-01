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
            case kv::rejection::change_in_progress:
                return client_error::change_in_progress;
            case kv::rejection::invalid_change:
                return client_error::invalid_change;
        }
    }
    return client_error::protocol_error; // a result where we expected registered, or the other way round
}

// What an add_member or remove_member answers when it worked: ok.
std::expected<void, client_error> expect_ok(const std::expected<kv::response, client_error>& answer) {
    if (!answer) {
        return std::unexpected(answer.error());
    }
    if (*answer != kv::response{kv::result{}}) {
        return std::unexpected(to_error(*answer));
    }
    return {};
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
        case client_error::change_in_progress:
            return "another change of the members is not committed yet; nothing was changed";
        case client_error::invalid_change:
            return "the cluster refused the change: no voter would be left, the id belongs to a member with other "
                   "addresses, or an address is invalid";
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

asio::awaitable<std::expected<void, client_error>> client::add_member(kv::add_member request) {
    co_return expect_ok(co_await administer(std::move(request)));
}

asio::awaitable<std::expected<void, client_error>> client::remove_member(kv::remove_member request) {
    co_return expect_ok(co_await administer(request));
}

asio::awaitable<std::expected<kv::members, client_error>> client::members() {
    const auto answer = co_await administer(kv::get_members{});
    if (!answer) {
        co_return std::unexpected(answer.error());
    }
    if (const auto* list = std::get_if<kv::members>(&*answer)) {
        co_return *list;
    }
    co_return std::unexpected(to_error(*answer));
}

asio::awaitable<std::expected<kv::response, client_error>> client::administer(kv::admin_request request) {
    const auto deadline = std::chrono::steady_clock::now() + options_.timeout;
    const bool changes = !std::holds_alternative<kv::get_members>(request);
    bool lost = false; // an earlier attempt may have made the change without our hearing of it
    bool busy = false; // the last answer said that another change is in progress
    for (;;) {
        const auto attempt = co_await send(request, deadline);
        lost = lost || attempt.unanswered;
        if (!attempt.answer) {
            co_return std::unexpected(changes && lost ? client_error::outcome_unknown
                                      : busy          ? client_error::change_in_progress
                                                      : client_error::unavailable);
        }
        if (*attempt.answer != kv::response{kv::rejection::change_in_progress}) {
            co_return *attempt.answer;
        }
        busy = true;
        co_await pause(deadline); // the other change commits within milliseconds, unless the cluster has no majority
    }
}

asio::awaitable<client::send_result> client::send(kv::client_request request,
                                                  std::chrono::steady_clock::time_point deadline) {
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
        result.unanswered = result.unanswered || (attempt.sent && !attempt.response);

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
            co_await pause(deadline);
        }
    }
}

asio::awaitable<void> client::pause(std::chrono::steady_clock::time_point deadline) {
    asio::steady_timer timer{
        executor_, std::min(std::chrono::duration_cast<std::chrono::steady_clock::duration>(options_.retry_pause),
                            deadline - std::chrono::steady_clock::now())};
    co_await timer.async_wait(asio::as_tuple(asio::use_awaitable));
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
