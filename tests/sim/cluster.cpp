#include "sim/cluster.h"

#include "sim/admin.h"
#include "sim/client.h"
#include "sim/client_packet.h"
#include "sim/history.h"
#include "sim/invariant_checker.h"
#include "sim/types.h"

#include <hammurabi/kv/format.h>
#include <hammurabi/kv/protocol.h>
#include <hammurabi/kv/state_machine.h>
#include <hammurabi/overloaded.h>
#include <hammurabi/raft/format.h>
#include <hammurabi/raft/node.h>
#include <hammurabi/raft/types.h>
#include <hammurabi/replica/replica.h>

#include <algorithm>
#include <cassert>
#include <format>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <ranges>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace hammurabi::sim {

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
    std::unreachable();
}

} // namespace

raft::configuration voters(const std::vector<raft::node_id>& ids) {
    raft::configuration config;
    for (const auto id : ids) {
        const auto address = std::format("{}", endpoint::node(id));
        config.members.push_back(
            raft::member{.id = id, .raft_address = address, .client_address = address, .voter = true});
    }
    return config;
}

cluster::cluster(std::size_t size, std::uint64_t seed, cluster_options options)
: options_{options}
, seeder_{seed}
, net_{seeder_()}
, client_net_{seeder_()}
, initial_{std::views::iota(raft::node_id{1}, static_cast<raft::node_id>(size) + 1) | std::ranges::to<std::vector>()} {
    for (const auto id : initial_) {
        const auto& address = addresses_.emplace(id, std::format("{}", endpoint::node(id))).first->second;
        admin_.learn(address, id);
    }
    for (const auto id : initial_) {
        storages_.emplace(id, std::make_unique<raft::memory_storage>());
        replicas_.emplace(id, make_replica(id));
    }
}

// A fresh seed on every start: a real server seeds from std::random_device, so a restarted node does not repeat
// its election timeouts. A node of the initial cluster passes the bootstrap on every start, as cluster.sh start
// does: only the first start, on an empty storage, uses it. A node started later never does, as cluster.sh add
// starts it without --bootstrap.
std::unique_ptr<replica> cluster::make_replica(raft::node_id id) {
    const bool initial = std::ranges::find(initial_, id) != initial_.end();
    return std::make_unique<replica>(raft::config{.self = id,
                                                  .bootstrap = initial ? std::optional{voters(initial_)} : std::nullopt,
                                                  .max_append_bytes = options_.max_append_bytes,
                                                  .random_seed = seeder_()},
                                     storages_.at(id).get(), options_.snapshot_every);
}

void cluster::step() {
    try {
        now_ += 1;
        for (const auto& packet : net_.deliver(now_)) {
            const auto target = replicas_.find(packet.to);
            if (target == replicas_.end()) {
                record(std::format("t={} lost    {} (node down)", now_, packet));
                continue;
            }
            record(std::format("t={} deliver {}", now_, packet));
            target->second->receive(packet);
        }
        for (const auto& packet : client_net_.deliver(now_)) {
            deliver(packet);
        }
        for (const auto& request : admin_.take_done()) {
            record(std::format("t={} done    {}", now_, request));
            if (const auto* removal = std::get_if<kv::remove_member>(&request)) {
                removed_.insert(removal->id);
            }
        }
        for (const auto& [id, r] : replicas_) {
            r->tick();
            distribute(id, r->take_output());
        }
        for (auto& c : clients_) {
            c.tick(now_);
            for (auto& packet : c.take_output()) {
                record(std::format("t={} send    {}", now_, packet));
                client_net_.send(std::move(packet), now_);
            }
        }
        admin_.tick(now_);
        for (auto& packet : admin_.take_output()) {
            record(std::format("t={} send    {}", now_, packet));
            client_net_.send(std::move(packet), now_);
        }
        for (const auto& [id, r] : replicas_) {
            const auto log = view_of(r->node());
            if (r->node().current_role() == raft::role::leader) {
                invariant_checker_.observe_leader(id, r->node().current_term(), log, now_);
            }
            invariant_checker_.check_configurations(id, log);
        }
        for (auto a = replicas_.begin(); a != replicas_.end(); ++a) {
            for (auto b = std::next(a); b != replicas_.end(); ++b) {
                invariant_checker::check_log_matching(a->first, view_of(a->second->node()), b->first,
                                                      view_of(b->second->node()));
            }
        }
    } catch (const invariant_violation& e) {
        throw invariant_violation{std::format("{}\n{}", e.what(), history())};
    }
}

// A packet from the client network: a request goes to a replica, under a fresh request id; a response to the client
// or the admin that waits for it.
void cluster::deliver(const client_packet& packet) {
    if (packet.to.role != endpoint::kind::node) {
        record(std::format("t={} deliver {}", now_, packet));
        if (packet.to.role == endpoint::kind::client) {
            clients_.at(packet.to.id - 1).receive(packet, now_);
        } else {
            admin_.receive(packet, now_);
        }
        return;
    }
    const auto target = replicas_.find(packet.to.id);
    if (target == replicas_.end()) {
        record(std::format("t={} lost    {} (node down)", now_, packet));
        return;
    }
    record(std::format("t={} deliver {}", now_, packet));
    const auto id = next_request_id_++;
    routes_.emplace(id, route{.requester = packet.from, .op_number = packet.op_number, .node = packet.to.id});
    std::visit(overloaded{
                   [](const kv::response&) { throw std::logic_error("a node got a response"); },
                   [&](const auto& request) { target->second->submit(id, request); }, // a request or an admin request
               },
               packet.body);
}

// One replica's output: Raft messages into the Raft network, committed entries to the invariant checker, answers
// back to the clients that wait for them.
void cluster::distribute(raft::node_id id, replica_output output) {
    for (auto& packet : output.messages) {
        record(std::format("t={} send    {}", now_, packet));
        net_.send(std::move(packet), now_);
    }
    if (output.restored) {
        record(std::format("t={} restore node {} index {}", now_, id, *output.restored));
    }
    for (const auto& [index, entry] : output.committed) {
        record(std::format("t={} commit  node {} index {} {}", now_, id, index, entry));
    }
    if (output.compacted) {
        record(std::format("t={} compact node {} index {}", now_, id, *output.compacted));
    }
    invariant_checker_.observe_committed(id, output.committed);
    for (auto& [request, response] : output.responses) {
        const auto waiting = routes_.find(request);
        if (waiting == routes_.end()) {
            continue; // submitted by the test itself: nobody waits
        }
        client_packet packet{
            .from = endpoint::node(id),
            .to = waiting->second.requester,
            .op_number = waiting->second.op_number,
            .body = std::move(response),
        };
        routes_.erase(waiting); // the replica answers every request exactly once
        record(std::format("t={} send    {}", now_, packet));
        client_net_.send(std::move(packet), now_);
    }
}

void cluster::run_for(tick_t ticks) {
    for (tick_t i = 0; i < ticks; ++i) {
        step();
    }
}

bool cluster::run_until(const std::function<bool()>& condition, tick_t limit) {
    for (tick_t i = 0; i < limit; ++i) {
        step();
        if (condition()) {
            return true;
        }
    }
    return false;
}

std::optional<raft::node_id> cluster::leader() const {
    std::optional<raft::node_id> result;
    raft::term_t best_term = 0;
    for (const auto& [id, r] : replicas_) {
        const auto& n = r->node();
        if (n.current_role() == raft::role::leader && (!result || n.current_term() > best_term)) {
            result = id;
            best_term = n.current_term();
        }
    }
    return result;
}

bool cluster::has_stable_leader() const {
    const auto l = leader();
    if (!l) {
        return false;
    }
    const auto term = node(*l).current_term();
    return std::ranges::all_of(replicas_, [&](const auto& entry) {
        const auto& [id, r] = entry;
        const auto& n = r->node();
        return n.current_term() == term && (id == *l || n.current_role() == raft::role::follower);
    });
}

bool cluster::caught_up() const {
    const auto l = leader();
    if (!l || !has_stable_leader()) {
        return false;
    }
    const auto last = node(*l).last_log_index();
    return std::ranges::all_of(replicas_, [last](const auto& entry) {
        const auto& n = entry.second->node();
        return n.last_log_index() == last && n.commit_index() == last;
    });
}

bool cluster::machines_agree() const {
    if (replicas_.empty()) {
        return true;
    }
    const auto& first = replicas_.begin()->second->machine();
    return std::ranges::all_of(replicas_, [&first](const auto& entry) { return entry.second->machine() == first; });
}

const raft::node& cluster::node(raft::node_id id) const {
    return replicas_.at(id)->node();
}

const kv::state_machine& cluster::machine(raft::node_id id) const {
    return replicas_.at(id)->machine();
}

void cluster::crash(raft::node_id id) {
    assert(is_up(id));
    take_down(id);
    record(std::format("t={} crash   node {}", now_, id));
}

void cluster::restart(raft::node_id id) {
    assert(!is_up(id) && !stopped_.contains(id));
    replicas_.emplace(id, make_replica(id));
    record(std::format("t={} restart node {}", now_, id));
}

bool cluster::is_up(raft::node_id id) const {
    return replicas_.contains(id);
}

void cluster::take_down(raft::node_id id) {
    replicas_.erase(id);
    // The host process died with the replica, and so did its client connections.
    std::erase_if(routes_, [id](const auto& entry) { return entry.second.node == id; });
}

raft::node_id cluster::start_node() {
    const auto id = storages_.rbegin()->first + 1; // a new id, even after the highest one was stopped for good
    const auto& address = addresses_.emplace(id, std::format("{}", endpoint::node(id))).first->second;
    storages_.emplace(id, std::make_unique<raft::memory_storage>());
    replicas_.emplace(id, make_replica(id));
    for (auto& c : clients_) {
        c.learn(address, id);
    }
    admin_.learn(address, id);
    record(std::format("t={} start   node {}", now_, id));
    return id;
}

void cluster::add_member(raft::node_id id) {
    const auto& address = addresses_.at(id);
    admin_.enqueue(kv::add_member{.id = id, .raft_address = address, .client_address = address});
}

void cluster::remove_member(raft::node_id id) {
    admin_.enqueue(kv::remove_member{.id = id});
}

bool cluster::admin_done() const {
    return admin_.idle();
}

void cluster::stop_removed() {
    for (const auto id : removed_) {
        if (is_up(id)) {
            take_down(id);
        }
        stopped_.insert(id);
        record(std::format("t={} stop    node {} (removed)", now_, id));
    }
    removed_.clear();
}

std::vector<raft::node_id> cluster::node_ids() const {
    return storages_ | std::views::keys |
           std::views::filter([this](raft::node_id id) { return !stopped_.contains(id); }) |
           std::ranges::to<std::vector>();
}

void cluster::submit(raft::node_id id, const kv::request& req) {
    replicas_.at(id)->submit(next_request_id_++, req); // no route: the answer is dropped
}

std::uint32_t cluster::add_client(const client_config& cfg) {
    const auto id = static_cast<std::uint32_t>(clients_.size() + 1);
    std::map<std::string, raft::node_id> nodes;
    for (const auto& [member, address] : addresses_) {
        nodes.emplace(address, member);
    }
    clients_.emplace_back(id, std::move(nodes), seeder_(), cfg);
    return id;
}

bool cluster::clients_done() const {
    return std::ranges::all_of(clients_, &client::done);
}

std::vector<recorded_op> cluster::operations() const {
    std::vector<recorded_op> result;
    for (const auto& c : clients_) {
        result.insert(result.end(), c.history().begin(), c.history().end());
    }
    // Stable: ops with the same call tick stay in client order, so the result is deterministic.
    std::ranges::stable_sort(result, {}, &recorded_op::call);
    return result;
}

network<raft::envelope>& cluster::net() {
    return net_;
}

network<client_packet>& cluster::client_net() {
    return client_net_;
}

tick_t cluster::now() const {
    return now_;
}

const invariant_checker& cluster::checker() const {
    return invariant_checker_;
}

std::string cluster::history() const {
    std::string result;
    for (const auto& s : history_) {
        result += s;
        result += "\n";
    }
    return result;
}

std::string cluster::describe() const {
    std::string result;
    for (const auto id : storages_ | std::views::keys) {
        const auto r = replicas_.find(id);
        if (r == replicas_.end()) {
            result += std::format("{}: {}\n", id, stopped_.contains(id) ? "stopped" : "down");
            continue;
        }
        const auto& n = r->second->node();
        result += std::format("{}: {} t={}\n", id, role_name(n.current_role()), n.current_term());
    }
    return result;
}

void cluster::record(std::string line) {
    history_.push_back(std::move(line));
    if (history_.size() > history_limit) {
        history_.pop_front();
    }
}

} // namespace hammurabi::sim
