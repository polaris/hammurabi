#include "hammurabi/net/host.h"

#include <asio/any_io_executor.hpp>
#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/ip/udp.hpp>
#include <asio/use_awaitable.hpp>
#include <hammurabi/net/address.h>
#include <hammurabi/net/log.h>
#include <hammurabi/net/udp_transport.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/replica/replica.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <exception>
#include <format>
#include <map>
#include <random>
#include <ranges>
#include <string>
#include <string_view>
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

host::host(asio::any_io_executor executor, host_config cfg, udp_transport transport)
: executor_{std::move(executor)}
, cfg_{std::move(cfg)}
, raft_endpoints_{raft_endpoints(cfg_)}
, storage_{cfg_.data_dir}
, replica_{raft_config(cfg_), &storage_, client_addresses(cfg_)} // loads term, vote and log from storage_
, transport_{std::move(transport)}
, timer_{executor_}
, last_term_{replica_.node().current_term()} {
    if (storage_.discarded_bytes() > 0) {
        log::warning("cut {} bytes of an incomplete record off the end of the log (a crash during a write)",
                     storage_.discarded_bytes());
    }
    log::info("starting in term {} with {} log entries", last_term_, replica_.node().log().size());
}

void host::start() {
    spawn(tick_loop());
    spawn(receive_loop());
}

void host::stop() {
    stopped_ = true;
    timer_.cancel();
    transport_.close();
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
    log_changes();
}

void host::log_changes() {
    const auto& n = replica_.node();
    if (n.current_role() == last_role_ && n.current_term() == last_term_) {
        return;
    }
    last_role_ = n.current_role();
    last_term_ = n.current_term();
    log::info("{} in term {}", role_name(last_role_), last_term_);
}

} // namespace hammurabi::net
