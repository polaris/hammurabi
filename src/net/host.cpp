#include "hammurabi/net/host.h"

#include <asio/any_completion_handler.hpp>
#include <asio/any_io_executor.hpp>
#include <asio/as_tuple.hpp>
#include <asio/async_result.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ip/udp.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/net/address.h>
#include <hammurabi/net/frame_stream.h>
#include <hammurabi/net/log.h>
#include <hammurabi/net/udp_transport.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/replica/replica.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <map>
#include <memory>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace hammurabi::net {

namespace {

std::string_view role_name(raft::role r) {
    switch (r) {
        case raft::role::follower:
            return "follower";
        case raft::role::candidate:
            return "candidate";
        case raft::role::leader:
            return "leader";
    }
    return "?";
}

raft::config raft_config(const host_config& cfg) {
    std::random_device device; // the server's only source of randomness: the core never reads one (section 5.11)
    const auto seed = (std::uint64_t{device()} << 32U) | device();
    return raft::config{
        .self = cfg.self,
        .members = cfg.nodes | std::views::transform(&node_address::id) | std::ranges::to<std::vector>(),
        .random_seed = seed,
    };
}

// What a follower puts into a leader hint: where clients reach the leader.
std::map<raft::node_id, std::string> client_addresses(const host_config& cfg) {
    std::map<raft::node_id, std::string> result;
    for (const auto& node : cfg.nodes) {
        result.emplace(node.id, to_string(node.client_endpoint()));
    }
    return result;
}

std::map<raft::node_id, asio::ip::udp::endpoint> raft_endpoints(const host_config& cfg) {
    std::map<raft::node_id, asio::ip::udp::endpoint> result;
    for (const auto& node : cfg.nodes) {
        result.emplace(node.id, node.raft_endpoint());
    }
    return result;
}

} // namespace

host::host(asio::any_io_executor executor, host_config cfg, udp_transport transport, asio::ip::tcp::acceptor acceptor)
: executor_{std::move(executor)}
, cfg_{std::move(cfg)}
, raft_endpoints_{raft_endpoints(cfg_)}
, storage_{cfg_.data_dir}
, replica_{raft_config(cfg_), &storage_, client_addresses(cfg_), cfg_.snapshot_every} // loads from storage_
, transport_{std::move(transport)}
, acceptor_{std::move(acceptor)}
, timer_{executor_}
, last_term_{replica_.node().current_term()}
, last_snapshot_{replica_.node().snapshot_index()} {
    if (storage_.discarded_bytes() > 0) {
        log::warning("cut {} bytes of an incomplete record off the end of the log (a crash during a write)",
                     storage_.discarded_bytes());
    }
    if (last_snapshot_ == 0) {
        log::info("starting in term {} with {} log entries", last_term_, replica_.node().log().size());
    } else {
        log::info("starting in term {} with a snapshot up to index {} and {} log entries after it", last_term_,
                  last_snapshot_, replica_.node().log().size());
    }
}

void host::start() {
    spawn(tick_loop());
    spawn(receive_loop());
    spawn(accept_loop());
}

void host::stop() {
    stopped_ = true;
    timer_.cancel();
    transport_.close();
    std::error_code error;
    if (acceptor_.close(error)) {
        log::debug("close: {}", error.message());
    }
    // The loops and connections notice later, when their operations complete with operation_aborted: Asio never
    // calls a handler from inside close(). So nothing erases from connections_ while we walk it.
    for (const auto& [id, connection] : connections_) {
        connection->close();
    }
}

const raft::node& host::node() const {
    return replica_.node();
}

void host::spawn(asio::awaitable<void> loop) {
    // asio::detached would swallow an exception. Rethrown from the completion handler, it leaves io_context::run(),
    // and main() stops the server: after a failed disk write nobody knows what is on disk (section 5.7).
    asio::co_spawn(executor_, std::move(loop), [this](const std::exception_ptr& error) {
        if (error && !stopped_) {
            std::rethrow_exception(error);
        }
    });
}

asio::awaitable<void> host::tick_loop() {
    auto next = std::chrono::steady_clock::now();
    while (!stopped_) {
        // A fixed rate, not "sleep one tick": a tick that runs late does not push all later ticks back.
        next += cfg_.tick_duration;
        // But after a long stall (a suspended laptop), skip the missed ticks instead of firing them all at once,
        // which would look like a long silence from the leader and start elections.
        next = std::max(next, std::chrono::steady_clock::now() - cfg_.tick_duration);
        timer_.expires_at(next);
        co_await timer_.async_wait(asio::use_awaitable);
        replica_.tick();
        flush();
    }
}

asio::awaitable<void> host::receive_loop() {
    while (!stopped_) {
        auto [env, sender] = co_await transport_.receive();
        // Only datagrams that come from the configured address of the node they claim to be from (section 5.6).
        if (env.to != cfg_.self || !from_member(env.from, sender)) {
            log::debug("ignored a datagram for node {} from {}, claiming to be node {}", env.to, to_string(sender),
                       env.from);
            continue;
        }
        replica_.receive(env);
        flush();
    }
}

asio::awaitable<void> host::accept_loop() {
    while (!stopped_) {
        auto [error, socket] = co_await acceptor_.async_accept(asio::as_tuple(asio::use_awaitable));
        if (error == asio::error::operation_aborted) {
            co_return; // stop() closed the acceptor
        }
        if (error) {
            // For example "too many open files". Not a reason to stop the node; wait a little instead of spinning.
            log::warning("accept: {}", error.message());
            asio::steady_timer pause{executor_, std::chrono::milliseconds{100}};
            co_await pause.async_wait(asio::as_tuple(asio::use_awaitable));
            continue;
        }
        spawn(serve_client(std::move(socket)));
    }
}

template<typename CompletionToken>
auto host::async_submit(kv::request request, CompletionToken&& token) {
    // async_initiate is Asio's way to write an asynchronous operation: the lambda starts it, and whatever the token
    // turns into (here a coroutine that resumes) is the handler that completes it.
    return asio::async_initiate<CompletionToken, void(kv::response)>(
        [this](asio::any_completion_handler<void(kv::response)> handler, const kv::request& req) {
            const request_id id = next_request_id_++;
            replica_.submit(id, req); // first: if the disk fails here, no handler is left waiting
            waiting_.emplace(id, std::move(handler));
            flush(); // the answer may already be there, such as not_leader
        },
        std::forward<CompletionToken>(token), std::move(request));
}

asio::awaitable<void> host::serve_client(asio::ip::tcp::socket socket) {
    const auto id = next_connection_id_++;
    const auto connection = std::make_shared<frame_stream>(std::move(socket));
    connections_.emplace(id, connection);
    log::debug("client {} connected", to_string(connection->remote_endpoint()));
    for (;;) {
        auto frame = co_await connection->read();
        if (stopped_) {
            break; // a stopped node answers nothing, like a crashed one
        }
        if (!frame) {
            if (frame.error() == frame_error::too_large) {
                // The rest of the frame is still in the stream, and we will not read it: answer, then hang up.
                co_await connection->write(kv::encode(kv::response{kv::rejection::too_large}));
            }
            break;
        }
        const auto request = kv::decode_request(*frame);
        // A malformed request still had a valid frame around it, so the connection stays usable.
        const auto response =
            request ? co_await async_submit(*request, asio::use_awaitable) : kv::response{kv::rejection::malformed};
        if (stopped_ || !co_await connection->write(kv::encode(response))) {
            break;
        }
    }
    log::debug("client {} disconnected", to_string(connection->remote_endpoint()));
    // Not reached after an exception (a disk error in async_submit), but then the whole server stops.
    connections_.erase(id);
}

bool host::from_member(raft::node_id id, const asio::ip::udp::endpoint& sender) const {
    const auto it = raft_endpoints_.find(id);
    return it != raft_endpoints_.end() && it->second == sender;
}

void host::flush() {
    // The node has already written to disk what these messages promise ("persist before you speak", section 5.7):
    // it calls the storage while it handles an event, and messages only leave through take_output().
    auto out = replica_.take_output();
    for (const auto& env : out.messages) {
        transport_.send(env, raft_endpoints_.at(env.to));
    }
    for (auto& [id, response] : out.responses) {
        const auto it = waiting_.find(id);
        if (it == waiting_.end()) {
            continue; // cannot happen: every submitted id waits until it is answered
        }
        // Posted, not called: calling it would resume the client's coroutine in the middle of this loop, and that
        // coroutine may submit again, which calls flush() again (section 5.4). Posted, it runs after flush().
        asio::post(executor_, [handler = std::move(it->second), answer = std::move(response)]() mutable {
            std::move(handler)(std::move(answer));
        });
        waiting_.erase(it);
    }
    log_changes(out);
}

void host::log_changes(const replica_output& out) {
    const auto& n = replica_.node();
    if (n.current_role() != last_role_ || n.current_term() != last_term_) {
        last_role_ = n.current_role();
        last_term_ = n.current_term();
        log::info("{} in term {}", role_name(last_role_), last_term_);
    }
    // The snapshot from disk comes out as restored too, at the first flush; the startup line has logged it.
    if (out.restored && *out.restored > last_snapshot_) {
        log::info("installed the leader's snapshot up to index {}", *out.restored);
    }
    if (out.compacted) {
        log::info("compacted the log up to index {}", *out.compacted);
    }
    last_snapshot_ = n.snapshot_index();
}

} // namespace hammurabi::net
