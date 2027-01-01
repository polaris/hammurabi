#ifndef HAMMURABI_NET_CLIENT_H
#define HAMMURABI_NET_CLIENT_H

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/ip/tcp.hpp>
#include <hammurabi/kv/command.h>
#include <hammurabi/kv/protocol.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <optional>
#include <string_view>
#include <vector>

namespace hammurabi::net {

enum class client_error : std::uint8_t {
    unavailable,        // no answer before the deadline, and the operation surely had no effect
    outcome_unknown,    // no answer before the deadline, but a write may have been executed
    too_large,          // refused without being executed: key and value exceed max_payload_bytes
    protocol_error,     // the server could not decode our request, or answered nonsense: different versions?
    change_in_progress, // another change of the members was still not committed at the deadline; nothing was changed
    invalid_change,     // the cluster refused the change: it is not allowed, now or later
};

[[nodiscard]] std::string_view describe(client_error error);

struct client_options {
    std::chrono::milliseconds timeout{5000};        // for one call, such as execute(), retries included
    std::chrono::milliseconds attempt_timeout{500}; // for one server: connect, send and wait for the answer
    std::chrono::milliseconds retry_pause{50};      // before the next server, unless we were sent to the leader
};

// Finds the leader and executes one operation at a time, retrying until it gets an answer or the deadline passes.
// Writes run in a session, so a retry after a lost answer is executed at most once (section 5.8).
class client {
public:
    client(asio::any_io_executor executor, std::vector<asio::ip::tcp::endpoint> servers, client_options options = {});

    asio::awaitable<std::expected<kv::result, client_error>> execute(kv::operation op);

    // The admin requests (section 5.14). They need no session: a retry is harmless, because adding a member that is
    // there already, or removing one that is gone, changes nothing. While another change is not committed yet (the
    // promotion of a learner, say), a change is tried again until the deadline.
    asio::awaitable<std::expected<void, client_error>> add_member(kv::add_member request);
    asio::awaitable<std::expected<void, client_error>> remove_member(kv::remove_member request);
    asio::awaitable<std::expected<kv::members, client_error>> members();

private:
    struct attempt_result {
        std::optional<kv::response> response;
        bool sent = false; // the whole request went out: a server may have received it
    };
    struct send_result {
        std::optional<kv::response> answer; // anything but not_leader; empty if the deadline passed first
        bool sent = false;
        bool unanswered = false; // a server may have received the whole request without answering it
    };

    asio::awaitable<std::expected<kv::response, client_error>> administer(kv::admin_request request);
    asio::awaitable<send_result> send(kv::client_request request, std::chrono::steady_clock::time_point deadline);
    asio::awaitable<void> pause(std::chrono::steady_clock::time_point deadline); // retry_pause, not past the deadline
    asio::awaitable<attempt_result> try_server(asio::ip::tcp::endpoint server, std::vector<std::byte> request);
    asio::ip::tcp::endpoint next_server();

    asio::any_io_executor executor_;
    std::vector<asio::ip::tcp::endpoint> servers_;
    client_options options_;
    std::size_t next_ = 0;                             // round robin through servers_
    std::optional<asio::ip::tcp::endpoint> preferred_; // the leader as far as we know: tried first
};

} // namespace hammurabi::net

#endif // HAMMURABI_NET_CLIENT_H
