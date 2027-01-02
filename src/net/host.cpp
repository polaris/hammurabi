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
#include <cstddef>
#include <cstdint>
#include <exception>
#include <format>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi::net {

namespace {

// At most this many strangers are remembered; then the host starts over. A bound against made-up node ids: a real
// stranger sends again soon, and the datagram that just arrived is always answered.
constexpr std::size_t max_strangers = 64;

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

// A member as the configuration holds it: the addresses as text, which only the host parses (section 5.14).
raft::member to_member(const node_address& node) {
    return raft::member{.id = node.id,
                        .raft_address = to_string(node.raft_endpoint()),
                        .client_address = to_string(node.client_endpoint()),
                        .voter = true};
}

const node_address& own_entry(const host_config& cfg) {
    const auto it = std::ranges::find(cfg.nodes, cfg.self, &node_address::id);
    if (it == cfg.nodes.end()) {
        throw std::invalid_argument(std::format("node {} has no entry in host_config::nodes", cfg.self));
    }
    return *it;
}

raft::config raft_config(const host_config& cfg) {
    std::random_device device; // the server's only source of randomness: the core never reads one (section 5.11)
    const auto seed = (std::uint64_t{device()} << 32U) | device();
    std::optional<raft::configuration> bootstrap;
    if (cfg.bootstrap) {
        auto members = cfg.nodes | std::views::transform(to_member) | std::ranges::to<std::vector>();
        std::ranges::sort(members, {}, &raft::member::id); // a configuration lists the ids in ascending order
        bootstrap = raft::configuration{.members = std::move(members)};
    }
    return raft::config{.self = cfg.self, .bootstrap = std::move(bootstrap), .random_seed = seed};
}

// Where the members listen for Raft messages. A member whose address does not parse is left out: it gets nothing
// from us, and we accept nothing from it.
std::map<raft::node_id, asio::ip::udp::endpoint> raft_endpoints(const raft::configuration& config) {
    std::map<raft::node_id, asio::ip::udp::endpoint> result;
    for (const auto& m : config.members) {
        if (const auto endpoint = parse_endpoint(m.raft_address)) {
            result.emplace(m.id, asio::ip::udp::endpoint{endpoint->address(), endpoint->port()});
        } else {
            log::warning("node {} has an invalid raft address: {}", m.id, endpoint.error());
        }
    }
    return result;
}

// An address the way the host writes it: every host can parse it, and equal servers give equal text.
bool canonical(const std::string& address) {
    const auto endpoint = parse_endpoint(address);
    return endpoint && to_string(*endpoint) == address;
}

// The one check the replica cannot make, since only the host parses addresses: those of a member to add.
bool addresses_valid(const kv::client_request& req) {
    const auto* admin = std::get_if<kv::admin_request>(&req);
    const auto* add = admin != nullptr ? std::get_if<kv::add_member>(admin) : nullptr;
    return add == nullptr || (canonical(add->raft_address) && canonical(add->client_address));
}

// "1, 2, 3, 4 (learner)" for the log.
std::string describe(const raft::configuration& config) {
    if (config.members.empty()) {
        return "none yet";
    }
    std::string result;
    for (const auto& m : config.members) {
        result += std::format("{}{}{}", result.empty() ? "" : ", ", m.id, m.voter ? "" : " (learner)");
    }
    return result;
}

} // namespace

host::host(asio::any_io_executor executor, host_config cfg, udp_transport transport, asio::ip::tcp::acceptor acceptor)
: executor_{std::move(executor)}
, cfg_{std::move(cfg)}
, storage_{cfg_.data_dir}
, replica_{raft_config(cfg_), &storage_, cfg_.snapshot_every} // loads from storage_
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
    // The others send to the addresses in the configuration, and accept only datagrams from there (section 5.6).
    // Listening elsewhere, this node would hear nothing and be heard by nobody.
    const auto& stored = replica_.node().current_configuration();
    if (const auto* me = stored.find(cfg_.self); me != nullptr) {
        const auto given = to_member(own_entry(cfg_));
        if (me->raft_address != given.raft_address || me->client_address != given.client_address) {
            throw std::runtime_error(std::format("the configuration has node {} at {} (raft) and {} (clients), but "
                                                 "its --node entry says {} and {}",
                                                 cfg_.self, me->raft_address, me->client_address, given.raft_address,
                                                 given.client_address));
        }
    }
    follow_configuration();
    if (members_.members.empty()) {
        log::info("no members yet: waiting for a leader to add this node");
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
        // A member only from its configured address (section 5.6); a node outside the configuration from anywhere.
        if (env.to != cfg_.self || !accept_from(env.from, sender)) {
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
auto host::async_submit(kv::client_request request, CompletionToken&& token) {
    // async_initiate is Asio's way to write an asynchronous operation: the lambda starts it, and whatever the token
    // turns into (here a coroutine that resumes) is the handler that completes it.
    return asio::async_initiate<CompletionToken, void(kv::response)>(
        [this](asio::any_completion_handler<void(kv::response)> handler, const kv::client_request& req) {
            const request_id id = next_request_id_++;
            // First: if the disk fails here, no handler is left waiting.
            std::visit([this, id](const auto& r) { replica_.submit(id, r); }, req);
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
        // A malformed request still had a valid frame around it, so the connection stays usable. Plain ifs, not ?:
        // GCC 14 runs a co_await in the last branch of a nested ?: whenever the outer condition picks the inner ?:, so
        // a member with addresses the host cannot parse reached the replica, and the client heard invalid_change.
        kv::response response;
        if (!request) {
            response = kv::response{kv::rejection::malformed};
        } else if (!addresses_valid(*request)) {
            response = kv::response{kv::rejection::invalid_change};
        } else {
            response = co_await async_submit(*request, asio::use_awaitable);
        }
        if (stopped_ || !co_await connection->write(kv::encode(response))) {
            break;
        }
    }
    log::debug("client {} disconnected", to_string(connection->remote_endpoint()));
    // Not reached after an exception (a disk error in async_submit), but then the whole server stops.
    connections_.erase(id);
}

bool host::accept_from(raft::node_id id, const asio::ip::udp::endpoint& sender) {
    if (id == 0 || id == cfg_.self) {
        return false; // 0 is no node, and no node sends to itself
    }
    if (const auto it = raft_endpoints_.find(id); it != raft_endpoints_.end()) {
        return it->second == sender;
    }
    // Not a member: a leader whose entry has not reached us yet, or a removed server. Its answer goes back to where it
    // came from (section 5.14).
    if (strangers_.size() >= max_strangers && !strangers_.contains(id)) {
        strangers_.clear();
    }
    strangers_.insert_or_assign(id, sender);
    return true;
}

const asio::ip::udp::endpoint* host::endpoint_of(raft::node_id id) const {
    if (const auto it = raft_endpoints_.find(id); it != raft_endpoints_.end()) {
        return &it->second;
    }
    const auto it = strangers_.find(id);
    return it != strangers_.end() ? &it->second : nullptr;
}

void host::follow_configuration() {
    const auto& current = replica_.node().current_configuration();
    if (current == members_) {
        return;
    }
    members_ = current;
    raft_endpoints_ = raft_endpoints(members_);
    std::erase_if(strangers_, [this](const auto& s) { return raft_endpoints_.contains(s.first); }); // members now
    log::info("members: {} (configuration of index {})", describe(members_), replica_.node().configuration_index());
}

void host::flush() {
    // The node has already written to disk what these messages promise ("persist before you speak", section 5.7):
    // it calls the storage while it handles an event, and messages only leave through take_output().
    auto out = replica_.take_output();
    follow_configuration(); // first: the messages may already go to a member that has just joined
    for (const auto& env : out.messages) {
        const auto* to = endpoint_of(env.to);
        if (to == nullptr) {
            log::debug("dropped a message to node {}: no address known", env.to); // say, removed a moment ago
            continue;
        }
        transport_.send(env, *to);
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
